# Phase 2: declaration compilation (done), and what it actually bought

Status: **done**. Shorthands are expanded once per rule into a per-slot arena in
the cached `CascadeSetup`; `expand_declaration` at apply time now only runs for
declarations whose value contained `var()` (they must be split *after*
substitution). Measured on getbootstrap:

```
expand  5.6-8.8 ms -> 0.9-1.2 ms
apply   61-93 ms   -> 18-21 ms
cascade 570 ms     -> 423-490 ms   (time: cascade line)
```

Two bugs the arena exposed, both real and now fixed:

- **Expansion is recursive.** `border` expands to `border-width`, which is
  itself a shorthand for the four side widths. One pass left a shorthand name in
  the style map and the side widths at their UA default.
- **A shared scratch buffer in the recursion corrupted names** (`border-bottom-widt`).
  Each level needs its own vector.
- **var()-carrying shorthands must expand at apply time** (`padding-inline:
  calc(var(--gutter) * .5)`); testing the *resolved* value for `var(` missed
  them, so logical padding/margin silently dropped to 0.

Computed styles are byte-identical to the pre-arena build (style dump diff is
only the rotating Carbon ad images), fidelity 70.0, ctest 7/7.

---

# Original verdict (superseded): declaration compilation is ~1.5% of the cascade

Measured with the new `expand` bucket in `NW_DEBUG_CASCADE_STATS` (391–393
elements, getbootstrap.com, two runs):

```
apply 92.2ms (expand 5.6ms)
apply 109.5ms (expand 8.8ms)
```

Phase 2 as specified — pre-expand shorthands once per rule, intern property
names, compile immutable declaration records — removes at most the `expand`
figure: **5.6–8.8 ms of a ~570 ms cascade (≈1.5%)**, before the cost of the
arena, the slot lookup and the extra setup memory.

The same run puts the actual levers in order:

| bucket | ms | share |
|---|---|---|
| custom-property pass | 231–275 | ~40% |
| matching | 207–275 | ~40% |
| apply (all declarations) | 92–110 | ~17% |
| sort | 11–12 | ~2% |
| collect candidates | 22–35 | ~5% |
| setup | 14 | ~2% |

Composition (unchanged): 270k matched declarations, 260k of them `--*`,
25.7k regular longhands, 179k custom entries materialised.

## Update: first re-priced step landed

Custom-property resolution now skips values with no `var()` (the old loop ran
every declared custom through `resolve_vars`, which copies the string even when
it returns it unchanged). `resolve_vars` calls on getbootstrap: **188k → 128k
(-32%)**; every computed style is byte-identical (style-hash diff is only the
rotating Carbon ad images).

Wall-clock could not be attributed on this host: another process (ipfs daemon,
~15% CPU, 25% memory) pushed load average to ~2 and the same document cascade
measured 230–700 ms across runs. Do not claim a speed-up from this step until a
quiet interleaved min-of-5 run; the call-count reduction is the evidence.

## Decision

Do **not** ship Phase 2 as a standalone refactor: a 1.5% win does not justify
rewriting the candidate/declaration path and re-validating byte-identical
output across the fixture suite.

Fold its useful half into the phase that actually targets volume:

1. **Compile declarations once per rule, but for `--*` first.** Custom
   properties are 96% of the declarations; pre-expanding *regular* properties is
   the small half. Store custom declarations as `(PropId, raw_value, priority
   key)` at setup time and keep only the winner per property per element
   (260k → 179k entries), preserving the final `custom_props` map exactly.
2. **Memoise `var()` resolution per element** by raw value string — Bootstrap
   repeats the same token expressions hundreds of times per element.
3. **Then** the regular declaration arena + winner map (the original Phase 5),
   which also absorbs the 5–9 ms expansion cost as a side effect.

Instrumentation (`expand`) stays: it is cheap, env-gated, and it is the number
that decides whether this file's advice still holds after the custom-property
work lands.
