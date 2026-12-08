# Derived Displaced Bound

How many bytes could a displaced-match frame save on real chains, measured as an upper bound against a naive exception frame, and is that saving larger than what codec v1 already stores?

## Verdict

The bound is against a naive frame baseline. Codec v1 stores 34 to 38 percent of that baseline. The all-sources displaced bound leaves more bytes than v1 stores on the same pairs: about 171.6 MB on the Drupal pairs and 178.3 MB on the Thunder pairs, against v1's 120.8 MB and 125.3 MB. The bound is therefore not a saving over v1. The hybrid design (copy operations plus zstd residuals) is not measured here.

## Question and Units

A changed page can be coded as a naive exception frame, `4 + k + ceil(k/8)` bytes capped at 4096, where `k` is the number of changed bytes. A displaced match copies a block from another position in a parent, module or earlier child page. This study sums `max(0, xr - displaced cost)` over changed pages to get a gain. All figures are frame-level estimates in bytes, not stored bytes.

Two costings for the uncovered bytes were run:

- Literal: uncovered bytes cost against zero (the spec text).
- Parent-relative: uncovered bytes cost against the parent page at the same offset.

The literal costing gives no gain on a block that moves by 100 bytes (control case B below), because the 3,900 same-offset bytes cost a full page. A codec would code those bytes against the parent, so the parent-relative figure is the one to quote. Both are shown.

## Instrument

The matcher and bound are `match.ts` and `bound.ts`, with a self-test `selftest.ts`. Those files ran from the working area the runs used and are not in this repository. The commands below describe the method and were not rerun by this export.

Matcher caps: 16-byte windows, minimum match 32 bytes, at most 64 hits per window, 4 KiB pages. The cap binds on 5.4 percent of scanned windows for Drupal, 7.8 percent for Thunder and 2.4 percent for gmux. Caps were not widened.

Chains are the Drupal, Thunder and gmux checkpoint chains used by the codec v2 study. Each pair is a child image and its parent image. The first image of each chain has no parent and is not coded. The gmux parent is subsampled: one of every four nonzero parent pages is indexed, so the gmux parent-same and parent-other figures are understated.

Passes and their raw rows:

- All sources: one scan over the parent and module images, costed both ways. `raw-bound-all-sources.jsonl`, 105 pairs.
- By source kind: sources split into parent-same, parent-other, module and child-earlier. `raw-bound-by-source-kind.jsonl`, 105 pairs.
- By distance: child-earlier matches split into same block, near (1 to 3 blocks back) and far (4 or more blocks back). `raw-bound-by-distance.jsonl`, 82 pairs (gmux 28, Drupal 31, Thunder 23).
- v1 stored bytes: codec v1 encoded the same changed pages. `raw-v1-stored-pairs.jsonl`, 54 rows, on Drupal and Thunder pairs only.

## Results, All Sources

Parent-relative costing. Gain is the sum of saved bytes. Baseline is the naive frame bytes.

| family  | pairs | changed pages | baseline frame bytes | gain bytes  | gain % |
| ------- | ----- | ------------- | -------------------- | ----------- | ------ |
| Drupal  | 54    | 169,440       | 371,799,162          | 164,001,651 | 44.11  |
| Thunder | 23    | 149,794       | 362,866,408          | 184,528,325 | 50.85  |
| gmux    | 28    | 14,888        | 15,618,128           | 10,235,329  | 65.53  |

Literal costing gives 49.19, 56.90 and 66.99 percent for the same three families.

Changed pages with any gain: 63.1 percent on Drupal and 69.3 percent on Thunder (distance pass subset, 31 and 23 pairs), and 35.6 percent on gmux.

## Results, Against v1 (Same Pairs)

The v1 pass covers 31 of 54 Drupal pairs (the chains front-cold and warm-repeat were not run) and all 23 Thunder pairs. The comparison below uses only those pairs.

| family             | naive baseline | all-sources gain | naive minus gain | v1 block bytes | v1 / naive |
| ------------------ | -------------- | ---------------- | ---------------- | -------------- | ---------- |
| Drupal (31 pairs)  | 317,053,628    | 145,479,242      | 171,574,386      | 120,784,994    | 38.10%     |
| Thunder (23 pairs) | 362,866,408    | 184,528,325      | 178,338,083      | 125,283,431    | 34.53%     |

The "naive minus gain" column is the bytes left after the all-sources gain. It is computed here from the rows above and is not a column in the source reports. The Drupal figure covers 31 pairs, not the 54 pairs in the full Drupal table. Both figures are larger than v1's stored block bytes, so the all-sources bound does not save bytes over v1.

The far-distance gain is not a saving over v1 either. Far gain divided by v1 bytes is 72.25 percent on Drupal and 90.20 percent on Thunder, but the numerator is in naive-frame units and the denominator is in v1 units. A ratio above 100 percent is possible. Turning the far gain into a saving needs a v1 encode of the far-copy frames, which this study does not run. v1 has a whole-block zstd candidate, so copies inside one 64 KiB block are already within its reach. Far copies are not.

## Source Kind

Parent-relative gain as a percent of baseline frame bytes:

| family  | parent-same | parent-other | module | child-earlier | all   | child-earlier plus module, share of all |
| ------- | ----------- | ------------ | ------ | ------------- | ----- | --------------------------------------- |
| Drupal  | 3.35        | 35.28        | 2.92   | 31.29         | 44.11 | 70.9 percent                            |
| Thunder | 7.42        | 40.70        | 3.55   | 35.10         | 50.85 | 69.0 percent                            |
| gmux    | 0.09        | 51.78        | 0.00   | 65.38         | 65.53 | 99.8 percent                            |

Changed pages that need parent-other: 35.8 percent of Drupal pages and 48.0 percent of Thunder pages on the full data. Parent-other is large, so a deployable set without it gives about 70 percent of the all-sources gain on Drupal and Thunder, and nearly all of it on gmux.

## Distance Classes

Child-earlier sources split by distance, parent-relative costing, Drupal (31 pairs), Thunder (23 pairs) and gmux (28 pairs). Percentages are of baseline frame bytes unless marked.

| family  | all    | same block | near   | far    | allNoFar | needs far      |
| ------- | ------ | ---------- | ------ | ------ | -------- | -------------- |
| gmux    | 65.53% | 7.97%      | 3.73%  | 64.39% | 53.18%   | 17.4% of pages |
| Drupal  | 45.88% | 13.57%     | 17.00% | 27.52% | 43.80%   | 37.7% of pages |
| Thunder | 50.85% | 18.91%     | 21.24% | 31.14% | 48.74%   | 40.3% of pages |

Far copies (4 or more blocks back) supply 27.5 percent of the Drupal baseline, 31.1 percent of the Thunder baseline and 64.4 percent of the gmux baseline. Far copies are the part v1 cannot reach with its whole-block candidate.

## Controls

The distance pass control arm has three rows that gate the bound:

| control                                         | required                                                         | result                                |
| ----------------------------------------------- | ---------------------------------------------------------------- | ------------------------------------- |
| Selftest with planted same, near and far copies | each copy gains under its own class only                         | `SELFTEST PASS`                       |
| Selftest mutant, class filter ignored           | class checks must fail                                           | all three checks FAIL, as required    |
| gmux full family, `all`                         | 10,235,329 bytes gain; 14,888 changed pages; baseline 15,618,128 | 10,235,329; 14,888; 15,618,128. Exact |

The distance pass has further control rows: windows at cap, the 82 per-pair comparisons against the source-kind pass, the v1 changed-page counts and a Drupal pair check. All of them matched exactly.

The planted selftest of the all-sources pass gave the same checks. Case A (rotate by 1000) gains 4078 bytes under both costings. Case B (64-byte block moved by 100) gains 170 bytes parent-relative and 0 literal. Case C (unchanged page) gains 0. Case D (block copied from an earlier child page) gains 105 parent-relative and 0 literal. Case E (zero-extended parent) and case F (parent longer than child) pass.

The source-kind pass selftest passed its six source cases (parent-same, parent-other, module, child-earlier, shrink and shared block) and the unchanged and zero-extend cases. Its Drupal pair admin-seq 0000 to 0001 gave 3,199,868 bytes under `all`, matching the all-sources pass.

Spread: each family ran once. The controls are exact, so no spread applies.

## Corrections

The all-sources report said the parent tail (the part of a parent beyond a shrunken child) is a source, and gave the thunder-peaks 0015 to 0016 shrink pair as an example. The code does not do that. `bound.ts` indexes parent entries only for child pages, so the parent tail is never a source. The numbers in that report reflect the code. The shrink case of the selftest pins that behaviour (zero shrink matches), and this README uses the corrected wording.

The source-kind pass first gave a one-pair reading (3.0 percent of Drupal pages needing parent-other, and 99.3 percent of the all-four gain from child-earlier plus module). Both came from one pair. The full-family figures above replace that reading.

## Mismatches and Limits

- Gmux parent subsampling understates the gmux parent-same and parent-other gains.
- The 64-hit cap binds on 2.4 to 7.8 percent of windows. A larger cap would move the bound, and no run with a larger cap exists here.
- The naive frame baseline is the unit. The gains are frame-level estimates, not stored bytes.
- The 64-hit cap is applied per window across the allowed kinds, not per kind chain. A per-kind cap would change the all-sources figure. That variant was not run.
- Timing: the distance pass ran 3.8 to 5.0 times slower than the source-kind pass on Drupal and Thunder, and 1.4 to 1.5 times slower on gmux. The seven added configs account for the slowdown. The cause on Drupal and Thunder is not established.
- Peak memory in the distance pass: 1.13 GiB (Drupal tail pair) to 1.43 GiB (Thunder warm chain). Chains ran under a 16 GiB address-space limit.

## Reproduce

Not rerun by this export. The harnesses are not on disk in this repository.

```sh
node selftest.ts                      # planted control cases
node bound.ts run <family>            # one family, writes raw rows
node bound.ts summarize > tables.md   # tables from the raw rows
node scripts/research/evidence.ts     # verifies the manifest in this repository
```

`bound.ts` needs the prepared stage 2 manifest and chain segments, which are not part of this repository.
