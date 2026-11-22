# Review: NEA-V2 vs the measured engine

Verdict: the direction is right, the sequencing is wrong, and two targets
contradict the hard constraint or the measurements. Details below, with the one
number that bounds the whole plan.

## 0. The sharing ceiling, measured

Added `--dump-style-hash` (one FNV line per element over `computed_style`,
`custom_props`, `pseudo_styles`, inline `style`) and ran getbootstrap.com at
1280×1200 twice:

```
elements 391 | distinct computed styles 135 | largest identical group 101
hash list identical across both runs
```

So on this page the maximum possible style-sharing factor is **2.9×** (391/135),
not 5–10×. Sharing is still the single best idea in NEA-V2 — a 2.5× cut in
matching and application is large — but every target below has to survive this
arithmetic, not the intuition that "most elements look the same".

Why the ceiling is not higher: the 135 unique styles are real. Bootstrap
components differ in inherited font size, colour, custom-property scope and
pseudo state, and those are exactly the inputs a sharing key must include.

## 1. Targets vs arithmetic

Current cascade stage 2.4–2.7 s includes parse (~450 ms) and the duplicate
document pass (~600–840 ms). The apply portion is ~1.9 s, split roughly
match 460 / apply 870 / collect 50, with ~500 ms still unaccounted (inheritance,
UA defaults, `style_of`, map churn).

- Style sharing at the measured ceiling turns 391 style computations into 135.
  Matching and application both scale with **unique** styles, so ~1.9 s becomes
  ~0.65–0.75 s *before* the cost of computing and comparing sharing keys.
  Cascade stage including parse: ~1.1–1.2 s, not 250–500 ms.
- Reaching 250–500 ms on the cascade stage requires, in addition: no sort
  (pre-expanded declarations + winner map), a matched-rule-set cache so repeated
  structures skip matching too, and a cheaper parse. That is three mechanisms,
  not one.
- "Duplicate cascade 602–842 ms → 0 redundant" is not achievable as written. The
  page genuinely sets `data-bs-theme` on `<html>` after load; a restyle is
  required. What dependency invalidation removes is the second **matching** pass,
  not the second **var-resolution** pass — theme variables live on `:root`, so a
  theme toggle legitimately touches nearly every element's custom-property
  inputs. Target "one matching pass + one cheap var pass", and measure the var
  pass separately.
- CSS parse 436–454 → 300–400 ms is plausible only as tokenizer work; it does
  not come from any of the five architectural changes.

Keep the targets, but mark them as the sum of four independent mechanisms. A
roadmap that assumes one of them delivers all four will stall at milestone 2.

## 2. Two contradictions with the hard constraints

**(a) Important-layer inversion.** NEA-V2 says the resolver "must correctly
distinguish … important declarations reverse layer precedence". CSS says so, but
the current engine does **not** implement it: it sorts layer rank ascending
regardless of importance. Implementing the spec here changes computed output and
therefore breaks the byte-identical gate unless fixtures are updated. Either the
gate admits a deliberate correctness change (separate commit, fixture diff
reviewed, fidelity re-baselined) or the resolver must reproduce today's order.
Decide explicitly; do not let the resolver "fix" it as a side effect.

**(b) Typed internal values everywhere.** `ComputedStyle`/`Node::computed_style`
are strings, and layout/paint read them with `css_px`/colour parsing. NEA-V2's
typed struct implies converting layout and paint in the same sweep. That makes a
fidelity regression unattributable: a 3 px band shift could be a cascade bug or a
typed-value bug. Convert the cascade's *output* first, keep the
`std::map<std::string,std::string>` adapter and both sides of the boundary, and
convert consumers later.

## 3. Where NEA-V2 is right and should not be watered down

- **Layout tree ≠ DOM tree.** Correct, and the reason several current fidelity
  defects exist (`display:none`, anonymous boxes, inline formatting, generated
  content). But it is a fidelity workstream touching every layout path. Run it as
  its own track after the style engine pays for itself; do not put it in the same
  milestone chain as the cascade rewrite.
- **Dependency masks per selector** (`self/parent/ancestor/sibling/structure`).
  This is the correct invalidation model, and it is a **prerequisite for style
  sharing**, not an optional later step: sharing keyed on `(parent style, previous
  sibling style, own attrs)` is only sound if an ancestor class change invalidates
  the subtree that could now match `.foo .bar`. Sharing without invalidation is a
  silent wrong-colour bug. So B must land before A, even though A has the larger
  headline number.
- **Document update transaction.** Right, with the caveat in §1: it removes
  duplicate matching, not all duplicate work.

## 4. Concrete type corrections

- **No `std::shared_ptr` per fragment.** `ComputedStyle` carrying two
  `shared_ptr`s means atomic refcount traffic on every style copy and an
  allocation per distinct style. Single-threaded engine: arena of immutable
  style blocks + `std::uint32_t StyleId`, as NEA-V2's own `ElementStyle` already
  sketches. Hash-consing: fingerprint → id, and on fingerprint hit compare the
  full input tuple exactly (byte-identical output cannot rely on a 64-bit hash).
- The sharing key must contain, at minimum:
  `parent StyleId`, `previous sibling StyleId` (for `+`/`:nth-child`), tag, id,
  sorted class list, attribute-value signature, pseudo-state mask
  (`:hover/:focus/:active/:checked`), inline `style`, own custom-property scope
  id, root-font/viewport epoch. Omit any one and the shared style is wrong.
- **Sharing applies to pseudo styles too**, keyed by the same tuple plus the
  pseudo name. `::before` is where Bootstrap puts backgrounds and blur.
- Inline `style` and script `style_override` should bypass sharing (or be part
  of the key); they are per-element by construction.
- Pseudo-state changes (hover) invalidate the key; do not cache across a hover
  transition.

## 5. Recommended sequence

Each step is a commit that keeps 7/7 green and the style-hash list identical
(except where explicitly noted), and is benchmarked min-of-5 interleaved.

1. **Instrumentation first.** `--dump-style-hash` exists now. Add counters:
   candidates collected, rules matched, declarations applied, pseudo buckets,
   inheritance writes, and split `parse` from `apply` in `NW_DEBUG_TIME` (the
   current `cascade` line conflates them). Explain the missing ~500 ms before
   designing a replacement for it.
2. **Winner map + pre-expanded declarations** (`docs/cascade-refactor-cpp.md`).
   Removes the per-element sort and shorthand expansion. Expected 1.9 s → ~1.1 s.
3. **Dependency masks + ancestor bloom.** Cheap, and the prerequisite that makes
   sharing sound. Stop here if this alone meets the interaction targets.
4. **Style sharing**, now that invalidation is trustworthy. Expected factor
   2–2.5× on this page, more on larger repeated pages.
5. **Transaction lifecycle** to collapse the load-time double matching pass.
6. **Typed cascade output** + adapter; then consumers, one property family at a
   time.
7. **Layout tree separation** as a parallel fidelity track.
8. **Display list** only when paint becomes the largest stage; today it is 6×
   smaller than the cascade.

## 6. How to know sharing is worth it before building it

The 2.9× ceiling is measured today. Repeat the same count on a synthetic page
with 5,000 repeated card components; if the unique ratio stays near 0.3, sharing
is a 3× lever and worth the machinery. If it collapses toward 1.0 (each element
unique), the win is smaller than the complexity and dependency invalidation alone
is the better investment.
