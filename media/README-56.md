# Derived Owner

If a region kept its cold chunks derived and only the touched chunks resident, what would a real PHP request trace cost in bytes held and codec time, against keeping them raw and against plain block compression?

## Instrument

`scripts/research/derived-owner.ts` (Node 26.10, Linux) replays a page-access trace through `ElasticRegion` over three holders. `native` keeps raw chunks. `derived` is `derivedHolder` with the codec. `block` is a holder in the harness that compresses each chunk with zstd level 1 (`zlib.zstdCompressSync`), the block-compressed paging baseline. Later runs add `derived-zstd` (holder mode `zstd`, one zstd frame per 64 KiB) and `derived-best` (mode `derived`, the smaller of per-page frames and the zstd frame).

The traces come from Drupflare's local harness running its PHP build on the drupflare-site workload at three sizes: `dfs` (a 133 MiB heap, 14 requests, 6 boundaries), `dfm` (50 requests, 8 boundaries) and `dfl` (104 requests, 8 boundaries). Every mark of a request records the 4 KiB pages touched and written. The region starts from the first boundary image, loaded and flushed so every chunk begins cold. A touched page is read through the region; a written page takes the bytes it has in the next boundary image. After each window the harness compares the touched pages with the boundary image. Frame budgets are 6.25%, 12.5%, 25%, 50% and 100% of the heap, with 4 KiB and 64 KiB chunks.

## Rows

`raw.jsonl` has a `trace` row per run file, a `config` row per arm, chunk size and budget (stored bytes, resident bytes, faults, codec milliseconds per request, exactness, write-back counts), and a `plain` row per trace with the unmodified adapter's wall time per request. The `dfs` file is the first grid. `dfs-v2` repeats `derived` and `block` as a control (identical counts and bytes), then adds the two new arms. `dfm` and `dfl` ran `derived` in its per-page mode and `block` at 64 KiB, at 12.5% and 25% frames and at 50% on `dfm` and `dfl`.

## Reproduce

```sh
node scripts/research/derived-owner.ts RUN_DIRECTORY out.json
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

A run directory holds `trace.bin.gz`, the boundary images and the module, in the layout the harness reads.

## Scope

Added time is the codec time the region spent, divided by the plain adapter's mean time per request. The plain runs and every `dfm` and `dfl` run differ from the golden transcript at two body hashes (`content-read-back` and `list-0`), which is probably drift in the rig and was not diagnosed, so those means are indicative and a mean is not a median. The traces record guest accesses only. On `dfs` twelve pages that no guest write touched differ from the boundary image after window 3, so host writes during the database calls are probably missing from the written lists; no page the trace marks written ever differed. A replay with the real codec measures codec time, not a running guest, so none of this is request time on a platform.

## Findings

On `dfs` at 64 KiB chunks, `derived-best` stores 28.6 MiB, `derived-zstd` and `block` 29.2 MiB and per-page `derived` 36.0 MiB, against 127 MiB held raw. Block paging has the least codec time at every budget; `derived-zstd` costs about 1.2 times its time and `derived-best` about 3 times. At 12.5% frames `block` adds 3,013 ms per request at the median, 25% adds 756 ms and 50% adds 11 ms, against a plain 363 ms; per-page `derived` adds 8,923, 2,398 and 45 ms. At 50% frames `block` adds 3% of a plain request at the median and 144% at the 90th percentile, and `derived-zstd` 4% and 197%. Faults, evictions and write-backs are identical across arms at each budget, so the arms differ only in encoding.

On `dfm` and `dfl` block paging again stores less than per-page derived frames (59.3 against 79.7 MiB on `dfm`, 98.0 against 137.0 MiB on `dfl`) and costs about a quarter of the time at 25% frames. On `dfs` at 64 KiB chunks 96% of the write-backs at 12.5% frames, 93% at 25% and 49% at 50% write a chunk that was already written back in the same request, which a deferred write-back would merge.
