# nordwind

A small browser engine written from scratch in C++20: it fetches a page over
HTTP, tokenises and parses HTML, runs the page's JavaScript in a sandboxed
QuickJS compiled to WebAssembly, cascades real-world CSS, lays out block,
inline, flex and grid boxes, shapes text with HarfBuzz/FreeType, and rasterises
the result to a PNG with cairo.

No Chromium, no WebKit, no Blink. Roughly 10.4k lines of `src/` C++ plus a
Python fidelity harness.

## Screenshots

Real sites are scored against Chromium rather than eyeballed. Same viewport
(1280x1200), left is Chromium, right is nordwind — grid hero, custom-property
theming, SVG `<use>` icons, gradient bands, `backdrop-filter` shadows and all:

![getbootstrap.com: Chromium vs nordwind](docs/screenshots/bootstrap-vs-chromium.png)

Both images in the table below are nordwind renders of local samples, no
post-processing:

| getbootstrap.com @1280 (nordwind) | samples/layout-rich.html |
|---|---|
| ![Bootstrap docs](docs/screenshots/bootstrap.png) | ![Layout sample](docs/screenshots/layout-rich.png) |

`samples/js-demo.html` ships only placeholders in its markup ("static title",
"waiting for the bundle..."): every string below comes from the page's own
`<script>` blocks — two plain scripts, a webpack-style IIFE bundle with its own
`require()`, and an `innerHTML` write — executed as wasm bytecode in the sandbox:

![JS demo](docs/screenshots/js-demo.png)

## What works

| Area | State |
|---|---|
| HTML | Tokeniser + tree builder for the practical subset: void elements, implied `tbody`, raw-text (`script`/`style`/`textarea`), character references, comments |
| CSS parsing | Tokeniser, rule/at-rule parser, shorthand expansion (`margin`, `padding`, `border`, `font`, logical `*-inline`/`*-block` pairs), `var()` substitution, `@layer`, `@container`, `@keyframes`, `::before`/`::after`, `@font-face` |
| Cascade | Specificity, `!important`, cascade layers, inline styles, inheritance, `@media` (width/height/resolution features, Level-4 `width>=x` syntax), `@supports`, `light-dark()`, forced states |
| Values | `px/em/rem/%/vw/vh/vmin/vmax/pt/cm/mm/in`, `calc()`/`min()`/`max()`/`clamp()` with `*` and `/` products, `fr` units |
| Colour | `#rgb`/`#rrggbbaa`, `rgb()`/`hsl()`, `oklch()`/`oklab()`, `color-mix(in oklch, …)` with premultiplied alpha |
| Layout | Block flow, margin collapsing, floats, inline formatting with line boxes, tables, flexbox (`flex-direction`, `wrap`, `grow`/`shrink`/`basis`, intrinsic widths), CSS grid (`repeat()`, `minmax()`, `fr`, spans, gaps, item alignment), `position: absolute/fixed/sticky`, `box-sizing: border-box` |
| Text | HarfBuzz shaping + FreeType rasterisation, fontconfig family matching, bold/italic and generic-family fallbacks, `@font-face` webfonts |
| Paint | Backgrounds (solid, gradients, `url()` layers), borders, border-radius, box-shadow, `clip-path`, `transform`, stacking contexts, text decoration, `overflow` clipping, `backdrop-filter: blur()` (emulated in place), cairo rasterisation, PNG via stb_image_write |
| JS | Page scripts run in QuickJS built with wasi-sdk and executed by WAMR — scripts never touch native code. Classic and ES module scripts, DOM shim with `getElementById`, `querySelector(All)`, `textContent`, `innerHTML`, `style.setProperty`, `addEventListener`, reflected attributes, timers, observers; page modules as large as Bootstrap's Pagefind search run to completion |
| Network | libcurl fetch, redirect handling, `file://` inputs, `srcset` selection |

Not implemented yet: no iframe rendering (third-party ad slots stay empty),
`overflow: scroll` clips instead of scrolling (there is no scroll offset),
CSS animations resolve to a fixed frame rather than running on a timeline,
`:hover`/`:focus` states only appear when forced, and there are no workers or
service workers.

## Measuring fidelity instead of eyeballing it

There is no "looks about right" here. Every change is scored against a real
Chromium screenshot:

```
python3 tools/fidelity.py out/baseline/bootstrap.ref.png out/bs_now.png
```

which reports vertical band alignment, block-colour delta, ink ratio and a
combined score. `tools/gt_boxes.py` extracts ground-truth geometry from
Chromium via Playwright so layout trees can be diffed box by box, and
`tools/run_fixtures.sh` renders the regression fixtures in `tests/fixtures/`
against their blessed baselines (all five at 100.0, so any drop is a regression):

```
flex-col: score=100.0 (baseline 100.0)
flex-row: score=100.0 (baseline 100.0)
float:    score=100.0 (baseline 100.0)
inline:   score=100.0 (baseline 100.0)
table:    score=100.0 (baseline 100.0)
```

Against Chromium at 1280x1200 the live pages currently score:

```
getbootstrap.com   53.1   page height 1420 vs Chromium's 1425
en.wikipedia.org   35.4
www.python.org     17.9
```

Bootstrap's docs homepage is the reference target and the one to look at first:
navbar, grid hero, gradient band, SVG icons, buttons and footer land in the right
places at the right size: the hero is centred in its `100vh` grid band, the
navbar's right cluster is flush with the container edge, and the button shadows
are the faint `oklch(from …)` stacks Bootstrap declares. What still costs points
is the type scale — the hero heading balances onto different lines and the
paragraph measure is narrower than Chromium's — plus a 6px-shorter navbar, which
shifts every band below it.

## Build

Prerequisites:

- CMake ≥ 3.20 and a C++20 compiler
- cairo, freetype, harfbuzz, fontconfig, libpng, zlib, libcurl (headers + libs)
- [WAMR](https://github.com/bytecodealliance/wasm-micro-runtime) built as
  `libiwasm.a` at `$NW_WAMR/product-mini/platforms/linux/build-wasi/`
- the QuickJS wasm module `nw_js.wasm` (built with wasi-sdk, see
  `quickjs-wasm/build.sh`); without it the engine still renders, just with
  JavaScript disabled

The defaults point at a local micromamba prefix; override them:

```
cmake -S . -B build -DNW_ENV=/usr/local -DNW_WAMR=/path/to/wamr
cmake --build build -j
ctest --test-dir build        # html, css, layout, shaping, paint, js
```

If `libiwasm.a` is missing, CMake warns and compiles wasm support out instead of
failing the build.

## Usage

```
./build/nordwind https://getbootstrap.com/ -w 1280 --vh 1200 -o out/bs.png
./build/nordwind samples/layout-rich.html -w 1000 -o out/layout.png
./build/nordwind samples/js-demo.html -w 900            # prints js 3/3 scripts ran
```

`--vh` sets the viewport height that `vh` units and `100vh` resolve against;
match it to the Chromium capture you are scoring against (the reference render
in `out/baseline/` is 1280x1200).

Diagnostics:

```
--dump-boxes     # layout tree: depth, tag/classes, display, x/y/w/h, margins, padding
--dump-hidden    # nodes suppressed by display:none / visibility
--run-wasm FILE  # execute a wasm/WASI binary directly
--run-js FILE [engine]
--measure TEXT [family] [size]
```

## Layout of the tree

```
src/html_tokenizer.cpp  + html_parser.cpp     HTML -> DOM
src/css_tokenizer.cpp   + css_parser.cpp      CSS text -> rules
src/css_cascade.cpp                           rules + DOM -> computed styles
src/css_value.cpp  css_color.cpp              lengths, calc(), colour spaces
src/js_host.cpp  dom_shim.cpp  wasm.cpp       QuickJS-in-wasm + DOM bindings
src/layout_block.cpp  layout_inline.cpp       box geometry, flex, tables, text flow
src/text.cpp                                  HarfBuzz/FreeType shaping
src/paint.cpp  image.cpp                      display list -> cairo -> PNG
tools/fidelity.py  gt_boxes.py                Chromium-scored regression harness
```

## License

No license file yet — all rights reserved by the author.
