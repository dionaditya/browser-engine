# Nordwind — cascade + engine architecture, and how it is measured

Context pack for evaluating an alternative cascade design. Everything below is
read from the source at `8a8c93b` and from runs on 2026-11-21.

## 1. The engine, end to end

Nordwind is a from-scratch browser engine in C++20 (~10.4k lines in `src/`), no
Chromium/WebKit code. Single process, single thread, software rendering.

```
URL
 └─ page.cpp        fetch (libcurl), redirects, base URL
 └─ html_tokenizer.cpp → html_parser.cpp
        DOM: Node { tag, attrs, children, parent,
                    computed_style, pseudo_styles, style_override, custom_props,
                    layout rect, scroll fields }
 └─ collect_css()   <link rel=stylesheet>, <style>, inline; base-URL resolution
 └─ css_tokenizer.cpp → css_parser.cpp → StyleSheet
        Rule { selectors[ComplexSelector{text, specificity}],
               decls[Declaration{name, value, important}],
               media, supports, container, layer, order }
        StyleSheet { rules, layers, font_faces, keyframes }
 └─ css_cascade.cpp  apply_cascade(doc, sheet, viewport)   <-- the subsystem in §2
 └─ layout_block.cpp / layout_inline.cpp
        box tree, block/flex/grid/inline flow, absolute/fixed/sticky, tables
 └─ paint.cpp        cairo: backgrounds, gradients, images, SVG, text, shadows,
                     clip-path, transform, stacking contexts, blur; PNG encode
 └─ main.cpp         CLI: --width/--vh/--dump-boxes/--serve/--window/--click/...
```

JavaScript is **not** native: QuickJS is compiled to wasm and run inside WAMR.
`src/js_host.cpp` implements ~100 native functions; `src/dom_shim.cpp` (1.5k
lines) is the DOM/CSSOM shim in JS. The shim mutates the same `Node` tree and
calls `mark_node_dirty(root)` on every mutation, which is what feeds the
incremental cascade. There is no separate style/layout thread, no compositor,
no style sharing between elements.

Values are **strings everywhere**. `Node::computed_style` is
`std::map<std::string, std::string>`; `ComputedStyle` is a flat struct of ~60
`std::string` fields built on demand by `style_of(Node*)` (map lookups per
field). There are no enums, no typed lengths, no interned property ids, no
inherited-value cache.

## 2. The cascade as built

### 2.1 Selector model and index

- Selectors are parsed lazily per selector *text*, into
  `Parts = vector<Part{combinator, Compound{tag, id, classes[], attrs[], pseudos[]}}>`,
  cached in a process-global cache (`cached_complex`). Parsing is not repeated
  per element.
- `Index` is `unordered_map<string, vector<uint32_t>> by_tag, by_id, by_class`
  plus `universal`, mapping to positions in a filtered `rules` vector.
  `index_rule()` files each selector of a rule under **one** bucket: its
  rightmost compound's id, else first class, else tag, else universal. A rule
  with three selector alternatives is filed three times, so `collect_candidates`
  can return the same rule more than once and matching retries every alternative.
- `build_setup()` re-filters `@media`/`@supports` for the current viewport and
  rebuilds this index on **every** cascade run, full or incremental. Measured
  12–13 ms for a 4.7k-rule Bootstrap sheet. It is deliberately not cached
  (setup is 8–25 ms; caching it was judged not worth the invalidation surface).

### 2.2 Per-element pass (`cascade_element`)

1. `collect_candidates(n)`: union of by_tag[tag] + by_id[id] + by_class[each
   class] + universal; sort + unique; materialise `const Rule*`.
2. For each candidate rule, for each of its `ComplexSelector`s, match
   right-to-left (`match_parts`): compound (tag/id/class/attr/pseudo, incl.
   `:nth-child`, `:not`, `:is/where`, `:has` via `has_descendant_match`),
   then walk ancestors/siblings for descendant/child/`+`/`~`. First/best
   matching alternative supplies specificity.
3. Container query filter, pseudo-element split (`::before/::after/::backdrop`
   go to a separate candidate list; only paint properties ride on the element
   when the pseudo generates no box).
4. Build one `Candidate{spec, order, important, decl*, rule*}` per matched
   declaration, then `stable_sort` ascending by:
   `!important`, layer rank (unlayered last = highest; layers compare *before*
   specificity), specificity, document order. Application is "last wins", so
   sorting + overwrite replaces a per-property winner map — no property-level
   max is maintained.
5. Pass 1 collects `--*` into a per-element `custom_props` map, **raw**, then
   resolves them lazily/recursively through a `vector<const map*>` property
   stack (only elements that declare customs push a frame). Eager resolution in
   declaration order was a real bug: `--a: var(--b)` written before `--b`.
6. Pass 2 walks the sorted candidates: `resolve_vars` (stack lookup, cycle
   depth cap), invalid-at-computed-value-time → unset/inherit semantics,
   `expand_declaration()` turns shorthands (`margin`, `border`, `flex`,
   `background`, `font`, `grid-*`, …) into longhands into a reused vector,
   then `font-size`/`line-height`/`currentColor` are resolved against parent
   and root font.
7. Inheritance for properties the element did not set (explicit list), then
   `style` attribute, then `Node::style_override` (script writes), then
   `pseudo_styles`, then `@keyframes` sampled at a frozen `NW_ANIM_TIME`.
8. `computed_style` and `custom_props` are cleared and rebuilt from scratch on
   every pass (stale entries previously short-circuited inheritance).
9. Children are recursed immediately — the parent `ComputedStyle` is passed by
   value, computed once per element.

`apply_cascade()` runs this **twice** when `<html>` resolves to a font-size
other than 16 px (pass at 16, detect `root_font_size`, re-run). Bootstrap does
not trigger it, but a page with `html{font-size:62.5%}` pays two full passes.

### 2.3 Incremental re-cascade

- JS mutations call `mark_node_dirty(root)`; `apply_cascade_incremental()` takes
  the list, drops detached roots, drops roots covered by an already-recorded
  ancestor, and re-cascades each surviving root's subtree.
- The ancestor custom-property stack is rebuilt from `Node::custom_props` before
  the walk; without it every `var(--bs-*)` below the root resolves empty and
  the page loses colour while still laying out.
- Invalidation granularity is **subtree**, not selector-level: an attribute
  change re-cascades from the parent (sibling combinators, `:nth-child`), a
  child-list edit from the container, text/inline-style/innerHTML from the
  element. Any mutation of `<html>` or the document falls back to a full
  document cascade. `dirty.size() > 64` also falls back to full.
- Setup (index + pseudo table) is rebuilt per call; a "no dirty nodes" call
  re-cascades the document only if hover/forced-state/viewport actually changed.

## 3. How it is measured

### 3.1 Performance

- `NW_DEBUG_TIME=1` → one line:
  `time: parse+css Xms | cascade Yms | layout Zms | paint Wms`.
  **Caveat (important):** the `cascade` timer starts before `collect_css()` and
  `StyleSheet::parse()` and ends after `apply_cascade()` — so it is "CSS fetch
  parse + cascade", not the cascade alone.
- Per-reflow lines from `apply_cascade_incremental()`:
  `reflow: incremental N subtree(s), M element(s), Xms (setup Ams + walk Bms)`
  or `reflow: full cascade (why), Xms`.
- `tools/bench.py <binary> <url> [reps]` runs min-of-N and prints min/median per
  stage. It also greps a `cascade:` stats line that **the engine does not
  print** (dead code path) — do not treat its absence as a regression.
- `tools/chromium_stage_metrics.py` reads Chromium's
  `RecalcStyleDuration`/`LayoutDuration`/`ScriptDuration` over CDP for the same
  URL/viewport; this is the reference for "how far off are we".
- Protocol: min-of-3 or -5, interleaved old/new binaries, never while a build
  or another render runs (this 3 GiB host swings ±40%).

Measured now, `https://getbootstrap.com/`, 1280×1200, two runs:

| Stage (reported) | Run 1 | Run 2 |
|---|---|---|
| parse+css | 454 ms | 436 ms |
| cascade (incl. CSS parse) | 2688 ms | 2409 ms |
| layout | 275 ms | 143 ms |
| paint (incl. PNG encode) | 420 ms | 392 ms |
| full re-cascade during load ("document mutated") | 842 ms | 602 ms |
| incremental after load (1 subtree, 13 elements) | 34.0 ms (setup 12.8 + walk 21.2) | 33.8 ms (setup 13.3 + walk 20.5) |

Input: 45,732 HTML bytes, 433,526 CSS bytes, 4,675 rules, 9/10 scripts ran,
page 1265×1419 (15 px scrollbar reserved), 347 boxes dumped.

Earlier instrumented breakdown on the same page (1,163 elements, from the
project log): collect candidates ~50 ms, matching ~460 ms, declaration apply
~870 ms of a ~1.9 s cascade. A 7-element toggle measured 22.6 ms incremental
vs 174.7 ms full; a 335-element section 837 ms vs 900–1200 ms full. Attribute
changes near the root are effectively full cascades.

Change measured after this snapshot: `build_setup()` is memoized on
`(StyleSheet generation, viewport)`. The incremental line now reads
`setup 0.0ms`, and the same 11–15-element subtree costs 18–28 ms instead of
34 ms. The 2.4–2.7 s document cascade is unchanged — setup was ~1% of it, so
the remaining bill is selector matching and declaration application, not
index construction.

### 3.2 Fidelity

- `tools/gt.py <url> out.png 1280 1200` = Chromium screenshot via Playwright.
- `tools/fidelity.py ref.png mine.png` prints four numbers and one score:
  text-band match (±4 px y, ±8 px x), total height delta, mean 8×8 block colour
  delta, ink ratio; `score = 45*bands + 25*(1-colour) + 15*height + 15*ink`.
- Current: **70.1 / 100** against `out/baseline/bootstrap.ref.png`
  (bands 5/11, colour delta 0.0318, ink 0.8785). The height term reads 18.33%
  because the reference is a 1200-px capture and the render is the full 1420-px
  page — a harness artifact, not a layout regression. `plan.md`'s table (61.3)
  predates this render and is stale.
- Regression gates: 7/7 ctest suites green (`html css layout shaping paint js
  host`), 6 fixture baselines at 100.0, and `test_css.cpp` compares full vs
  incremental cascade byte-for-byte over `computed_style`, `custom_props` and
  `pseudo_styles` on a fixture with a var chain, an ancestor override, `+`,
  `:nth-child` and a generated `::after`.

## 4. Constraints any alternative must preserve

- Byte-identical computed styles for the same document, full or incremental
  (the existing equality test is the acceptance gate).
- Cascade precedence: importance, then layer order (unlayered wins), then
  specificity, then document order; `@layer` inversion is load-bearing for
  Bootstrap 6.
- Custom properties: raw storage, lazy resolution, ancestor scope, IACVT
  behaves as unset (inherited properties inherit, others revert to UA/initial).
- Shorthand expansion, UA defaults, inline `style`, script `style_override`,
  pseudo-element paint-only filtering, frozen keyframe sampling.
- Incremental invalidation semantics (parent for attribute, container for
  child list, element for text/inline style, document for `<html>`).
- No persistence, no threads, no external style service; single process.

## 5. Known dead ends (measured, reverted — do not re-propose as new)

- A rightmost-selector index: **already exists**; the per-element cost is
  matching and declaration application, not candidate collection.
- Parse each selector once per sheet + allocation-free `match_compound` +
  skip shadowed declarations: compiled, 7/7 green, **flat**.
- `StyleMap` with interned ids / sorted contiguous storage instead of
  `std::map`: compiled, 7/7 green, **flat** (and chained assignment dangles
  unless `operator[]` returns an id proxy).
- `perf` is unusable on this host (`perf_event_paranoid=4`); only `-pg`/gprof
  and the built-in timers are available.
- Skity rasteriser: measured slower than cairo on text/path-heavy pages; cairo
  is the default and is not the bottleneck (cascade dominates).

## 6. The ask

Propose a **different architecture for the cascade**, not a micro-optimisation
of this one. For each proposal give:

1. The data model (how specified/computed values are stored; how inheritance
   and custom properties are represented).
2. How selector matching is indexed and invalidated; what replaces the current
   per-element candidate scan.
3. How the incremental path decides what to restyle, and what its worst case is
   (theme toggle on `<html>`, a class change on `<body>`, 300 inserted nodes).
4. Expected effect on the measured 2.4–2.7 s "cascade" stage and the 0.6–0.8 s
   duplicate document cascade, with a reason the win is structural rather than
   constant-factor.
5. Migration plan that keeps the byte-identical full-vs-incremental test green
   at every step, and the benchmark evidence that would falsify the proposal.
