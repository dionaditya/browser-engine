# Competing with Chromium: what that actually requires

## Where we stand today (getbootstrap.com, 1280×1200)

| stage | nordwind | Chromium (same page) |
|---|---|---|
| style recalc | 423–490 ms (whole cascade line, incl. reparse) | ~245 ms |
| layout | 143–175 ms | ~264 ms |
| paint | ~400 ms software (cairo), PNG encode included | GPU composited, not comparable |
| fidelity | 70.0 / 100 | reference |
| JS | QuickJS in wasm, 13/13 scripts on google.com | V8 |

The raw cascade is now ~2× Chromium, and layout is already competitive. **The gap
is not speed — it is fidelity, DOM/JS breadth, and the paint pipeline.**

## What Chromium has that we do not

1. **Style**: invalidation sets per selector, inline-style sharing, typed values,
   rule hashing, style containment, shadow-tree scoping.
2. **Layout**: LayoutNG block/inline algorithm, real table layout, writing modes,
   containment, intrinsic sizing everywhere.
3. **Paint/composite**: display lists, damage rects, GPU raster, compositor
   thread, tiled scrolling.
4. **Scripting**: V8, full DOM/HTML, custom elements with reactions, shadow DOM,
   workers with real threads.
5. **Text**: font fallback per glyph, shaping across scripts, woff2.

## Three ways to compete — pick one

**A. Head-on general browser.** Not winnable with this codebase; every missing
CSS feature is a week and Chromium has 15 years of them.

**B. Deterministic embeddable renderer** (screenshot/PDF/print, docs, QA
harnesses). Winnable: small binary, no persistence, reproducible output, no GPU,
single process. Requirements: fidelity ≥ 90 on a fixed corpus, deterministic
pixels, fast cold start.

**C. Privacy/offline browser shell.** Also winnable: no storage, no profile.
Requirements: JS compatibility on the top 100 sites, forms, navigation.

All three need the same first three tiers.

## Tier 0 — close fidelity (weeks)

- [ ] Fidelity corpus: 10 real sites + 30 fixtures, scored with `tools/fidelity.py`,
      gate 85 at 1280×1200, tracked per commit.
- [ ] `:has()` done; add attribute selectors with operators, `:nth-of-type`,
      `:lang`, `:dir`.
- [ ] Per-glyph font fallback (shape → coverage split → reshape), woff2 decode
      (Brotli + glyf/loca) so the served webfont is actually used.
- [ ] Shadow DOM v1: `attachShadow`, slot distribution, scoped style, `::part`.
- [ ] Fix the known layout defects: percent heights in flow, `calc()` with %,
      table layout, `text-transform`, `all: revert`.

**Gate**: fidelity ≥ 85 on the corpus, 0 style-dump diffs per commit.

## Tier 1 — make rendering incremental (months)

- [ ] Style: dependency masks (Phase 6) → skip subtrees that cannot change.
- [ ] Layout: dirty-subtree layout, containment, cached intrinsic sizes.
- [ ] Paint: display list + damage rects; repaint only damaged regions. This is
      what removes the 400 ms whole-viewport repaint per scroll/event.
- [ ] Image/font caches keyed by content hash.

**Gate**: a scroll tick and a hover repaint cost < 30 ms at 1280×900; a 300-node
insert costs < 3× a single node.

## Tier 2 — DOM/JS breadth (months)

- [ ] Custom element lifecycle with reactions; shadow roots in the cascade.
- [ ] Observers (Intersection/Resize/Mutation) with correct timing.
- [ ] Module graph + dynamic import (exists, needs conformance tests).
- [ ] Workers: same-context today; real isolation is a design change.
- [ ] Form semantics: validation, `:invalid`, submission encoding.

**Gate**: 90% of the top-50 sites render with no missing content (text-run and
character counts vs Chromium).

## Tier 3 — performance parity (months)

- [ ] Invalidation sets instead of subtree re-cascade (this is where Chromium's
      245 ms vs our ~430 ms actually lives).
- [ ] Style sharing with exact-tuple verification (measured ceiling 2.9× here).
- [ ] Typed values end-to-end, removing string churn from layout/paint.
- [ ] Optional GPU raster via the vendored Skity backend (currently slower on
      software pages; only a win once paint moves to a display list).

**Gate**: within 1.5× of Chromium on style, layout and paint across the corpus,
and lower cold-start time.

## What to do next, concretely

1. Build the fidelity corpus + scoring gate (a week; everything else needs it).
2. Tier 0 items in the order above, one commit each, style-dump and PNG gates.
3. Then Tier 1 paint (display list + damage) — the largest user-visible win
   after fidelity.

Do not start Tier 3 before Tier 0/1: shaving 100 ms off a 70/100 render does not
make a browser.
