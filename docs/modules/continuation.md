# Continuation

## Overview

`@gmitch215/folio/continuation` runs a Wasm guest across Durable Object alarm events. Each event gets its own CPU budget, and the platform ends an event that runs past it. A guest that needs more CPU than one event allows stops at a clean point, keeps its state and resumes in a later event.

The model has four parts.

- Planned stop. The guest returns from its `run` function at a point it chose, a quiescent point where its state lives entirely in linear memory, its mutable globals and a small host state record. The host runs the guest for a step budget.
- Commit. When the budget runs out, the event commits the pages that changed, the mutable globals and the host state record to the object's SQLite storage, then arms the next alarm. Every event that stops on its budget commits before it returns.
- Signal. The platform raises a CPU warning before the budget ends. The warning is a u32 word in the guest's memory, whose address the guest exports as the i32 global `__instance_signal`. A guest that polls the word returns early. That event stops without a commit. The next event commits before it runs the guest.
- Restore. If the isolate changed between events, the next event restores the last commit first.

An unplanned loss is a reset the platform causes. The design limits its cost to the work since the last commit. A suspended JSPI stack does not survive an isolate change, so a guest resumes from a quiescent point and never from a suspended call.

The entry exports `runSlice`, `cpuSignal`, `saveCheckpoint`, `loadCheckpoint`, `peekCheckpoint`, `checkManifest`, the two checkpoint stores `sqlCheckpointStore` and `memoryCheckpointStore`, `hashPages`, `changedPages`, `halvedBudget` and `CheckpointError`. For a guest whose logical memory is larger than its `WebAssembly.Memory` it also exports `runPagedSlice`, `savePagedCheckpoint`, `loadPagedCheckpoint`, `pagedCheckpoint` and the types `PagedGuest` and `PageSource`. `runSlice` takes a `checkpoint` option that replaces how a commit and a restore treat the memory. Use it for a job that needs more CPU than one event allows and whose state a guest keeps in linear memory. `runSlice` returns the outcome of each event. Four events of the guest in `tests/c/continuation.c`, each in a new instance over an in-memory SQLite stand-in for the storage, return:

```text
{ finished: false, restored: false, stop: 'budget', epoch: 1, budget: 4000 }
{ finished: false, restored: true, stop: 'budget', epoch: 2, budget: 8000 }
{ finished: false, restored: true, stop: 'budget', epoch: 3, budget: 16000 }
{ finished: false, restored: true, stop: 'budget', epoch: 4, budget: 32000 }
```

## Getting Started

A guest needs three things. It has a `WebAssembly.Memory`. It has a `run(budget)` function that runs up to `budget` steps and returns at a quiescent point, with a nonzero value when the job is finished. It has a step counter that only increases. The names belong to the caller, because `runSlice` takes callbacks. A guest that wants the early stop polls the `__instance_signal` word in its loops and returns when the word is nonzero. `tests/c/continuation.c` is a small C guest that does this.

```ts no-check
import { cpuSignal, runSlice } from '@gmitch215/folio/continuation';
import { DurableObject } from 'cloudflare:workers';
import guest from './guest.wasm';

export class Job extends DurableObject {
  #instance?: WebAssembly.Instance;

  async start(): Promise<void> {
    await this.ctx.storage.setAlarm(Date.now() + 5000);
  }

  override async alarm(): Promise<void> {
    const instance = (this.#instance ??= new WebAssembly.Instance(guest));
    const memory = instance.exports.memory as WebAssembly.Memory;
    const run = instance.exports.run as (budget: number) => number;
    const steps = instance.exports.get_steps as () => number;
    const signal = cpuSignal(instance, memory);

    const result = await runSlice({
      storage: this.ctx.storage,
      memory,
      signal,
      run(budget) {
        if (run(budget)) return 'finished';
        return signal?.raised ? 'signal' : 'budget';
      },
      steps
    });
    if (result.lost) console.log('retrying with budget', result.lost.to);
    if (result.finished) console.log('done after epoch', result.epoch);
  }
}
```

`runSlice` is called from `alarm()`. It clears the signal word, restores the last checkpoint when this is a new isolate, runs the guest with the event budget and commits at a budget stop. It re-arms the alarm unless the job finished. `cpuSignal(instance, memory)` returns `undefined` for a guest that does not export `__instance_signal`, and `signal` is then optional in `runSlice`.

`start()` sets the first alarm 5 s ahead. The start of a chain is a request path. On bare objects running events of about 0.25 s of CPU, an alarm 1 ms to 1 s ahead reset 13 to 16 of 20 first events, against 0 of 20 at 5 s and 60 s. The result is in the Retirement and Alarm Shape paragraph of [Storage Resets and the Growth Governor](../../TECHNICAL_REPORT.md#storage-resets-and-the-growth-governor).

The [continuation example](https://github.com/gmitch215/folio/blob/master/examples/continuation.ts) is the same object with a `fetch` handler that starts the chain, and `tests/integration/memory/continuation.test.ts` runs a longer one on a local workerd and compares its final memory with an uninterrupted run.

## Intermediate

### Event Budget

`runSlice` gives each event a step budget. The first event runs `initialBudget` steps, 2,000 by default. Before the first signal stop, each committed budget stop doubles the budget. After a signal stop in which the guest ran `s` steps, the budget becomes the larger of `initialBudget` and `0.7 s`. After each later committed budget stop it grows by 2%. Each commit saves the budget and the step count in a state envelope, so a restore after an isolate change brings the budget back. A signal stop writes nothing. If the object moves before the next commit, the new budget is lost, and the next signal re-measures it at the cost of one event. See [Event Budget](../../TECHNICAL_REPORT.md#event-budget).

### Loss Detection

An event that runs past its CPU limit is killed before it can commit, and a retry at the same budget would be killed again. `runSlice` records each attempt. It writes an attempt row with the event number and budget and flushes it with `storage.sync()` before the guest runs. An event that starts in a new isolate and finds an open attempt with no commit after it knows the previous attempt was killed. It halves that budget, never below `initialBudget`, stops doubling and returns the halving as `lost`.

```ts
import { runSlice, type SliceOptions } from '@gmitch215/folio/continuation';

declare const options: SliceOptions;

const result = await runSlice(options);
if (result.lost) {
  console.log(`event ${result.lost.k} died at ${result.lost.from}, retrying at ${result.lost.to}`);
}
```

At most `log2(b / B0)` kills occur before an event fits, where `b` is the killed budget and `B0` the initial one, unless a single stretch of guest code that cannot park is longer than one event. A kill that lands before the flush returns leaves no row, and that event retries at the same budget. A signal stop or a cut closes the attempt after it re-arms. The checkpoint stores take a `flush` for this: `sqlCheckpointStore(sql, { sync: () => storage.sync() })` provides it, and `runSlice` builds its own store that way. Without the flush a killed invocation discarded the marker in a deployed run, and the rule never fired. See [PHP Park](../../TECHNICAL_REPORT.md#php-park).

### Host State and Globals

A guest whose state includes mutable globals lists them in `globals`, as `WebAssembly.Global` objects by name. Each commit stores their values, and a restore writes them back. A checkpoint whose recorded globals differ from the list is refused with `CheckpointError` code `global`. State that lives in JavaScript goes through `state` and `restore`. `state()` returns a string saved with each commit, and `restore(state)` runs after a restore and before the guest.

```ts no-check
import { cpuSignal, runSlice } from '@gmitch215/folio/continuation';
import { DurableObject } from 'cloudflare:workers';
import guest from './guest.wasm';

export class Job extends DurableObject {
  #instance?: WebAssembly.Instance;
  #log: string[] = [];

  override async alarm(): Promise<void> {
    const instance = (this.#instance ??= new WebAssembly.Instance(guest));
    const memory = instance.exports.memory as WebAssembly.Memory;
    const run = instance.exports.run as (budget: number) => number;
    const steps = instance.exports.get_steps as () => number;
    const signal = cpuSignal(instance, memory);

    await runSlice({
      storage: this.ctx.storage,
      memory,
      signal,
      globals: { stack: instance.exports.stack as WebAssembly.Global },
      initialBudget: 5000,
      state: () => JSON.stringify(this.#log),
      restore: (state) => {
        this.#log = state ? (JSON.parse(state) as string[]) : [];
      },
      run(budget) {
        if (run(budget)) return 'finished';
        return signal?.raised ? 'signal' : 'budget';
      },
      steps
    });
  }
}
```

A guest that performs effects keeps its own log, because the module does not log imports. Pure compute replays for free. A write to the object's own SQLite happens once when the guest logs each import result in the same synchronous span as the write it reports. An external effect happens at least once, and an idempotency key derived from the job, the checkpoint epoch and the sequence makes it safe when the far side honours the key. No study measures these three classes.

### Checkpoint Stores

`saveCheckpoint(store, memory, options)` hashes every 64 KiB page, compares the hashes with the last manifest and writes only the pages that changed, with the globals and the host state. `loadCheckpoint(store, memory, { globals })` verifies every page against its hash before it writes any page into memory, grows the memory to the checkpoint's size and returns the epoch and the saved state. A failed check throws `CheckpointError` with code `hash`, `size`, `global`, `manifest`, `identity` or `epoch`. `memoryCheckpointStore()` is the in-process store for tests and Node, and `sqlCheckpointStore(sql, { groupPages, prefix, sync })` keeps one row per group of pages in Durable Object SQLite, 16 pages or 1 MiB by default. Keep one `groupPages` per prefix, and run a commit in one synchronous span.

```ts
import {
  CheckpointError,
  loadCheckpoint,
  memoryCheckpointStore,
  saveCheckpoint
} from '@gmitch215/folio/continuation';
import { readFileSync } from 'node:fs';

const module = new WebAssembly.Module(Uint8Array.from(readFileSync('./build/continuation.wasm')));
const first = new WebAssembly.Instance(module);
const run = first.exports.run as (budget: number) => number;
const memory = first.exports.memory as WebAssembly.Memory;

const store = memoryCheckpointStore();
run(50);
console.log(saveCheckpoint(store, memory, { stateJson: { note: 'after 50' } }));
run(50);
console.log(saveCheckpoint(store, memory));

const second = new WebAssembly.Instance(module);
try {
  const restored = loadCheckpoint(store, second.exports.memory as WebAssembly.Memory);
  console.log(restored?.epoch, (second.exports.get_steps as () => number)());
} catch (error) {
  if (error instanceof CheckpointError) console.log(error.code);
}
```

`saveCheckpoint` returns `{ epoch, pagesWritten, bytesWritten, phases }`, plus `storedBytes` and `rowsWritten` when the store reports them. The second save writes fewer pages than the first, because only the changed pages go out. The hash pass costs a read of the whole memory at every checkpoint, since linear memory has no write barrier. `hashPages` is pure JavaScript, so it runs wherever the module does. A deployed object took 7.3 ms for a checkpoint with no change, 23.7 ms with 4 MiB changed and 78 ms with 16 MiB changed. See [Claims](../../TECHNICAL_REPORT.md#claims).

### Bounded Peak

A checkpoint of a large memory can hold a second copy of it while it saves or loads, and in a 128 MiB isolate the second copy is the difference between finishing and a reset. Two options bound it.

`saveCheckpoint` hands the store each changed page. A store with `copiesPages: true` copies every page inside `commit` and keeps no reference to one, so `saveCheckpoint` passes views of the live memory and no page is copied twice. `sqlCheckpointStore` and the SQL and memory derived stores set it. `memoryCheckpointStore` keeps the bytes it receives, and a derived store with `cacheBytes` above 0 keeps them as parents, so neither sets it and `saveCheckpoint` copies each page for them. A store of your own that leaves the flag unset gets copies. Set it only when `commit` reads the pages before it returns, because the guest's next write to a viewed page would change what the store holds.

`loadCheckpoint` reads every page and verifies it before it writes any, which holds the whole image beside the memory. `batchPages` reads, verifies and writes that many pages per read, so the load holds one batch. A store with `readPages(epoch, indexes, visit)` is read through it: the derived store decodes each page into one 64 KiB buffer it reuses, and the SQL store passes a view of the row it just read. The bytes handed to `visit` are valid during the call only. A store without `readPages` is read with `pages` one batch at a time.

```ts no-check
const restored = loadCheckpoint(store, memory, { batchPages: 16 });
```

The default is unchanged: nothing is written until every page matches its hash. In batch mode a page that fails its hash throws `CheckpointError` with code `hash` that names the first failing page and says how many pages before it were written. The memory is then partly overwritten, so drop it and boot a fresh one before running the guest. The globals are set before the first batch. The size and global checks still run before any write.

`scripts/research/checkpoint-peak.ts` measures the peak resident memory of a save and a load of a 1,161-page memory (72.6 MiB, a quarter of it zero pages) above a post-gc baseline, in a fresh Node 26 process per run on a Mac, with the SQL stores over a file database. Medians of three runs, peak above baseline:

| operation | store   | before  | after, with the options above | after, collecting after each write or batch |
| --------- | ------- | ------- | ----------------------------- | ------------------------------------------- |
| save      | plain   | 155 MiB | 86 MiB                        | 23 MiB                                      |
| save      | derived | 142 MiB | 67 MiB                        | 24 MiB                                      |
| load      | plain   | 144 MiB | 61 MiB                        | 2 MiB                                       |
| load      | derived | 95 MiB  | 27 MiB                        | 1 MiB                                       |

The last column separates live buffers from garbage: the rest of the bounded peak is row buffers, one 1 MiB group row per 16 pages, that the collector has not freed yet. In a deployed isolate the peak depends on when V8 collects. The measurement is local, and a Durable Object's memory charge is not part of it.

### Identity and Epoch Guards

A checkpoint written by one build of a guest cannot restore into another. `saveCheckpoint(store, memory, { identity })` stores named parts in the manifest, such as the interpreter hash and the driver digest. `loadCheckpoint(store, memory, { identity })` compares them and throws `CheckpointError` with code `identity` at the first part that differs, naming the key and both values. A part present on one side only counts as a difference. A checkpoint saved with no identity loads when the caller passes none and is refused when the caller passes one. `expectEpoch` throws code `epoch` when the newest checkpoint is not the one a job record names. Both options are optional, and checkpoints written before they existed still load.

```ts no-check
saveCheckpoint(store, memory, { identity: { binary: sha, driver: digest } });
loadCheckpoint(store, memory, {
  identity: { binary: sha, driver: digest },
  expectEpoch: job.epoch
});
```

`runSlice` takes both. Its `identity` option is saved with every commit and compared when a new isolate restores, before `restore` and the guest run, so a mismatch throws `CheckpointError` with code `identity` and the guest never starts on a checkpoint from another build. `expectEpoch` is the epoch the job record names, and `runSlice` checks it at the same point. A slice that continues in the same isolate does not restore and compares nothing, and an empty store is not a mismatch. The paged checkpoint honours both options as well. A custom `checkpoint` receives them in its `save` and `load` options and decides what to do with them; `checkManifest(manifest, { identity, expectEpoch })` runs the same two comparisons for it.

```ts no-check
await runSlice({
  storage: this.ctx.storage,
  memory,
  run,
  steps,
  identity: { binary: sha, driver: digest },
  expectEpoch: job.epoch
});
```

### Reading a Checkpoint Without Restoring It

`peekCheckpoint(store)` returns `{ epoch, pages, state, identity, json() }` from the newest manifest, or undefined when the store is empty. It reads no page and touches no memory. A restore needs the page count and the saved host state before it boots, so it peeks first, boots a memory of `pages` pages and then loads.

### Reports

`saveCheckpoint` returns `phases: { encodeMs, commitMs }`, the time spent hashing and collecting pages and the time in `store.commit`. The clock is `performance.now()`. On Workers it does not advance inside a synchronous span, so pass `now` with a clock that does, or read both as zero. The SQL stores also report `storedBytes`, the blob bytes bound to the rows of that commit, and `rowsWritten`, the rows inserted including the manifest row. A store that cannot report them leaves both out. `store.clear()` on the SQL stores and the derived stores deletes every row and manifest the store wrote and resets `latest()`. It leaves the attempt row that `runSlice` keeps.

### Transactions and the Job Cursor

`saveCheckpoint` opens no transaction. A caller that holds one, such as a stepper that must commit its cursor row with the checkpoint, calls `saveCheckpoint` inside it, and the checkpoint commits or rolls back with the rest. A store written for a transaction runs its inserts in one synchronous span, as `sqlCheckpointStore` does.

`runSlice` wraps its own commit in `storage.transactionSync`. Its `within()` option runs inside that transaction after the checkpoint is written, so a row it writes commits with the checkpoint. A throw from `within` rolls the commit back and propagates, and a commit cut by the CPU signal never reaches it.

```ts no-check
await runSlice({
  storage: this.ctx.storage,
  memory,
  run,
  steps,
  within: () => this.ctx.storage.sql.exec('UPDATE job SET cursor = ? WHERE id = ?', cursor(), id)
});
```

A host that cuts slices by another means, such as a park or an interrupt, and wants the budget policy of `runSlice` uses `halvedBudget(budget, floor)`. It is the budget a retry takes after an attempt at `budget` was killed: half of it, never below `floor`.

### Paged Guests

A paged guest has a logical address space larger than its `WebAssembly.Memory`. A pager keeps recently used 64 KiB pages in a fixed number of frames inside the memory and holds the rest in a store, as in the translated PHP interpreter measured in [Derived Memory](../studies/derived-memory.md). Checkpointing such a guest with `runSlice` would hash and copy only the frames and the page table, which is the wrong state: the program's heap is split between the frames and the pager's store, and the frames hold copies at the wrong addresses.

`runPagedSlice` checkpoints the logical pages instead. It is `runSlice` with the memory replaced by a `PagedGuest`, so the budget, attempt rows, loss detection and signal stops are unchanged.

What a commit does:

1. It calls `guest.flush()`, which writes every modified resident page to the pager's store and starts dirty tracking again. Pages stay resident, so the guest does not fault its working set back in after a commit.
2. It collects the changed pages: the heap pages in `guest.written()` (the pages written back since the last commit, plus the ones just flushed) and the identity pages, which are the static data and the stack window that live in `memory` at their own index, whose hash differs from the previous manifest.
3. It commits those pages with one hash per logical page from page 0 up to `logicalBytes`. A page that is all zeros is recorded in the manifest and stores no copy. The cost follows the number of changed pages, not the size of the heap.
4. After the commit succeeds it calls `guest.mark()`. A commit cut by the platform's CPU signal marks nothing, and the next commit writes the same pages again.

What a restore does:

1. It copies only the identity pages into `guest.memory`, each checked against its hash, and writes the mutable globals back.
2. It calls `guest.attach(source, logicalBytes)`. The pager resets to a fresh state with every frame free and every heap page unmapped, and it reads a page it has not written since from `source` the first time the guest touches it. `source` reads from the checkpoint store and verifies each page against the manifest hash, so a restored guest never loads the whole heap, and a damaged page throws `CheckpointError` with code `hash`.

The pager's own store between commits is scratch. A kill discards it with the rest of the work since the last commit, and a restore starts from the checkpoint. The durable copy of the heap lives in the checkpoint store, so `sqlDerivedCheckpointStore` from [Derived](derived.md) keeps it as derived blocks. A page that was written back to the pager's store before a commit stays in it, so a later read hits the store before the checkpoint and sees the newest bytes.

```ts no-check
import { runPagedSlice, type PagedGuest } from '@gmitch215/folio/continuation';
import { DurableObject } from 'cloudflare:workers';

export class PagedJob extends DurableObject {
  #pager?: PagedGuest;
  #exports?: { run(budget: number): number; steps(): number };

  override async alarm(): Promise<void> {
    // a pager for the translated module, over an empty scratch store; new in every isolate
    const pager = (this.#pager ??= makePager());
    const exports = (this.#exports ??= makeInstance(pager));

    await runPagedSlice({
      storage: this.ctx.storage,
      guest: pager,
      initialBudget: 5000,
      run: (budget) => (exports.run(budget) ? 'finished' : 'budget'),
      steps: () => exports.steps()
    });
  }
}
```

A guest has to provide the `PagedGuest` members:

| member                         | meaning                                                                        |
| ------------------------------ | ------------------------------------------------------------------------------ |
| `memory`                       | the physical memory: identity pages, page table and frames                     |
| `identityRanges`               | `[first, end)` page ranges that live in `memory` at their own index            |
| `logicalBytes`                 | the size of the logical space in use, a multiple of 64 KiB, owned by the pager |
| `flush()`                      | writes modified resident pages to the store and starts tracking again          |
| `written()`                    | heap pages changed since the last `mark`, ascending, identity pages excluded   |
| `mark()`                       | forgets what `written` returned                                                |
| `readPage(page, into)`         | current bytes of a heap page, resident or stored                               |
| `attach(source, logicalBytes)` | resets the pager over a restored checkpoint                                    |

The page numbers in this contract are 64 KiB pages, the unit of a checkpoint, whatever translation page the pager uses. A pager with 4 KiB pages reports the 64 KiB pages that hold a changed page, assembles a 64 KiB page from its sixteen from `readPage`, and reads a restored page through a one-page cache. `identityRanges` leaves out the pager's page tables, which `attach` rebuilds.

`savePagedCheckpoint` and `loadPagedCheckpoint` are the lower-level pair for a caller that does not use `runSlice`, and `pagedCheckpoint(guest)` returns them as the `checkpoint` option of `runSlice`. Do not mix a paged checkpoint with `loadCheckpoint` on the same store: the manifest of a paged checkpoint covers the logical space, not the physical memory.

The guest has to stop at a quiescent point, as for any guest of this module. For the PHP interpreter that means a park that the build can reach, with the pager state out of the way: nothing about the pager is part of the guest's own state, so a commit can happen whenever `run` returns.

### Reusing the Memory of an Evicted Guest

An object that loses its guest and restores a checkpoint usually lands in the same isolate, and the evicted guest's memory is still charged to it until V8 collects it. A restore that allocates a second memory holds both. `MemoryPool` from [Memory](memory.md#reusing-a-dropped-memory) gives the restore the old allocation. The module has to import its memory (`importMemory`), the guest keeps its memory in the pool while it runs, and the successor claims it before `runSlice` restores into it. A restore writes the checkpoint over the claimed memory, which `claim` has already zeroed.

```ts no-check
import { cpuSignal, runSlice } from '@gmitch215/folio/continuation';
import { MemoryPool, type MemoryClaim } from '@gmitch215/folio/memory';
import { DurableObject } from 'cloudflare:workers';
import guest from './guest.imported.wasm';

const pool = new MemoryPool();
const LIMITS = { initial: 1600, maximum: 2048 };

export class Job extends DurableObject {
  #claim?: MemoryClaim;
  #instance?: WebAssembly.Instance;

  override async alarm(): Promise<void> {
    const key = this.ctx.id.toString();
    if (!this.#instance) {
      this.#claim = pool.claim(key, LIMITS);
      this.#instance = new WebAssembly.Instance(guest, { env: { memory: this.#claim.memory } });
      // a successor in this isolate finds it under the key, once this instance is gone
      pool.keep(key, this.#claim.memory);
    }
    const memory = this.#claim!.memory;
    const run = this.#instance.exports.run as (budget: number) => number;
    const steps = this.#instance.exports.get_steps as () => number;
    const signal = cpuSignal(this.#instance, memory);
    await runSlice({
      storage: this.ctx.storage,
      memory,
      signal,
      run: (budget) => (run(budget) ? 'finished' : signal?.raised ? 'signal' : 'budget'),
      steps
    });
  }
}
```

The pool holds the memory weakly, so keeping it while the guest runs costs nothing: when the instance goes away the memory stays reachable only through the pool until a successor claims it or V8 collects it. A guest that treats everything past its start size as free space, such as a kernel, should claim with `acceptLarger: false`, so a restore only reuses a memory no larger than the one the guest starts with. The Drupflare and gmux reports measured the evicted-guest case on deployed objects. See [Reusing a Dropped Memory](../../TECHNICAL_REPORT.md#reusing-a-dropped-memory).

### PHP Guests

PHP is the first guest measured with this module. It needs a build with the interrupt-park patch. The patch places a poll at the interrupt check of the interpreter loop. A park saves the current execute data and opline, then jumps back to the host. A resume re-enters the interpreter with the saved execute data at the saved opline. The Zend VM keeps its frames on the heap, so a jump out of the interpreter loop keeps every live value in linear memory, and a parked state is a quiescent point.

A poll inside a region that cannot park is refused, and the next admissible poll is tried. In the study workload two regions were refused, an `array_map` with a closure and a generator body, and the park landed at the first admissible poll inside the generator loop. The paired poll cost on a Linux x86-64 machine was a median ratio of 1.018 for `fib(35)` and 1.020 for a string-array workload. The repository drives such a build with `experiments/continuation-php`, which takes the interpreter module from a directory the caller names.

On paid Durable Objects a PHP guest of 96 to 115 MiB stopped on a step budget that started at 10 million polls and doubled at each commit until the first signal. A commit preceded every event's return. After the checkpoint streamed one page group at a time and loss detection was in place, one object finished with the same output SHA-256 as the uninterrupted local run, with one exact restore and one alarm kill paired with one `lost` record. Three objects then ran the same code at once and all finished with the same output hash. See [PHP Park](../../TECHNICAL_REPORT.md#php-park) and [Continuation Across Events](../studies/continuation-across-events.md).

## Limits

- A loop with no poll and no import can only be killed. Wasm has no asynchronous interrupt except termination, so a guest needs a poll on every loop not proved short (B1). See [Boundaries](../../TECHNICAL_REPORT.md#boundaries).
- No event exceeds its budget only if the largest CPU between two polls plus the cost of stopping is below the lead the platform gives before the budget ends. The lead is not measured, so this is a condition the design depends on and no measured guarantee. In the signal study 10 of 30 events reset before returning, and 20 returned with the signal fired in each. See [Platform Facts](../../TECHNICAL_REPORT.md#platform-facts) and [Claims](../../TECHNICAL_REPORT.md#claims).
- The signal timing is platform policy and can change (B3). If the warning stopped arriving, the fallback is a wall-clock bound, which stops compute-bound slices early.
- A write left pending while a guest runs synchronously for about 30 s resets the object. `runSlice` awaits its attempt row before it runs the guest. The report attributes the 10 first-event resets of the signal study to a pending write by contrast with the durable chain study. That comparison spans two studies and is not a controlled arm.
- Design rule for a marker written before an effect: writes are durable once an await or flush has passed them. On bare objects, a marker followed by an awaited yield survived every reset kind tested, and a marker followed directly by the effect can be lost with the effect repeated. `await storage.sync()` before a CPU kill kept two earlier plain writes in 10 of 10 objects, with or without a later yield. See [Storage Resets and the Growth Governor](../../TECHNICAL_REPORT.md#storage-resets-and-the-growth-governor) and [Storage Resets](../studies/storage-resets.md).
- The hash pass is a read of the whole memory at every checkpoint (B4). In paired Node 26 runs on one machine `hashPages` had a median of 1.26 GiB/s on 32 MiB and 1.01 GiB/s on 128 MiB. The 128 MiB runs split between about 1 and about 0.25 GiB/s, and the cause is not measured.
- Alarm handlers have a wall-clock limit, and a slice that waits on I/O reaches it as well as the CPU budget (B5). An inbound client connection cannot move to a new isolate (B6).
- The platform replaces isolates between events and a deploy can reset a running object in the middle of an event. Work since the last commit is lost, which is at most one event's budget (B7, B8). No study measures a deploy reset.
- A refused stretch of PHP that is longer than one event's CPU never reaches an admissible poll inside that event and does not complete (B9). The design predicts that each event restarts the region from the last commit, and that replay was not measured.
- The deployed PHP runs are four objects with one workload. They show recovery from one kill per object and not from repeated kills, and no signal park occurred. The tail CPU sum exceeds the platform's GraphQL CPU figure by a wide margin in every deployed run, and the cause is not resolved.
- The cost of a commit at every budget stop is a model. With the inputs measured so far it is 1.088 to 1.149% per event at 18 events between signal stops, and an upper bound, because the mean CPU between moves is known only as a lower bound of 261.2 s. See [Claims](../../TECHNICAL_REPORT.md#claims).
- The poll cost for a generic C guest has no study, and the local poll cost in the checkpoint study is not resolved.
- A paged checkpoint is tested on a small translated guest across simulated isolate changes, and its library half on a fake guest. The guest's park point, the alarm wiring and the decision to use it belong to the host. Its commit cost follows the changed pages, plus one hash pass over the identity pages and one over each changed heap page.
- A restored paged guest faults each heap page from the checkpoint store on first touch, one store read per page, so the first event after a restore runs slower than the events after it.
- The pager and the translator ship in the [Swap](swap.md) subpath. `runPagedSlice` depends only on the `PagedGuest` interface, and `createSwap(...).guest` implements it.

[Limits](../limits.md) lists the limits that cross modules.

## See Also

- The API reference for `@gmitch215/folio/continuation`, generated from `src/continuation.ts`.
- [Memory](memory.md) for the other storage-backed memory tools, and [Boot](boot.md) for starting a guest from an image.
- [Continuation Across Invocations](../../TECHNICAL_REPORT.md#continuation-across-invocations) in the technical report, with the claims C1 to C9, the boundaries B1 to B9 and the proofs.
- [Continuation Across Events](../studies/continuation-across-events.md) and [Storage Resets](../studies/storage-resets.md) for the studies and deployed runs.
