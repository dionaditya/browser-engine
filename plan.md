# Nordwind — status and remaining plan

Target: render `https://getbootstrap.com/` at width 1280 so that a screenshot is
recognisably the same page as Chromium's, and keep the JS path solid enough that
JS-driven pages lay out correctly after mutation.

**Current status (2026-11-21):**

| Metric | Value |
|---|---|
| Fidelity vs Chromium, 1280x1200 | **61.3 / 100** (`tools/fidelity.py`) |
| Page height | 1420 px vs Chromium's 1425 (0.35%) |
| Text bands matching ±4 px y / ±8 px x | 3 / 11 (the 6 px-shorter navbar and the un-reserved scrollbar shift them) |
| Fixture regression suite | 6 / 6 at 100.0 against blessed baselines |
| CTest | 6 / 6 green (`html css layout shaping paint js`) |
| Source size | ~10.4k lines of `src/` C++ |

Definition of done (measured, not eyeballed):

- `tools/gt.py https://getbootstrap.com/ out/baseline/bootstrap.ref.png 1280`
  is the ground truth; the reference is a 1280x1200 capture, so nordwind must be
  rendered with `--vh 1200` for the comparison to mean anything.
- `python3 tools/fidelity.py out/baseline/bootstrap.ref.png out/bs.png` prints
  band match, block-colour delta, ink ratio and one score.
- Gate: ≥90% of bands within ±4 px in y and ±8 px in x, total height within 5%.
  Height passes, band match does not — that is what "type scale" below means.
- `--dump-boxes` shows no zero-width box that holds text, no negative widths, and
  no element outside its parent's content box unless it is absolutely positioned.

---

## 0. What exists, and what is still wrong

Implemented (verified in source):

| Area | State |
|---|---|
| Cascade | specificity, order, `!important`, custom properties (lazy resolution), inheritance, `@media` incl. Level-4 `width>=x`, `@supports`, `@layer`, `@container`, `light-dark()`, forced `:hover`/`:focus` |
| Values | `var()`, `calc()/min()/max()/clamp()` with `*` and `/`, px/%/rem/em/pt/pc/in/cm/mm/vw/vh/vmin/vmax, logical `*-inline`/`*-block`, `fr` |
| Colour | hex, named, `rgb(a)`, `hsl(a)`, `hwb`, `lab/lch`, `oklch/oklab`, `color-mix(in <space>, …)` premultiplied, `light-dark()`, **relative colours** (`oklch(from …)`, `rgb(from …)`, `calc()` alpha) |
| Paint | background colour, multi-layer gradients (linear/radial incl. `at`/`farthest-corner`, premultiplied stops), `url()` layers cover-scaled, per-corner radius, borders, `box-shadow` (outset layers, no black fallback), `clip-path` (inset/circle/ellipse/polygon), `transform` + `transform-origin`, stacking contexts, `overflow` clip, `backdrop-filter: blur()` emulated, PNG via stb_image_write |
| Layout | block flow, margin collapsing, floats, inline formatting with line boxes, tables (block approximation), flex row/column with wrap, grow/shrink/min-content floor, intrinsic widths, **grid** (`repeat()`, `minmax()`, `fr`, spans, gaps, item alignment, row stretch), `position: absolute/fixed/sticky`, `box-sizing: border-box` |
| Text | HarfBuzz shaping + FreeType, fontconfig family matching, per-weight faces, `@font-face` webfonts, `line-height`, `letter-spacing`, `white-space`, `text-overflow: ellipsis`, SVG `<use>` sprites with own `viewBox` |
| JS | QuickJS-in-wasm on WAMR: `querySelector(All)`, `classList`, `style`, `textContent`, `innerHTML` (no script re-exec), reflected attributes, `addEventListener`, timers, `fetch`/`XHR`, `localStorage`, firing `IntersectionObserver`/`ResizeObserver` shims, classic + module scripts (Bootstrap's 163 KB Pagefind search module runs to completion) |
| JS gaps | `getComputedStyle` reads the cascade's computed declarations (not layout numbers); geometry reads force a layout (`flush_layout`), and a DOM mutation re-cascades only the subtree it touched — a mutation of `<html>`/the document still re-cascades everything |
| Cascade perf | re-cascade after a mutation is subtree-scoped: the JS host records the affected root per mutation (`mark_node_dirty`), `apply_cascade_incremental` dedupes/drops covered roots and rebuilds the ancestor custom-property stack first. Min of 3 on a 4656-rule Bootstrap 6 fixture: 7-element toggle 22.6 ms vs 174.7 ms for a full cascade |
| Interaction | capture/bubble event dispatch with `target`/`currentTarget`/`preventDefault`/`stopPropagation`, hit testing (`--click x,y`), `--hover`, `--scroll`, `:hover`/`:focus` from the synthetic pointer, `alert`/`confirm`/`prompt` with `--dialogs`, `<dialog>` + `::backdrop`, form-control widgets (input types, checkbox, radio, range, colour, select, progress, meter), `<iframe srcdoc|src>` rendering, Worker/serviceWorker/Cache shims |
| Tooling | `tools/gt.py`, `gt_boxes.py`, `gt_fixtures.py`, `fidelity.py`, `cmp_render.py`, `run_fixtures.sh`, `--dump-boxes`, `--dump-hidden`, `--vh`, CTest |

Still wrong, in the order it hurts the gate:

1. **Navbar is 59 px tall vs Chromium's 65** (missing the 1 px keyline plus a 5 px
   content difference), which shifts every band by ~6 px.
2. **The scrollbar is not reserved**: Chromium lays the 1280-wide viewport out at
   1265, so horizontally centred content sits ~7 px off. `text-balance` is in and
   the hero heading breaks onto the same two lines, so the type scale is no longer
   the band-gate blocker.
3. **Matching cost per element is the remaining cascade bill**: a Bootstrap 6
   sheet matches hundreds of descendant rules per node (~1.5 ms/element), so a
   mutation recorded near the root (a body-level class, a theme attribute) still
   costs a near-full cascade. Attribute invalidation uses the parent subtree
   rather than selector-level invalidation sets.
4. **Page WebAssembly is unsupported** (`WebAssembly.instantiate` rejects) and a
   Worker runs in the same JS context — no isolation, no threads.
5. **iframe scripts do not run**, so ad slots inside frames stay empty.
6. **Animations/transitions are frozen** at a sampled `NW_ANIM_TIME`, not run on
   a timeline; `transitionend` is never fired.
7. **`text-transform` is parsed but not applied**; `all: unset|revert` unsupported.
8. Smaller: textarea drops its first line; `npm i bootstrap@6.0.0- alpha.1` prints
   a space and clips inside `pre`; `@import` is parsed but not fetched.

---

## 1. Next: the navbar and the scrollbar (closes the band gate)

1.1 ~~`text-balance` / `text-wrap: balance`~~ — done (minimax line balance plus a
DP that measures each word once); the hero h1 is 48 px on two lines like Chromium's.
1.2 Keep verifying heading/lead sizes against Chromium's computed styles at
1280x1200 (`gt.py`-style probe), not against the published scale.
1.3 Navbar: fix the 6 px height (keyline border + line box height in `.nav-link`)
so every band below it shifts down into place.
1.4 Re-run the loop in §8 after each of the three; expect band match to jump.

Exit: ≥90% of bands inside the gate, score ≥70.

## 2. JS geometry and reflow (the real blocker for JS-heavy sites)

2.1 One `flush_layout()` entry point: `offsetWidth/offsetHeight/clientWidth/
clientHeight/getBoundingClientRect/getComputedStyle` must return the numbers the
layout pass produced, laying out first if the DOM is dirty.
2.2 Mark the DOM dirty on every mutating shim call (`appendChild`, `innerHTML`,
`style` writes, `classList`), and re-run cascade + layout before paint when dirty.
2.3 `MutationObserver` must deliver records for those mutations (microtask,
batched) so widget bootstraps that wait for their own insertion work.

Exit: `samples/js-demo.html` screenshot reflects post-mutation geometry, and a
fixture that reads `offsetWidth` before writing styles matches Chromium.

## 3. Paint and cascade leftovers

3.1 `text-transform` (uppercase/lowercase/capitalize) in the inline splitter.
3.2 `all: unset|revert`; `@import` fetch + splice at the top of the sheet.
3.3 Inset shadows (skipped at the moment) and shadow spread for `< 0` cases — only
if a real site needs them.

## 4. Bootstrap.com convergence loop

Repeat until the gate passes:

1. `./build/nordwind https://getbootstrap.com/ -w 1280 --vh 1200 -o out/bs.png`
2. `python3 tools/fidelity.py out/baseline/bootstrap.ref.png out/bs.png` → worst bands
3. For each band, `--dump-boxes` around that y, find the box, fix the smallest CSS
   feature that explains it, add a fixture, add a test.
4. Only then move to the next band.

Useful reference values from the current ground truth (1280x1200, scrollbar 15 px):

```
navbar          y=0    h=65      masthead        y=64   h=1108  (grid, place-items:center)
masthead inner  y=307  h=622     h1              y=361  h=96
read-docs btn   x=818  y=613    w=165 h=46      footer         y=1188 h=237
```

## 5. Non-goals

- No scrolling / fixed-position viewport simulation until a scroll model exists.
- No iframe *script* execution; framed documents render, ad slots stay empty.
- No animation timeline (keyframes are sampled at a fixed time).
- No workers, service workers, or native JS execution — scripts stay in wasm.
- Table layout beyond the block approximation; pages that depend on real table
  algorithms will drift.

## 6. Milestones

| # | Milestone | Gate | Status |
|---|---|---|---|
| M1 | Harness + baselines | fidelity score prints, fixtures in CTest | done |
| M2 | Colour/paint correct | gradient fixture exact, hero pastel | done |
| M3 | Box model correct | fixture rects ±1 px | done |
| M4 | Flex complete | nav on one row, `.row` splits | done |
| M5 | Grid | footer 5 columns, hero centred via place-items | done |
| M6 | Positioning | badges/absolute decorations in place | done |
| M7 | Text | line breaks match ±1 word/line | in progress — `text-balance` missing |
| M8 | Cascade (`@layer`) | no Bootstrap rule lost | done |
| M9 | JS reflow + geometry | js-demo reflects mutation, reads return layout numbers | in progress |
| M10 | Convergence | ≥90% band match, height ±5%, score ≥70 | height passes, bands at 1/11 |

Workflow rules for every change: one feature per commit, a fixture that fails
before and passes after, no debug prints left enabled, `--dump-boxes` before/after
in the commit message for layout changes, and `ctest` green in both `build/` and
`build-dbg/`.
