# nordwind

A small browser engine written from scratch in C++20: it fetches a page over
HTTP, tokenises and parses HTML, runs the page's JavaScript in a sandboxed
QuickJS compiled to WebAssembly, cascades real-world CSS, lays out block,
inline, flex and grid boxes, shapes text with HarfBuzz/FreeType, and rasterises
the result to a PNG with cairo.

No Chromium, no WebKit, no Blink. Roughly 10.4k lines of `src/` C++ plus a
Python fidelity harness.

It also runs as a live view: `--serve 8091` keeps the page loaded and serves it
to a normal browser as a frame stream, with clicks and keystrokes posted back into
the engine as synthetic events. That is the interactive mode — one tab, no
history, but a page you can type into and watch repaint.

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

Frameworks sit on the same DOM shim. `samples/react.html` loads React 18's UMD
builds, mounts into `#root`, and this is the render after a click was dispatched
into the canvas at the button's coordinates (`--click 55,72`) — React's handler
ran, updated state, and the list grew by the item it appended:

![React 18 demo](docs/screenshots/react.png)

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
| Paint | Backgrounds (solid, gradients, `url()` layers — including `data:image/svg+xml` and extensionless SVG endpoints), borders (rounded uniform borders paint an even-odd ring), border-radius, box-shadow, `clip-path`, `transform`, stacking contexts, text decoration, `overflow` clipping, off-screen culling on the subtree extent, `backdrop-filter: blur()` (emulated in place), cairo rasterisation, PNG via stb_image_write |
| JS | Page scripts run in QuickJS built with wasi-sdk and executed by WAMR — scripts never touch native code. Classic and ES module scripts, DOM shim with `getElementById`, `querySelector(All)`, `textContent`, `innerHTML`, `style.setProperty`, `addEventListener`, reflected attributes, timers, observers; page modules as large as Bootstrap's Pagefind search run to completion |
| Events | Capture → target → bubble propagation with `target`/`currentTarget`/`preventDefault`/`stopImmediatePropagation`; listeners keyed by node handle rather than wrapper identity; `box_at()` hit testing so `--click`/`--hover` land on the element the render actually put there; `:hover`/`:focus` follow the synthetic pointer and its ancestors; `alert`/`confirm`/`prompt` answer to `--dialogs`, `<dialog>` paints `::backdrop`, form controls render as widgets (checkbox/radio/range/colour/select/progress/meter) |
| Frameworks | React 18 (UMD) mounts, re-renders on a dispatched click and runs its scheduler: node wrappers are cached per handle, DOM constructors exist with `Symbol.hasInstance`, `ownerDocument` is real. Document-level delegation — what React's root container and Bootstrap's widgets use — dispatches correctly |
| Tasks | Mutations invalidate layout; `MutationObserver` delivers real records (childList, attributes, characterData, subtree) on the microtask queue; timers carry due times on a virtual clock and fire in order; `requestAnimationFrame` runs once per frame with that clock as its timestamp; effects land after the event and layout re-runs |
| Input | Synthetic pointer (move/press/click) and keyboard: `keydown` → `keypress` → `input` → `keyup` per character, `key`/`code`/`keyCode`/`which`/modifier flags, focus + `focusin`/`blur`, Tab/Shift-Tab traversal, Enter/Space activating buttons and links, Escape closing modals, Backspace editing a field, `--type`/`--key`/`--focus` on the CLI and the same events over HTTP in live view |
| Live view | `--serve PORT`: page loaded once, timers/rAF ticking on the clock, repaint on change, `/frame.png` + `/state` + `/event`; the viewer maps pointer coordinates back to page pixels, so clicking the image is a real click in the engine |
| Scrolling | Scroll ports (`overflow-y: scroll|auto` + definite height) keep their content extent, reserve the classic 15px scrollbar and re-flow at the narrower width; the document reserves the same gutter when it overflows (a 1280 window lays out at 1265, like Chromium); `position: sticky` follows the offset of its scroll port or the document; scrollbars are painted; `scrollTop`/`scrollHeight`/`clientHeight`/`scrollTo` and `window.scrollY` are real |
| Zoom | `--zoom 1.5` lays the page out at width/zoom CSS pixels and paints through one CTM — the same model a browser zoom uses, so text reflows instead of being scaled |
| Selection | Drag selection over glyphs: two points are hit-tested to a character (measured prefix by prefix), the range is highlighted, `getSelection().toString()` returns exactly what is highlighted, and the live viewer turns a drag into a selection. `--select x1,y1,x2,y2` on the CLI |
| Network | libcurl fetch, redirect handling, `file://` inputs, `srcset` selection |

Not implemented yet: wheel scrolling is host-driven (the CLI sets the document
offset with `--scroll`, the live view repaints from it), so a scroll port has no
momentum/rubber-band of its own; `<iframe srcdoc|src>` documents render but their scripts do
not run, so third-party ad slots stay empty; CSS keyframes/transitions are sampled
at `--anim-time` (the clock advances, but the cascade only re-runs when the DOM
changes, so a pure-CSS animation does not walk frame by frame yet);
page `WebAssembly.instantiate` rejects; a Worker shim exists but runs in the page's
own JS context, so there is no isolation, no threads and no service workers.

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
against their blessed baselines (all six at 100.0, so any drop is a regression):

```
flex-col:     score=100.0 (baseline 100.0)
flex-row:     score=100.0 (baseline 100.0)
float:        score=100.0 (baseline 100.0)
inline:       score=100.0 (baseline 100.0)
table:        score=100.0 (baseline 100.0)
text-balance: score=100.0 (baseline 100.0)
```

Against Chromium at 1280x1200 the live pages currently score:

```
getbootstrap.com   61.3   page height 1420 vs Chromium's 1425
en.wikipedia.org   35.4
www.python.org     17.7
```

Bootstrap's docs homepage is the reference target and the one to look at first:
navbar, grid hero, gradient band, SVG icons, buttons and footer land in the right
places at the right size: the hero is centred in its `100vh` grid band, the
`text-balance` heading now breaks onto the same two lines as Chromium's, and the
button shadows are the faint `oklch(from …)` stacks Bootstrap declares. What still
costs points is the 6 px-shorter navbar, which shifts every band below it, and the
scrollbar nordwind does not reserve (Chromium lays the 1280-wide viewport out at
1265, so the centred hero sits 7 px further right here).

## Performance

`NW_DEBUG_TIME=1` prints one line per stage and one per re-cascade. The cascade is
incremental: the JS host records the subtree each DOM mutation can affect
(`mark_node_dirty`) and a reflow re-cascades only those roots, rebuilding the
ancestor custom-property stack first so `var(--bs-*)` chains still resolve below
the root. Attribute changes record the element's parent (sibling combinators and
`:nth-child` depend on it), child-list edits record the container, and a mutation
of `<html>`/the document falls back to a full cascade — which is what a theme
switch does.

On a 4656-rule Bootstrap 6 fixture (local copy of the docs CSS, 1280 px), min of
three runs:

```
list-item class toggle   22.6 ms   (7 elements re-cascaded; 174.7 ms full)
section toggle           837 ms    (335 elements; ~900-1200 ms full)
```

The gate for this path is `tests/test_css.cpp`: the same document is built twice,
the same mutations are applied to both, one is cascaded fully and one
incrementally, and every computed style, custom property and pseudo style must
match. Renders are also byte-identical on `samples/mutation.html`, the Bootstrap 6
docs markup, python.org and Wikipedia — set `NW_NO_SUBTREE_CASCADE=1` to force the
full path and diff the PNGs.

### Where the script phase goes

Per-stage timing hides the biggest term: work the *page's* scripts trigger lands
inside the js phase. `NW_DEBUG_TIME=1` prints a `js-detail` line that separates
it, plus `timers-pass N` and a `reflow-layout` split. Wikipedia Main_Page at
1280x900, module blocklist on:

```
js-detail: boot 272 | eval 2262 (reflow 1336 in 1) | timers 2717 |
           raf 397 | ready 9 | network 1254 | other -946 = 5966
```

- **eval** is QuickJS-in-wasm time for every `<script>`/`load.php` payload;
  **timers/raf** are the host's pump of `setTimeout`/`requestAnimationFrame`;
  **network** overlaps timers (a module fetch happens inside the pump), which is
  why `other` can come out negative.
- **`reflow`** is cascade + full layout spent inside a script that read geometry
  after mutating the DOM. One such read cost 1.34 s here — the first layout pays
  every cold image and font. Prefetching images before scripts (behind
  `NW_PREFETCH_EARLY`, off by default) overlapped them with the JS phase but
  starved a 1-core host: js 6.0 s → 5.5–7.2 s.
- **The blocklist is not where the remaining bytes are.** The 790 KB
  `modules=ext.centralNotice…` request is one bundle of ~40 module groups;
  `ext.centralNotice` alone is 68 KB of it. With it blocked the surviving 700 KB
  is jquery / `mediawiki.*` / `skins.vector.*` and still evaluates for 1.7 s.
  Bytecode caching is what would shorten that, and only for repeat loads.
- **Off-screen culling** uses the subtree extent, not the box rect (`body` is
  900 px tall, the article 5,504 px). A scrolled paint is pixel-identical to an
  unculled one and still costs 122 ms against 306 ms.

## Rasteriser backends

The painter (`src/paint.cpp`) is compiled unchanged against either rasteriser:

- **skity** (default when a built tree exists) — `src/raster/skity/` is a
  cairo-shaped shim (`cairo_image_surface_*`, paths, clip, gradients, groups,
  glyphs, PNG) implemented over `skity::Canvas::MakeSoftwareCanvas`. Skity lives
  at `../skity` (repo `lynx-family/skity`; the old `skity-io/skity` URL is 404).
- **cairo** — the original cairo + pixman path, kept as the reference.

`-DNW_RASTER=auto|cairo|skity` selects it (auto = skity when
`NW_SKITY_DIR/libskity.so` exists, else cairo, so the macOS package still builds).
Both produce byte-compatible frames: the shim writes Skity's `kBGRA` +
`kPremul_AlphaType` straight into the buffer the live view, scroll blit and
`CGImage` already expect.

Measured at 1280x900, cold load:

```
                       cairo    skity
raster fixture         ref      mean |diff| 0.21/255, max 2 (0% of pixels >8)
getbootstrap.com       ref      mean |diff| 1.35/255, 2.6% >8 (glyph AA only)
  frame draw           412 ms   879 ms
wikipedia (50k px tall)
  frame draw           363 ms   456 ms
python.org
  paint_box            400 ms   4.2 s   (text 2.0 s, backgrounds 2.3 s)
```

Skity's software backend is a *correctness* alternative, not a speed win: its
per-scanline path rasteriser and uncached glyph rasteriser are several times
slower than cairo+pixman on text- and path-heavy pages. Two engine bugs found
while measuring were worth more than any rasteriser choice: `opacity:0`
elements used to build and composite a full-frame group, and every group copied
the whole surface (Wikipedia's frame draw went 5.9 s -> 456 ms once groups were
sized to the element box). The cascade still dominates a load: 1.2-3.6 s against
Chromium's 120-330 ms on the same pages, because every rule is matched against
every element. That index is the next fix, not the rasteriser.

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
ctest --test-dir build        # html, css, layout, shaping, paint, js, host
```

If `libiwasm.a` is missing, CMake warns and compiles wasm support out instead of
failing the build.

## Usage

```
./build/nordwind https://getbootstrap.com/ -w 1280 --vh 1200 -o out/bs.png
./build/nordwind samples/layout-rich.html -w 1000 -o out/layout.png
./build/nordwind samples/js-demo.html -w 900            # prints js 3/3 scripts ran
./build/nordwind samples/react.html -w 500 --click 55,72 -o out/react.png
```

### Live view

```sh
./build/nordwind https://getbootstrap.com/ -w 1280 --vh 800 --serve 8091
# then open http://127.0.0.1:8091/ in any browser
```

The page is loaded once and stays loaded: timers, `requestAnimationFrame` and
`MutationObserver` keep ticking on the engine's clock, and the frame is re-rendered
whenever something changed. The viewer forwards what you do to `/event` —
`{"type":"click","x":…,"y":…}`, `{"type":"type","text":"…"}`,
`{"type":"key","key":"Enter","mods":0}` — and the engine dispatches it as a
synthetic event at the hit-tested node or the focused element. `GET /state` reports
page size, viewport and frame number; `GET /frame.png` is the current render.

`--vh` sets the viewport height that `vh` units and `100vh` resolve against;
match it to the Chromium capture you are scoring against (the reference render
in `out/baseline/` is 1280x1200).

### Native window (macOS)

```sh
./build/nordwind https://getbootstrap.com/ -w 1280 --vh 900 --window
```

`--window` is a real `NSWindow` — native scrolling, clicks, drag selection and
keyboard — instead of a browser tab pointing at the HTTP stream. It is built
only on macOS (`src/macos_window.mm`, Objective-C++; CMake adds it and defines
`NW_HAVE_COCOA`) and on other hosts the flag says so and exits 2.

Both hosts drive the same `Session` through `include/host.h`
(`src/host.cpp`), so a native click and a posted `/event` click take an
identical path: hit test → `mousemove`/`mousedown`/`mouseup`/`click` → reflow
only if the DOM changed → one repaint. What the window adds:

| Gesture | Engine event |
|---|---|
| wheel / trackpad | scroll offset (`update_scroll`, no relayout) |
| click | hit-tested click at that page point |
| drag | selection points, then Cmd+C copies the text |
| keys | `keydown`/`keypress`/`keyup` at the focused node |
| typing | text input, one keystroke per character |
| Cmd+R | reload, Cmd+Q quit |
| window resize | re-flow at the new width (media queries fire) |

Layout stays in CSS px; on Retina the frame is painted at
`width × backingScaleFactor` device pixels, so text is sharp. Scrolling at 2x
costs ~4x a 1x frame (measured 129 ms vs 504 ms per frame on getbootstrap.com at
1280x900), so a wheel tick paints at 1x and the sharp frame is restored 200 ms
after the wheel stops.

`test_host` (ctest) exercises the whole host path on any platform: open → pixels,
click, scroll + clamp + repaint, resize re-flow, device scale 2 — everything but
AppKit itself.

Interaction and diagnostics:

```
--click x,y      # dispatch a click after the script drain, through hit testing
--hover x,y      # synthetic pointer; :hover/:focus follow it and its ancestors
--scroll y       # paint offset for a scrolled view
--focus SEL      # focus the first match, so typed input has a target
--type TEXT      # type TEXT into the focused field (one keystroke per character)
--key NAME       # one named key: Enter, Tab, Escape, ArrowDown, ctrl+Enter (repeatable)
--zoom F         # browser-style zoom: layout at width/F, paint at F
--select X1,Y1,X2,Y2  # drag-select from one point to another, then paint it
--serve PORT     # live view: keep the page loaded and serve it over HTTP
--window         # native macOS window (scrolling/click/keyboard); no HTTP
--time MS        # page time to run before the shot (timers, rAF, animation clock)
--frames N       # same, counted in 16 ms frames (default: one)
--dialogs M      # what alert/confirm/prompt answer: accept | dismiss
--state S        # force pseudo-classes for a screenshot: hover,focus,active
--anim-time T    # freeze CSS animations at T seconds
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
src/server.cpp                                live view: HTTP frame stream + input
tools/fidelity.py  gt_boxes.py                Chromium-scored regression harness
```

## Session state

The engine keeps nothing on disk and nothing between runs. There is no profile,
no history, no cache directory, no cookie jar outside the process:

- `localStorage`/`sessionStorage` are plain objects in the page's JS context.
- `document.cookie` works (set / read / `Max-Age=0` deletes) but the jar is an
  in-memory map that dies with the process.
- The live view keeps the DOM, the box tree and the last frame in memory only.

Close the process and there is no user state left anywhere.

## License

No license file yet — all rights reserved by the author.
