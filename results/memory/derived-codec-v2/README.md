# Derived Codec v2

Does the codec v2 objective set change the bytes written and stored for a real memory-image chain, does every restore stay exact, and what does each member cost in time?

## Instrument

The chains were captured from a Drupal, a Thunder and a gmux run. The chain images are not copied here (hundreds of megabytes). The checkpoint store and its objectives come from the library in `src/derived/` (`checkpoint.ts`, `codec.ts`). The owner replay reads a holder trace and is described by `scripts/research/derived-owner.ts`. The chain driver (`chains.ts`), the displaced-match harnesses and the timing scripts (the codec timing script and the `dm` timing and size scripts) ran from a working area outside this repository and are no longer on disk. The commands below describe the method. They were not rerun by this export.

Chain runs used a Linux x86-64 box under `ulimit -v 8388608`. Codec timings in the synthetic arm ran under Node 26.8.2 with the Wasm module.

Arms:

- `v1-fast-bytes`: the first chain set. Each chain ran the `v1`, `fast` and `bytes` objectives in one process, interleaved per chain. Restores were the last image and every fourth image from index 0, in both the memory arm and the SQL arm.
- `dm`: the second chain set, on the same chains. The `dm` member (frame id 37) is in the codec, and the arm ran `v1` and `bytes` paired.
- `synthetic`: page-level timings and sizes for each member, from the codec timing and the `dm` timing passes.

## Rows

`raw-v1-fast-bytes-drupal.jsonl` and `raw-v1-fast-bytes-thunder.jsonl` hold one row per image and arm. `summary.json` is the per-family summary of the first set. `raw-v1-fast-bytes-owner.json` is the holder replay trace header and results. `raw-dm-drupal.jsonl` and `raw-dm-thunder.jsonl` hold the second set. `raw-synthetic-members.json` holds the codec member timings, `raw-synthetic-dm-members.json` and `raw-synthetic-dm-k.json` hold the `dm` timings and the residual-size sweep, and `raw-synthetic-dm-native.jsonl` holds the native index costs.

The trace `run` field and the format name were changed in the copy. The owner file's run directory is now `<run-dir>`, and its format tag, which carried a working-area label, is now `folio-trace/1`. Nothing else in the file was changed.

## Reproduce

Not rerun by this export.

```sh
node scripts/research/derived-owner.ts # holder replay, arguments not recorded in the run log
node scripts/research/evidence.ts      # verifies the manifest in this directory
```

## Results

Chains: written and stored are the store's `bytesWritten` (memory arm) and the sum of `derived_rows` blobs (SQL arm). MiB is bytes divided by 1,048,576.

| family  | objective | written MiB | stored MiB | commit median ms | restores exact |
| ------- | --------- | ----------- | ---------- | ---------------- | -------------- |
| drupal  | v1        | 225.80      | 72.39      | 303.6            | 21/21          |
| drupal  | fast      | 221.41      | 71.16      | 298.0            | 21/21          |
| drupal  | bytes     | 212.87      | 71.74      | 2,760.1          | 21/21          |
| thunder | v1        | 187.95      | 40.87      | 734.7            | 8/8            |
| thunder | fast      | 185.51      | 40.58      | 748.0            | 8/8            |
| thunder | bytes     | 178.82      | 40.31      | 8,144.6          | 8/8            |

Images per family: drupal 59 over 5 chains, thunder 25 over 2 chains. Commit and restore times are medians over chains of per-chain medians.

Against v1, the bytes objective writes 5 to 6 percent less and stores about 1 percent less. The fast objective writes 1 to 2 percent less and stores 1 to 2 percent less. The bytes commit took 9 to 11 times the v1 commit.

The second set repeats the v1 and bytes rows with the `dm` member present. Written and stored bytes move by less than 0.01 percent against the earlier bytes rows (for example 212.8584 MiB against 212.8663 MiB on drupal). The `dm` frames are 0.48 percent of drupal frame bytes and 0.31 percent of thunder frame bytes under the bytes objective.

Exactness: 174 of 174 restores in the first set and 116 of 116 in the second set matched the byte count and SHA-256 of the checkpointed image.

Member mix under bytes, drupal: the zref member is the largest by bytes. Most changed blocks still end as whole-block zstd (about 131 MB of 230 MB of block bytes). Frame blocks carry a minority of the bytes. The fast default never picks wr, shuffle or zref.

Holder replay (`dfs` trace, 4 KiB chunks, `derived-best`, fast objective):

| budget | resident MiB | stored MiB | added p50 ms | added p90 ms | faults p50 | replay s |
| ------ | ------------ | ---------- | ------------ | ------------ | ---------- | -------- |
| 6.25%  | 8.297        | 36.02      | 708.2        | 4,380.8      | 39,966     | 29.3     |
| 3.125% | 4.148        | 36.02      | 1,392.0      | 6,608.1      | 74,213     | 44.3     |

Stored bytes match the earlier pre-v2 run to two decimals. The owner replay has no objective option, so this arm ran once with the holder default.

Synthetic codec timings, per 4 KiB page under Node 26.8.2:

- Decode p99, the v1 and v2 members: zero 1.50 µs, const 5.33 µs, temporal 11.54 µs, zstd 14.13 µs, xr 4.12 µs, shuffle 9.83 µs, zref 2.17 µs. The wr member reached 66.13 µs at width 1 under the bytes objective, over the 20 µs limit.
- Encode p50 per page: bytes 729 µs, fast 30 µs, v1 25 µs.
- The dm member decodes at p99 3.71 µs on corpus and planted frames. Its encode adds 2.9 percent to the mean bytes encode time on the 3,100 timing pages and 4.4 percent on 400 planted pages. The wasm memory grew by one static 64 KiB index arena, which does not grow with use.

## Controls

- Gate coverage for the codec: native `test_codec2` 29,728 checks with 0 failures, the same file under ASan and UBSan with no output, a 60 s fuzz run of 8.8 million executions with 0 crashes, the full TypeScript unit gate 1,900 of 1,900 tests, and typecheck and prettier passing. These gates ran in the working tree before the export, not in this export.
- Byte totals depend only on the codec output for the same images, so they compare across runs. Commit and restore times do not, and each objective ran once per chain, so there is no spread.

## Scope

Two chain families and one holder trace. The gmux family is not in the chain results: one `createPageCodec()` reserves about 6.3 GB of address space, which left too little room for two 256 MiB gmux memories under the 8 GiB limit. The gmux images are 267,911,168 bytes each (4,088 pages). Raising the limit or fixing the reservation is outside this study.

The holder row of the first set may not exercise codec v2. The owner replay has no objective option, and the run did not confirm which members it wrote.

The `dmSkipped` counter read 0 on all 28 arm rows. The counter is cumulative per codec instance, and the run did not confirm that it increments on the encoder path. A zero does not prove that no skips happened.

The `bytes` objective is opt-in. Its commit cost (2.8 seconds on drupal and 8.1 seconds on thunder, medians per commit) buys 1 to 6 percent less written data. The `dm` member changes totals by 0.005 percent on these chains. Whether either earns a place as a default is a decision these rows do not make.

The synthetic timings are single runs with no spread. The `wr` member at width 1 exceeds the decode limit under the bytes objective. The encoder refuses XR above 512 exceptions, so pages with more exceptions fall back to v1 frames, and the compression on the default path was not re-measured after that cap.
