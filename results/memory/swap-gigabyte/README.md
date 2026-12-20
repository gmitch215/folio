# Swap Gigabyte

What does transparent swap cost at logical heaps of 1, 2 and 4 GiB behind a 64 or 96 MiB window, and is the output equal to an untranslated run?

## Instrument

`scripts/research/swap-gigabyte.ts` (Node 26.10.0, V8 14.6, one Ryzen 9 9900X, 30 GiB). Each cell is one child process. Two programs:

- `synthetic`: a generated module that fills the heap with `memory.fill`, stamps 64 bytes in every 4 KiB, copies the lower half onto the upper half with `memory.copy`, does 16,384 random read-modify-writes and sweeps one word per 4 KiB. The heap starts at 1 MiB. At 4096 it ends at 0xFFFF0000, one page below 4 GiB.
- `corpus`: `build/fixture.wasm` from `tests/c/fixture.c`, the program the worker pool tests use, built for a shared memory. `dependent_program` then `program` run over every word of the heap. The run is checked at 4,096 sampled words against a closed form.

Arms: `native` is the untranslated module on a plain memory, `resident` is the translated module with a frame for every page, `swap` is the translated module with 64 or 96 MiB of 64 KiB frames, a write table and the call shape. Stores: `pool` is `swapPoolStore({ mode: 'derived' })`. `tiered` is `swapTieredStore` with a 16 MiB pool over `sqlSpill` on a node:sqlite file with journaling off. The corpus swap arm runs the module as built, whose shared memory is declared with a 512 MiB maximum, on a pager with `pinned: false` and one agent. Native and resident corpus arms use the same module with only the declared maximum raised. Every cell ran three times. Wall is the sum of the phases and leaves out the verification reads and the setup.

Every cell, every arm and every repeat produced the output of the native run (`equalToNative` is true in all 34 groups of `summary.json`). The box was shared: the one-minute load average at cell start was 3.2 to 9.5, and the spread columns show it.

## Reproduce

```sh
FOLIO_SPILL_DIR=/tmp/folio-swap-gigabyte node scripts/research/swap-gigabyte.ts sweep results/memory/swap-gigabyte 4096,2048,1024:64,96:3
node scripts/research/export.ts --manifest results/memory/swap-gigabyte
node scripts/research/evidence.ts
```

A rerun skips the cells already in `raw-cells.jsonl`. The resident arm is left out at 4096, which does not fit a 32-bit memory.

## Synthetic

| Heap MiB | Arm | Frames MiB | Store | Wall s (min to max) | Native x | Resident x | Hard | Zero | Writebacks | Rows written | Resident MiB | Peak RSS MiB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 4096 | native |  |  | 0.8 (0.8 to 0.9) | 1.0 |  |  |  |  |  |  | 4,304 |
| 4096 | swap | 64 | pool | 19 (19 to 20) | 24.0 |  | 212,147 | 65,519 | 179,404 |  | 156 | 524 |
| 4096 | swap | 64 | tiered | 7.5 (7.4 to 7.5) | 9.3 |  | 212,147 | 65,519 | 179,404 | 154,256 | 81 | 458 |
| 4096 | swap | 96 | pool | 19 (19 to 19) | 23.9 |  | 211,760 | 65,519 | 179,042 |  | 188 | 556 |
| 4096 | swap | 96 | tiered | 7.7 (7.7 to 7.7) | 9.5 |  | 211,760 | 65,519 | 179,042 | 153,716 | 113 | 490 |
| 2048 | native |  |  | 0.4 (0.4 to 0.4) | 1.0 |  |  |  |  |  |  | 2,257 |
| 2048 | resident |  |  | 0.4 (0.4 to 0.4) | 1.1 |  |  | 32,752 |  |  |  | 2,281 |
| 2048 | swap | 64 | pool | 11 (10 to 11) | 26.1 | 24.5 | 113,598 | 32,752 | 97,253 |  | 111 | 468 |
| 2048 | swap | 64 | tiered | 3.8 (3.6 to 3.9) | 9.0 | 8.5 | 113,598 | 32,752 | 97,253 | 68,973 | 81 | 441 |
| 2048 | swap | 96 | pool | 11 (11 to 11) | 26.2 | 24.6 | 113,047 | 32,752 | 96,739 |  | 143 | 500 |
| 2048 | swap | 96 | tiered | 3.9 (3.8 to 4.0) | 9.4 | 8.8 | 113,047 | 32,752 | 96,739 | 68,420 | 113 | 466 |
| 1024 | native |  |  | 0.2 (0.2 to 0.2) | 1.0 |  |  |  |  |  |  | 1,231 |
| 1024 | resident |  |  | 0.2 (0.2 to 0.2) | 1.1 |  |  | 16,368 |  |  |  | 1,255 |
| 1024 | swap | 64 | pool | 6.0 (6.0 to 6.0) | 28.2 | 26.8 | 63,911 | 16,368 | 55,789 |  | 88 | 407 |
| 1024 | swap | 64 | tiered | 1.2 (1.2 to 1.5) | 5.6 | 5.4 | 63,911 | 16,368 | 55,789 | 7,278 | 81 | 412 |
| 1024 | swap | 96 | pool | 5.9 (5.9 to 5.9) | 27.8 | 26.4 | 63,114 | 16,368 | 55,059 |  | 120 | 439 |
| 1024 | swap | 96 | tiered | 1.2 (1.2 to 1.2) | 5.5 | 5.3 | 63,114 | 16,368 | 55,059 | 7,225 | 113 | 447 |

## Corpus

| Heap MiB | Arm | Frames MiB | Store | Wall s (min to max) | Native x | Resident x | Hard | Zero | Writebacks | Rows written | Resident MiB | Peak RSS MiB |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 4096 | native |  |  | 3.1 (3.1 to 3.1) | 1.0 |  |  |  |  |  |  | 4,306 |
| 4096 | swap | 64 | pool | 73 (73 to 76) | 23.7 |  | 69,615 | 65,519 | 131,038 |  | 2,959 | 3,743 |
| 4096 | swap | 64 | tiered | 42 (34 to 47) | 13.5 |  | 69,615 | 65,519 | 131,038 | 131,038 | 81 | 341 |
| 4096 | swap | 96 | pool | 74 (74 to 78) | 23.9 |  | 69,615 | 65,519 | 131,038 |  | 2,991 | 3,768 |
| 4096 | swap | 96 | tiered | 35 (29 to 54) | 11.3 |  | 69,615 | 65,519 | 131,038 | 131,038 | 113 | 376 |
| 2048 | native |  |  | 1.6 (1.5 to 3.2) | 1.0 |  |  |  |  |  |  | 2,260 |
| 2048 | resident |  |  | 3.4 (3.4 to 3.5) | 2.2 |  |  | 32,752 |  |  |  | 2,283 |
| 2048 | swap | 64 | pool | 36 (36 to 38) | 23.1 | 10.6 | 36,848 | 32,752 | 65,504 |  | 1,512 | 2,073 |
| 2048 | swap | 64 | tiered | 12 (12 to 12) | 7.6 | 3.5 | 36,848 | 32,752 | 65,504 | 65,504 | 81 | 342 |
| 2048 | swap | 96 | pool | 36 (36 to 36) | 23.0 | 10.5 | 36,848 | 32,752 | 65,504 |  | 1,544 | 2,097 |
| 2048 | swap | 96 | tiered | 13 (12 to 13) | 8.4 | 3.8 | 36,848 | 32,752 | 65,504 | 65,504 | 113 | 369 |
| 1024 | native |  |  | 0.8 (0.8 to 0.8) | 1.0 |  |  |  |  |  |  | 1,237 |
| 1024 | resident |  |  | 1.7 (1.7 to 1.7) | 2.2 |  |  | 16,368 |  |  |  | 1,254 |
| 1024 | swap | 64 | pool | 18 (18 to 18) | 23.0 | 10.3 | 20,464 | 16,368 | 32,736 |  | 788 | 1,174 |
| 1024 | swap | 64 | tiered | 6.0 (6.0 to 6.2) | 7.7 | 3.5 | 20,464 | 16,368 | 32,736 | 32,736 | 81 | 334 |
| 1024 | swap | 96 | pool | 17 (17 to 18) | 22.6 | 10.1 | 20,464 | 16,368 | 32,736 |  | 820 | 1,208 |
| 1024 | swap | 96 | tiered | 6.0 (6.0 to 6.0) | 7.7 | 3.4 | 20,464 | 16,368 | 32,736 | 32,736 | 113 | 363 |

"Native x" is the median wall over the native median at the same heap. "Resident x" is the median over the all-resident translated median. Hard is a fill from the store, zero a fill with zeros, rows written the spill inserts. Resident MiB is the library count with the store included. Peak RSS is the process maximum.

## Reading

- The synthetic swap arm costs 24 to 28 times native with the pool store and 5.5 to 9.5 times with the tiered store, at every heap size. The pool's derived codec is the difference: the tiered store encodes with zstd level 1.
- The corpus kernel's data does not compress. At 4 GiB the pool store holds 2,893 MiB and the library count is 2,959 MiB, so the pool is a capacity tier only where pages compress. The tiered store keeps 16 MiB in the isolate and writes 131,038 rows to reach the same answer in about half the time.
- The window size, 64 or 96 MiB, did not change faults or wall beyond the spread: the programs touch pages in a sweep or at random, and neither pattern reuses a window this small.
- Native memory at 4 GiB took 4.3 GiB of resident set. The swap arms stayed under 560 MiB with the tiered store and the synthetic data.

## Limits

One machine, shared with other work. Data that compresses (synthetic) and data that does not (corpus) are the only two shapes. The corpus program ran on one agent. Shared-memory agents use a pinned pager, which cannot overcommit, so no multi-agent cell exists at these sizes.
