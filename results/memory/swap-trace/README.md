# Swap Trace

Does the offline touch trace of a guest predict the faults a real paged run takes, and what does recording the trace cost?

## Instrument

`scripts/research/swap-trace.ts` (Node 26.8.2, erasable TypeScript). It imports `translateModule`, `TouchRecorder`, `replayTrace`, `faultCurve`, `workingSet` and `Pager` from `src/derived/swap/`. The guest generator is copied from `tests/unit/derived/swap/trace.test.ts`. The guest is one loop of 2,000 accesses over a 24-page logical heap (pages 4 to 27), with a 40-page imported memory. Every fourth access writes a byte. Three address patterns:

- `sequential`: a 4,096-byte step, wrapping at the heap end.
- `strided`: a 5-page step, which cycles the whole heap.
- `random`: a seeded xorshift32 index.

The real arm translates the guest with `translateModule` (shape `call`) and runs it on a `Pager` with a fixed number of 64 KiB frames and an in-memory store. The replay arm translates the same guest with `trace: true`, records every access with `TouchRecorder`, and drives a fresh `Pager` through `replayTrace`. The replay store keeps nothing: reads fill zeros, writes are dropped, and each traced write adds one to the byte it names, so the pager sees a change and writes the page back.

The equality check compares every `PagerStats` counter. The `fillMs`, `evictMs` and `crcMs` fields are wall-clock time and are left out.

The slowdown arm runs the `random` guest for 2,000,000 accesses twice per round: once untranslated, once translated with `trace` and recording into a fresh `TouchRecorder`. Only `run(n)` is timed. Each round runs native first, then traced, with no warm-up round.

## Reproduce

```sh
node scripts/research/swap-trace.ts results/memory/swap-trace
node scripts/research/export.ts --manifest results/memory/swap-trace
node scripts/research/evidence.ts
bunx prettier --check results/memory/swap-trace/summary.json
```

The study writes `raw-fidelity.jsonl`, `raw-curves.jsonl`, `raw-slowdown.jsonl`, `summary.json`, `environment.json` and `run.log`. The manifest step writes `manifest.json` over the other six files. The unit spec is `tests/unit/scripts/research/swap-trace.test.ts`.

## Replay fidelity

Nine cells (three patterns, frames 4, 8 and 16, 2,000 accesses each) and one rewrite cell (sequential, 4 frames, a write that stores back the byte it read).

| Pattern | Frames | Hard | Soft | Evictions | Writebacks | Verdict |
| --- | --- | --- | --- | --- | --- | --- |
| sequential | 4 | 101 | 0 | 121 | 121 | equal |
| sequential | 8 | 101 | 0 | 117 | 117 | equal |
| sequential | 16 | 101 | 0 | 109 | 109 | equal |
| strided | 4 | 494 | 0 | 1996 | 499 | equal |
| strided | 8 | 494 | 0 | 1992 | 498 | equal |
| strided | 16 | 494 | 0 | 1984 | 496 | equal |
| random | 4 | 1577 | 134 | 1660 | 479 | equal |
| random | 8 | 1232 | 314 | 1296 | 453 | equal |
| random | 16 | 615 | 562 | 647 | 347 | equal |

The rows show the real arm's counters. The replay arm matches on every counter in each of these nine cells.

The rewrite cell (sequential, 4 frames) is not an equality cell:

| Arm | Hard | Zero | Evictions | Writebacks | Clean evictions |
| --- | --- | --- | --- | --- | --- |
| real | 0 | 125 | 121 | 0 | 121 |
| replay | 101 | 24 | 121 | 121 | 0 |

The fill total (125) and the evictions (121) match. The replay writes back every eviction and stores those pages, so a later fill of a stored page counts as hard where the real run counts it as zero. The replay gives an upper bound on writebacks, and the fill split and the clean-eviction count follow from that. Writebacks are exact in a trace-driven replay when the writes change the bytes they touch; this cell is the case where they do not.

## Fault curves

Each pattern replayed at 2, 4, 8, 16 and 24 frames from its 2,000-access trace. `thrash` is evictions divided by distinct pages (24 for every pattern). The 24-frame row is the control: the heap fits, so nothing faults.

| Pattern | Frames | Hard | Soft | Evictions | Writebacks | Thrash |
| --- | --- | --- | --- | --- | --- | --- |
| sequential | 2 | 101 | 0 | 123 | 123 | 5.13 |
| sequential | 4 | 101 | 0 | 121 | 121 | 5.04 |
| sequential | 8 | 101 | 0 | 117 | 117 | 4.88 |
| sequential | 16 | 101 | 0 | 109 | 109 | 4.54 |
| sequential | 24 | 0 | 0 | 0 | 0 | 0 |
| strided | 2 | 494 | 0 | 1998 | 500 | 83.25 |
| strided | 4 | 494 | 0 | 1996 | 499 | 83.17 |
| strided | 8 | 494 | 0 | 1992 | 498 | 83.00 |
| strided | 16 | 494 | 0 | 1984 | 496 | 82.67 |
| strided | 24 | 0 | 0 | 0 | 0 | 0 |
| random | 2 | 1745 | 42 | 1836 | 500 | 76.50 |
| random | 4 | 1577 | 134 | 1660 | 479 | 69.17 |
| random | 8 | 1232 | 314 | 1296 | 453 | 54.00 |
| random | 16 | 615 | 562 | 647 | 347 | 26.96 |
| random | 24 | 0 | 0 | 0 | 0 | 0 |

Working set over windows of 256 accesses, summarised by nearest rank:

| Pattern | p50 | p90 | Max | Distinct pages |
| --- | --- | --- | --- | --- |
| sequential | 14 | 14 | 14 | 24 |
| strided | 24 | 24 | 24 | 24 |
| random | 24 | 24 | 24 | 24 |

## Trace slowdown

Random pattern, 2,000,000 accesses (2,500,000 touches), 5 rounds, local.

| Arm | Median ms | Min ms | Max ms | Runs ms (in round order) |
| --- | --- | --- | --- | --- |
| native | 6.95 | 4.55 | 38.62 | 38.621, 9.704, 5.797, 6.953, 4.545 |
| traced | 81.94 | 60.47 | 120.68 | 120.684, 71.960, 60.473, 81.935, 97.148 |

The median ratio is 11.79. The first native round (38.6 ms) is a cold outlier, and the median keeps it out. The traced arm includes the growth of the recorder buffers from 64 Ki to 4 Mi entries, because that cost is part of recording. The spread on the traced arm is wide (60 to 121 ms), so treat the ratio as a figure for this machine and this run only. Node v26.8.2, Apple M2 Pro, 12 logical cores, 16 GiB (`environment.json`).

## Scope

- Synthetic guests only: three address patterns, 24-page heap, one loop body, one store rule.
- One machine, one Node version, one run of the study. The slowdown has n = 5.
- The replay writeback rule has two cases. When the writes change the bytes they touch, writebacks and every other counter match the real run. When a write leaves the byte unchanged, the replay writes back more than the real run, and the rewrite cell is the pinned example of that upper bound. The write-table path (`dirty` translation with a write table) is not exercised by these cells.
- Replay with a fill-count check only covers the counters listed above. Timing fields are excluded.

## What it does not show

- The fault counts of any real interpreter or a deployed run. The PHP and Drupal traces are not part of this study.
- Trace cost on workerd or any platform other than this Mac under Node.
- Anything about the translation pass beyond the guests listed here.
