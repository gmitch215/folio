# Changelog

## 1.3.3

### Added

- `swapDeltaStore`, a swap store that keeps each evicted page as the 64-byte blocks that differ from a reference row. A reference is captured with `captureReference`, or with `rebase` for a page already written, and its block hashes stay in the isolate. `rowBudget` caps the rows written, and a capture past it throws `SpillBudgetSpent`. A write whose spill fails leaves the page as it was. Changed blocks are kept raw, without compression, and hashed with a seed drawn per store. A page past `budgetBytes` spills whole to `beneath`. The store is the `DeltaPageStore` class.

### Limits

- The delta store beats a plain row only with a captured reference, and only on unchanged or lightly changed pages. An unchanged page decodes in about half a row's time. With one changed block, encode is faster than a row and decode is about twice as slow. At 10 percent of blocks changed, encode is faster and decode is level. At 60 percent or more, the store is slower on both. Without a reference it is slower on both at every level measured.
- Hash memory is 8 KiB per 64 KiB reference page. On a heap where most pages change in most blocks, the store holds the same isolate memory as the raw pages.

## 1.3.2

### Added

- `@gmitch215/folio/swap` translates what 1.3.1 refused:
  - `memory.copy`, `memory.fill`, `memory.init` and `data.drop`. Every range is checked before a byte moves, overlapping copies run in the order that keeps them exact, and a range outside the memory traps without a partial write. The host imports are `folio.copy`, `folio.fill` and `folio.range`.
  - Atomic loads, stores, read-modify-write, compare-exchange, `wait` and `notify`.
  - SIMD memory access: `v128` loads and stores, splat, extend and zero loads, and lane loads and stores. A 16-byte access across a page takes the slow path.
- `Pager` options `pinned`, and `createSwap` option `pinned`: a pinned pager maps each page once and never evicts or moves it. It is the default over a shared memory.
- `agentChannel`, `serveAgents` and `agentImports`: a fault service on the pager's thread and the imports for translated modules that run in worker threads over one shared memory.
- `Pager.range`, `Pager.copyLogical` and `Pager.fillLogical`, the bulk operations over logical addresses.
- Study pages: gigabyte-sized swap runs and memory growth on a deployed isolate.

### Changed

- `translateModule` accepts a module with no globals. Only `exempt` needs a stack pointer global.
- `LogicalHeap.copyWithin` checks both ranges first and works with one frame.

### Limits

- A pinned pager cannot hold more logical pages than it has frames, and `flush` needs the agents idle.
- Bulk memory is still refused in a traced translation.
- A deployed memory stopped growing at 256 MiB in every arm of the memory growth probe.

## 1.3.1

### Added

- `@gmitch215/folio/boot` chunked images:
  - `chunkImage`, which splits an image into chunk files and an index with per-page hashes.
  - `parseImageIndex`, which returns the index or the reason it is not one.
  - `applyImageChunks`, which fetches chunks with a bounded width and writes each file only after it matches its hashes.
  - `ImageIndex`, the index type.
  - `ImageChunk`, a chunk entry in the index.
  - `ImageChunkError`, the refusal, with a `code` and `bytesWritten`.
  - `imageContext`, which builds a context key from named parts.
  - `imageVerdict`, which says whether an index applies and why not.
  - `pageHash`, the 32-bit page hash the index uses.
- `@gmitch215/folio/boot` host state, generic over the emscripten FS and a handle table:
  - `captureStreams` and `replayStreams`, the open descriptors above stdio.
  - `captureHandles` and `replayHandles`, the handle table recorded by name.
  - `fdTableProblems`, which lists every descriptor mismatch at once.
  - `StreamFS`, `StreamRecord`, `HandleIndex` and `HandleRecord`, the interface and record types.
- `@gmitch215/folio/boot` defrost:
  - `pageHashes`, the page hashes of a live memory.
  - `restoreChanged`, which copies only the pages whose hash differs from an image.
- `@gmitch215/folio/derived` allocator layout:
  - `LAYOUT_FIELDS`, the fields a layout export reports, in call order.
  - `readLayout`, which reads that export.
  - `findSbrkWord`, which finds the word that holds the break.
  - `planExtentFromBinary` and `verifyExtentFromBinary`, which plan and check a restore from the export.
- Page members in `@gmitch215/folio/derived`, picked when a frame is smaller than the v1 frame:
  - `xr`, an exact reference (module, parent, or a constant) plus the bytes that differ.
  - `wr`, word residuals against a lagged predictor, with an optional base.
  - `zref`, zstd with the parent or module page as a prefix.
  - `shuffle`, byte planes regrouped within each word, then zstd.
- `dm`, a fifth page member that copies runs from other offsets of the parent or module page; only the `bytes` objective picks it. `CodecStats` gains `dmSkipped` and `dmScratch`.
- `EncodeOptions.objective`: `fast` (default), `bytes` and `v1`. Block, checkpoint-store and holder options take the same `objective`.
- An `xr` frame holds at most 512 exceptions. The decoder still accepts any valid frame up to a whole page.
- `@gmitch215/folio/continuation` bounded peak:
  - `CheckpointStore.copiesPages`, which lets `saveCheckpoint` pass views of the live memory instead of a copy of each changed page. The SQL stores and the derived stores without `cacheBytes` set it.
  - `loadCheckpoint` option `batchPages`, which reads, verifies and writes a few pages at a time. A hash failure then leaves the memory partly written and names the first bad page.
  - `CheckpointStore.readPages`, a visitor read. The derived store decodes into one reused buffer.
- `@gmitch215/folio/continuation` guards: `SaveOptions.identity`, and `loadCheckpoint` options `identity` and `expectEpoch`, with `CheckpointError` codes `identity` and `epoch`.
- `@gmitch215/folio/continuation` reports: `saveCheckpoint` returns `phases` and, for the SQL stores, `storedBytes` and `rowsWritten`; `SaveOptions.now` sets the clock. `CommitReport`, `SaveResult` and `LoadOptions` are the types.
- `clear()` on `sqlCheckpointStore` and the derived stores, and on `memoryCheckpointStore`.
- `peekCheckpoint`, which reads the newest manifest without touching memory.
- `runSlice` option `within`, which runs inside the commit transaction so a consumer's own rows commit with the checkpoint.
- `runSlice` options `identity` and `expectEpoch`, saved with each commit and checked when a new isolate restores. The paged checkpoint honours them, and `checkManifest` runs the same comparisons for a custom `checkpoint`.
- `derivedStore` and `derivedCodec` in `@gmitch215/folio/derived`: a SQL derived store over a codec made once per compiled module, taking the module as `codecModule`.
- `halvedBudget`, the budget `runSlice` retries with after a killed attempt.
- `MemoryPool.take`, which returns undefined where `claim` would allocate.
- `@gmitch215/folio/derived/codec.wasm`, the encoder module as a package export, for `createPageCodec(module)` on Workers. `bun run build` writes it from the embedded bytes.
- Study pages for results that did not meet their gate: Elastic Functions, Derived Memory Limits and Paged Interpreter Costs.
- `@gmitch215/folio/swap`, the derived memory engine under the swap name. It exports the same bindings as `@gmitch215/folio/derived`:
  - Stores: `swapPoolStore`, `swapTieredStore`, `swapPackedStore` and `sqlSpill`, with `SwapStore` as the interface. Each store reports `storedBytes` and `residentBytes`.
  - Translation: `translateModule` with the call, inline and hybrid shapes, `dirty`, `exempt`, `trace` and `passiveData`, `Pager.adopt` for a heap a native run already holds, and `TranslateRefusal` for a module the pass refuses. The hybrid shape, `passiveData` and `adopt` are tested on synthetic modules only.
  - Touch trace: `TouchRecorder`, `replayTrace`, `faultCurve` and `workingSet`.
  - Residency and planning: `swapResidency`, `planSwap` and `defaultSwapCosts`.
  - Cooperative mode: `swapRegion`, which gives a region with derived or SQL tiers.
  - `createSwap`, which wires the pager, store, heap, host imports and residency for a translated module. Its `guest` works with `runPagedSlice` and `savePagedCheckpoint`.
  - `Pager`, `LogicalHeap` and `physicalPagesFor` in the same subpath.

### Changed

- `@gmitch215/folio/derived` stores take `maxStoredBytes`. A save that would store more throws `CheckpointError` with the new `'budget'` code before any row is written.
- `CheckpointError` gains the code `'budget'`.
- The research translation pass accepts `dirty` in the call shape. It adds a `folio_xl_w` helper that stores use, and imports `folio.slow_w` beside `folio.slow` and `folio.stack_miss`. Inline output and call output without `dirty` are byte for byte unchanged.
- The SQL checkpoint manifest tables gain an `identity` column, added on first open of a table made before it. Older checkpoints still load.
- `saveCheckpoint` returns `phases` and may return `storedBytes` and `rowsWritten`, so a result compared with `deepEqual` to the three original fields no longer matches.

### Fixed

- The derived checkpoint stores treat a page the writer left out as zero when its manifest hash is the zero hash and refuse it otherwise, so `savePagedCheckpoint` over `sqlDerivedCheckpointStore` no longer throws `page N has no block in its group`.
- The derived-memory study and technical report gave 37.8 MiB of physical memory as the saving of a Thunder flush at 512 frames. That figure leaves out the 22.4 MiB derived store; with the store counted, the net saving was 4, 17 and 25 MiB at 768, 512 and 384 frames.

## 1.3.0

### Added

- `@gmitch215/folio/derived`, memory stored as derivations, with these names:
  - `createPageCodec`, `createPageDecoder`, `compileCodec`, `compileDecoder`, `frameMember`,
    `isZeroPage`, `DerivedError`, `codecPageBytes` and `maxBlockLevel`. The codec compiles from the
    derived-memory engine's own C source into two embedded Wasm modules, a 71 KB decoder and an
    encoder that adds zstd's compressors. It codes a 4 KiB page as the smallest of zero, constant,
    module image, parent page, 32-bit and 64-bit word deltas, zstd level 1 and raw.
  - `encodeDerived` and `decodeDerived`, one 64 KiB Wasm page as a zero, key, delta, zstd, xor or raw
    block, with the parent and the module image as optional context. `decodeDerived` takes an
    optional buffer to decode into.
  - `memoryDerivedCheckpointStore` and `sqlDerivedCheckpointStore`, a `CheckpointStore` that writes
    each changed page as a delta against its previous version and rewrites a group as a keyframe row
    after `maxChain` deltas or when its deltas outweigh its keyframe (`maxBloat`).
  - `derivedHolder`, a `SyncHolder` that keeps the cold chunks of an `ElasticRegion` encoded.
  - `planExtent`, `applyExtent` and `lowerMemoryMinimum`, a restore of a dlmalloc heap into the
    smallest legal memory.
  - `moduleImage` and `modulePageAt`, the instantiate image of a module's data segments.
  - `priceImage` and `priceChain`, and `node scripts/research/derived.ts price` for a chain of your
    own memory images.
- `@gmitch215/folio/memory` hands a dropped guest's memory to its successor:
  - `MemoryPool`, a weak pool of `WebAssembly.Memory` objects by key. `keep(key, memory)` stores one,
    `claim(key, descriptor, options)` returns a kept memory that fits the descriptor (zeroed, and grown
    to the initial size) or a new one, and `bytes`, `residency` and `forget` report and drop what is
    kept. A claim reports `reused`, `startBytes` and `grown()`. `zero` and `acceptLarger` options
    cover a restore that overwrites every byte and a guest that treats memory past its start size as
    free space. The pool generalizes the spare-memory slot of a PHP host and the per-object pool of a
    Linux machine host. The deployed measurements are in the report's Reusing a Dropped Memory
    section.
  - `importMemory`, which moves a module's one defined memory to an `env.memory` import with the same
    limits, so the host can pass a pooled memory in.
  - the `memory-reuse` example, and a section in the Memory and Continuation pages.
- `runSlice` takes an optional `store(hooks)` that builds the checkpoint store, so a continuation
  chain can keep derived checkpoints. `hooks.guard` and `hooks.sync` carry the signal cut and the
  storage flush.
- `@gmitch215/folio/continuation` checkpoints a paged guest, one whose logical memory is larger than
  its `WebAssembly.Memory`:
  - `runPagedSlice`, `savePagedCheckpoint`, `loadPagedCheckpoint` and `pagedCheckpoint`, with the
    `PagedGuest` and `PageSource` interfaces. A commit saves the logical pages that changed and a
    restore reads the rest from the checkpoint store on first touch, verified against the manifest.
  - `runSlice` takes an optional `checkpoint` that replaces how a commit and a restore treat the
    memory. The default is unchanged.
- `bun run build:derived` regenerates the embedded modules from `experiments/derived-engine/wasm`.

## 1.2.0

### Breaking

The 1.1 subpaths are replaced by six: `@gmitch215/folio`, `@gmitch215/folio/workers`,
`@gmitch215/folio/browser`, `@gmitch215/folio/memory`, `@gmitch215/folio/boot` and
`@gmitch215/folio/continuation`. The removed subpaths have no aliases. Every name keeps its spelling.
`@gmitch215/folio/browser` and `@gmitch215/folio/continuation` keep their paths. Update each import
with this table:

| Old subpath                           | New subpath                | Names                                                                                                                                 |
| ------------------------------------- | -------------------------- | ------------------------------------------------------------------------------------------------------------------------------------- |
| `@gmitch215/folio/node`               | `@gmitch215/folio`         | `Call`, `ExecutionProfile`, `ExecutionReport`, `Folio`, `FolioOptions`, `ProgramInput`, `RunOptions`, `suspending`                    |
| `@gmitch215/folio/compiler`           | `@gmitch215/folio`         | `LoopPlan`, `PrepareOptions`, `PreparedContext`, `PreparedProgram`, `prepare`, `prepareContext`                                       |
| `@gmitch215/folio/remote`             | `@gmitch215/folio/workers` | all 9 names                                                                                                                           |
| `@gmitch215/folio/host`               | `@gmitch215/folio`         | `FolioHost`, `HostArtifact`, `HostLimits`                                                                                             |
| `@gmitch215/folio/managed`            | `@gmitch215/folio/workers` | `FolioLane`, `ManagedArtifact`, `ManagedFolio`, `ManagedLaneTransport`, `ManagedReport`                                               |
| `@gmitch215/folio/pages`              | `@gmitch215/folio/memory`  | `MemoryPageOwner`, `PageDirectory`, `PageDirectoryOptions`, `PageOwner`, `PageScope`, `PageVersion`, `ResidentPageLease`, `pageBytes` |
| `@gmitch215/folio/bake`               | `@gmitch215/folio/boot`    | all 25 names                                                                                                                          |
| `@gmitch215/folio/tasks`              | `@gmitch215/folio`         | all 13 names                                                                                                                          |
| `@gmitch215/folio/slices`             | `@gmitch215/folio`         | all 9 names                                                                                                                           |
| `@gmitch215/folio/fold`               | `@gmitch215/folio`         | `FoldChunk`, `FoldOptions`, `adler32Combine`, `chunkRanges`, `crc32Combine`, `ctrAdvance`, `foldChunks`                               |
| `@gmitch215/folio/context`            | `@gmitch215/folio`         | `ContextRange`, `ContextResetError`, `ContextResetReport`, `InstanceCheckpoint`                                                       |
| `@gmitch215/folio/affine`             | `@gmitch215/folio`         | all 24 names                                                                                                                          |
| `@gmitch215/folio/certify`            | `@gmitch215/folio`         | all 11 names                                                                                                                          |
| `@gmitch215/folio/ownership`          | `@gmitch215/folio`         | all 19 names                                                                                                                          |
| `@gmitch215/folio/ownership-redirect` | `@gmitch215/folio`         | `OwnershipRedirect`, `OwnershipRedirectError`, `RedirectErrorCode`, `RedirectStats`, `ownershipRoute`, `redirectOwnership`            |
| `@gmitch215/folio/ownership-slices`   | `@gmitch215/folio`         | `OwnershipSliceRunOptions`, `OwnershipSlices`, `OwnershipSlicesError`, `ownershipSlices`                                              |
| `@gmitch215/folio/router`             | `@gmitch215/folio`         | all 24 names                                                                                                                          |
| `@gmitch215/folio/certified`          | `@gmitch215/folio`         | all 9 names                                                                                                                           |

### Added

- `@gmitch215/folio/memory` with `governGrowth(memory, { capBytes, onRefuse })`. It refuses any
  `memory.grow` whose final size would pass `capBytes` by throwing `RangeError`, so an Emscripten guest's
  `emscripten_resize_heap` returns failure and the guest reports out of memory, with the memory left at its
  size. The cap sits on `grow` because the glue tries 1.2 times the current size first, which a cap on the
  requested size would let through.
  Governors stack, and `restore()` runs in reverse install order.
- `@gmitch215/folio/continuation` runs a Wasm guest across Durable Object alarm events. `runSlice`
  restores the last checkpoint when the isolate changed, commits at the end of every budget-stopped
  event and re-arms the alarm. `saveCheckpoint` and `loadCheckpoint` write only the 64 KiB pages whose
  hashes changed, into `sqlCheckpointStore` (one row per 1 MiB group by default) or
  `memoryCheckpointStore`. `cpuSignal` reads the platform CPU warning from an exported
  `__instance_signal` word. A checkpoint that fails its hash check throws `CheckpointError`.
- `runSlice` detects a killed attempt. It writes and flushes an attempt row before the guest runs; the
  next event in a new isolate that finds the row with no commit after it halves the budget (never
  below `initialBudget`), stops doubling and returns `{ lost: { k, from, to } }`. `CheckpointStore`
  gains an optional `flush`, and `sqlCheckpointStore` takes a `sync` option that provides it.
- Experiments for Durable Object storage resets and memory accounting: `alarm-discipline` (alarm moves
  inside an event), `alarm-retirement` (which alarm shapes turn an isolate retirement into a reset),
  `commit-ladder` (commit size), `idle-floor` (idle restart rate), `memory-ladder` (which allocations
  count toward the memory limit) and `growth-governor` (the cap on a PHP guest). Each README states its
  instrument, sample counts and limits.
- `@gmitch215/folio/memory` exports `ElasticRegion`, `AsyncElasticRegion`, `sqlHolder`, `peerHolder` and
  `peerStore` for memory larger than one window. A region keeps a fixed set of chunk frames, fetches a missing
  chunk on access, writes a dirty chunk back with a raised version, and refuses a chunk whose holder
  copy is stale or missing with `StaleChunkError`.
- `@gmitch215/folio/workers` exports `LanePool`, `serveLane` and `TaskTable`, a durable pool of tasks for
  Durable Object lanes. Tasks are rows in the coordinator's SQLite; lanes on other objects claim them by
  RPC under a lease, run `registry[name](args)` and complete them, and a task whose lane reset is replayed
  when its lease ends, up to `maxAttempts`. A result is written once per task id, and `fold` joins results
  in id order. The pool flushes an enqueue, a claim and a completion before anything depends on it, and
  `resume()` continues after a coordinator reset from an alarm. `experiments/lane-pool` holds the
  deployable check, and `model.ts` there projects the pool's speed from a fitted overhead.
- `@gmitch215/folio/workers` exports `Outbox` and `PermanentError`, a durable outbox for effects that
  must not be lost or repeated without notice, on the same task table. Each row has a `kind`, and the
  kind's replay policy (`resend` for at least once, `report` for at most once, `report` by default)
  decides what a successor does with a running row whose lease ended. The effect receives the row id as
  its idempotency key, a `PermanentError` ends a row without a retry, and each row goes claim, flush,
  effect, complete, flush. `TaskTable.enqueue` takes a kind and `claim` takes `policies`; a table made
  before the `kind` column gains it.

- A documentation site built with TypeDoc by `bun run docs:build`: a page for each of the six subpaths
  under `docs/modules/`, study summaries under `docs/studies/`, `docs/getting-started.md`,
  `docs/configuration.md`, `docs/limits.md` and `ADVANCED_USAGE.md`. `bun run docs:check` checks its links,
  anchors and contrast.

### Changed

- The package description and README describe folio as WebAssembly tooling for Node, Workers and
  browsers: shared-memory parallelism, instance resets, boot images and memory caps.

## 1.1.0

### Added

- `@gmitch215/folio/slices` with `SlicePool` and `SliceConflictError`. `run(entry, count, args)` calls an
  exported function over slices of a range on one shared memory, with one private stack per worker for a
  module that keeps a stack pointer global, no copy and no tracking. The caller declares the calls
  independent; `audit: true` replays the slices serially on a copy of the memory and throws when a returned
  value or a byte below the stacks differs.
- `{ share: true }` for `TaskPool.submit`, `run` and `runSync`, which posts a `SharedArrayBuffer` input
  without copying it. The default still copies.
- `restore(strategy, overwrite)` on `InstanceCheckpoint`: ranges the caller rewrites before the next read are
  neither compared nor copied back, and `ContextResetReport` gains `skippedBytes`. `ContextRange` is exported.
- `@gmitch215/folio/fold` with `chunkRanges`, `foldChunks`, `crc32Combine`, `adler32Combine` and
  `ctrAdvance`, which split a CRC-32, Adler-32 or AES-CTR stream across the task pool and join the chunk
  states into the serial result.
- `@gmitch215/folio/certify` with `certifyStream`, `verifyCertificate` and `guardInput`. `certifyStream`
  proves that an exported `entry(state, ptr, len)` is the left fold of one affine byte step for every length
  of at least one byte, by running the function symbolically, and returns a certificate bound to the module
  digest or the reason it refused. It covers unrolled loops with tails, tables the module carries or builds
  on its first call, 64-bit states and internal calls over GF(2), Z/2^w and two 16-bit residues of one
  modulus (Adler-32), and a function that rewrites its input in place gets an `output` proof that byte i
  becomes a fixed function of the original byte and the fold state before it.
- `@gmitch215/folio/certified` with `shareCertified`, `installPrefill`, `serveCertified`, `foldCertified`
  and `reconstructCertified`: a certified function runs once per chunk on workers that read the input in
  place from shared memory, and the end states combine through the certificate's model with no second
  pass. `reconstructCertified` runs a kernel that rewrites its input, starting each chunk at the state the
  model gives it.
- `@gmitch215/folio/affine` exports `probeAffine`, `foldAffine` and the affine model types that the
  certificate carries.
- Iteration route options `iterationReadWindows`, `iterationReadSummary`, `iterationSecondChance`,
  `iterationLogCeiling` and `iterationStall`, all off by default. Slot windows, verdict memory and
  cold-start admission were added to the route. A module-local `call_indirect` table no longer refuses a loop.
- `ManagedFolio` options `ranges`, `runs`, `memo` and `inline`, and the paged, hash-verified `Lease`
  (`src/memory/lease.ts`, with `LeaseMismatch`) for immutable content. Managed lanes ship learned byte ranges,
  answer in runs, track inline in a lane and reuse recorded region results.
- `@gmitch215/folio/ownership` with `certifyOwnership` and `verifyOwnership`. `certifyOwnership` proves
  that a record's scratch window is private under six obligations (state isolation, read before write,
  aliasing, final state, escaping addresses, failure) and returns a window and a copy-out rule or a typed
  refusal. Options cover a prefix-written buffer, a configuration premise, recursion and an allocator mode
  with pointer provenance. `verifyOwnership` re-derives a certificate.
- `@gmitch215/folio/ownership-redirect` with `redirectOwnership` and `ownershipRoute`, which run a certified
  window on per-worker shadow copies on the iteration pool, and `@gmitch215/folio/ownership-slices` with
  `OwnershipSlices` and `ownershipSlices`, which run it in place on the slice pool. The slice route is fail
  closed: on a trap or any failure it publishes nothing and reruns serially, and it refuses a certificate
  that has wild stores.
- `@gmitch215/folio/router` with `Router`, `CertificateCache`, `decide` and `analyzeModule`. The router picks
  the certified summary, the certified window, tracked speculation or serial per call, caches certificates
  and refusals by module digest, backend, checker versions and options, and ends a dispatch after two losing
  dispatches. The ownership and router results on the development drivers are development results: 6 of
  10 drivers certify and the router's development interval does not exclude 1.0. On the frozen final
  corpus of 47 drivers the router missed its gates: geomean 0.899 on x86_64 and 0.900 on arm64 against
  1.20, slowest of the five slowest drivers 0.594 and 0.561 against 0.90, no wrong output in 17,484 rows
  (see the report).
- A second verifier for stream certificates (`scripts/research/certify-verify*.ts`), a counts script
  (`certify-counts.ts`) and the four adversary rounds, with their raw rows under `results/certification/`.
- Research tooling for the elastic-memory study under `scripts/research/` and `experiments/elastic*`: the
  translating pass, the translation tax and duration summaries, the stack-limit check pass, the paging
  governor with an injectable clock, a paging runtime with real eviction, and the live ladder harness.
- Research tooling under `scripts/research/` for the corpus, the lane studies and the rig, and
  `export.ts --manifest` so every study sits under the evidence gate. The report carries a Correctness
  Boundary, a Related Work section and the measured limits of each route.

### Changed

- A refused loop in the iteration route is now re-admitted from the median of its serial block means, not the
  lower of the last two, so records of different sizes no longer hide a loop that wins. The first batch after
  a call that stopped on cost is one iteration per worker, and ordered validation is linear in the pairs
  it checks.
- `ContextResetReport` has a new field, `skippedBytes`, always present and zero without `overwrite`.

The evaluation behind this release, including the gates it missed, is in the
[technical report](TECHNICAL_REPORT.md) and under [results/](results).

## 1.0.1

### Added

- `@gmitch215/folio/context` with `InstanceCheckpoint` and `ContextResetError`, and `prepareContext`
  in `@gmitch215/folio/compiler`, to reset a private instance between independent jobs.
- `adaptiveRouting` pool option. A call shape that keeps replaying runs natively for 16 calls and is
  then probed again. Off by default.
- `snapshotEncoding: 'auto'` for managed lanes, which omits all-zero pages. Off by default, and
  lanes older than 1.0.1 reject its frames.
- `ImageMismatchError` code `start`.
- Examples for routing, context reset, the task pool, boot images and the iteration route.
- An iteration route for `Folio.run`: a function with one countdown loop whose iterations call into a
  function set that may use one stack-pointer global and recursion runs its iterations on workers, on
  private stack slots, with ordered validation and serial replay. It needs a shared `memory` option. The
  first iteration runs on the owner and its measured time, and then the time of each batch, decide whether
  dispatch continues. Pointer and counter updates may sit anywhere at the top level of the loop body, with a
  constant step or a step held in a local that the loop does not write. `ExecutionReport` gains
  `extraction: 'iteration'` and an `iteration` field, and `reason` gains `no-arena`,
  `memory-size-observed`, `import-order`, `workers-unavailable`, `trip-zero`, `no-admission`,
  `log-exhausted` and `frame-carried dependence`. Dispatch ends, and the rest of the loop runs serially,
  when an iteration exhausts its undo log (2,048 write granules), a frame conflict occurs, a batch
  replays more than half of its iterations, or the batches lose to the serial time.

### Changed

- The managed snapshot limit defaults to 31 MiB, down from 32 MiB. The frame limit defaults to the
  snapshot limit plus 1 MiB, capped below the 32 MiB Workers RPC argument limit. A frame over the
  limit is not sent, the call runs at the owner, and the fallback diagnostic names the frame size and
  the limit. At 32 MiB every lane call used to fail after the frame was built.
- A program with no plan, an eligible loop and a shared host `memory` dispatches under
  `parallel: 'auto'`. `parallel: 'off'` and a host memory that is not shared keep the serial run.
- `captureImage` compares table slots by function identity, so the table references are copied
  before boot on the same instance.

### Fixed

- `bakeModule` accepted a module whose start function then ran again over the restored heap.
- A `TaskPool` audit compared a changed caller buffer against the submitted copy and raised a false
  `TaskConflictError`. A `SharedArrayBuffer`-backed input is now copied before it is posted.

### Unchanged defaults

`minimumRegionWork` (200,000), the dense snapshot encoding, worker counts and transaction budgets.
A program that already had a plan keeps it.

The evaluation behind this release is in the [technical report](TECHNICAL_REPORT.md) and under
[results/](results).
