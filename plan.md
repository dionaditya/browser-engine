# Nordwind — CSS & JS improvement plan

Target: render `https://getbootstrap.com/` at width 1280 so that a screenshot is
recognisably the same page as Chromium's, and make the JS path solid enough that
JS-driven pages lay out correctly after mutation.

Definition of done (per milestone, measured not eyeballed):

- `tools/gt.py https://getbootstrap.com/ /tmp/ref.png 1280` is the ground truth.
- `./build/nordwind https://getbootstrap.com/ -w 1280 -o out/bs.png`
- `tools/cmp_render.py /tmp/ref.png out/bs.png` line bands agree within ±4 px in
  y and ±8 px in x for ≥90% of bands; total page height within 5%.
- `--dump-boxes` shows no box with `w=0` that has text, no negative widths, and
  no element whose x/y is outside its parent's content box unless it is
  absolutely positioned.

---

## 0. Audit — what exists, what is missing

Exists (verified in source):

| Area | State |
|---|---|
| Cascade | specificity, order, `!important`, custom properties, inheritance, `@media`, `@supports` (`css_cascade.cpp`) |
| Values | `var()`, `calc()/min()/max()/clamp()`, px/%/rem/em/pt/pc/in/cm/mm/vw/vh/vmin/vmax, logical `padding-block|inline`, `margin-*`, `inset-*` |
| Colour | hex, named, `rgb(a)`, `hsl(a)`, `oklch/oklab`, `color-mix(in <space>, …)`, `light-dark()` (`css_color.cpp`) |
| Paint | background colour + multi-layer gradients (linear/radial with focal point), `border-radius` (single value), `opacity` groups, text runs, images |
| Layout | block flow, inline formatting, flex **row** (basis/width/max-width, `flex-grow`, `justify-content`, `align-items:center`), margin collapse |
| JS | QuickJS compiled to wasm driven by WAMR (`js_host.cpp`, `wasm.cpp`) with a DOM shim: `getElementById`, `querySelector(All)`, `classList`, `style`, `textContent`, `innerHTML`, `addEventListener`, `setTimeout`/`rAF`, `fetch`, `localStorage`, `XMLHttpRequest` |
| Tooling | `tools/gt.py` (Chromium ground truth), `tools/cmp_render.py` (line-band diff), `--dump-boxes`, `--dump-hidden`, CTest suite |

Missing / wrong, in the order they hurt Bootstrap:

1. `color-mix()` mixing is not premultiplied → every semi-transparent layer
   darkens toward black. This is the muddy hero gradient.
2. `intrinsic_width()` of a flex container returns `max(children)`, not the sum
   for a row → nav and footer columns collapse and wrap.
3. No grid layout at all (`grid-template-columns` is parsed into `ComputedStyle`
   but never used) → footer columns, hero `display:grid; place-items:center`,
   `.row/.col-*` all collapse to one stack.
4. No absolute/fixed positioning → badges, `.position-absolute` decorations,
   sticky nav all land in flow.
5. No `flex-wrap`, no `flex-direction: column`, no `flex-shrink` min-content
   floor → nav items wrap incorrectly or squash instead of shrinking to
   min-content.
6. `box-sizing` is in `ComputedStyle` but ignored by `layout_block.cpp` → every
   `padding`+`100%` element overflows by 2×padding.
7. `min-width`/`max-width`/`min-height`/`max-height` resolution is ad-hoc; %
   basis is sometimes the viewport instead of the containing block.
8. Border radius only supports one value and no per-corner; no `box-shadow`; no
   `transform`; no `overflow: hidden` clipping except via radius; no
   `z-index`-ordered stacking context.
9. Text: font fallback stack picks the first available family only, no
   per-weight face selection, no `white-space: nowrap` handling in inline
   layout, no `text-overflow: ellipsis`.
10. JS: `getComputedStyle` absent; `style` writes don't trigger a reflow; DOM
    mutation after script execution never re-lays out; `defer`/`async`/module
    scripts unsupported; no `DocumentFragment`, no `Element.matches/closest`.

---

## 1. Phase 1 — measurement harness (before touching layout)

1.1 Add `tools/fidelity.py`: loads two PNGs, reports (a) height delta, (b) text
band match percentage, (c) coarse 8×8 block colour delta. Single number to
compare runs.
1.2 Commit baseline renders in `out/baseline/` for: bootstrap.com, plus fixtures
`tests/fixtures/{flex-row,flex-wrap,grid-cols,position,gradient-mix}.html`.
1.3 Add a CTest wrapper `tests/run_fixtures.sh` that renders each fixture and
asserts on `--dump-boxes` geometry (exact numbers, not images).
1.4 Keep `NW_DEBUG_BG` etc. as documented env switches; delete temporary prints
before each commit.

Exit: one command prints a fidelity score for the current build.

## 2. Phase 2 — colour & paint correctness

2.1 `css_color.cpp` / `parse_color_mix`: premultiplied alpha (mix in
`sRGB-linear`-ish space is optional; premultiplication is mandatory). Effect:
`color-mix(in oklch, X 50%, transparent)` keeps X's hue at α=0.5.
2.2 `oklch()/oklab()`: verify the matrix conversion against known values
(`oklch(0.6 0.2 250)` ≈ `#2f7ef7`); add a unit test in `tests/test_css.cpp`.
2.3 Gradient geometry: `linear-gradient` angle vs corner keywords, `to bottom`
default, `radial-gradient(closest-side | farthest-corner | at …)` sizing.
2.4 `border-radius`: four corners, `/` elliptical syntax, % basis = box size.
2.5 `box-shadow` (outset only first), `overflow:hidden` clip rect, `z-index`
painting order (stable sort by z-index then document order).
2.6 Remove the `NW_DEBUG_BG` block once gradients are verified.

Exit: hero gradient in `bs.png` samples the same pastel range as `ref.png`;
fixture `gradient-mix.html` matches its expected colours exactly.

## 3. Phase 3 — box model & units

3.1 Honour `box-sizing: border-box` in `layout_block.cpp` (width includes
padding+border) — must be applied in the same place explicit widths resolve.
3.2 Centralise resolution: one `resolve_box(Box*, containing_block_w)` that
applies width/min/max/height/min/max, box-sizing, and margin auto. Delete the
scattered `css_px(...)` calls in the flow path.
3.3 Correct containing-block basis for % (parent content width, not viewport;
viewport only for `position: fixed` and html/body).
3.4 `css_px()` should not silently treat `%` as the fallback; callers that can
see the basis must use `css_len()`.
3.5 `min-height: 100vh` chains (hero uses `calc(100vh - offset)`) — verify after
3.3.

Exit: no element overflows its container by exactly 2×padding in the dump;
fixture `box-model.html` matches Chromium's rects to ±1 px.

## 4. Phase 4 — layout engines

Order matters: each item is independently shippable and testable.

4.1 **Flex fixes** (`layout_block.cpp`)
  - `intrinsic_width()`: for `display:flex` + `flex-direction:row` + `nowrap`
    return the **sum** of children (plus gaps); for column return the max.
  - support `flex-wrap: wrap` with real line breaking and per-line
    `align-items`/`align-content`.
  - support `flex-direction: column` with the same basis/grow logic on the
    block axis.
  - `flex-shrink` with min-content floor: shrink proportionally but never below
    the child's min-content width (longest word / widest unbreakable element).
  - `align-items: stretch` (default) must stretch children cross-axis.

4.2 **Grid** (`src/layout_grid.cpp`, new)
  - `grid-template-columns/rows`: track list of `px`, `%`, `fr`, `auto`,
    `min-content`, `max-content`, `repeat(n, …)`, `minmax()`.
  - auto-placement in row flow, `grid-column`/`grid-row` explicit spans.
  - `gap`/`row-gap`/`column-gap`.
  - `justify-items`/`align-items`/`place-items` (needed by `.bd-masthead`).
  - Bootstrap's `.row/.col-*` (12-column, gutter via padding) must fall out of
    this without special cases.

4.3 **Positioning** (`layout_block.cpp` + paint order)
  - `relative` offsets after normal flow.
  - `absolute`: out of flow, containing block = nearest positioned ancestor's
    padding box, `top/right/bottom/left` with `auto` = static position.
  - `fixed`: containing block = viewport.
  - `sticky`: treat as `relative` until scroll exists (documented limitation).
  - stacking contexts: positioned + `z-index` sorts painting; `opacity < 1`
    also creates one.

4.4 **Intrinsic sizing pass**: a `min_content_width`/`max_content_width` pair
  used by flex and grid; table-free, text-driven.

Exit: nav renders on one row inside the header; footer shows 5 columns; hero
content centred; `.col-md-6` splits at 1280.

## 5. Phase 5 — text & typography

5.1 Font stack: iterate the family list keeping the best match; per-weight face
selection with synthetic bold only when the face is missing.
5.2 `line-height` (done), `letter-spacing`, `word-spacing`, `text-transform`.
5.3 Inline layout: `white-space: nowrap | pre | pre-wrap`, `text-overflow:
ellipsis` with `overflow:hidden`, `text-decoration` variants, `vertical-align`
(`top|middle|baseline` at least).
5.4 Inline box model: `padding`/`margin`/`border` on inline elements affect line
box height and advance.

Exit: nav labels no longer break mid-word; docs sidebar text wraps at the same
words as Chromium (±1 word per line).

## 6. Phase 6 — cascade completeness

6.1 `@layer` ordering (Bootstrap 6 depends on cascade layers for resets vs
utilities). Parse the layer statement list and sort candidate rules by
(layer order, specificity, document order).
6.2 `@container` queries: at least `inline-size` against the nearest container.
6.3 `@supports` must answer honestly per implemented property (it currently
answers from a hardcoded list — keep it in sync, and use it to guard new
features).
6.4 Inline `style` attribute: run through the same `expand_declaration()` path
(this already exists — add tests so shorthand/logical props behave).
6.5 `all: unset|revert` and the UA stylesheet completeness (headings, `ul`,
`pre`, `table`).

Exit: `--dump-hidden` shows no rule dropped for an unsupported at-rule that
Bootstrap actually uses.

## 7. Phase 7 — JS engine & DOM shim

Current: QuickJS-in-wasm + hand-written shim. Keep the sandbox; grow the shim.

7.1 **Reflow integration** (highest value): after `run_scripts`, re-apply the
cascade and re-layout before painting (check whether `page.cpp` already does
this once); expose `document.body.offsetHeight` etc. from real layout.
7.2 `window.getComputedStyle(el)` → resolved `ComputedStyle` as a read-only
object with `getPropertyValue`.
7.3 Element API: `matches`, `closest`, `children`, `firstElementChild`,
`nextElementSibling`, `insertBefore`, `remove`, `replaceWith`, `append` (already
partial), `dataset`, `attributes`, `getAttributeNames`.
7.4 Events: proper bubbling through ancestors, `event.target/currentTarget/
defaultPrevented`, `preventDefault`, `dispatchEvent`, `DOMContentLoaded` +
`load` ordering, `MutationObserver` (microtask, batched).
7.5 Script loading: `defer`, `async`, `type="module"` (module scope + no
top-level `var` leak), inline vs external ordering, `integrity` ignored with a
warning.
7.6 Layout-triggering reads (`offsetWidth`, `getBoundingClientRect`) must flush
pending style/layout — one `flush_layout()` entry point.
7.7 Error surface: `window.onerror`, uncaught rejection logging into
`JsReport.first_error`, and `--dump-js` CLI switch.
7.8 Performance guard: cap total script time per page (e.g. 5 s) and report it.

Exit: `samples/js-demo.html` mutates the DOM and the screenshot reflects it;
`getComputedStyle` returns the same numbers the layout used.

## 8. Phase 8 — Bootstrap.com convergence loop

Repeat until the fidelity gate passes:

1. `./build/nordwind https://getbootstrap.com/ -w 1280 -o out/bs.png`
2. `tools/cmp_render.py /tmp/ref.png out/bs.png` → worst 5 bands
3. For each band, `--dump-boxes` around that y, find the box, fix the smallest
   CSS feature that explains it, add a fixture, add a test.
4. Only then move to the next band.

Known live defects to clear first (from `out/bs_v8.png`):

- hero gap above the masthead (header height/overflow, nav h≈198)
- hero gradient muddy (Phase 2.1)
- nav row collapsed (Phase 4.1 intrinsic sum)
- footer columns single file (Phase 4.2 grid)
- "npm i bootstrap" code block mis-sized (inline-block + monospace metrics)

## 9. Risks / non-goals

- No scrolling/`position: fixed` viewport simulation until a scroll model
  exists; sticky is documented as relative.
- No table layout engine beyond the existing block approximation.
- No CSS animations/transitions/`transform` matrices in this plan (separate
  project; `transform` is needed by Bootstrap only for a few utilities).
- No `@font-face` webfont loading; system faces only, metrics may differ by a
  few px — the fidelity gate is band-limited, not pixel-exact.
- JS stays in wasm: never add native script execution.

## 10. Milestones

| # | Milestone | Gate |
|---|---|---|
| M1 | Harness + baselines | fidelity score prints, fixtures in CTest |
| M2 | Colour/paint correct | gradient fixture exact, hero pastel |
| M3 | Box model correct | fixture rects ±1 px |
| M4 | Flex complete | nav on one row, `.row` splits |
| M5 | Grid | footer 5 columns, hero centred via place-items |
| M6 | Positioning | badges/absolute decorations in place |
| M7 | Text | line breaks match ±1 word/line |
| M8 | Cascade (`@layer`) | no Bootstrap rule lost |
| M9 | JS reflow + getComputedStyle | js-demo screenshot reflects mutation |
| M10 | Convergence | ≥90% band match, height ±5% |

Workflow rules for every change: one feature per commit, a fixture that fails
before and passes after, no debug prints left enabled, `--dump-boxes` snapshot
in the commit message for layout changes.
