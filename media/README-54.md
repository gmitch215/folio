# Derived Codec

Does the library's page codec, compiled to Wasm from the engine's `codec.c`, give the same sizes as the engine's native codec and round-trip every page, and what does it cost per page?

## Instrument

Two harnesses, both on Node 26.10 on Linux (Ryzen 9 9900X).

`experiments/derived-engine/tools/f1ref.c`, compiled against the engine's objects, reads pages and writes one record each: the page, its index, whether a parent page and a module page apply, and the native `dm_codec_cost` of each member of the library's catalog with the minimum member. `scripts/research/derived-replay.ts` encodes every page with `createPageCodec()`, decodes the frame with both `createPageCodec` and `createPageDecoder`, and checks that the frame's size equals the native cost of the member it names, that the member is the native minimum among the members the context allows, and that the page round-trips. The context mirrors the library's call: the page index, a parent only when given, a module page only when given, `lag_c` 3, no liveness mask.

`scripts/research/derived-bench.ts` times a stratified sample (500 zero, 500 constant and 250 each of module, temporal, w32, w64, zstd and raw, 2,500 pages) pinned to one core, in V8's default tier, after three warm passes, as the median of seven calls per page. Medians and 99th percentiles are over pages.

## Pages

1,746,495 pages from three sources: the hard-page pool of the corpus runs (training and validation splits; the frozen test split was never read), every image of the imported Drupal, Thunder, varbase and gmux chains with each page against the same page of the previous image as its parent (WordPress chains excluded), and synthetic zero, constant, counter, text and random pages. The imported chains carry no module pages because no instantiate image was extracted for them, so the module member is exercised by the pool and the synthetic pages only. Corpus run snapshots outside the pool were not sampled.

## Rows

`raw.jsonl` has one `f1` row (the replay summary on the final modules, with per-group counts) and three `f3` rows: the first fast-path attempt that failed the decode limit, and two runs on the final modules about twenty minutes apart.

## Reproduce

```sh
node scripts/build/derived.ts --write
# build f1ref against the engine objects, list the images, then
node scripts/research/derived-replay.ts records.bin results.json
node scripts/research/derived-bench.ts records.bin bench.json
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

## Scope

One machine, the box shared with other work (load average about 7 during the final runs), and Node's default tier. The 1,000,000-page replay is the registered fidelity gate; the replay was repeated on three builds of the modules and passed on each. The round-trip comparison has no negative control; the size comparison does (50 deliberately altered records were flagged).

## Findings

The replay covers 1,746,495 pages with no mismatch of any kind: no size difference, no non-minimal pick, no round-trip failure through either the codec or the decoder, and no ties. The library's frames total 1,954,244,638 bytes, equal to the native minimum. Members chosen: zstd 724,386, zero 509,622, temporal 401,956, raw 50,853, w32 37,313, module 12,021, w64 6,349, const 3,995.

On the final modules the decode median is 1.21 us per page and the 99th percentile 5.69 us (5.72 us in the second run), against limits of 6 and 20. The encode median is 14.37 us (14.30 in the second run), against 30. Per member the decode medians are 0.13 to 0.14 us for zero and raw, 0.24 us for module, 0.16 us for temporal, 1.28 us for constant, 2.95 us for w64, 3.34 us for w32 and 5.16 us for zstd. The first fast-path build had a decode 99th percentile of 20.56 us, over the limit, because its w64 escape codes read bit by bit; the final modules read them in words. The decoder module uses 95,808 bytes of its persistent pool and 393,216 bytes of Wasm memory, and the codec module 1,490,592 bytes and 1,835,008 bytes.
