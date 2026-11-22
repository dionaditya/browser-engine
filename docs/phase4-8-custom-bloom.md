# Phase 8 (custom properties) + Phase 4 (matching): first slices

## Custom-property winner selection

`matched` is sorted ascending by priority, so the last write per name wins.
The pass now walks it backwards and `emplace`s: the first write is the winner,
overridden duplicates never allocate a map node. Roughly 31% of the 260k custom
declarations on getbootstrap are overridden; the rest still land in
`Node::custom_props`.

Computed styles are byte-identical (style dump diff 0 outside the rotating
Carbon ad images).

## Ancestor bloom for selector matching

Each complex selector gets a 64-bit FNV bloom of the tag/id/class tokens of its
guaranteed-ancestor parts — only when every combinator in the selector is
descendant/child. Any `+`, `~` or `:has` opts that selector out, so pruning can
never reject a real match; collisions only add work.

`walk()` carries the ancestor bloom down (parent bloom | own tag/id/classes) and
`cascade_element` rejects a selector before `match_parts` when required bits are
missing.

Measured on getbootstrap (395 elements, 152,817 candidate rule offers):

```
bloom pruned 57,218 candidates (37%)
```

Stage timings are host-noise-bound at the moment (ipfs daemon, load ~2): match
best 160.8 ms vs 153.9 ms before the bloom, so the wall-clock win is not yet
demonstrated. The pruning count is; re-measure on a quiet host before claiming
a speed-up.

## Gates

- style dump: 0 differences outside ads
- ctest 7/7
- deterministic samples render byte-identical

## Next

1. Bloom for attribute/`:has` parts, and the matched-rule cache (exact key).
2. Custom-property bucket: 260k declarations still become Candidates; a lighter
   custom record would remove them from the share of the shared sort.
3. Regular-property winner map (Phase 5) now that the arena exists.
