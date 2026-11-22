# Cascade refactor: pre-expanded declarations, packed priority, per-property winners

Target: the ~460 ms selector-matching and ~870 ms declaration-application slices
of the 2.4–2.7 s "cascade" line, with byte-identical
`computed_style` / `custom_props` / `pseudo_styles` output.

This is a design, not a patch. Every recommendation is constrained by the current
engine's observable behaviour, including two behaviours that are *not* what CSS
says — see §4.1 and §4.2.

---

## 1. Where the time actually goes today

`cascade_element()` currently does, per element:

1. `collect_candidates()` — union of tag/id/class/universal buckets, sort+unique.
2. For each candidate rule, re-test **every** `ComplexSelector` right-to-left.
3. Emit one `Candidate` **per matched declaration**, then `stable_sort` the whole
   list (`!important`, layer, specificity, order).
4. Walk the sorted list: `resolve_vars()` → `expand_declaration()` → write into
   `std::map<std::string,std::string>`.
5. Inheritance pass, inline style, `style_override`, pseudo buckets, keyframes.

Steps 3–4 are O(matched declarations) with a string-keyed map write and a
shorthand expansion on every element, even though only the last declaration per
property survives. That is the 870 ms. Step 2 is the 460 ms.

The refactor moves 3–4 to O(distinct properties) with **no sort**, and adds a
conservative prune to 2.

---

## 2. Architecture

Split the work along the lifetime of the data, not along the current function
boundaries:

```
StyleSheet::parse                 raw rules (unchanged)
        │
build_setup (cached per generation+viewport)
        ├── filtered rule list + Index                  (exists)
        ├── PropTable: name ↔ PropId                    (new)
        ├── ExpandedDecl[] per rule span                (new, shorthand-expanded once)
        ├── selector Parts + ancestor bloom per selector(new)
        └── pseudo_generates                            (exists)
        │
cascade_element (per element)
        ├── match: candidates → (rule, spec) pairs      (pruned)
        ├── select: Winner[prop] = max(key)             (no sort, O(1) per decl)
        ├── resolve: replay winners in ascending key,
        │            resolving var()/IACVT/font-size/line-height/currentColor
        └── materialize: write Node::computed_style (adapter, unchanged format)
```

Three invariants make this safe:

- **Expansion is element-independent.** `expand_declaration(name, value, out)`
  reads only its arguments, so it can run once per rule. (Verified: it takes no
  node, style or parent.)
- **Winner selection is element-independent given the matched (rule, spec).**
  Specificity is the only per-element input to the key.
- **Cross-property reads happen only for three properties** (`font-size`,
  `line-height`, `color`). Everything else is independent, so replaying only
  winners cannot change the final map — provided those three keep their full
  candidate list (§4.3).

### File split

- `include/css.h` — `PropId`, `ExpandedDecl`, `RuleSpan`, `PriorityKey`, the new
  `CascadeSetup` fields. No behaviour.
- `src/css_parser.cpp` — unchanged except it keeps assigning `generation`.
- `src/css_cascade.cpp` — expansion, priority packing, winner selection, replay.
  `cascade_element` loses `Candidate` and `stable_sort` entirely.
- `src/css_props.cpp` *(new, optional)* — the `PropTable` and the name↔id map, so
  `css_cascade.cpp` (2.3k lines) does not grow further.

---

## 3. Concrete C++20 types

```cpp
// include/css.h
using PropId = std::uint16_t;            // 0 reserved for "unknown"
constexpr PropId kPropUnknown = 0;

struct PropTable {
    std::vector<std::string> names;                 // PropId -> spelling
    std::unordered_map<std::string, PropId> ids;    // spelling -> PropId
    PropId intern(std::string_view name);           // stable for the sheet's life
};

// One longhand, already expanded from its shorthand, owned by the setup.
struct ExpandedDecl {
    PropId   prop   = kPropUnknown;
    std::string value;        // raw specified value, var() still unresolved
    std::uint64_t base_key;   // important + layer rank, packed (see §3.1)
    std::uint32_t order;      // rule document order (same for every decl of a rule)
};

struct RuleSpan { std::uint32_t begin = 0, count = 0; };

struct CascadeSetup {
    Index index;
    std::vector<const Rule*> rules;          // index into this vector = rule slot
    std::vector<RuleSpan>     spans;         // slot -> ExpandedDecl range
    std::vector<ExpandedDecl> decls;         // arena; spans index into it
    PropTable props;
    std::map<std::string, bool> pseudo_generates;
    const std::vector<KeyframeBlock>* keyframes = nullptr;
    unsigned long long generation = 0;
    bool packable = true;                    // false => legacy slow path (§3.2)
};
```

`value` is owned rather than a `string_view` because shorthand expansion produces
new strings (`margin: 4px` → four longhands). An arena of `std::string` in a
`std::deque`/reserved vector would work too; the copy is once per declaration per
sheet, not per element.

### 3.1 Priority encoding

One `std::uint64_t`, compared with `>`, encodes exactly the current comparator's
outcome:

```
bit 63      : !important            (0 = normal, 1 = important)
bits 48..62 : layer rank            (0..32766, unlayered = 32767)
bits 24..47 : specificity           (the matched selector's, clamped by guard)
bits 0..23  : document order        (rule->order; ties broken by position via >=)
```

```cpp
inline std::uint64_t pack_key(bool important, std::uint32_t layer_rank,
                              std::uint32_t spec, std::uint32_t order) {
    return (std::uint64_t(important)            << 63)
         | (std::uint64_t(layer_rank & 0x7FFF)  << 48)
         | (std::uint64_t(spec       & 0xFFFFFF)<< 24)
         |  std::uint64_t(order      & 0xFFFFFF);
}
inline std::uint64_t with_match(std::uint64_t base, std::uint32_t spec,
                                std::uint32_t order) {
    return base | (std::uint64_t(spec & 0xFFFFFF) << 24)
                |  std::uint64_t(order & 0xFFFFFF);
}
```

Why this reproduces the current order: today the key is the tuple
`(!important, layer_rank, spec, order)` sorted ascending and applied last-wins.
The packed integer is that tuple as a big-endian bit string, so `max` is the
last-applied declaration. `>=` on equal keys makes a later declaration in the
same rule win, which is what `stable_sort` + overwrite did.

`layer_rank` must use the *same* mapping as today: `layer < 0 → 0x7FFF`, else
the layer index. Do not "fix" important-layer inversion in this refactor (§4.1).

### 3.2 Guard, not hope

`order` and `spec` are 24 bits. Add one check when the setup is built:

```cpp
setup.packable = sheet.rules.size() < (1u << 24);
```

and one per matched selector:

```cpp
if (spec >= (1u << 24)) { legacy_cascade_element(...); return; }
```

`legacy_*` is the current implementation kept intact behind the flag. A sheet
with >16M rules or a selector with >16M specificity takes the old path and stays
correct; everything real takes the new one.

### 3.3 Winner selection (no sort)

```cpp
struct Winner {
    std::uint64_t key   = 0;
    const ExpandedDecl* decl = nullptr;
    std::uint32_t seen  = 0;       // element generation stamp
};

// Scratch owned by the cascade walk, reused across elements.
struct WinnerTable {
    std::array<Winner, 512> slots{};   // PropId index; 512 > any style's property count
    std::uint32_t gen = 0;
    void begin_element() { ++gen; }
    void offer(const ExpandedDecl& d, std::uint64_t key) {
        Winner& w = slots[d.prop];
        if (w.seen != gen) { w = Winner{key, &d, gen}; return; }
        if (key >= w.key) { w.key = key; w.decl = &d; }   // >= : later wins ties
    }
};
```

Per element: one pass over matched declarations calling `offer()`. No candidate
vector, no `stable_sort`, no per-declaration heap allocation.

Then replay the winners **in ascending key order** (≤ a few hundred entries, sort
that small array) through the existing resolution/apply code. Ascending order is
required: `line-height` and `color: currentcolor` read the map mid-pass.

### 3.4 Materialisation adapter

`Node::computed_style` stays `std::map<std::string, std::string>`. The adapter is
the only place a `PropId` becomes a string:

```cpp
inline void put(std::map<std::string,std::string>& style,
                const PropTable& t, PropId p, std::string v) {
    style[t.names[p]] = std::move(v);
}
```

Do **not** keep a parallel typed style on `Node` in phase 1. Layout/paint read the
map today; changing both sides at once makes a fidelity regression
indistinguishable from a cascade regression.

---

## 4. Edge cases that decide whether this is correct

### 4.1 `@layer` + `!important`: preserve the current (non-spec) order

CSS reverses layer order for important declarations. This engine does not: it
sorts `layer_rank` ascending regardless of importance, then applies last-wins, so
an unlayered `!important` also beats a layered one — which happens to match the
spec for unlayered, but layered-vs-layered important is inverted from the spec.

The byte-identical constraint wins: encode the current mapping and add a test with
two layers, both `!important`, asserting today's winner. Fixing this is a separate
commit that knowingly changes output and must update the fixtures — never fold it
into the performance refactor.

### 4.2 IACVT: unset the property, do not fall back to the next candidate

A proposal circulating says "if the winning declaration is invalid at
computed-value time, step to the next-highest candidate". **That is wrong** and
would change output. CSS says an IACVT declaration behaves as `unset` *at its own
priority*: it still wins over lower-priority declarations, and then resolves to
inherit (inherited property) or initial/UA (non-inherited). The current code does
exactly that (`style.erase(prop)` / inherit for the empty resolved value).

With a winner table, the rule is therefore:

```cpp
const std::string v = resolve_vars(win.decl->value, lookup);
if (v.empty()) apply_unset(prop, parent_style);   // never look at a lower candidate
else apply(prop, v);
```

This is also why the winner map is legal: an invalid *lower* declaration is
overwritten by any valid higher one, and an invalid *higher* one dominates — both
match replaying only the winner.

### 4.3 The three order-sensitive properties

Dropping non-winning declarations is only safe when nothing reads the map between
writes. Two places do:

- `line-height` resolves against `style["font-size"]` as it stands at that moment;
- `color: currentcolor` reads `style["color"]` as it stands.

So keep **all** candidates for `font-size`, `line-height`, `color` in ascending
order (three short lists), replay them through the existing code, and use the
winner map for every other property. Values in the map after the pass are then
identical to today's, including the quirk where a low-priority `font-size` is
what a higher-priority `line-height` was resolved against.

Add a fixture that pins this quirk: low-priority `font-size:20px`, independent
`line-height:1.5`, higher-priority `font-size:40px`, and assert the final
`line-height` string. If a later commit wants spec-correct behaviour, that test
is the one it must change deliberately.

### 4.4 `<html>` non-16px: probe instead of a second full pass

Today `apply_cascade()` runs the whole document at 16 px, reads
`root_font_size(doc)`, and runs the whole document again when it differs. Replace
the first full pass with an **html-only cascade**:

```cpp
float detect_root_font(Node* doc, const CascadeSetup& setup) {
    Node* html = find_html(doc);
    if (!html) return 16.0f;
    ComputedStyle parent; parent.font_size = "16px";
    std::vector<const PropScope*> props;
    cascade_element(html, parent, props, ctx_with_root_font_16);
    return parse_length(html->computed_style["font-size"], 16, 16).px;
}
```

Then run the document once at the detected root font. This uses the same
`cascade_element`, so the number is identical to today's pass-1 result; the
discarded first pass is what disappears. Keep the cheap sanity clamp
(`4 < f < 64`) so a pathological `html{font-size:1px}` cannot poison every
`rem`.

Verify with a fixture `html{font-size:62.5%}` plus a page whose `html` rule is
inside `@media` and `@layer`, and hash the full computed-style tree before/after.

### 4.5 Mid-load incremental mutations

No change to invalidation semantics. Two details:

- `WinnerTable::begin_element()` must be called for every element, including
  subtree roots, or stale winners leak across elements via the stamp.
- A dirty root's ancestor scope is still rebuilt (`ancestor_scope`); the expanded
  declaration arena is per-sheet and survives, which is why the setup cache
  (§P1, already landed) is a prerequisite, not an optimisation.

### 4.6 var() repetition

Bootstrap repeats the same raw values thousands of times. Within one element,
`resolve_vars` depends only on the raw value and the element's scope, so cache it
per element:

```cpp
struct VarMemo { const std::string* raw; std::string resolved; };
```

A small `std::vector<VarMemo>` (linear scan, ≤ 32 entries) beats a hash map at
this size. Do this **after** the winner map lands — it is the second-largest
declaration-application win and it composes with it.

---

## 5. Matching: conservative ancestor bloom

The rightmost index exists and must stay. The remaining 460 ms is re-walking
ancestors for every candidate whose rightmost compound matched.

Precompute, per complex selector, a 64-bit bloom of the tags and classes required
by its **ancestor-only** parts (` ` and `>` combinators; skip `+`/`~`/`:has`,
which are not ancestors):

```cpp
// in Parts, computed once by cached_complex()
std::uint64_t anc_required = 0;   // hash(tag)|hash(class) for each ancestor part
```

During the cascade walk, carry the ancestor bloom down:

```cpp
std::uint64_t bloom = parent_bloom | tok_hash(n->tag) | class_hashes(n);
```

Before `match_parts(cs)`, reject when `(cs.anc_required & ~bloom) != 0`. The test
can only produce false positives (hash collisions), never false negatives, so
output is unaffected. Cost is one AND per candidate selector; it kills
`.container .row .col-lg-4`-style walks on nodes that cannot have the ancestor.

Measure it separately from the winner map — if the prune does not move the
matching number, drop it rather than carrying the bloom through `Node`.

---

## 6. Phased migration (each step ships green)

**Step 0 — characterisation harness (no engine change).**
Add `--dump-style-hash` to the CLI: FNV-1a over every element's `computed_style`,
`custom_props` and `pseudo_styles` in document order. Capture hashes for
bootstrap.com, a local mirror with rotating ads removed, and the fixtures. This
is the regression oracle for every step below; `test_css.cpp` alone is too small
to catch a replay-order bug.

**Step 1 — PropTable + ExpandedDecl arena (behaviour-neutral).**
Build the table and arena in `build_setup`; `cascade_element` still uses raw
`rule->decls`. Under `NW_CASCADE_VERIFY=1`, expand every rule both ways and
`assert` identical `(name, value)` sequences. Exit: hash unchanged, 7/7 green.

**Step 2 — winner table for non-order-sensitive properties.**
Keep the three-property replay (§4.3). Legacy path behind
`NW_CASCADE_LEGACY=1`; tests run both and compare hashes. Exit: hash unchanged on
all oracles, `test_css.cpp` green with the flag on and off.

**Step 3 — delete `Candidate`/`stable_sort` from the hot path.**
Default new path; keep `NW_CASCADE_LEGACY=1` for one release as a bisect tool.
Benchmark min-of-5 interleaved, old binary vs new, never during a build. Exit:
cascade-portion improvement ≥ 20% or revert.

**Step 4 — root-font probe (single pass).**
Flag it; verify on the `62.5%` fixture and a `@media`-gated html rule. Exit:
identical hash, one fewer document pass in `NW_DEBUG_TIME` on such pages.

**Step 5 — var() memo, then ancestor bloom.**
One at a time, same hash oracle. Revert either if it does not beat host noise
(±40% single-run, hence min-of-5 interleaved).

---

## 7. What this deliberately does not do

- No `perf`-driven plan: `perf_event_paranoid=4` here, so evidence is the stage
  timers plus the hash oracle.
- No typed style on `Node`, no string interning of the style map, no `StyleMap`
  rewrite — measured flat before, and it multiplies the byte-identical surface.
- No "fall back to the next candidate on IACVT" (§4.2).
- No spec-correct important-layer inversion inside this refactor (§4.1).
- No per-element matched-rule-list cache keyed by structure in phase 1: it is the
  one idea here that can silently change output through a hash collision, and it
  should be argued on its own measurements, not bundled with the mechanism that
  makes the other wins cheap.
