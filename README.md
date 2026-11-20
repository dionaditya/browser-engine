# nordwind

A small browser engine written from scratch in C++20: it fetches a page over
HTTP, tokenises and parses HTML, runs the page's JavaScript in a sandboxed
QuickJS compiled to WebAssembly, cascades real-world CSS, lays out block,
inline and flex boxes, shapes text with HarfBuzz/FreeType, and rasterises the
result to a PNG with cairo.

No Chromium, no WebKit, no Blink. Roughly 8.1k lines of `src/` C++ plus a
Python fidelity harness.

## Screenshots

Rendered by nordwind itself (no post-processing):

| getbootstrap.com @1280px | samples/layout-rich.html |
|---|---|
| ![Bootstrap docs](docs/screenshots/bootstrap.png) | ![Layout sample](docs/screenshots/layout-rich.png) |

`samples/js-demo.html` — the headings and paragraphs below are produced by the
page's own `<script>` blocks (including a webpack-style bundle with its own
`require()`), executed as wasm bytecode:

![JS demo](docs/screenshots/js-demo.png)

## What works

| Area | State |
|---|---|
| HTML | Tokeniser + tree builder for the practical subset: void elements, implied `tbody`, raw-text (`script`/`style`/`textarea`), character references, comments |
| CSS parsing | Tokeniser, rule/at-rule parser, shorthand expansion (`margin`, `padding`, `border`, `font`, logical `*-inline`/`*-block` pairs), `var()` substitution |
| Cascade | Specificity, `!important`, inline styles, inheritance, `@media` (width/height/resolution features), `@supports` |
| Values | `px/em/rem/%/vw/vh/vmin/vmax/pt/cm/mm/in`, `calc()`/`min()`/`max()`/`clamp()` with `*` and `/` products, `fr` units parsed |
| Colour | `#rgb`/`#rrggbbaa`, `rgb()`/`hsl()`, `oklch()`/`oklab()`, `color-mix(in oklch, …)` with premultiplied alpha, `light-dark()` |
| Layout | Block flow, margin collapsing, floats, inline formatting with line boxes, tables, flexbox (`flex-direction`, `wrap`, `grow`/`shrink`/`basis`, intrinsic widths), `box-sizing: border-box` |
| Text | HarfBuzz shaping + FreeType rasterisation, fontconfig family matching, bold/italic and generic-family fallbacks |
| Paint | Backgrounds, borders, border-radius, text decoration, clipping, cairo rasterisation, PNG via stb_image_write |
| JS | Page scripts run in QuickJS built with wasi-sdk and executed by WAMR — scripts never touch native code. DOM shim provides `getElementById`, `querySelector(All)`, `textContent`, `innerHTML`, `style.setProperty`, `addEventListener`, timers |
| Network | libcurl fetch, redirect handling, `file://` inputs |

Not implemented yet: CSS grid layout (parsed, `fr` tracked, no layout pass),
`position: absolute/fixed` is only partially applied, `@font-face` is parsed but
not loaded, images are decoded but not `srcset`-aware, no ES module scripts.

## Measuring fidelity instead of eyeballing it

There is no "looks about right" here. Every change is scored against a real
Chromium screenshot:

```
python3 tools/fidelity.py out/baseline/bootstrap.ref.png out/bs_now.png
```

which reports vertical band alignment, block-colour delta, ink ratio and a
combined score. `tools/gt_boxes.py` extracts ground-truth geometry from
Chromium via Playwright so layout trees can be diffed box by box, and
`tools/run_fixtures.sh` renders the regression fixtures in `tests/fixtures/`:

```
flex-col: score=90.7 (baseline 90.7)
flex-row: score=78.3 (baseline 78.3)
float:    score=42.3 (baseline 42.3)
inline:   score=47.0 (baseline 47.0)
table:    score=51.5 (baseline 51.5)
```

Bootstrap's docs homepage currently scores ~43/100 against Chromium at 1280px:
the structure and colours are close, the vertical rhythm is not, mainly because
`.bd-masthead` is a `display: grid; place-items: center` box and grid layout is
the next milestone.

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
./build/nordwind https://getbootstrap.com/ -w 1280 -o out/bs.png
./build/nordwind samples/layout-rich.html -w 1000 -o out/layout.png
./build/nordwind samples/js-demo.html -w 900            # prints js 3/3 scripts ran
```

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
