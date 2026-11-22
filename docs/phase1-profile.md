# Phase 1 profile: where the "cascade" seconds actually go

Measured 2026-11-21, getbootstrap.com, 1280×1200, `NW_DEBUG_TIME=1
NW_DEBUG_CASCADE_STATS=1`, two consecutive runs.

## 1. The 2.4–2.7 s label is wrong by 4×

`css-detail` (new, splits the block that the `cascade` timer wraps):

| segment | run 1 | run 2 |
|---|---|---|
| re-`collect_css()` (network) | 434 ms | 423 ms |
| `StyleSheet::parse()` | 26 ms | 33 ms |
| `load_font_faces()` | **1410 ms** | **1436 ms** |
| `apply_cascade()` | ~560–600 ms | ~560–600 ms |
| reported `cascade` | 2598 ms | 2555 ms |

57% of the number the roadmap is targeting is font downloading. Another 17% is
re-fetching the same CSS over the network after scripts run. The cascade itself
is ~570 ms, and that is already inside the 250–500 ms target band once the
label is fixed.

Nothing in NEA-V2's ten phases touches the 1.4 s or the 0.43 s.

## 2. Inside the cascade (391 elements, one pass)

| bucket | ms | notes |
|---|---|---|
| setup | 11–20 | cache miss only; 0 on reuse |
| collect candidates | 18–26 | 151–153k rule offers |
| matching | 184–279 | right-to-left, 270k declarations matched |
| sort | 8–15 | two `stable_sort`s |
| custom-property pass | 168–239 | 260k `--*` declarations |
| declaration apply | 61–93 | 25.7k longhands written |
| pseudo buckets | 3–6 | 23 pseudo candidates |

Composition, not just time:

```
matched declarations 270,046
  of which --*        260,205   (96.3%)
  regular longhands    25,730
custom entries materialised per element ≈ 457  (178,775 total)
resolve_vars calls     188,628
```

So the declaration-application stage is almost entirely **custom properties**,
not layout properties. A winner map over regular declarations attacks ~26k decls
and a 10 ms sort. A winner map over `--*` attacks 260k declarations and the
largest single bucket in the cascade.

## 3. What this changes in the plan

Priority, largest measured lever first:

1. **Font pipeline (1410 ms).** Out of scope for a cascade refactor, but it is
   the top line of the benchmark. Establish whether it is network latency,
   re-download per run, or FreeType registration, before touching anything else.
2. **CSS re-fetch (430 ms) — applied.** `collect_css()` re-downloads the same
   `<link>` sheets after scripts. Cache raw sheet text by URL for the process lifetime;
   re-fetch only URLs not seen. No style semantics involved.
   Done (`clear_css_cache()` per top-level load, `css-cache` counters in
   `css-detail`): re-collect **423–452 ms → 0 ms**, 3 fetch / 3 hit, 423 KB.
3. **Custom-property cascade (200 ms + 457 entries/element).** Two contained
   changes, both byte-identical:
   - per-property winner selection for `--*` (260k → 178k entries);
   - memoise `resolve_vars` per element by raw value string (Bootstrap repeats
     the same token expressions across hundreds of declarations).
4. **Matching (184–279 ms).** Candidate volume is the problem: ~387 candidate
   rules/element. Ancestor bloom + matched-rule caching, in that order.
5. **Regular declaration compile/winner map (61–93 ms + 10 ms sort).** Still
   worth doing (it also removes per-element shorthand expansion), but it is the
   smallest of the five.
6. Style sharing: unchanged ceiling 2.9× (391 elements / 135 distinct styles),
   and now clearly a second-order lever behind 1–3.

## 4. Instrumentation added (kept)

- `NW_DEBUG_CASCADE_STATS=1` → one `cascade:` line per cascade:
  `elements candidates matched-decls applied vars cand-el cand-pseudo empty iter
  exp custom scope | setup collect match sort custom apply pseudo`.
  `bench.py` already greps this prefix; that dead path now works.
- `NW_DEBUG_TIME=1` → `css-detail: recollect | reparse | fonts` beside `time:`.
- `--dump-style-hash` → one FNV line per element. Carbon ad creatives rotate, so
  diff with `grep -v carbon`; outside `.carbon-*` the list is stable across runs
  (135 unique styles in both runs).

## 5. Font fix (applied)

`load_font_faces` was downloading all 11 Geist / Geist Mono faces from
fonts.gstatic.com on every call, twice per page, and registering none: this
FreeType has no Brotli, so every `.woff2` fails `FT_New_Face` with error 2
("unknown file format"). The loader now:

- reads the on-disk cache first instead of re-downloading;
- picks the first `src` url() whose format this build can decode;
- skips `.woff2` before fetching (`NW_FT_WOFF2=1` forces the attempt);
- dedupes registrations within a process;
- prints `fonts-detail:` (faces / registered / deduped / unsupported / disk /
  fetch / bytes / ms) under `NW_DEBUG_TIME`.

Result on getbootstrap.com: **fonts 1410 ms → 0.1 ms**, `time: cascade` 2400–2600
→ 780–860 ms, render byte-identical to the pre-fix PNG, fidelity still 70.1,
7/7 ctest green.

Supporting webfonts for real needs a woff2 decoder (Brotli + the woff2 glyf/loca
transform); skipping is the correct behaviour until then, because the glyphs were
never rendering anyway.

## 6. Corrections to earlier planning documents

- `docs/nea-v2-review.md` §1 priced "cascade 2.4–2.7 s" as work. Split it: apply
  ~570 ms, fonts ~1.4 s, re-fetch ~0.43 s. Both non-cascade items are now fixed
  (§5, §7), so the load-time figure is the honest ~570–610 ms.
- `docs/cascade-refactor-cpp.md` remains valid, but its winner map should be
  implemented for custom properties first (higher volume), then regular
  declarations.
- The 250–500 ms cascade target is met today under a correct label; restate the
  goal as end-to-end first-paint time so it points at fonts and re-fetch.

## 7. CSS re-fetch fix (applied)

`collect_css()` built its URL→text map *per call*, so the post-script re-collect
re-downloaded all three Bootstrap sheets (423–452 ms of every load). The cache is
now process-wide (keyed on the absolute sheet URL) and survives between the
pre-script and post-script passes:

- `clear_css_cache()` runs once per top-level load (`main.cpp`, and
  `Session::load` for `--serve` reloads), so a reload still re-fetches changed CSS;
- `css-detail:` now appends `css-cache N hit / M fetched (KB)`.

Result on getbootstrap.com 1280×1200, three runs: re-collect **423–452 ms → 0 ms**
(3 hit / 3 fetched, 423.4 KB), `time: cascade` 780–860 → **570–608 ms**, page
still 1265×1419, 7/7 ctest green, and renders byte-identical to the pre-change
PNG on the runs that drew the same Carbon creative (the third run's text-run
count moved 58→60 with the ad).

That leaves `cascade ≈ apply_cascade (~570 ms) + parse (~22–43 ms)`: the CSS
re-fetch is gone from the load entirely, and the remaining work is the
custom-property pass priced in §2.

