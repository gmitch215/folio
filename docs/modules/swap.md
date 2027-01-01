# Swap

## Overview

Swap is the second name for derived memory, in `@gmitch215/folio/swap`. It exports the same bindings as `@gmitch215/folio/derived`, so a program can use either path. The module adds the names that describe memory as an overflow tier: a slow place for pages that do not fit in the guest's memory.

Swap is a slow overflow tier. It lets a program run that otherwise would not, because its heap passes the isolate's memory limit and nothing smaller holds it. It is not a speed feature. Every guest access that goes through the pager pays for a check, and a page that is not resident costs a fill from the store. Measure the cost on your own program before you rely on it. The [study](../studies/paged-interpreter-costs.md) has the numbers for one synthetic program and for PHP renders.

Swap has two modes:

- **Cooperative swap.** `swapRegion` gives the host a byte range larger than its resident window. The program or host reads and writes through the region, so nothing is translated.
- **Transparent swap.** `translateModule` rewrites a Wasm module so each load and store checks a page table first. `createSwap` wires the pager, the store and the host imports that the translated module uses. The guest does not change.

A swapped guest can also be checkpointed. `createSwap(...).guest` is a `PagedGuest`, so `runPagedSlice` and `savePagedCheckpoint` work on it unchanged, as described in [Continuation](continuation.md#paged-guests).

## Getting Started

Translate the module, build a layout that matches it, and run it on a swap. This example assumes the module imports its memory as `env.memory` with 40 pages, and that its table sits at byte 0.

```ts
import { readFileSync } from 'node:fs';
import { createSwap, translateModule, type Layout } from '@gmitch215/folio/swap';

const wasm = readFileSync(new URL('./guest.wasm', import.meta.url));
const { bytes, layoutHints } = await translateModule(wasm, { tableBase: 0 });

// the table takes pages 0 to 3, so those pages are identity pages; the heap starts at page 4
const layout: Layout = {
  ...layoutHints,
  identity: [[0, 4]],
  heapStart: 4,
  frameRuns: [[4, 12]]
};

const memory = new WebAssembly.Memory({ initial: 40, maximum: 40 });
const swap = createSwap({ memory, layout, frames: 8 });
const instance = new WebAssembly.Instance(
  new WebAssembly.Module(new Uint8Array(bytes)),
  swap.imports
);
const run = instance.exports.run as (n: number) => number;

console.log(run(1000), swap.residency().total);
```

`swap.imports` holds `env.memory` and the pager's `folio` calls. A module from `translateModule` imports only those names. `swap.heap` reads and writes the logical address space from the host, and `swap.pager.stats` counts the faults.

## Intermediate

### Cooperative Swap

`swapRegion` builds an `ElasticRegion` whose cold chunks sit in a derived holder. A region of `byteLength` bytes holds `frames` chunks of `chunkBytes` in guest memory. The host reads and writes by offset, and a miss fetches the chunk from the holder. Pass `sql` to keep the chunks in SQL rows instead.

```ts
import { swapRegion } from '@gmitch215/folio/swap';

const region = swapRegion({ byteLength: 64 * 1024 * 1024, chunkBytes: 1024 * 1024, frames: 8 });
region.write(0, new Uint8Array(1024));
console.log(region.residency().total);
```

### Transparent Swap

`translateModule` accepts the call shape, which routes each access through one helper, and the inline shape, which expands the lookup at each access. The call shape is the default. `dirty` adds a write table, so only the pages a store marks dirty take the write path. `exempt`, `staticLimit` and `stackFloor` leave constant and stack-window addresses untranslated.

The hybrid shape (`shape: 'hybrid'`) keeps the call shape for most accesses and expands the lookup inline in the functions named in `hot`. Addresses below `idtop`, the top of the identity region, skip the check. Hot names are the names in the module's name section, so a stripped module needs its own name mapping.

`passiveData: true` turns the module's active data segments into passive ones that an exported `folio_init_data()` applies. A host can then run the module native, and later call `Pager.adopt(firstPage, brkPage)` to hand the heap pages the native run already holds to the pager without copying them. The output uses bulk memory only inside `folio_init_data`.

The pass translates atomic accesses, `memory.copy`, `memory.fill`, `memory.init`, `data.drop` and SIMD memory access. Bulk operations are host calls (`folio.copy`, `folio.fill`, `folio.range`) that check every range before a byte moves, move overlapping ranges in the order that keeps them exact, and trap when a range leaves the memory, as the untranslated instruction does. A module with no globals translates; only `exempt` needs a stack pointer.

The pass refuses exceptions, and bulk memory when `trace` is set. A refusal throws `TranslateRefusal`, whose `reasons` names each construct it found.

### Shared Memory

A pager over a shared memory is `pinned`: it maps each page once and never evicts or moves it, so a table entry an agent has read stays true. `serveAgents(pager, channel)` runs on the pager's thread and answers the faults of agents that run the translated module in workers with `agentImports(channel, agent)`. Atomics, locks and `wait`/`notify` keep their addresses because a page has one frame for as long as the pager lives. A pinned pager cannot hold more logical pages than it has frames. Pass `pinned: false` for a shared memory that a single agent uses.

### Store Tiers

`createSwap` evicts pages to a `SwapStore`. The default is `swapPoolStore()`, which keeps evicted pages in isolate memory, compressed with zstd. Its `mode` option picks `raw` (uncoded pages), `zstd` or `derived` (the page codec).

- `swapTieredStore({ poolBytes, spill })` keeps up to `poolBytes` in isolate memory and writes the rest to `spill`. `sqlSpill(sql)` makes a spill of SQLite rows, one row per page.
- `swapDeltaStore({ rows, beneath, budgetBytes })` keeps each evicted page as the 64-byte blocks that differ from a reference row, uncompressed, up to `budgetBytes` of isolate memory. Past that a page goes whole to `beneath`. `captureReference(page, bytes)` records the reference of a page not yet written, and `rebase(page, bytes)` makes the current bytes of any page its reference, which is how a warmed heap is captured. Block hashes take 8 KiB of isolate memory per 64 KiB reference page. Without a reference, or on pages where most blocks change, a plain row is faster.
- `swapPackedStore()` keeps page codec frames in shared 1 MiB slabs and compacts them once dead bytes outweigh live ones.

Each store reports `storedBytes`, the bytes it holds, and `residentBytes`, the part in isolate memory. Only `residentBytes` counts toward the platform meter.

### Delta Store on PHP Heaps

Per page, the delta store is slower than a plain row on a PHP heap. These figures cover 846 non-zero 64 KiB pages in Node 26 on a Mac, one run, each page's reference captured before it was written. Times are medians in microseconds per page.

| Pages        | Delta encode | Row encode | Delta decode | Row decode |
| ------------ | ------------ | ---------- | ------------ | ---------- |
| All 846      | 69           | 43         | 54           | 24         |
| 87 unchanged | 61           | 40         | 11           | 21         |
| 759 changed  | 69           | 43         | 54           | 25         |

Most of those pages changed in most of their blocks, so the store held 55.7 MB against 55.4 MB of raw pages.

### Delta Store on Drupal Renders

Over a whole render the result reverses when the reference is taken from a warmed heap. These figures render a Drupal front page on local workerd on a Mac, two runs per store, with paging forced by a low limit on linear memory and 800 frames. Both stores had a 32 MiB budget. The delta store captured 717 reference pages with `rebase` after the first render.

| Render            | `swapTieredStore` | `swapDeltaStore` |
| ----------------- | ----------------- | ---------------- |
| Cold              | 7.8 to 7.9 s      | 5.4 s            |
| First warm        | 248 to 270 ms     | 114 to 130 ms    |
| Later warm        | 190 to 214 ms     | 85 to 92 ms      |
| Peak store memory | 15 MiB            | 38 MiB           |
| Reference rows    | none              | 717, once        |

The delta store's cold time includes the capture. Its speed costs isolate memory and one row per reference page, so measure both on your own heap before choosing it. The test used one small page. Larger heaps need more hash memory and were not measured.

### Residency

`swap.residency()` lists each term of what the swap holds:

- `frames`, the frame bytes of the pager in guest memory.
- `translationTable` and `writeTable`, the page tables. The write table is zero when the layout has none.
- `identityPages`, the logical pages that are their own frames.
- `stores`, the `residentBytes` of the stores.
- `extras`, any byte counts the caller adds through `swapResidency`.
- `total`, the sum of those terms. `linearMemoryBytes` reports the memory size and is not in the total.

`notCounted` lists what the total leaves out: the compiled module code, the glue functions and their source, the host's JS heap, the pager's CRC and frame maps, and the platform's own accounting of isolate memory. The total is the library's count. It is not the platform meter.

### Checkpoint Budgets

`maxStoredBytes` on the derived checkpoint stores caps the bytes a save may write. A save that would go over throws `CheckpointError` with the code `'budget'`, before any row is written, so the previous checkpoint stays whole.

```ts
import { memoryDerivedCheckpointStore } from '@gmitch215/folio/derived';
import { loadPagedCheckpoint, savePagedCheckpoint } from '@gmitch215/folio/continuation';
import { createSwap, type Layout } from '@gmitch215/folio/swap';

const layout: Layout = { tableBase: 0, identity: [[0, 4]], heapStart: 4, frameRuns: [[4, 12]] };
const store = memoryDerivedCheckpointStore({ maxStoredBytes: 8 * 1024 * 1024 });

const before = createSwap({ layout, frames: 8 });
// run the guest on before.imports here
savePagedCheckpoint(store, before.guest);

const after = createSwap({ layout, frames: 8 });
loadPagedCheckpoint(store, after.guest);
```

### Planning With a Touch Trace

A traced translation records every access the guest makes. `translateModule` with `trace: true` replaces each access with a call to `folio.touch`, and `TouchRecorder` keeps those calls. The traced run uses plain memory. `recorder.finish()` returns a `TouchTrace`.

```ts
import { readFileSync } from 'node:fs';
import { createSwap, TouchRecorder, translateModule, type Layout } from '@gmitch215/folio/swap';

const wasm = readFileSync(new URL('./guest.wasm', import.meta.url));
const traced = await translateModule(wasm, { tableBase: 0, trace: true });
const memory = new WebAssembly.Memory({ initial: 40, maximum: 40 });
const recorder = new TouchRecorder();
const instance = new WebAssembly.Instance(new WebAssembly.Module(new Uint8Array(traced.bytes)), {
  env: { memory },
  ...recorder.imports
});
(instance.exports.run as (n: number) => number)(1000);
const trace = recorder.finish();

const layout: Layout = { tableBase: 0, identity: [[0, 4]], heapStart: 4, frameRuns: [[4, 20]] };
const swap = createSwap({ memory, layout, frames: 8 });
const plan = swap.plan(trace, {
  frames: [4, 8, 16],
  limitBytes: 64 * 1024 * 1024,
  fixedBytes: 1024 * 1024
});
for (const row of plan.rows) console.log(row.frames, row.hard, row.thrashing, row.fits);
console.log(plan.suggestedFrames);
```

The planning tools also work on their own:

- `replayTrace(trace, { frames, layout })` drives a real pager over a store that keeps nothing. Its stats count the same faults the translated module takes. In the [Swap Trace](../../results/memory/swap-trace/README.md) study, all nine cells (three patterns at three frame counts) gave replayed stats equal to the real run's.
- `faultCurve(trace, frames, { layout })` replays once per frame count and returns `hard`, `soft`, `evictions`, `writebacks` and `thrash` for each.
- `workingSet(trace, window)` returns the p50, p90 and maximum count of distinct pages in windows of `window` accesses.
- `planSwap` turns a fault curve into rows. Each row gives the frame bytes, the resident bytes and whether they fit `limitBytes`. A row is thrashing when the run evicts more than three times per distinct page. `suggestedFrames` is the smallest count that gets under 1.5 evictions per distinct page. Between two listed counts it is an interpolated estimate, rounded up.

`fits` counts the frames, the translation table and `fixedBytes`. Set `costs.faultSqliteSeconds` to get `estimatedFaultSeconds` in each row. There is no default fault cost, because none has been measured for a store.

## Costs

The check runs on every guest access. On the synthetic program in the [study](../studies/paged-interpreter-costs.md), the all-resident translated run takes 1.21 times the native run with the inline shape and 1.55 times with the call shape. The native run takes 4,240 ms.

With 256 frames (16 MiB) and 1,500 strings, the run takes 3,520 hard faults inline and 3,483 with the call shape. The in-memory derived store takes 5,481 ms inline, against 5,124 ms all-resident, which is 1.29 times. The call shape takes 6,650 ms, 1.57 times the native time of 4,240 ms.

The in-memory store is isolate memory, so it counts toward the limit. With the store counted, that inline run holds 54.7 MiB, against 238.1 MiB for the native run.

On PHP renders, the study measured the full check path at about 2.1 to 2.6 times native.

## Limits

- The pass refuses exceptions, and bulk memory in a traced translation.
- Shared-memory agents run on a pinned pager: no eviction, so the heap is limited to the frames, and `flush` and checkpoints need the agents idle.
- Exact output is shown on one interpreter (PHP, in the study above) and on the synthetic modules in the test suite. It is not shown for arbitrary programs.
- The touch-trace arm is an offline instrument. It ran about 12 times slower than the untranslated run in the study's run (spread 60 to 121 ms traced, n=5, one machine). See [Swap Trace](../../results/memory/swap-trace/README.md). Do not read that figure as a production cost.
- The hybrid shape, `passiveData` and `Pager.adopt` are tested on synthetic modules only. A native run that escalates through `adopt` ends with the same memory and output as an uninterrupted native run in those tests, with and without forced evictions. They are not shown on PHP, on a program with threads or SIMD, or on a guest that holds host pointers across the adopt.
- A replayed writeback is exact when the traced writes change the bytes they touch, and over a layout with a write table, where every write marks its page dirty. `replayTrace` documents the case where a write leaves the bytes unchanged without a write table.
- `swapRegion` is cooperative. The host or the program reads and writes through the region, and the guest's own loads and stores are not paged.
- The planner's costs are model parameters, not measurements, except where you pass your own.

## Reference

- [Derived](derived.md) for the codec, the derived checkpoint stores and the holder behind a region
- [Continuation](continuation.md#paged-guests) for `savePagedCheckpoint`, `loadPagedCheckpoint` and `runPagedSlice`
- [Memory](memory.md#elastic-regions) for `ElasticRegion` and the holder interface
- [Paged Interpreter Costs](../studies/paged-interpreter-costs.md) for the measurements behind the numbers above
