# Nordwind cascade: current state, blockers, and open questions

Snapshot: commit `4dde667`, getbootstrap.com at 1280×1200, single-threaded C++20,
software cairo raster, QuickJS-in-WAMR for page JS. 7/7 ctest suites, fidelity
70.0 against a 1280×1200 Chromium capture.

## 1. Measured state

Per-document cascade on getbootstrap (391–395 elements, 4,675 rules, 433 KB CSS):

| bucket | ms | notes |
|---|---|---|
| setup | 19–29 | index + arena; cached per (sheet generation, viewport) |
| collect candidates | 8–14 | 151–153k rule offers |
| match | 155–216 | 152k offers, bloom prunes 57k (37%) |
| sort | 9–12 | two `stable_sort`s over ~289k Candidates |
| custom pass | 148–210 | 260k `--*` declarations, ~457 per element |
| declaration apply | 17–22 | 26.8k longhands written |
| pseudo | 3–4 | |
| `time: cascade` | 407–470 | includes ~30 ms CSS reparse |

Chromium on the same page: style recalc ~245 ms, layout ~264 ms. Our layout is
143–242 ms, i.e. at or better than Chromium. Style is ~1.7×.

Fidelity 70.0; text bands 5/11 within ±4 px y / ±8 px x; page height 1420 vs 1425.

## 2. Architecture as it stands

- `StyleSheet` (include/css.h): raw `Rule{selectors, decls, media, supports,
  container, layer, order}`; `generation` is a monotonic id assigned by parse.
- `build_setup()` (css_cascade.cpp): filters `@media`/`@supports`, builds
  `Index{by_tag, by_id, by_class, universal}` over `rules`, expands every
  shorthand into `expanded[slot]` (slot = position in `sheet.rules`), records
  which rules contain `:has(` and which are "structural" (nth-child/first/last/
  only/`+`/`~`), and is memoised on (sheet address, generation, viewport).
- `cascade_element()`: collect candidates → match each rule's selectors
  right-to-left with an ancestor-bloom pre-check → build one `Candidate` per
  surviving declaration → `stable_sort` by (important, layer, specificity,
  order) → pass 1 fills `Node::custom_props` (unordered_map) winner-first →
  resolve `var()` for values that contain it → pass 2 applies longhands into
  `Node::computed_style` (std::map<string,string>) with shorthand expansion only
  for declarations that still carry `var()`.
- `apply_cascade_incremental()`: `take_dirty_nodes()`, drop detached and
  ancestor-covered roots, prune to ≤64 roots, rebuild the ancestor custom-property
  stack, walk each subtree. Full cascade for document mutations.
- `style_of(Node*)` materialises a 60-field `ComputedStyle` by ~60 map lookups;
  layout and paint consume that.

## 3. Hard constraints

1. Byte-identical `computed_style`, `custom_props`, `pseudo_styles` between full
   and incremental cascades (tests/test_css.cpp compares full vs incremental on a
   fixture with var chain, ancestor override, `+`, `:nth-child`, `::after`).
2. Exact cascade order: `!important` → layer (unlayered wins) → specificity →
   document order. Note: the engine does **not** implement CSS's reversal of layer
   order for important declarations; changing that changes output.
3. Custom properties: raw storage, lazy `var()` resolution with ancestor scope,
   cycle/depth cap, IACVT behaves as `unset`.
4. Single process, single thread, no persistence (no profile/cache/history).
5. Verification oracle: `--dump-style-hash` (FNV per element), full style dump
   (`NW_DUMP_STYLES`), style-hash diff must be 0 outside rotating `.carbon-*` ads.

## 4. Phase-by-phase status and blockers

### Phase 3 — rule indexing (partial)
Exists: tag/id/class/universal buckets; each rule filed once under the rightmost
compound's id, else first class, else tag, else universal.
Missing: attribute index; compound-class indexing.
Blocker: no measured payoff. Bootstrap's rightmost compounds are almost all
class-based, so an attribute index would only move rules out of `universal`.
Open question: is a per-rightmost-compound *fingerprint* (tag bit + class bits)
cheaper than the bucket union we do now?

### Phase 4 — selector matching (partial)
Done: 64-bit ancestor bloom over guaranteed-ancestor parts, carried down the
walk; 57,222 of 152,817 candidate offers rejected (37%). Selector text parsed
once into `Parts`, cached process-wide.
Blocker: the remaining 95k `match_parts` calls are ~1 µs each — class token
compares plus ancestor walks. No index can remove them without caching results.
Failed attempt: matched-rule cache (see Phase 7).

### Phase 5 — cascade winner map (closed by measurement)
270k matched declarations = 260k `--*` + 26k regular; 26.8k longhands applied.
Regular declarations are effectively one property per element, so a winner map
saves ~3%; the sort it would replace is only 9–12 ms. Not worth it.
Remaining idea: replace the two `stable_sort`s with a single pass using a 64-bit
priority key — saves the 9–12 ms and the Candidate vector, but the cross-property
reads (`line-height` reading `font-size`, `color: currentcolor`) force a replay in
ascending key order, so the complexity buys ~2%.

### Phase 6 — dependency invalidation (not started) — **main blocker for 9**
What is missing:
- Nothing records *why* an element matched. `Node` stores the computed style only;
  after a cascade the matched-rule list is gone. To skip a subtree, the engine
  needs, per element or per selector, a "depends on ancestor class / own class /
  sibling position / :has" bitmask.
- Selector→axis metadata must be computed at parse time (`cached_complex`) and
  kept per rule: own-tag/id/class/attrs, ancestor path, sibling position, subtree
  (`:has`), dynamic state.
- Invalidation also has to distinguish "element's own matched set may change" from
  "inherited values may change". Custom properties are inherited, so a root-level
  change still touches everything that reads `var()`.
Blocker: correctness proof. A wrong skip passes the small fixture and only shows
up as a wrong colour on a real page; the only oracle is the full style dump on a
real site, which is slow but available.
Open question: store per-element dependency bits (memory: 2 bytes × elements) and
per-selector axis bits, then on a class change re-match only elements whose axis
bits intersect the mutation kind. Is that enough for `:has()` and `:nth-child`
without a full sibling walk?

### Phase 7 — matched-rule caching (attempted 3×, rejected)
Attempts and results:
1. Key = parent pointer + tag/id/class/attrs + element self pointer → 0/391 hits.
2. Key without self, position only when the sheet uses structural pseudos →
   0/393 hits (Bootstrap has `:nth-child` somewhere, so every key carried the
   index).
3. Key = ancestor-chain hash + tag/id/class/attrs; structural and `:has` rules
   excluded per rule → **36/391 hits (9%)**, no measurable time win.
Root cause: the page has little structural repetition under identical ancestor
chains, and key construction (ancestor walk + string build) costs about what the
matching saves.
Open question: is there a cheaper cache identity — e.g. hash of the *matched rule
set of the parent* — or should caching move to per-selector results keyed by
(selector, element signature) with verification?

### Phase 8 — custom properties (done, first-order win)
Changes landed: skip `resolve_vars` when the value has no `var(` (188k → 128k
calls), fill `Node::custom_props` in place (no second map copy), winner-first
`emplace` (~31% fewer inserts), `custom_props` is `std::unordered_map`.
Blocker: the pass is still 148–210 ms because every element declares ~457 custom
properties and each value that contains `var()` is resolved through the ancestor
scope stack. A memo keyed by raw value was tried and measured **slower** (hash +
insert cost exceeded the saved resolution) — reverted.
Open question: can custom properties be resolved lazily per *use* (only the ones a
declaration actually references) while still materialising the identical map for
the test oracle? Note the oracle compares `custom_props` contents, so unresolved
entries would break it unless unresolved entries are resolved at the end — which
is the work we are trying to avoid.

### Phase 9 — style sharing (not started)
Measured ceiling on this page: 391 elements / 135 distinct computed styles = 2.9×.
Blockers:
- No canonical/immutable style record to point at; `computed_style` is a mutable
  per-element `std::map`.
- A safe key needs: matched-rule-set identity, parent style id, own custom scope
  id, pseudo-state, inline style, root-font/viewport epoch.
- Custom properties differ per element (457 declared each), so the shared record
  must include the custom scope or sharing collapses to "same custom scope".
- Invalidation of shared records requires Phase 6.
- Lifetime model: arena + 32-bit ids (no `shared_ptr`; single-threaded).
Open question: given 457 custom entries per element, does sharing survive once the
custom scope is part of the key, or does it become a no-op on design-token-heavy
sites?

### Phase 10 — typed computed styles (not started)
Blockers:
- `ComputedStyle` is 60 `std::string` fields built by `style_of()` from the map;
  layout and paint parse lengths repeatedly (`css_px`, `css_len`).
- Typed `Length` must keep the `%` component (percentages resolve against the
  containing block at layout time), so "typed" is not "resolved to px".
- Tests and the JS `getComputedStyle` path read strings; the map adapter has to
  stay until consumers are converted family by family.
- The byte-identical oracle compares strings, so a typed path must serialise back
  to exactly the same spelling (`0px` vs `0`, `#c00` vs `rgb(192,0,0)`).
Open question: is a two-layer value (`Specified{raw_string, kind}`) plus a typed
fast path in layout cheaper than converting the cascade output?

## 5. Outside the cascade phases (bigger user-facing gaps)

- **Paint**: 373–440 ms per frame, whole viewport, software raster; PNG encode
  included. No display list, no damage rects, no layer cache. `NW_SCROLL_BLIT`
  exists but is known incorrect (glyph edges differ) and stays opt-in.
- **Shadow DOM**: absent (`attachShadow`, slots, scoped styles, `::part`).
- **Per-glyph fallback**: shaping picks one face per run; Thai works via a
  run-level fallback, mixed-script runs still get one face.
- **woff2**: the bundled FreeType has no Brotli, so `.woff2` faces are skipped
  (measured: 11 faces, 0 registered; skipping removed 1.4 s per load).
- **Fidelity**: 70.0. Bands 5/11. Height 1420 vs 1425. Remaining defects are
  mostly type metrics and a 6 px navbar offset.

## 6. What I would ask for

1. A Phase 6 design that can be proven correct against a full-document style dump,
   with a concrete memory budget and a rule for inherited custom properties.
2. A Phase 7 identity function that can plausibly beat 9% hits on a page with 391
   elements and 4,675 rules, plus its key-construction cost.
3. A Phase 9 answer to the 457-custom-properties-per-element problem: does sharing
   pay once custom scope is in the key?
4. A Phase 10 migration order that keeps string output byte-identical.
5. For paint: display-list + damage-rect design that keeps the current scroll and
   sticky behaviour (currently repaint-on-scroll, no compositor).
