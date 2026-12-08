# Derived Memory

## Question

How much of a Wasm program's linear memory can be stored as something smaller that rebuilds it exactly, and what does reading it back cost? The study has two halves. An engine priced pages offline across a wide corpus. A library then implemented the parts that survived and measured them on the same chains, in local workerd and on the platform.

The module page is [Derived](../modules/derived.md) and the full record is in the [Technical Report](../../TECHNICAL_REPORT.md#derived-memory).

## Instruments

| instrument            | what it reads                                                                                                  | where                                                                    |
| --------------------- | -------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------ |
| derived-memory engine | 96,184 fetched artifacts, 56,852 binaries, 78,916 priced snapshots (4,054.6 GiB raw), every page round-tripped | `experiments/derived-engine`, published at `folio-derived.gmitch215.dev` |
| fidelity replay       | the library's frames against the engine's native codec on 1,746,495 pages                                      | `results/memory/derived-codec`                                           |
| checkpoint chains     | the stores on 32 imported chains of Drupal, Thunder, varbase and gmux memory                                   | `results/memory/derived-checkpoints`                                     |
| owner replay          | real PHP request traces through `ElasticRegion` over three holders                                             | `results/memory/derived-owner`                                           |
| metered extent run    | the platform meter on a restore at the smaller size                                                            | `results/memory/derived-extent`                                          |
| soak                  | 100,000 commits for leaks and growth                                                                           | `results/memory/derived-soak`                                            |
| paged interpreter     | the translated PHP interpreter in Node through the pager over three stores                                     | `results/memory/derived-pager`                                           |

Offline figures and implementation figures stay apart. A ratio is raw bytes over coded bytes unless a row says share.

## Design

The engine prices each 4 KiB page against a ladder (raw, zstd level 1, exact tiers, predictors, an oracle that takes the cheapest exact form) and ran for 85.5 hours on one machine. The library keeps what held up. A page is coded as the smallest of zero, constant, the module image's page, the previous version's page, a 32-bit or 64-bit word delta, zstd level 1 and raw. A 64 KiB Wasm page is a block of sixteen of those, or one zstd frame, or the page XORed with its parent and compressed. A checkpoint store writes each changed page as a delta against its previous version, rewrites a group as a keyframe after eight deltas or when the deltas outweigh the keyframe, and so bounds what a restore reads and what the store holds. The library omits what the engine's measurements closed: a learned selector, object-aware coding, artifact references and a live direct-read tier.

## The Claims

| claim                                                                        | evidence                                                                                                         | verdict                                 |
| ---------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------- | --------------------------------------- |
| the library's frames equal the engine's native sizes and round-trip          | 1,746,495 pages, 0 mismatches of any kind                                                                        | met (F1)                                |
| the decoder is under 80 KB and decodes within 6 us median and 20 us p99      | 71,423 B; 1.21 us and 5.7 us; encode median 14.3 us                                                              | met (F2, F3)                            |
| a derived checkpoint store writes and holds fewer bytes than the plain store | written 6.87x byte-weighted, 8.03x median; stored 4.76x and 4.57x                                                | measured, no target (F4)                |
| a restore into the smaller memory lowers the platform meter                  | 46.1 MB lower on a 74.4 MB baseline, 90.8% of the planned reduction                                              | met at the restore point (D19, partial) |
| a derived holder keeps a PHP heap in less memory                             | 133 MiB held in 28.6 to 29.2 MiB; 3x total expansion at about 6% resident, about 11 extra requests at the median | capacity measured, time a cost (D4, D9) |
| the store does not leak over 100,000 commits                                 | RSS 177 to 195 MiB, rows 8 to 32, pool constant, final restore exact                                             | met                                     |

## Results

### What the Offline Run Found

Expansions are raw bytes over coded bytes.

| population                              | zstd-1 per page | oracle, standalone | oracle, incremental |
| --------------------------------------- | --------------- | ------------------ | ------------------- |
| corpus runs, Q3 and above (28 families) | 3.42x           | 74.5x              | 151.1x              |
| checked workloads, Q4 (48 families)     | 4.06x           | 5.18x              | 14.79x              |

Page-hash checkpoints reach 29.8x and derived checkpoints 419.5x over 19,335 snapshots in 3,269 chains. The oracle is an upper bound that no selector reaches: a learned selector costs 2.52x it, and a fixed six-predictor catalog is within 0.24% of its bytes. Only 8.4% of reads land on pages readable without decoding, so a live direct tier did not pay. On PHP heaps whole-image zstd-19 with long-distance matching reaches 6x to 10x, against 3.2x to 4.5x for zstd-1 per page, and typed-object coding (1.095 of that baseline) and references to shipped artifacts (0.99 to 1.06) did not beat it. [Derived Memory in the report](../../TECHNICAL_REPORT.md#derived-memory) has every row.

### Fidelity and Cost

The replay over 1,746,495 pages (zstd 724,386, zero 509,622, temporal 401,956, raw 50,853, w32 37,313, module 12,021, w64 6,349, constant 3,995) found no size difference, no non-minimal pick and no round-trip failure through the codec or the decoder. The library's frames total 1,954,244,638 bytes, equal to the native minimum. On the final modules a page decodes in 1.21 us at the median and 5.7 us at the 99th percentile, and encodes in 14.3 us at the median. Per member, w64 decodes in 2.95 us and zstd in 5.16 us. A first fast-path build failed the p99 limit at 20.56 us because w64 escape codes read bit by bit.

### Checkpoint Chains

Over 32 imported chains of Drupal, Thunder, varbase and gmux memory (49 segments), the final store configuration writes 6.87 times fewer bytes than the plain page store byte-weighted and 8.03 times at the chain median, and holds 4.76 and 4.57 times fewer at the end of a chain. Every one of 2,232 restores in the last run is exact.

| configuration                                     | stored vs plain, byte-weighted | stored, chain median | written vs plain, byte-weighted |
| ------------------------------------------------- | ------------------------------ | -------------------- | ------------------------------- |
| first design, per-page frames and `maxChain` only | 2.18                           | 3.05                 | 5.97                            |
| plus whole-block zstd and the bloat rule at 1     | 4.47                           | 4.46                 | 7.16                            |
| final: bloat 0.25, XOR block                      | 4.76                           | 4.57                 | 6.87                            |

By family the final stored ratios are 4.7 on the Drupal and Thunder chains, 3.3 on varbase and 79.5 on gmux. The whole-block zstd form cut written and stored bytes by about 26% on its own, and the bloat rule cut stored bytes by about 33% at 13% more written bytes. The match predictor would have covered at most 1.46% of the derived stream, so it stayed out. Commit takes a median 488 ms because it encodes every changed page, and eight varbase segments take over a second; restore takes at most 205 ms and did not grow from zero to sixteen delta rows. On a booted gmux machine the second and third checkpoints are 40,660 and 35,411 bytes against 375,754 and 355,779 for packed pages deflated, and the first is 15% larger.

### Holders Under a Request Trace

On the `dfs` trace, a 133 MiB PHP heap over 14 requests, 64 KiB chunks:

| holder                                | stored   | added per request at 12.5% frames | at 25%   | at 50% |
| ------------------------------------- | -------- | --------------------------------- | -------- | ------ |
| raw (native)                          | 127 MiB  | 0                                 | 0        | 0      |
| per-page derived frames               | 36.0 MiB | 8,923 ms                          | 2,398 ms | 45 ms  |
| zstd block per 64 KiB                 | 29.2 MiB | 3,013 ms                          | 756 ms   | 11 ms  |
| derived-zstd (library `zstd` mode)    | 29.2 MiB | 3,747 ms                          | 990 ms   | 15 ms  |
| derived-best (library `derived` mode) | 28.6 MiB | 9,455 ms                          | 2,715 ms | 50 ms  |

Medians, against a plain request of about 363 ms. Faults, evictions and write-backs are identical across holders at each budget, so the holders differ only in encoding. Per-page derived frames stored more than a plain zstd block on `dfs`, `dfm` and `dfl`, which is why the library's holder defaults to the block form. The smallest holder, derived-best, is 2% below block paging at about three times its time. Half the heap resident costs 3% to 4% of a request at the median and 144% to 197% at the 90th percentile; a quarter resident costs 2.1 to 2.7 requests.

### Restoring Into a Smaller Memory

`planExtent` on a Drupal boundary returned 249 pages for a 1,024-page memory, the same target and four mstate words as the engine's recipe, and the platform meter read 74,413,391 bytes for the full memory and 28,276,048 bytes for the smaller one, identical in three rounds: a difference of 44.0 MiB, 90.8% of the 48.4 MiB planned. Drupflare's local harness restored 51 boundaries at the smaller size with its own plan and matched an unrestored control on responses and database state. A second pass used `planExtent` and `applyExtent` on 16 boundaries of Drupal and Thunder: the target page count equals the harness's own rule on 65 of 65 shrinking restores, every patched word matches, `applyExtent`'s image is byte-equal to the harness's, and all seven plan checks held. Bodies, status sequences, rows written and thrown exceptions equal the control. Host I/O equals the control at statement level on 284 of 320 window pairs; of the 36 that differ, about 22 are alarm work landing in another window, four are session-collection deletes, two read one more file, and two have no cause found, and the control differs from itself on 3 of 80 pairs. The extra rows a Thunder write chain once showed are alarm timing: with the alarm in the same window in both arms, the restored run writes the control's 983 rows exactly. These figures were reported by the Drupflare session from its own harness, and the raw records are not in this repository. Light requests keep the saving; admin and write chains grow back to the control's size. Heavy boundaries save 1.2 to 2.8 MiB because only the top chunk returns.

### A Paged Interpreter

The translated PHP interpreter runs a heap far larger than its frames with evicted pages held as derived blocks. In Node, a program whose heap reached 237.7 MiB ran in 21.8 MiB of physical memory (256 frames) and returned the all-resident checksum in all 42 matrix runs, also at 333.8 MiB. The evicted pages took 224.9 MiB raw, 32.9 MiB derived, and 2.0 or 8.0 MiB in memory with a 2 or 8 MiB pool spilling to SQLite. Against 4.24 s native the inline shape took 5.12 s all-resident, 5.48 s over the derived store and 6.31 s over the tiered store; the call shape, a module 4.4 MB larger than the shipped one, took 6.58, 6.65 and 7.25 s. On a Thunder cache flush (85.9 MiB of heap) in Drupflare's local workerd, 512 frames over the derived store matched the native control on status, body hash and database digest in 12.0 to 12.5 s against 2.9 to 3.2 s. The 37.8 MiB of physical memory counts the frames and their page tables. It leaves out the 22.4 MiB derived store, which is isolate memory the residency estimate does not see, so 37.8 MiB overstates the saving against 91.0 MiB native. With the store counted, the net resident saving was 4, 17 and 25 MiB at 768, 512 and 384 frames (consumer's measurement, local, stock Drupal, n=3). Cold admin, the export and the front page also completed over raw, derived and tiered stores in both module shapes. Status, body hash and database digest match the native reference everywhere except the flush at 768 frames and above, which shows one or two extra state rows. Drupal writes those rows back in a post-flush fill that runs 5 s after the flush, and the slower elastic runs finish it before the digest is read, so the digest compared unequal work. Read as Node RSS with eager compilation, the module costs 128 MiB shipped, 460 MiB inline and 248 MiB call-shaped; the platform meter is not measured. Study: `results/memory/derived-pager`.

## Reading

The offline ratios say what an oracle could reach. The implementation says what survives a catalog a runtime can run: zero, module, parent, word and zstd forms recover most of it on checkpoints, and a whole-block zstd form recovers the cross-page repeats that per-page frames cannot see. For a live tier the holder adds capacity at a time cost: 3x total expansion at about 6% of the heap resident, at about 11 extra requests at the median, and zstd blocks hold the bytes as well as any derived form on the PHP trace. A running guest reaches a holder only through a translated access path. That path now runs on the PHP interpreter, and what remains open is the platform meter, the module's compiled size and the time. The place derived memory pays today is state the host owns and rewrites in small changes, which is what a checkpoint is, and the smaller restore, which needs no codec at all.

## Closed and Open

| gate                         | result                                                                                                                                                                                                                                                           |
| ---------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| D1, D5                       | K=6 and derived checkpoints adopted and implemented; the checkpoint store holds 4.76x fewer bytes than the plain store and writes 6.87x fewer                                                                                                                    |
| D2, D3, D6, D7, D8, D12, D16 | not met; the mechanisms they name are closed                                                                                                                                                                                                                     |
| D4                           | 3x total expansion needs about 6% of the heap resident, at about 11 extra requests at the median; the median request clause of 1.25x holds with half resident (1.03x to 1.04x), where total memory is 1.3x smaller; request time is reported as a cost           |
| D9                           | zstd blocks hold the 133 MiB heap in 29.2 MiB and the smaller of blocks and per-page frames in 28.6 MiB; time is reported as a cost, lowest for blocks                                                                                                           |
| D11, D13                     | met                                                                                                                                                                                                                                                              |
| D14                          | split                                                                                                                                                                                                                                                            |
| D15                          | not met as registered (artifact references 0.99 to 1.06); the other-chain control puts same-site references at 0.66 for strings and 0.89 for whole allocations, which passes 0.90 pooled by 0.009 and fails on varbase                                           |
| D17                          | not run                                                                                                                                                                                                                                                          |
| D18                          | met on responses, database state, exceptions and request sequences through `planExtent` and `applyExtent`; host I/O equal at statement level on 284 of 320 window pairs, and the control differs from itself on 3 of 80                                          |
| D19                          | meter lower by 44.0 MiB at the restore point; after regrowth, a 50-drive platform run on stock Drupal recovers 24.7 MiB at the median on the front route and 1.2 to 6.8 MiB on admin routes, where a restore that regrew to 64 MiB reads the same as the control |
| D10, D20                     | D10 measured once on the platform for one Thunder install: only admin recovers 16 MiB at 1.25x of the wall time (22.1 MiB, or 12.8 MiB without the first control drive), and admin-modules and admin-config end at the same size in both arms. D20 is open       |

## See Also

- [Derived](../modules/derived.md) for the API and options
- [Limits](../limits.md#derived)
- [Technical Report](../../TECHNICAL_REPORT.md#derived-memory)
- [experiments/derived-engine](https://github.com/gmitch215/folio/tree/master/experiments/derived-engine)
