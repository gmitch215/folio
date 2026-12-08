# Technical Report: A WebAssembly Toolkit for Capacity, State and Parallel Execution

Folio runs larger and longer WebAssembly programs in JavaScript runtimes. A program in a host meets
three limits it knows nothing about: one thread, a memory cap, and a call or isolate that ends and
takes its state with it. Folio works on the running instance and leaves the program as compiled.
It holds memory as derivations and pages it behind a running guest. It checkpoints, resets and
resumes an instance across jobs and Durable Object alarm events, and starts a module from a booted
heap. It also runs native WebAssembly across several V8 isolates over one physical memory
allocation, where a compiler discovers regions of an ordinary program that can run apart and an
ordered validator keeps the serial result. The work targets Node, browsers, workerd and Cloudflare
Workers with Durable Objects.

The report covers four areas: capacity, state, compute and reach. They were measured separately,
each on its own instrument, and they are not one combined system. [Derived Memory](#derived-memory)
holds the capacity work: an engine that priced memory offline, the library built on it, and a paged
interpreter. [Continuation Across Invocations](#continuation-across-invocations) holds the state
work. The execution sections hold the compute work.

This document is the engineering reference. It records what the library does, which platform limits
shape each backend, what every route costs, and which claims the evidence does not support.
`src/` holds the library, `tests/` the gate, `scripts/` the build, measurement and analysis tools,
and `experiments/` the deployed and local Cloudflare probes. `results/` holds the raw samples, the
exact source snapshots and the deterministic summaries behind every figure. Each figure names the
instrument that produced it, because a Node wall clock, a deployed `cpuTime` reading and a platform
tail event are not interchangeable.

---

## Executive Summary

Folio has four areas of work. Each was measured on its own instrument, and the areas are not one combined system.

| Area     | The limit it addresses                                  | Best measured result                                                                                                                                                     | Section                                                                    |
| -------- | ------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------ | -------------------------------------------------------------------------- |
| Capacity | a memory cap smaller than the program's heap            | a translated PHP interpreter ran a 238 MiB heap in 22 MiB of frames plus a derived pool, same output (Node); checkpoints write 6.87x fewer bytes than a plain page store | [Derived Memory](#derived-memory)                                          |
| State    | a call or isolate that ends, and a boot paid every time | a baked after-render image cuts open plus first render from 1,247 ms to 373 ms; a guest runs across alarm events and commits only changed pages                          | [Continuation Across Invocations](#continuation-across-invocations)        |
| Compute  | one thread                                              | **7.519x** elapsed speedup on eight pinned workers over one shared allocation, 4.87% extra CPU work                                                                      | [Measurements: CPU Scaling and Taxes](#measurements-cpu-scaling-and-taxes) |
| Reach    | one runtime at a time                                   | managed Workers and a portable client, all 39 deployed rows exact                                                                                                        | [Managed Cloudflare Deployment](#managed-cloudflare-deployment)            |

The compute area has three execution backends.

| Backend         | Where it runs                          | Memory model                                | Best measured result                                                                                      |
| --------------- | -------------------------------------- | ------------------------------------------- | --------------------------------------------------------------------------------------------------------- |
| Node            | co-located `worker_threads` isolates   | one physical allocation, zero copy          | **7.519x** elapsed speedup on eight pinned workers, 4.87% extra CPU work                                  |
| Managed Workers | named Durable Object lanes, JSPI owner | copied frozen snapshots, ordered validation | **1.618x** end to end (four lanes, binary fetch); **2.0x to 9.7x** SQLite shards, declared merge          |
| Browser Run     | Chromium Web Workers                   | one physical 256 MiB Wasm allocation        | **3.449x** automatic extraction at eight workers on the Free plan; earlier explicit partitions **3.874x** |

| Subject                                                       | Measured                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            | Instrument                                                                                                                                                         |
| ------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| Physical sharing across isolates                              | additional RSS **3.871 MiB** for four isolates on a touched 64 MiB backing, against **259.930 MiB** for copied buffers                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              | Node 26.10.0, `results/memory/sharing/`                                                                                                                            |
| One unannotated entry on several CPUs                         | **7.619x** at eight workers on a compute kernel, CPU ratio 1.037, 207 byte-exact samples                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            | Ryzen rig, `results/execution/scaling/`                                                                                                                            |
| Normally inlined C, automatic region discovery                | **7.519x** median at eight pinned workers; **5.636x** unpinned                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      | Ryzen rig, `results/execution/placement/`                                                                                                                          |
| Streaming workload                                            | stops improving near four workers (3.497x at four, 3.474x at eight)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 | same sweep family, shared memory system                                                                                                                            |
| Managed Workers, deployed                                     | all **39** rows exact, 64 regions, 2/4/8 distinct module UUIDs per row                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              | deployed account, `experiments/managed/runs/cfw-folio-managed-a627504d/`                                                                                           |
| Ordinary Worker lanes, deployed probe                         | four service-bound lanes showed about 2.8x of observed wall-time overlap on a 4 ms kernel, not a guarantee of parallel CPU, and the overlap does not reproduce at 100 ms of CPU per call (see Lane Concurrency); range-only transfer holds 2.6x to 3.1x from 128 KiB to 8 MiB while a full copy falls to 0.22x; no Folio code ran                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   | Free account, `results/managed/ordinary-worker-lanes/`                                                                                                             |
| Lane concurrency, deployed                                    | at 100 ms of CPU per call, four service-bound Worker lanes take 4.07 times one lane's wall (fully serialized), four Durable Object lanes take 1.42 times (CPU over wall 0.94 to 0.98); 1,381 invocations                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            | deployed account, `results/managed/lane-concurrency/`                                                                                                              |
| Range lanes, deployed                                         | an 8 MiB arena ships 0.20% of a snapshot's bytes; at 65,536 rounds on Durable Object lanes the warm run is 1.98x to 2.00x faster than serial with fuel 1e9, and 0.84x to 0.90x at the default fuel, where the owner runs everything serially after 100,000,000 back-edges                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           | deployed account, `results/managed/range-lanes/`                                                                                                                   |
| SQLite shards on Durable Object lanes, deployed               | 1,000,000-row table at 4 and 8 shards: range scan 2.04x and 2.40x, group-by 5.34x and 9.68x, like 2.35x and 2.75x, join 2.76x and 4.10x, top-10 2.76x and 3.78x of the serial time; 178 samples all equal to the unsplit serial result; group-by exceeds the shard count because a smaller table runs faster per row on one thread (cause not isolated)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             | deployed account, `results/managed/sqlite-lanes/`                                                                                                                  |
| Affine state recovery from a binary                           | the operator of six streaming update functions (CRC-32, CRC-32C, CRC-16, CRC-64, a multiplicative hash, an LCG) recovered by probing in 525 to 585 calls and 7 to 42 ms, three refusals (FNV-1a, Adler-32, SHA-256 compression); exact mode 1.45x to 2.83x at eight workers on 64 MiB on the quiet rig (an earlier loaded-laptop run gave 2.0x to 3.2x) with the serial state in every sample, including a function that fools the probe                                                                                                                                                                                                                                                                                                                                                                                                                            | Apple M2 Pro at load 5.8 to 7.1, directional (see Affine State Recovery)                                                                                           |
| Certified stream folds                                        | a symbolic proof that a compiled stream function is the fold of one affine byte step for every length and split: all 7 valid compiled subjects certified (CRC-32C, CRC-16, CRC-64, a hash, an LCG, miniz CRC-32 and Adler-32 over two residues) plus 4 kernels that rewrite their input in place, all 14 split-sensitive constructed modules refused, 506 of 519 in-class valid red-team modules certified, no certificate in 1,096 red-team modules or in 3,492 round-three modules disagrees with execution after the fixes, and two adversary rounds and two code reviews each found a false certificate that is fixed; one pass on shared memory at eight workers 3.4x to 4.1x at 8 MiB and 4.7x to 6.8x at 64 MiB at a CPU ratio of 1.02 to 1.10, with wide session ranges                                                                                     | Ryzen rig; ground truth is sampled execution, the checker is not formally verified and both reviewers share the author's model family (see Certified Stream Folds) |
| Exact chunked CRC-32, Adler-32 and AES-CTR                    | one 64 MiB stream at eight workers on a loaded laptop: 4.25x, 5.00x and 3.69x, outputs equal to serial and to `zlib` and `node:crypto`; the quiet rig gave 3.45x for the hand-derived CRC-32 combine over the same size (Affine State Recovery)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | Mac at load 8 to 13, directional (see Exact Chunked Recurrences)                                                                                                   |
| Browser Run, deployed                                         | eight workers, **40000** exact atomic increments, 256 MiB arena, growth and zero fill                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               | deployed account, `experiments/browser/runs/cfw-folio-browser-0e66d825/`                                                                                           |
| Cross-isolate shared memory through managed Worker RPC        | refused in both directions; `MessageChannel` refuses SAB                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            | deployed capability probe                                                                                                                                          |
| Stock workerd to the Node host                                | four distinct Folio threads, all 131072 bytes exact, i64 and void results exact                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | Miniflare on workerd 1.20260815.1 and again on 1.20261019.1                                                                                                        |
| Real consumer artifacts                                       | tinyimg (809,683 bytes) and machine core (4,303 bytes) match native returns and every memory byte                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   | `results/compatibility/integration/admitted.json`                                                                                                                  |
| Independent PHP and Drupal tasks                              | **7.65x** median regenerating 31 pages on ten private contexts (n=20), process CPU 1.087x; **7.06x** for eight concurrent renders; **7.58x** for eight named tasks inside one request                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               | Ryzen rig, `results/php/regeneration/`, `php/requests/`, `php/intra-request/`                                                                                      |
| Cold start of a booted Wasm PHP interpreter                   | a baked after-render image cuts open plus first render from 1,247 ms to 373 ms (70%) locally, renders equal to a booted context in 80 of 80; deployed as static assets it cuts the first request of a fresh site that matches the pack by 60 to 72% of cpuTime (n=5 per run, two runs) and, on PHP 8.5.12, 72% again (n=5); the `/bootphase` re-boot rows (8.5.2: 19% to 33% less cpuTime; 8.5.12: 9% more cpuTime and 40% more wall time) measure an instrument that rebuilds a second kernel; the serve path after a drop, which is what a host runs after an eviction, takes 555 ms of cpuTime baked against 989 ms plain on PHP 8.5.12 (44% less, n=4 per arm, paid account) and a cold boot after a real eviction 682 and 799 ms against 1,751 and 2,035 ms (n=2 per arm); as data segments it exceeds the upload limit; a site with edited config boots plain | Mac, `results/boot/php-852/`; Free plan account, `experiments/bootimage/`                                                                                          |
| One uncached Drupal render, automatic extraction              | no speedup: 0.87x to 1.02x, zero workers dispatched; no independent sibling work found (best 1.004)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 | M2 Pro, `results/php/serial/`, `analysis/span-validation/`                                                                                                         |
| Independent corpus, record level (30 drivers, quiet rig)      | automatic admission wins 7 and admits 17; explicit private contexts win 26; the slice pool, where the caller declares the records independent, runs 20 exact at 1.94x to 3.88x and fails the output check on 10 that share an allocator or statics; geometric mean 0.98, 1.89 and 2.10 over the 30                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  | See [Record-Level Corpus](#record-level-corpus)                                                                                                                    |
| Independent corpus, native parallel-for baseline (38 drivers) | the same drivers compiled natively with a parallel-for at eight threads: 3.46x geometric mean, output equal on 37; the best exact wasm mode per driver reaches 2.80x, 0.81 of native                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                | See [Final Corpus and Baselines](#final-corpus-and-baselines)                                                                                                      |
| Independent corpus, held out (8 drivers, six new projects)    | explicit private contexts win all 8 (1.94x to 3.96x); automatic admission wins 1 (BLAKE2, 1.84x) and the slice pool is exact on 2; a serial-work gate fitted on the 30 failed on them                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               | See [Held-Out Workloads](#held-out-workloads)                                                                                                                      |
| Independent corpus, automatic extraction, single call         | on 21 kernels from nine projects, default admission dispatches no worker; forced admission makes all 11 kernels that receive regions 108 to 45,645 times slower                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | Ryzen 9 9900X and M2 Pro, `results/corpus/`                                                                                                                        |
| Independent corpus, explicit tasks                            | 18 of 21 kernels reach 2x or more on eight batched `TaskPool` workers with learned-page reset, 8 of 21 with the checkpoint reset                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    | Ryzen 9 9900X, `results/corpus/reset-policies/`                                                                                                                    |
| Outside program, BLAKE3 1.8.7                                 | one task per input on the explicit route reaches 2.5x to 3.3x at eight workers; default admission reaches 2.4x to 3.1x (32 x 4 MiB) and 2.0x (128 x 256 KiB) through the iteration route, 1.00x before, and forced admission is 0.40x to 0.51x; the same route gains 1.7x to 2.1x on SHA-256 with a helper per input and nothing on LZ4                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             | Ryzen 9 9900X, `results/corpus/blake3-consumer/`, `results/corpus/iteration-route/`                                                                                |
| One 64 KiB AES-CBC decrypt call, explicit grains              | 2.1x to 2.7x at eight workers with a 1 MiB private context, 0.7x to 0.9x with the 8 MiB corpus layout                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               | Ryzen 9 9900X, `results/corpus/single-call-grain/`                                                                                                                 |
| Baked Drupal lifecycle                                        | 830.5 ms to 444.7 ms elapsed (1.90x), process CPU 0.56 of native, compile through first render                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      | M2 Pro, 15 paired rounds, `results/boot/lifecycle/`                                                                                                                |
| Derived memory, offline engine run                            | 78,916 snapshots (4,054.6 GiB) priced and round-tripped with no failure; derived checkpoints 419.5x against 29.8x for page hashes over 3,269 chains; a live direct tier did not pay (8.4% of reads)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 | See [Derived Memory](#derived-memory)                                                                                                                              |
| Derived memory, library                                       | frames equal the engine's native sizes on 1,746,495 pages; decode 1.21 us median; checkpoint chains write 6.87x fewer bytes and hold 4.76x fewer than the plain store; a restore into the planned smaller memory lowers the platform meter by 44.0 MiB, 90.8% of the plan                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           | See [Implementation Measurements](#implementation-measurements)                                                                                                    |
| Derived memory, paged interpreter                             | the translated interpreter ran a 238 MiB heap in 22 MiB of frames plus a derived pool with identical output (Node, 42 runs); a Thunder cache flush completed exactly at 512 frames; the net resident saving with the derived store counted was 17 MiB against 91.0 MiB native (local workerd, stock Drupal, n=3)                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    | See [Implementation Measurements](#implementation-measurements)                                                                                                    |

The corpus holds library kernels and no full application. See
[Independent Corpus](#independent-corpus).

The v1.1 work added an ownership certificate and a router, a second verifier and fourth adversary round for stream certificates, and an elastic-memory study. Every gate measured so far is unmet. The ownership certificate covers 6 of 10 drivers against a locked line of 8. The router's development geomean is 1.209 with an interval that does not exclude 1.0, and on the frozen final corpus it misses both speed gates: geomean 0.899 on x86_64 and 0.900 on arm64 against 1.20, slowest of the five slowest drivers 0.594 and 0.561 against 0.90, with no wrong output. Three unmodified outside programs gain nothing. Software translation at default tiering misses its gate on every PHP route, the managed page plane misses its gates on the two Free plan days it ran (10 and 11 November), and no deployed fix completes the failing Thunder routes. Each section names the mechanism that closed and the objective that stays open.

### What Decides the Design

**Sharing is a host property.** V8 can attach several wrappers to one backing store. Ordinary
Worker RPC drops the backing-store table before delivery, `MessageChannel` refuses it, and managed
Workers expose no way to create parallel agents over one allocation. Physical sharing therefore
needs a host Folio controls: Node `worker_threads`, a self-hosted runtime, or a browser.

**The original stack is the continuation.** Folio does not serialize Wasm frames. JSPI suspends the
original Wasm stack while regions run elsewhere, so scalar carry, branches, nested calls and host
effects keep their native semantics.

**Dependencies are validated, not assumed.** Regions with a proved footprint run directly. Others
run on private overlays over a frozen base and commit in original order, with replay on conflict.

**Copying is the managed cost.** The managed route copies one frozen snapshot per lane batch and
measured 1.618x end to end including setup, a serial oracle and close. With those removed, a later
operation at width four reads about 1.7x faster than native on a 128 KiB arena, a margin within the
measurement noise, and 0.71x on an 8 MiB arena (Costs, Snapshot Limits and State Loss). Fan-out may
pay for a small arena reused across operations, and the data does not resolve it.
Copying whole arenas will not scale past the owner's memory.

---

## Scope and Acceptance

The acceptance answer is "Arbitrary input; preserve serial dependencies." It means Folio accepts
any valid program the host engine accepts, with its required host bindings, and on the routes that
validate keeps the serial result. The routes that take a caller declaration (task pool, slice pool,
chunked recurrences, declared merge) keep the contract in Correctness Boundary. It does not make
an unknown dependency a proved serial one, and it does not promise that every program speeds up.

The input domain is WebAssembly supported by the host engine. It is not arbitrary JavaScript, and
it is not machine code without an adapter. A JS runtime compiled to Wasm can own its guest heap,
and an emulator can provide decoded blocks and explicit machine state. Required imports remain the
program's host ABI. No claim covers joining independent JS or Wasm GC heaps through linear memory.

Extraction has explicit admission rules (see Region Extraction). Nothing here claims that a finite
test corpus proves every optimizer transformation correct, that every safe region is recognized, or
that every accepted program is faster.

| Objective                                            | Status                                                                                                                                                                                                                                                                                                        |
| ---------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Physical zero-copy backing across distinct isolates  | Implemented and measured on Node: native handle trace, aliasing, atomics, RSS controls, growth, lifetime                                                                                                                                                                                                      |
| One entry automatically uses several CPUs            | Final unannotated inlined C: 7.519x median, eight pinned workers, exact full memory                                                                                                                                                                                                                           |
| Engine-valid Wasm input accepted                     | Original native instance retained; bytes, ArrayBuffer and Module inputs, memories, opaque refs, initialization, async effects                                                                                                                                                                                 |
| Dependence preservation                              | Ordered validation and replay, byte overlaps, trap prefixes, budget fallback; scalar carry stays native                                                                                                                                                                                                       |
| General automatic region extraction                  | Native CFG coordinator, inline numeric-memory spans, pure call regions, ordered state and effect boundaries                                                                                                                                                                                                   |
| Managed Workers CPU fan-out                          | Deployed; eight distinct module UUIDs; platform CPU overlap observed                                                                                                                                                                                                                                          |
| Workerd execution route                              | Portable client plus authenticated host; stock workerd to four Node isolates                                                                                                                                                                                                                                  |
| Physical shared memory through managed RPC and ports | Refused in deployed tests; the execution host is the workaround                                                                                                                                                                                                                                               |
| Real consumer compatibility                          | tinyimg and machine core match native; no full consumer adapter                                                                                                                                                                                                                                               |
| PHP boot and real Drupal render                      | Local prepared coordinator proved with shipping glue, ROM and SQLite; single owner region, zero worker dispatch; no shared-PHP-heap claim                                                                                                                                                                     |
| Automatic extraction on independent programs         | 21 library kernels from nine projects: default admission dispatches no worker, and forced admission is slower for all 11 kernels that receive regions; no full application tested                                                                                                                             |
| Explicit independent tasks on private contexts       | 18 of 21 kernels reach 2x or more with learned-page reset and 8 of 21 with the checkpoint reset (Ryzen, eight workers); the caller names the boundaries                                                                                                                                                       |
| Iteration route on an outside program                | BLAKE3 1.8.7 unmodified: default admission dispatches the file loop on workers with ordered validation, 2.0x to 3.1x on the Ryzen machine; SHA-256 with a helper 1.7x to 2.1x; LZ4 and the plain SHA-256 loop gain nothing; one loop shape, shared host memory                                                |
| Ordinary Worker lanes                                | Deployed probe on a Free account: observed wall-time overlap about 2.8x at four lanes on a 4 ms kernel, which does not reproduce at 100 ms (service-bound lanes serialize, Durable Object lanes overlap); range-only transfer holds 2.6x to 3.1x while a full copy falls to 0.22x at 8 MiB; no Folio code ran |
| A real workload speeds up on managed Workers         | SQLite shards on Durable Object lanes with a declared merge: 2.0x to 9.7x on a 1,000,000-row table, 178 samples exact; the automatic route is refused or slower (Architectural Boundaries)                                                                                                                    |

---

## Mechanism and Correctness

The usage guides for these mechanisms are [Core](docs/modules/core.md) and [Pools](docs/modules/pools.md).

### Physical Sharing

Each isolate gets its own wrapper around the same native backing store. It keeps its own instance,
VM stack, globals, tables and JS heap. The allocation is neither duplicated nor moved away from its
creator.

On Node 26.10.0 the sender retains `GetBackingStore()` and the receiver builds another SAB wrapper
from the same native handle [1][2]. V8 keeps the allocation alive while backing-store references
remain [3]. The mutation, lifetime and copy-control probes test the observable consequences of
that implementation.

### Region Extraction

The fast path recognizes whole void countdown entries with affine i32 parameter updates. It accepts
inline scalar temporaries when every read of a written local is dominated by a write in the same
iteration, merges conditional definitions by intersection, and preserves Wasm operand order,
including `select` and `local.tee`. It refuses reads of the changing remaining count, extra
control-variable mutation, escaping or nested control, and scalar carry. A refusal records analysis
coverage. It does not assert that no parallel algorithm exists.

The generalized compiler (`src/execution/extract.ts`) outlines contiguous inline scalar-memory statements
with numeric live-ins. Modified locals must have no reads outside the span and must be definitely
assigned before reads on every admitted path. Branch targets stay inside the region. These rules
exclude scalar carry across repeated invocations, because capturing a stale local on each loop
iteration would be wrong. The same path extracts discarded calls to transitive effect-free numeric
functions, and tracks loads, stores and bulk operations inside a region.

Region admission is static. `prepare` estimates each candidate in instruction units and keeps it at
its owner below `minimumRegionWork`; see Static Admission and the Native Fallback. A module with no
admitted region gets no control plan and runs as the original Wasm, unless it has one eligible
countdown loop and a shared host memory (see The Iteration Route).

The original Wasm engine remains the coordinator. It runs branches, nested loops and calls,
switches, reductions and return values. Helpers evaluate operands in native order, then join
pending regions before canonical memory, global state, growth, host effects or opaque calls.
Opaque calls run with native execution forced, so synchronous reentry cannot spawn untracked work.
Start and data initialization run once in this instance, and workers hold only the outlined or
pure function closure plus the imported shared arena.

JSPI suspends the original stack during joins [4]. Numeric-result controller exports get an
internal promising wrapper; reference-returning exports keep their original ABI. Raw exports and
serial paths select the original bodies through an imported mode global. The generated barrier and
poll cross into JSPI only while an imported `pending` global is raised, which the coordinator does
when a region is queued. Float region arguments are
reinterpreted to i32 or i64 before crossing JS and worker messages, so operands keep their bits. A
native coordinator trap drains earlier queued regions before it surfaces, and bounded polling
prevents an earlier queued trap hiding behind later unbounded control flow.

### Ordered Speculation

Queues hold at most 16 regions per participating worker, and one message carries one lane. Each
worker runs its lane against the frozen base with a separate overlay per region. All lanes finish
before the first commit. Commits and replays follow original region order.

1. Workers read a frozen canonical allocation and keep private byte writes. Reads see their own
   earlier writes, and external reads are tracked.
2. All speculative workers stop before any canonical commit.
3. Regions validate in order. A preceding write that intersects a later read forces replay against
   the committed state. Blind writes commit in order, and byte granularity catches partial and
   unaligned overlaps.
4. A validated trap commits that region's preceding writes, throws at the ordered head and discards
   later speculative results.
5. Fuel or tracking exhaustion discards the overlay. If tracked replay also exhausts, the original
   native head and the rest of that batch run serially.

The lane shares one retained tracking allowance across its results and is not multiplied by
16, and exhausted later jobs return empty sentinels. A failed snapshot allocation or growth keeps
native execution: an optimization resource refusal never becomes a Wasm trap. The same fallback
covers explicit `runAll` batches whose shared-mirror refresh fails before dispatch.

For deterministic admitted instructions, equal externally sourced reads imply the same region
computation, so ordered writes and return values match serial execution. Fuel lets a region stuck
on stale state yield to the native head. It does not make a nonterminating program terminate. The
design follows established ordered speculative execution [5].

A native guard additionally proves complete memory footprints, finite loops and nontrapping i32
arithmetic for the kernels it admits. Runtime checks reject bounds violations, pointer wrap and
every cross-region read/write or write/write overlap before concurrent canonical writes. Guarded
payload execution has no per-access translation, private overlay, byte log or commit copy.

### Loop Iterations

A function with one countdown loop whose iterations call into a function set has a second route, on Node
with a shared host memory. The owner module is rewritten so that the loop is one host call. The host runs
iteration 0 itself as the serial program's first iteration and times it. It dispatches the rest in batches
of up to 32 iterations, each worker running an iteration on its own 32 KiB stack slot over the same
shared allocation. Inline marks record each read (64-byte granules) and each write (32-byte granules), and
the first write to a granule saves its 32 prior bytes in an undo log. Writes land in place, so validation
checks write-after-read and write-after-write as well as read-after-write between the iterations of a
batch. The first iteration that fails, and every later one in its batch, is rolled back from the undo logs
and replayed serially at the owner. Once an iteration fails, the workers start no further iteration of that
batch.

The owner frame needs its own check, because every iteration works on a copy of it. An iteration that reads
a frame byte before writing it, where an earlier iteration of the batch wrote that byte, is a conflict.
The shadow is byte-exact, and each kept iteration's frame writes are copied into the owner frame in order, so
the next batch starts from the serial frame. The guarantee covers dependences through heap bytes and owner
frame bytes. It does not cover a read of stack below the owner frame, where a callee frame holds whatever an
earlier call left, or an imported host function that touches memory, which the marks do not see.

Dispatch follows the measured time of iteration 0 and of each batch. A loop whose remaining serial time is
below the dispatch floor runs serially. After a batch, dispatch ends when the undo log was exhausted, a
frame conflict occurred, more than half of the batch replayed, two batches in a row did not beat the serial
time of their iterations, or one batch took 1.5 times as long as that serial time. The rest of the loop then
runs serially and the report names the reason (see The Iteration Route).

### Related Mechanisms

Hardware thread-level speculation detects violations and buffers speculative state in the memory
system. Steffan and Mowry extend cache coherence to detect dependence violations and keep
speculative state in the primary data caches [21] (first two pages read). Multiscalar
assigns tasks to a ring of processing units, forwards register values around the ring and tracks
memory in a shared structure [22] (first two pages read). Folio needs no hardware
change. Its unit is a Wasm region run by an isolate, its speculative state is a private byte overlay
over a frozen base, and validation runs in original order at the owner. LLVM's vectorizer versions a
loop with a runtime pointer-overlap check and runs the scalar loop on overlap [13]. Folio's native
route does the equivalent with a dispatch-time disjointness check after the guard has proved the
shape (see Region Extraction), and its speculative route runs with no proof and validates
afterwards. Hydra [5] is the closest hardware precedent. Its hardware forwards writes from earlier threads to later
ones, records each processor's reads to find true dependence violations, and discards speculative
data and restarts the thread on a violation (sections 3 and 4, read in full). Folio forwards nothing
between regions. A region reads a frozen base and writes a private byte overlay, and the owner
validates results in original order and replays a region whose reads touch a byte that an earlier
committed result wrote. Software systems use forwarding as well. Rundberg and Stenstrom [23] have
each thread write a local copy of shared data, forward a value from a lower-numbered thread, and flag
a violation when a thread writes a variable that a higher-numbered thread has already read (first five
pages read). Software multi-threaded transactions [24] have each sub-transaction replay the buffered
stores of earlier sub-transactions and check conflicts with a value-based trace at commit time (first
five pages read). Rundberg checks each access as it happens, the transaction system checks at commit,
and Folio checks each region once, in order, when its result reaches the owner. No source on
speculation specific to WebAssembly was found.

### Resource Limits and Recursion

The equivalence argument covers admitted deterministic instructions and their instruction-defined
traps. Engine resource exhaustion is a separate boundary: native stack capacity, allocation failure
and process termination vary with placement and instrumentation. Folio does not promise identical
resource-limit thresholds in every isolate. A review found this through recursive calls, so direct
and mutually recursive call components keep their original bodies at the owner with ordered
joins before entry. Whole-module legacy tracking refuses recursive call graphs. Tests cover native
stack exhaustion and its exact preceding writes.

### Contract With the Host

The host gives Folio exclusive access to the arena while a run is active. External writes or
growth, concurrent raw-export calls, and callbacks that mutate tracked state outside this protocol
break the contract. Prepared plans are trusted build artifacts, and Node JS imports are trusted
host code. They are not a tenant sandbox.

---

## Memory and Program State

The usage guide for the memory subpath is [Memory](docs/modules/memory.md).

| State or operation                            | Behavior                                                                                      | Beyond the optimized path                                       |
| --------------------------------------------- | --------------------------------------------------------------------------------------------- | --------------------------------------------------------------- |
| Shared wasm32 linear bytes                    | One physical backing across Node workers                                                      | Remote memory needs an explicit ownership and transport backend |
| i32 scalar memory, narrow and unaligned       | Byte-exact tracking, guarded native subset                                                    | Unproved footprints use validation                              |
| i64 scalar memory                             | Signed and unsigned narrow reads, all store widths, bit-exact overlay                         | Typed i64 helper ABI                                            |
| f32 and f64 memory                            | Reinterpreted around integer helpers; NaN payloads and signed zero preserved in copied memory | No intermediate Number conversion for stored bits               |
| Numeric return values                         | Scalar and tuple transport, NaN bit metadata where structured clone canonicalizes             | Opaque identities stay native                                   |
| memory.copy and memory.fill                   | Complete bounds before mutation, memmove ordering, bounded tracking                           | Large speculative operations fall back at the native head       |
| Start and data initialization                 | Coordinator initializes once; worker module has neither                                       | Source module owns initialization                               |
| Mutable globals, tables, funcrefs, GC objects | State stays in the original instance; controlled accesses join preceding regions              | Owner handles or explicit lowering could widen coverage         |
| Atomics, size and grow, SIMD memory           | Coordinator and opaque boundaries keep semantics; growth joins first                          | Guarded lowering could admit more computation                   |
| Memory 64 and multiple memories               | Native path with original declarations                                                        | Wide address ABI and per-memory read/write sets                 |
| Owned, unshared memory                        | Original identity, buffer kind and detachment kept; workers share a snapshot                  | Copy once per batch; report copied bytes                        |
| Imported memory                               | Allocate declared wasm32 limits or use a supplied binding                                     | Compiled Module and memory64 limits need explicit bindings      |
| externref and JS identity                     | Values stay at the native call site                                                           | Owner-side capabilities or an explicit guest heap               |
| Host exceptions and effects                   | Drain preceding regions, run once at the owner, keep exception identity                       | Native Wasm stack with JSPI is the continuation                 |
| JSPI suspension                               | Explicit suspending imports and promising exports                                             | No suspension through arbitrary synchronous JS frames           |
| C linear stacks, TLS, allocator state         | Owner keeps opaque and global state                                                           | Concurrent mutation needs disjoint stack or TLS ownership       |
| Cancellation                                  | Worker termination joined; repeated close shares the join                                     | Native partial writes need checkpoint restoration               |

No hard 190 to 200 MiB cutoff exists in the library. Native allocation limits, the module's
declared maximum and the host's memory budget apply. A shared 256 MiB backing on Node does not
prove that a managed provider accounts it once or fits it inside four 128 MB isolate budgets.
Logical address space, committed memory, RSS and provider quota are four different quantities.

An ordinary source memory needs an explicit copy into the worker group before speculative batches,
and committed writes update the owner and the mirror. `memoryMode` and `snapshotBytes` report the
difference. A singleton region at an observation boundary runs at its owner, which avoids both the
message and the snapshot.

Memory that the host owns, such as checkpoints, boot state and cold regions, can also be stored as
derivations instead of bytes, and a heap can be restored into a smaller memory than it ran in. A guest's
own loads and stores cannot be redirected that way, because nothing traps when a page is missing
([Derived Memory](#derived-memory)).

A dropped guest's memory can also go to its successor. An isolate holds the old memory until V8 runs
a full collection, so a guest booted again in the same isolate used to hold two heaps. `MemoryPool`
keeps a weak reference to the dropped memory and hands it to the next guest, whose module imports its
memory (`importMemory`). It avoids the overlap and does not shrink either memory
([Reusing a Dropped Memory](#reusing-a-dropped-memory)).

---

## Measurements: Physical Sharing

Ryzen 9 9900X, Node 26.10.0 with V8 14.6, `nice 19`. Raw sets and exact source
snapshots are in `results/memory/sharing/`, `results/memory/large-arena/` and `results/memory/large-repeat/`.

| Control                                                        | Result                                                                              |
| -------------------------------------------------------------- | ----------------------------------------------------------------------------------- |
| Attach one touched 64 MiB shared backing to four isolates, n=3 | additional RSS median 3.871 MiB [3.773 to 3.961]                                    |
| Give four isolates copied 64 MiB buffers, n=3                  | additional RSS 259.930 MiB [259.523 to 260.004]                                     |
| Attach a 256 MiB shared backing                                | about 4 MiB attachment overhead                                                     |
| Wasm atomics plus disjoint ordinary stores                     | 40,000 atomic adds and all ordinary outputs exact                                   |
| Shared growth                                                  | new pages visible and zero-filled through fresh views; old views keep stale lengths |
| Creator exits                                                  | backing stays usable from 4 of 4 surviving holders                                  |

RSS alone does not prove identity. The native-handle implementation, bidirectional mutation,
atomic contention and the copied-buffer control together separate sharing from coincidentally
equal copies. None of this implies zero total private overhead per isolate.

The earlier combined C proof used one unannotated entry over 67,108,864 words, one 268,500,992-byte
shared allocation and a separate expected-output copy used only for verification. All 14 measured
whole-allocation comparisons passed.

| Combined 256 MiB proof, n=7 per arm | median [observed range]      |
| ----------------------------------- | ---------------------------- |
| Serial elapsed                      | 38.985 ms [38.916 to 39.229] |
| Automatic four-isolate elapsed      | 10.625 ms [10.536 to 14.105] |
| Paired speedup                      | 3.663x [2.766 to 3.699]      |
| Total CPU ratio                     | 1.063 [1.054 to 1.069]       |
| Process CPU over elapsed            | 3.896 [2.958 to 3.932]       |

---

## Measurements: CPU Scaling and Taxes

The sweep uses the same unannotated C entry, one shared arena and a serial oracle. CPU affinity
4 to 11 spans eight distinct physical cores on this host (the earlier mask 4,6,8,10 supplied four).
Workers may migrate inside the mask; individual pinning is not claimed. The governor stayed
`powersave`, services kept running and priority was `nice 19`.

Two warmup rounds precede nine rotating measured rounds per arm. Initialization, worker
construction, reference creation and the full byte comparison sit outside the timed span.
Planning, guards, dispatch, join and optional profiling sit inside it. All 207 samples compare the
complete 268,500,992-byte allocation exactly and none was discarded. Peak process RSS was
1,137.20 MiB, which includes several idle pools and the reference allocations. One-minute load
ranged 0 to 0.44. The fixture SHA256 is
`7891b9c96268aef30999ac335abe3ac6f3646d9d1f565c8d5e9365e047abb726`.

| Compute: 4096 words, 32768 mixes | Elapsed median | Paired speedup [range] | Total CPU ratio | CPU / wall |
| -------------------------------- | -------------: | ---------------------: | --------------: | ---------: |
| Untouched serial                 |     150.706 ms |                      1 |               1 |      1.000 |
| Two native workers               |      76.191 ms | 1.976 [1.952 to 1.987] |           1.009 |      1.995 |
| Four native workers              |      38.591 ms | 3.903 [3.892 to 3.932] |           1.017 |      3.974 |
| Eight native workers             |      19.780 ms | 7.619 [7.525 to 7.705] |           1.037 |      7.899 |
| Four tracked workers             |      41.398 ms | 3.640 [3.550 to 3.661] |           1.070 |      3.889 |

More isolates unlock more simultaneous CPU when cores and independent work exist. Eight workers
did about the same computation in one eighth of the time. They did not reduce total CPU work.

With S as serial time over parallel time, R as parallel CPU over serial CPU and A as parallel CPU
over parallel time, A equals S times R times (serial CPU over serial time). The earlier 3.663x
speedup and 1.063x CPU ratio imply about 3.89 simultaneous CPU equivalents, or 91.57% of the
four-core ideal, with 6.274% extra work. The compute result reaches 95.23% of the eight-core ideal
with 3.65% extra CPU. Products of separately summarized medians are approximations, not per-sample
identities.

| Streaming 256 MiB, one mix per word | Elapsed median | Paired speedup | Total CPU ratio |
| ----------------------------------- | -------------: | -------------: | --------------: |
| Untouched serial                    |      38.777 ms |              1 |               1 |
| Two workers                         |      20.415 ms |          1.898 |           1.040 |
| Four workers                        |      11.096 ms |          3.497 |           1.097 |
| Eight workers                       |      11.166 ms |          3.474 |           1.791 |

Compute scales to eight while streaming stops near four. That fits a shared memory system or cache
contention, but no bandwidth or stall counters were collected, so no causal breakdown is claimed.
`maximumWorkers` exposes the cap per run; four is the better choice for the streaming case.

| Cost, compute case                       | Four native |    Four tracked |
| ---------------------------------------- | ----------: | --------------: |
| Longest worker active elapsed, median    |   38.428 ms |       39.418 ms |
| Sum of worker thread CPU, median         |  150.959 ms |      155.655 ms |
| Run elapsed minus longest worker, median |    0.128 ms |        2.085 ms |
| Validation, median                       |           0 |        0.245 ms |
| Commit, median                           |           0 |        0.488 ms |
| Tracked read and write bytes             |     0 and 0 | 16384 and 16384 |

The residual includes dispatch, receipt, scheduling, orchestration and log serialization.
Validation and commit sit inside it, and sums of medians need not equal a median total. Profiling
is opt-in so ordinary jobs do not pay for it.

On the generalized path `workerWallMs` and `workerCpuMs` hold per-region observations. The
no-replay harness knows its round-robin placement and sums each lane before taking the longest.
Taking the largest single region would undercount worker time, and the public arrays do not carry
enough lane metadata to rebuild arbitrary replay schedules.

Tiny jobs lose to dispatch overhead. For a 4096-word stream in the profiled large-arena sweep, raw
execution took 0.01089 ms, the four-worker pool's automatic serial route took 0.02490 ms, and
forced tracking took 3.47807 ms. Work thresholds avoid the large tracking tax but not the API cost,
and microsecond values depend on timers and cache state.

Implemented levers: whole-range native guards remove per-access tracking and commit copies;
pools reuse modules, instances and shared backing; work thresholds keep small proved kernels at
the original entry; `maximumWorkers` limits contention; fuel and byte budgets bound failed
speculation; profiling makes a routing mistake measurable. Further levers have prerequisites and
need matched tests: range or page interval logs instead of per-byte sets, transferable compact
commit logs, guarded SIMD and bulk kernels, NUMA-aware placement, chunk and load-balance tuning,
and learned worker counts per workload.

### Generalized C Entry

`tests/c/generalized.c` compiles to 511 bytes at `-O2` with inlining on. It has branches, a count-up
loop, an inlined compute kernel and a scalar return carried across iterations, with no
caller-defined chunks or access annotations. The compiler discovers 64 dynamic regions while the
owner computes the scalar. Each sample runs 64 words with 2097152 mixes in a 268500992-byte
arena. Two warmup rounds precede seven rotating measured rounds, and all 45 executions compare the
whole arena and return against untouched native execution.

| Normally inlined C, n=7 per arm | Elapsed median | Paired speedup [range] | Total CPU ratio | CPU / wall |
| ------------------------------- | -------------: | ---------------------: | --------------: | ---------: |
| Untouched serial                |     150.485 ms |                      1 |               1 |      1.000 |
| One-worker native route         |     150.555 ms |                  1.000 |           1.000 |      1.000 |
| Two workers                     |      77.759 ms | 1.937 [1.902 to 1.941] |           1.037 |      2.008 |
| Four workers                    |      39.125 ms | 3.832 [2.180 to 3.877] |           1.031 |      3.954 |
| Eight workers                   |      31.827 ms | 4.721 [3.830 to 4.909] |           1.051 |      5.021 |

This is tracked speculation with zero replays and fallbacks, shared canonical backing and zero
snapshots. Four-worker validation and commit medians are 0.015110 and 0.020590 ms; eight-worker
medians are 0.011690 and 0.016300 ms. Eight-worker lane wall times exceed their thread CPU times,
which motivated the placement check below. Peak RSS was 1690.637 MiB, with five comparison arenas,
a verification copy and 14 worker wrappers across pools. Source artifact SHA256 is
`9169ad33306925c9d9a890a8049a8c1e1670464bcff78e0be11da78054b0cc19`, the measured
`source.tar.gz` is `868554729acdc86b9183c7862753fd26a17fc81ac6747c4af1d8a96b18736f66`, and the raw
`control.jsonl` is `ba815a8e1b60d2febe695061fc04cc1c4ce5dec30ccb907db5c4b0a68d10becf`.
`scripts/analyze/control.ts` regenerates the summary. This is a different workload from the
207-sample sweep, so the speedups are not a matched before and after.

The initial `results/execution/control-pilot/` run stays on record separately. Its eight-worker median was
7.437x with a 4.979 to 7.575x range, but it predates the final lane-budget, allocation-fallback and
idle-lifetime fixes and is not substituted for the final implementation.

### Worker Placement

`results/execution/placement/` tests the final production source and the same C artifact. Each
width reuses one pool for both placement arms. Linux worker TIDs are found before and after pool
creation, checked to belong to this process and verified after every affinity change. Unpinned
workers may use CPUs 4 to 11; pinned workers each use a distinct physical core in that mask.
Affinity commands and full-memory checks sit outside timed intervals. Two warmup rounds and seven
rotating measured rounds give 72 exact executions (56 measured), and every return and all
268500992 bytes match untouched native execution. No sample was discarded.

| Workers / placement | Elapsed median | Paired speedup [range] | CPU work / serial | CPU / wall |
| ------------------- | -------------: | ---------------------: | ----------------: | ---------: |
| Serial oracle       |     150.676 ms |                      1 |                 1 |      1.000 |
| Two, unpinned       |      77.738 ms | 1.935 [1.665 to 1.943] |             1.031 |      1.995 |
| Two, pinned         |      77.992 ms | 1.935 [1.927 to 1.941] |             1.033 |      1.996 |
| Four, unpinned      |      41.962 ms | 3.595 [2.357 to 3.866] |             1.030 |      3.710 |
| Four, pinned        |      39.148 ms | 3.853 [3.824 to 3.861] |             1.030 |      3.968 |
| Eight, unpinned     |      26.627 ms | 5.636 [3.438 to 6.354] |             1.058 |      5.982 |
| Eight, pinned       |      20.062 ms | 7.519 [6.349 to 7.550] |             1.049 |      7.893 |

Pinning improves the eight-worker paired result by 1.215x median [1.188 to 2.032]. The largest
per-lane gap between wall time and thread CPU falls from 3.543 ms to 0.871 ms. Worker CPU and total
process CPU stay similar, so placement recovers elapsed concurrency without reducing arithmetic
work. The earlier `results/execution/placement-pilot/` run stays intact (eight-worker paired median
improvement 1.291x, with a slower paired sample in the 0.739 to 1.552 range). The final run has no
slower eight-worker pair, but seven pairs do not establish a universal improvement. Per-core procfs
counters use 10 ms ticks, so no scheduler or hardware-stall attribution is claimed.

Pinning is a verified Linux probe mechanism. Node's Worker API has no affinity parameter, so it
cannot be a portable default. A production host can apply native thread placement under its own scheduler.
Worker caps, batching, singleton routing and shared arenas do not depend on affinity.

Final run: peak RSS 1699.129 MiB, minimum free RAM 24293.6 MiB, one-minute load 0 to 0.37. Source
archive SHA256 is `7390d5558f8c2b39d58152a52b2a8b33a31cdbfe545eecd1b4f394413cfbc634` and the raw
`affinity.jsonl` is `def380244cf05c12866462c091a1f8276980dcfa3b57575b8afa947d657521a8`. All 12
production source files and their built output matched that archive byte for byte when the run
was recorded (`results/execution/source/manifest.json`). The repository was formatted with Prettier and
documented with TSDoc afterwards, which changed whitespace, import order and comments only. The
measured sources remain in each set's source archive, and the full gate passes on the formatted
tree.

---

## Managed Cloudflare Deployment

The usage guide for the managed backend is [Workers](docs/modules/workers.md). The scaling results are summarized in [Parallel Execution](docs/studies/parallel-execution.md).

### Capability Probe

`experiments/cloud/` holds the first deployed probe. Its bundled Wasm atomic control uses the
freestanding C build and compiles nothing at request time. Each deployed run was bounded to three
external requests, at most 57 Worker and Durable Object invocations and zero SQL or storage calls,
and nothing enabled a paid plan. Two measured runs used at most 114 invocations. The published
Free allowance is 100,000 Durable Object requests and 13,000 GB-s a day [6].

| Deployed mechanism                       | Observation                                                                 |
| ---------------------------------------- | --------------------------------------------------------------------------- |
| Ordinary byte RPC                        | exact independent copy: recipient 17 to 29, caller stays 17                 |
| Same-isolate SAB clone                   | bidirectional aliasing                                                      |
| Bundled C Wasm atomic control            | exact                                                                       |
| MessageChannel SAB                       | explicitly refused                                                          |
| SAB and shared Memory as RPC arguments   | unable to deserialize cloned data                                           |
| SAB and shared Memory as RPC returns     | unable to deserialize cloned data                                           |
| Ordinary Memory and MessagePort over RPC | clone or serialization refusal                                              |
| Eight CPU lanes                          | eight distinct module UUIDs, exact checksums, no co-residency observed      |
| Account cleanup                          | delete-class migration, then script deletion; resource lists equal baseline |

Corrected telemetry run `cfw-folio-6f050255` kept two measured rounds after one warmup. Coordinator
spans for K=1, 2, 4, 8 were 122.5, 67.5, 45 and 32.5 ms (medians), with eight-lane paired speedups
of 3.968x and 3.588x. The first run's 195.5 ms serial baseline and 4.775 to 5.405x ratios stay on
record; different runs are never combined into one matched speedup. Workers clocks freeze during
synchronous JS, so a lane's own `Date.now` delta is not CPU telemetry [7]. The tail captured 38 of
45 lane events and every incomplete row is marked. One complete eight-lane row used 127 ms of
platform CPU inside 31 ms of coordinator wall time (4.097 CPU over wall, 3.719 after subtracting one
millisecond per lane for resolution). Missing events are never invented. This shows CPU overlap and
says nothing about memory sharing.

The sanitized summary is `results/portability/capabilities/deployed.json` and the local workerd control is
`results/portability/capabilities/local.json`. Raw tails, baselines and logs live in the ignored
`experiments/cloud/runs/`. Both successful runs restored the one pre-existing Worker and namespace
exactly.

### What Blocks Sharing on Managed Workers

At workerd release v1.20261019.1 (commit `781048bc05cb205c92e503c1062ef3266ab959b5`), JSG local
cloning keeps a `shared_ptr<v8::BackingStore>`. Worker RPC keeps serialized bytes and drops the
shared backing-store array, so the receiver has no matching handle. `MessageChannel` refuses
shared backing stores outright, and the `worker_threads` shim does not create an execution agent
[8][9][10][11]. The deployed failures agree with these source boundaries.

Three independent blockers follow. RPC loses the backing-store table. `MessagePort` rejects SAB and
only entangles ports inside one isolate. Managed Workers expose neither process-local placement nor
a scheduler for parallel agents over one allocation. Enabling `nodejs_compat` changes available
APIs and polyfills, and `worker_threads`, `vm`, `cluster`, `child_process` and `v8` stay stubs.
The Free and Paid plans show no difference in these semantics in anything measured here; the
published limits (128 MB per isolate, no threads) are the same for both.

| Route                                       | Physical sharing                                    | Required work                                                                                               |
| ------------------------------------------- | --------------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
| Folio Node execution host                   | Between its co-located isolates                     | Transport, authorization, admission and lifetime exist; the consumer registers artifacts and bindings       |
| Self-hosted workerd arena channel           | Native building block identified, adapter not built | Retain handles in a process-local authenticated channel; add a separately scheduled isolate group           |
| Managed Workers with copied owners or pages | None                                                | Ownership, coherence, resumable guest accesses and a production adapter; never label copied pages zero-copy |

A native workerd adapter needs a tenant-scoped arena registry, an unforgeable membership
capability, same-process placement, retained backing-store lifetime, growth coordination,
cancellation and explicit physical and private accounting. It must reject remote and cross-tenant
attachments, and revocation stops new attachments while existing native references run down.
Managed JS cannot install this registry through the tested RPC interface. That is a missing host
capability and says nothing about whether V8 can share memory.

### Managed Coherent Backend

`src/managed/index.ts` with `src/remote/frames.ts` (`@gmitch215/folio/workers`) runs entirely in managed Workers
and Durable Objects. The coordinator and its JSPI stack stay in a Durable Object. It sends bounded
binary region batches and a frozen memory snapshot to named lane objects, and validates results in
order. The memory is copied and kept coherent, and none of it is shared. Neither route depends on Node
compatibility creating operating-system threads.

Final run `experiments/managed/runs/cfw-folio-managed-a627504d/`: all 39 rows pass (13 warmups,
26 measured). Every parallel row discovers 64 regions, has zero replay, native or transport
fallbacks, and matches the native scalar and all 131072 memory bytes. Two, four and eight lanes
report 2, 4 and 8 distinct module UUIDs in every measured row. JSPI is present and exercised by the
extracted coordinator.

| Transport                   | Two lanes | Four lanes | Eight lanes |
| --------------------------- | --------: | ---------: | ----------: |
| Batched RPC bytes           |  473.5 ms |   370.0 ms |    358.0 ms |
| Binary fetch                |  472.5 ms |   353.5 ms |    357.0 ms |
| Streamed binary fetch       |  537.5 ms |   398.5 ms |    360.0 ms |
| Persistent binary WebSocket |  453.0 ms |   381.0 ms |    357.5 ms |

Medians of two samples. Serial is 572.0 ms [570 to 574]. Each timed row includes preparation, lane
admission, a serial oracle and joined close, so these are end-to-end figures. The best paired
improvement is 1.618x (four-lane binary fetch). They are not isolated kernel speedups, no
aggregate CPU claim is made, and every raw sample and byte count stays in the result files.

The backend copies a whole frozen arena per lane batch, with a default snapshot limit of 31 MiB.
The request frame limit defaults to the snapshot limit plus 1 MiB, capped 4 KiB below the 32 MiB
Workers RPC argument limit, and a frame over it is not sent: the call falls back to the owner and
the diagnostics name the frame size and the limit (see Costs, Snapshot Limits and State Loss). It has no distributed page ownership, residency
leases or native memory larger than the owner's budget. WebSocket events need `binaryType = 'arraybuffer'`; the default blob events produced
invalid frames and correctly triggered native fallback.

Earlier attempts stay in their own cleaned-up run directories. The first hit route propagation
(404) before any workload ran, which now has an unauthenticated readiness check ahead of the
protected call. The second finished three exact serial rows and then found the prepared pool gone
on a later RPC. The final `runPrepared` keeps preparation, execution and close in one owner
invocation, so nothing assumes in-memory state survives between independent calls. A cleanup
timeout was recovered with `experiments/cleanup.ts`, and account scripts and namespaces match
baseline.

### Costs, Snapshot Limits and State Loss

[The phase study](results/managed/phases/README.md) preserves four request arrangements that failed
to retain owner state and a final direct-invocation cohort: 32 of 32 operations exact at 128 KiB and
8 MiB, widths 2 and 8. Instrumented lifecycle wall ratios run from 0.841x to 1.419x and include
setup, an oracle, diagnostics, four operations and close. Stored event recovery supplies
deduplicated CPU, which includes the oracle and diagnostics and does not isolate region compute,
validation or transfer. An account-wide, lagged duration increment does not establish an
attributable bill, so no price is stated.

**Snapshot size.** At width four, 128 KiB and 8 MiB arenas complete 16 of 16 operations exact, and
the bytes sent per automatic operation equal the width-two figures. At 16 MiB the automatic
operations complete through the lanes with no fallback and 67.1 MB sent per operation, and larger
snapshots use tens of MiB of wire traffic per operation. At 32 MiB, which was the default snapshot
limit, every lane call fails: the serialized frame is 33,554,540 bytes against the platform's 32 MiB
limit for RPC arguments, so all four operations complete exact through native fallback. The usable
snapshot on this backend is below 32 MiB by the frame header, so a 32 MiB default could not be
used. The default is 31 MiB, the encoded frame size is checked before a frame is sent, and unit
tests cover a frame at the limit and one byte over it for two program shapes with different header
sizes and for sparse encoding. A deployed run at the 31 MiB default is not measured. CPU for the width-four and large-snapshot runs
was not recovered.

**Operation cost.** The [operations study](results/managed/operations/README.md) removes the oracle,
diagnostics and close from the timing. It runs invocations with 0, 1 and 5 operations after the same
setup at width four and differences the counts, with stored invocation CPU for the entry, owner and
lane events (35 of 36 invocations complete). At 128 KiB a later automatic operation uses 304 ms of CPU
against 211 ms natively (1.44x) and sends 0.54 MB. Its wall time reads 155 ms against 267 ms (1.72x),
but that margin is as large as the setup jitter and is indicative only. The
owner waits 344 to 574 ms for the first automatic operation and 97 to 158 ms for later ones. At 8 MiB
a later operation takes 599 ms against 425 ms natively (0.71x) with 676 ms of CPU against 405 ms and
33.6 MB sent, so the measured window is a small arena reused for several operations. Three
invocations per count do not resolve wall differences below a few hundred milliseconds, and no price
is stated.

**State loss.** The [state-loss analysis](results/managed/state-loss/README.md) asks why the owner
lost state in the separate-request arrangements. Routing is excluded: the object identifier never
differs from setup's in any later operation. The owner's in-memory state is replaced, and the module
identifier changes in 14, 15 and 45 later operations of three arrangements and in none of 56 direct
calls inside one invocation. A run of the separate-request arrangement with a 65 s wait after
starting tail still loses state in all 4 native cells (the owner runs the workload itself) and in
none of 4 automatic cells, where the three older arrangements lost 20 of 96 failures in automatic
cells. That fits tail-induced replacement for the automatic cells and leaves the native-cell loss
unexplained: it correlates with 0.3 s to 0.6 s of owner CPU per operation and does not depend on
memory size. A reusable session on this backend cannot assume the owner's state survives between
requests, and should rebuild it from the request or run every operation in one invocation. Module
identifiers are not isolate identities.

**Sparse snapshots.** `snapshotEncoding: 'auto'` omits all-zero pages from a frame. It is exact in
unit tests and has no deployed measurement, so the default stays `dense`, and lanes from 1.0.0
reject sparse frames.

### Ordinary Worker Lanes

The [ordinary-worker-lanes study](results/managed/ordinary-worker-lanes/README.md) asks two questions
about lanes that are plain Workers joined by service bindings, with no Durable Objects. It is a
feasibility probe with a known kernel, and no Folio code ran.

**Overlap.** Four concurrent lanes ran CPU work with a serialization index of 1.42 (1.0 is full
overlap and 4.0 fully serialized), an observed wall overlap of about 2.8x on a Free account. That is
what this account did over 14 rounds; it does not guarantee parallel CPU execution across
Workers. The platform documentation says service-bound Workers run on the same
thread by default, and a local workerd process gave 0.99 to 1.01 for a similar shape (see One workerd
process runs CPU-bound requests one at a time). The cause of the disagreement was not isolated. A
later run with calls of about 100 ms and 380 ms (Lane Concurrency) does not reproduce the 1.42: four
service-bound Workers ran serially there. The result holds for a 4 ms kernel and does not carry to
longer calls.

**Transfer.** Four partitions of 16 KiB in an arena of 128 KiB, 1 MiB or 8 MiB compared a full-arena
copy per lane with a range-only copy and a retained copy. The full copy fell from 2.64x over one
resident lane at 128 KiB to 1.03x at 1 MiB and 0.22x at 8 MiB. Range-only and retained stayed at 2.6x
to 3.1x, with 0.2% and 0.05% of the full copy's payload at 8 MiB and digests equal. Bytes sent
drive the copy cost of the managed backend on this route.

The kernel declared its ranges. Folio knows a footprint before a call only for guard-proven kernels,
so general programs still need a way to bound what a region touches, plus ordered validation,
conflicts and replay, none of which this run exercised. The measurement is wall time on one account
and location; seven of 168 requests returned 503, and CPU and price were not measured. This supports
a scoped follow-up and is not a managed speedup.

### Lane Concurrency

The [lane-concurrency study](results/managed/lane-concurrency/README.md) repeats the overlap
question with CPU calls of about 100 ms and 380 ms, on a paid account, and adds Durable Object
lanes. The overlap index is the wall of four calls at once over the wall of one call, with the
empty-loop cost removed; 1.0 is full overlap and 4.0 is serial.

| Lane type                                         | Index at 100 / 380 ms | Lane CPU over wall |
| ------------------------------------------------- | --------------------- | ------------------ |
| four service-bound Workers                        | 4.07 / 3.87           | 0.27               |
| one Worker called four times                      | 4.13 / 3.94           | 0.28               |
| four Durable Object instances                     | 1.42 / 1.42           | 0.94 / 0.98        |
| four Durable Objects with distinct location hints | 1.86 / 1.81           | 0.57 / 0.83        |
| four direct top-level requests                    | 1.84 / 1.48           | 0.99 / 1.00        |

Service-bound Workers ran CPU work serially for calls of 100 ms and longer. The platform
documentation says they run on the same thread of the same server by default, and this run agrees
with it. Durable Object instances overlapped: four calls took 1.4 times as long as one. Location
hints moved the objects to other data centers and added round trips without improving overlap. The
managed lane transport therefore uses Durable Objects, and `FOLIO_RANGES_LANES=do` selects them in
the range harness. One account and one coordinator location produced these figures, and they are
what the platform did over 12 repetitions.

### Range Lanes

`ManagedFolio` option `ranges` replaces the full snapshot per lane call with byte ranges. The owner
keeps the canonical memory and is the only committer. A footprint cache keyed by export and
arguments records the ranges a region read and wrote. A lane call ships those ranges, plus 4 KiB
pages of margin, to a lane that runs the tracked module on a private memory that is zero outside
them. The lane returns its read set, its writes and any read outside what it received. The owner
recomputes escapes from the returned read set and never trusts a lane's own flag. An escape widens
the footprint and retries, up to three rounds, and then falls back to a snapshot or to serial
execution. A lane that predates the protocol rejects the frame.

The [range-lanes study](results/managed/range-lanes/README.md) ran a partitioned kernel (four 16 KiB
partitions per wave, an integer mixing step repeated `rounds` times per word) on four lanes, deployed
on a paid account. At an 8 MiB arena every returned sample was exact, ranges shipped 0.1% to 0.2% of
the snapshot's bytes, and a 32 MiB arena ran where snapshot mode cannot send it.

| rounds | lanes           | serial   | ranges warm | serial over warm |
| ------ | --------------- | -------- | ----------- | ---------------- |
| 1,024  | Workers         | 135 ms   | 233 ms      | 0.58             |
| 4,096  | Workers         | 431 ms   | 396 ms      | 1.09             |
| 16,384 | Workers         | 1,683 ms | 1,212 ms    | 1.39             |
| 16,384 | Durable Objects | 1,796 ms | 1,105 ms    | 1.62             |
| 65,536 | Durable Objects | 7,349 ms | 3,702 ms    | 1.99             |

Medians over zero and random fill, three measured rounds, and the 65,536-round row with `fuel` raised
(Speculative Fuel). On Durable Object lanes the speedup grows with the kernel's length, and the
owner's CPU fell to 78 to 81 ms against 6.5 s for the serial arm. The 65,536-round row is the first
managed result in this report where lanes beat serial execution of the same program by a wide
margin. The kernel touches two memory words per 4,096 rounds of arithmetic, so the row measures
transport and overlap and carries no tracking cost. Corpus kernels behave differently
(Managed Corpus Transfer). Four Durable Object lanes could overlap up to about 2.8 times by the
concurrency run, and 2.0 times was observed; the gap is not explained. Lane CPU for Durable Object
calls did not arrive through `wrangler tail`, so those rows carry owner CPU and wall only.

### Speculative Fuel

A tracked lane call carries a fuel budget of back-edges (`ManagedFolio` option `fuel`, default
100,000,000, at most 1,000,000,000). A call that exhausts it reports `exhausted`, and the owner runs
that call natively, which stays exact. A 65,536-round call needs about 268 million back-edges. With
the default every call exhausted, the report counted four fallbacks, and the owner ran the kernel
serially while the lanes did wasted work: 0.84 to 0.90 of serial wall, with owner CPU equal to the
serial arm's. Raising `fuel` to its maximum for the run, with the default unchanged, gave 1.99. The
exhaustion path is correct and costs the lane time twice, so a caller that knows its calls are long
should pass `fuel`; sizing it from a measured first call belongs to admission and is open.

### Managed Corpus Transfer

The corpus kernels that win on the iteration route lose on managed lanes. Driving the record-level
corpus through `ManagedFolio` with ranges and in-process lanes on a laptop (directional) gave
three results.

**Seven of 27 bulk drivers run as one region per record**, all exact: CRC-32, Adler-32, xxHash32,
xxHash64, LZ4 decompress, and three drivers rebuilt with per-record contexts (jsmn, AES-CBC encrypt,
MD5). They need `minimumRegionWork` set to 0, since default admission finds no region in any of the
27, and a call tree free of shadow-stack frames. Kernels with frames inside the call tree fall into
thousands of tiny regions (33,809 per record for SHA-256).

**The cost is per tracked address.** The managed lane ran each tracked load and store through a
JavaScript call, and `src/execution/transaction.ts` kept a `Set` of read addresses and a `Map` of writes, one
entry per byte. A lane spent 115 to 810 ns per tracked address against about 3 ns serial, so each
driver ran 43 to about 1,000 times slower per record than serial and no batch size paid. Ranges
shipped 6 to 16 times fewer bytes than a snapshot and wall time did not change.

**Tracking inside Wasm cuts the lane cost, and run encoding cuts the owner cost.** A lane has private
memory, so the iteration route's inline marks need no shared memory. With `inline` on, the lane runs
the inline-tracked module and reports bytes that changed, and lane cost per record fell 6 to 23
times (CRC-32: 7,113 to 593 us). The owner then spent 0.8 to 5.5 ms per record decoding and checking
addresses one at a time. With `runs: true`, reads and writes travel as sorted `[start, length]`
runs, escapes and conflicts are interval operations, and writes commit as bulk copies. Owner cost per
record fell to 22 to 90 us (CRC-32 1,193 to 55, LZ4 5,297 to 49, AES 1,433 to 27, MD5 1,065 to 22,
jsmn 926 to 90). A frame from a lane that predates runs is still decoded, and an unknown version is
refused by name. All 96 sweep rows over eight drivers were exact in callout and inline lanes with
address and run encoding.

A model of wall per record at width `W` as owner cost plus lane cost over `W` puts CRC-32 at 0.80
(width 4) and 1.58 (width 64) of serial wall, MD5 at 0.88 and 2.98, and AES at 0.42 and 1.90. The
other drivers stay below 0.4 because their lane cost per record is 17 to 29 times serial. That model
leaves out per-request and transport cost, and no deployed measurement of a corpus kernel exists, so
none of this is a managed speedup. The remaining term is the cost of tracking each access inside the
lane, which is the same term that limits the Node route.

### SQLite on Durable Object Lanes

SQLite was never written to run in parallel, and the managed corpus transfer above shows the cost of
making a tracked lane look like one. Sharding avoids tracking altogether. The
[sqlite-lanes study](results/managed/sqlite-lanes/README.md) splits a 1,000,000-row, 52,772,864-byte
table by rowid range into 4 or 8 shards, each held warm by its own Durable Object with a private
SQLite instance (a freestanding 1,003,837-byte Wasm build). The owner sends a query to every shard at
once and merges the partial results with a merge declared for that query: counts and sums add, group
tables merge, top-10 lists merge. A query with no declared merge, such as a recursive CTE or
`CREATE INDEX`, is refused. Median client wall over 12 repetitions on a paid account:

| Query           | Serial (whole table, one object) | 4 shards | 8 shards | Speedup at 4 / 8 |
| --------------- | -------------------------------- | -------- | -------- | ---------------- |
| range aggregate | 192.6 ms                         | 94.5 ms  | 80.2 ms  | 2.04 / 2.40      |
| group by        | 2,208.4 ms                       | 413.4 ms | 228.2 ms | 5.34 / 9.68      |
| LIKE scan       | 253.2 ms                         | 107.7 ms | 92.0 ms  | 2.35 / 2.75      |
| join            | 480.6 ms                         | 174.4 ms | 117.2 ms | 2.76 / 4.10      |
| top-10          | 799.4 ms                         | 289.4 ms | 211.4 ms | 2.76 / 3.78      |

All 178 returned samples equal the serial result byte for byte, and every arm of a query executes the
same number of SQLite virtual-machine steps (19.0 million for the group-by in all three), so the
shards do the same work in less wall time. Two samples hit an evicted shard, received a 409, and
reloaded it in 1.0 to 1.4 s; they carry no result. The figures describe warm shards: the whole table
loads in about 3.8 s in two parts and each 13 MB shard in 1.0 to 1.15 s. The group-by at eight shards
(9.7x on eight lanes) is above the lane count. Wall per virtual-machine step is about 116 ns in the
serial object and at most about 95 ns per lane in a shard, which fits a smaller working set per
lane. A Node control found that one worker on a one-eighth shard runs 2.2 times faster per row than
one-eighth of the whole-table time, and a page cache sized to the shard did not change it, so about
2.2x of the group-by figure is a single-thread effect of the smaller table whose cause is not
isolated, and the rest is lane overlap.

This is the first measurement in this report of a managed speedup on a real program with an exact
result. It is an explicit decomposition under a declared merge (the declared-contract reformulation
described under Architectural Boundaries), not an automatic one. The automatic route on the same
program loses by a wide margin, and that comparison is in the SQLite section of the corpus.

### Region Reuse

`ManagedFolio` option `memo` records the read set, the write set and the return value of a validated
region and replays them without running it when the recorded read bytes are unchanged. A region is
deterministic given its arguments, its module and the bytes it reads, so equal bytes give an
identical execution, and the recorded writes are applied exactly as a validated lane result would be.
The key is the module's identity, the export and the exact integer arguments. A region that trapped,
exhausted its fuel, was inconclusive or escaped is never recorded. `RegionMemo.probe` counts how
often a (key, read digest) pair repeats without recording anything, so a host can measure repetition
in its own traffic before enabling reuse.

The digest is SHA-256 through the platform's `SubtleCrypto`, about 0.47 ns per byte at 8 MiB. On
the partitioned kernel at 4,096 rounds with 24 records, a hit cost the same as hashing plus the commit
and the hit rate equalled the repeated fraction:

| Repeated records | Speedup over native serial | Speedup over the lane path |
| ---------------- | -------------------------- | -------------------------- |
| 0%               | 0.66 to 1.01               | 0.88 to 1.46               |
| 25%              | 0.91 to 0.99               | 1.14 to 2.05               |
| 50%              | 1.21 to 1.40               | 1.38 to 1.63               |
| 90%              | 4.76 to 5.01               | 6.31 to 7.35               |

Three runs per row on a loaded laptop; the 0% and 25% rows are inside the run-to-run spread. Reuse
beats serial only where repetition is high and a region costs much more than its hash. Hashing the
reads of a record costs more than serial execution for xxHash32, xxHash64, Adler-32 and LZ4
decompress (a computation from the read sizes, not a measurement). With `runs` on, a hit commits as
runs and the coordinator commit per 16 KiB region fell from 1.26 ms to 0.001 ms.

### Leased Immutable Content

`Lease` (`src/memory/lease.ts`) is a paged, hash-verified read-through cache over a remote immutable object.
A manifest holds one SHA-256 per page; a page enters the cache only after it verifies, a mismatch is
refetched once and then refused, and the LRU budget is never exceeded except while a single read
needs more pages than fit. A synchronous `peek` throws `PageAbsent` naming the missing pages, so a
host that can suspend a call (a host with a park mechanism) can await the pages and resume, and an
asynchronous `read` fetches and verifies what is missing. The host decides what to lease and how to
suspend; Folio guarantees that a wrong or stale page is never used. The stock pack mount of a booted
PHP isolate costs 18 to 19 MiB (blob 12.4, index 1.9, resident files 4.0, measured per isolate row on
the platform meter), which is the most this lease can remove. It is not enough alone to move a
booted isolate under the platform's reset line. Per-isolate platform readings taken on a production
application object by its host project show where the rest sits: a bare isolate for that object reads
46.5 to 47.7 MiB with no interpreter, a fresh object in the same worker reads 15.1 MiB, and a booted
idle isolate reads 169.3 to 169.7 MiB, 68.4 MiB over a stock pack at idle (32.6 bare, 35.8 at boot).
A full logical copy of that object loaded into a fresh object reads 15.2 MiB (n=7), as do bisects by
table group, synthetic write history and a 150 MiB allocate and release, so the 32 MiB is not
content. The original object's reading decays with time: 47.5 and 44.8 MiB at 2 to 15 minutes after a
lane, then 15.2 MiB from 14.5 to 46 minutes. The host project's open rule is that an instance that
starts soon after another inherits the residue, and its readings taken inside that window may overstate
the booted cost. A lease covers the 18 to 19 MiB mount and nothing else in that total.

### Browser Run

The usage guide for browser execution is [Browser](docs/modules/browser.md). `experiments/browser/` serves a cross-origin-isolated page from a deployed Worker and drives it
through the Browser Run binding. Run `cfw-folio-browser-0e66d825` passes cross-origin
isolation, eight distinct worker UUIDs, a 256 MiB shared Wasm attachment, 40000 native atomic
increments, bidirectional and cross-worker aliasing, an isolated copied-buffer control, growth and
zero fill. Creator termination is requested and surviving holders keep access; the browser API
gives no termination acknowledgement.

| Elapsed median (three samples) |      owner | one worker |       two |      four |     eight |
| ------------------------------ | ---------: | ---------: | --------: | --------: | --------: |
| Native kernel                  | 119.250 ms | 128.695 ms | 63.620 ms | 30.785 ms | 36.790 ms |

Four workers give 3.874x over the owner. The kernel partitions are explicit, so this proves the
memory and CPU mechanism and says nothing about automatic extraction. No native aggregate CPU meter exists; the
whole session reports 5257 ms and its page 2487.435 ms. Browser JSPI is absent, so the generalized
controller needs a fallback or another configuration before it can use this arena. A compiler-proved
countdown adapter without JSPI bridges it for the guarded subset (Browser Automatic Extraction
Without JSPI). Account resources matched
baseline after cleanup. This result says nothing about ordinary Worker or Durable Object backing
allocations.

---

## Execution Host and Portable Client

An edge Worker can keep its URL and stream a response from a Folio execution host. Sharing happens
inside that host, and the request and result cross a network transport. This moves execution and
does not merge Cloudflare isolate quotas. The usage guides are [Workers](docs/modules/workers.md) for the portable client and [Core](docs/modules/core.md) for the execution host.

`src/remote/index.ts` and `src/node/host.ts` (`@gmitch215/folio/workers` and `@gmitch215/folio`) implement it. The client
uses fetch or service bindings, has no Node imports and compiles no Wasm. The host registers
trusted artifacts and export allowlists, creates real Folio groups, and exposes ordered run, read,
write and close commands. Number bit patterns, BigInts and void values have an explicit codec.
Object identity and executable JS stay at the host.

Each session has an unforgeable random capability and a monotonic sequence. An exact duplicate gets
its cached response, and conflicting duplicates and gaps are refused. Lost success and trap
responses are tested without replaying effects, and `retryPending()` recovers explicitly. The cache
is bounded and in memory, so it gives no exactly-once effects across host restarts. Authorization,
live groups, worker count, request, response, read and write bytes, argument count, idle expiry
and retained sessions are bounded, and disposal joins workers and pending effects before releasing
its admission slot.

Memory admission is an initial check of the accessible backing, including a hidden primary arena
exposed by the coordinator. It is not a hard V8 heap or growth quota: trusted artifact factories
enforce declared maxima, reserve snapshot and private overhead, and account for hidden
allocations.

`experiments/cloud/host-probe.ts` runs the portable module in stock workerd (Miniflare) with a
service binding to the authenticated Node host. Four distinct Folio threads execute the C entry,
all 131072 bytes match an untouched oracle, i64 and void results match, and eight host requests
create and dispose two groups with zero active groups at the end. Evidence:
`results/portability/host/repeated.json` (workerd 1.20260815.1, Miniflare 5.20260815.0-alpha,
compatibility date 2026-08-22, Node 26.8.2), with the earlier `results/portability/host/first.json`,
`second.json` and `checked.json` kept. The probe passes again on workerd
1.20261019.1 and Miniflare 5.20261019.0-beta (`results/portability/host/current-runtime.json`). This route is
tested in local stock workerd. A publicly deployed Worker to host endpoint and its network latency
are not measured.

---

## API and Compatibility Evidence

The package root exports `Folio`, `prepare`, `suspending` and types. `/node`, `/compiler`,
`RemoteFolio` and `ManagedFolio` are exported from `@gmitch215/folio/workers`, and `FolioHost` from `@gmitch215/folio`. Inputs may be source bytes, ArrayBuffer, a compiled
Module or a trusted `PreparedProgram`; a compiled Module keeps its native path because its bodies
cannot be inspected through reflection. Multiple memory imports bind by name, and ordinary wasm32
imported memories can be allocated from their original limits. Owned memory keeps its identity and
buffer semantics, and a coordinator plan can expose its single hidden arena through `memory`.

`run` owns automatic discovery and `runAll` is the lower-level ordered-call API. Reports carry
serial, speculative or native-shared mode, participating workers, region, replay and fallback
counts, a routing reason and optional timing. Generalized runs also report `extraction`,
`memoryMode` and `snapshotBytes`. `inspect(entry)` separates native guards, counted-loop plans and
control-flow plans. A serial report has zero participating workers even when singleton regions were
found and run at their owner.

For JSPI, `suspending(asyncHostImport)` wraps an import and `promising` lists the asynchronous
exports. Wrapping reference-returning exports would change an externref Promise's identity through
Promise assimilation, so they keep the native ABI. Numeric coercions happen once at the original
call site and host exceptions keep their identity. Concurrent runs are refused. Close joins worker
termination and outstanding JSPI calls; a suspended external operation may still need to finish.

Integrated checks cover compiler discovery, private locals and conditionals, scalar carry refusal,
dynamic conflicts, blind and partial writes, guard overlap, bounds and wrap, trap prefixes,
budgets, initialization, growth, imports, refs, async effects, numeric bit preservation and
cancellation. Import accessor order and receivers match native instantiation, and cross-realm
bytes, compiled modules and shared memory keep their native brands.

Real consumer artifacts were compared with original native instances:

| Artifact                             | Result                                                                                                        |
| ------------------------------------ | ------------------------------------------------------------------------------------------------------------- |
| tinyimg 809,683-byte ABI 2 module    | 14 create, fill, invert, size, destroy and free calls; every return and the complete 1 MiB final memory agree |
| Machine 4,303-byte core ABI 1 module | 10 queue, version and reset calls with imported table and globals; return sequence and entire memory agree    |

The generalized implementation repeats the comparisons in
`results/compatibility/integration/admitted.json`. tinyimg image creation runs three regions on two
workers; fill finds 24576 singleton regions that stay local after the singleton routing fix; invert
stays native. No image speedup is claimed. The machine core queue stays serial through `runAll` with its
imported global and table state. This shows artifact compatibility and observed extraction; no full
consumer adapter exists. SHA256: tinyimg
`b6b52b8c2b9341191795d589d2bf8590f728539766c9914f900ae0fe96a914bb`, machine core
`0a92cb8087557b71c763e5aa38c72d17b3cf47fafa67352150df30f2a1340a22`.

Two defects were caught in review before measurement: scalar carry was lost when an outlined local
was captured again on the next iteration, and an earlier queued trap could starve behind infinite
tail recursion. Both have dedicated regressions. tinyimg also exposed missing Binaryen feature flags
for sign-extension and saturating conversions.

### Extraction Coverage

| Case                                     | Current implementation                                                 | Extension that would raise coverage                                   |
| ---------------------------------------- | ---------------------------------------------------------------------- | --------------------------------------------------------------------- |
| Admitted scalar CFG                      | Engine coordinator; nested loops, calls, switches, returns, tail calls | Larger region selection and alias guards                              |
| Inline memory kernels                    | Outlined with capture, remap, local-use and definite-assignment proofs | Full CFG liveness instead of conservative outside-use counts          |
| Scalar carry and reductions              | Original owner stack; independent surrounding regions still extract    | Future-valued scalars and proved scan or reduction transforms         |
| Used callee return                       | Coordinator runs the result dependency; inner regions may extract      | Def-use scheduling of independent later calls                         |
| Globals, tables, allocator, C stack, TLS | Kept at owner; joins before opaque state and effects                   | Owner capabilities, disjoint private stacks or tracked state slots    |
| SIMD, GC and refs, EH and longjmp        | Whole native function boundary                                         | Typed continuation and state lowering                                 |
| Memory 64 and multiple memories          | Original native module and supplied bindings                           | Wide address ABI and memory IDs in transaction sets                   |
| Irreversible host effects                | Join, run once at owner, resume the original stack                     | Consumer-specific effect routing; no generic rollback of external I/O |
| Direct and mutual recursion              | Original native owner; legacy tracking refuses it                      | Resource-aware continuation model                                     |
| Modules Binaryen cannot inspect          | Original native module                                                 | Another frontend                                                      |

An unrecognized feature is an analysis exclusion and never proof of a serial dependency; every
exclusion keeps a working native path. Polly [12], LLVM runtime alias guards [13] and NewAge [14]
remain relevant prior art without being dependencies. A next-input chain that depends on an
unpredictable external response keeps its order, and independent surrounding work can still
overlap. A memory recurrence may admit a proved scan; speculative replay alone need not speed it
up. The proof obligation for each region is captured scalar inputs, complete tracked effects,
ordered validation and observation barriers, exercised by finite differential tests and not by a
formal whole-compiler verification.

---

## Browser Automatic Extraction Without JSPI

`BrowserFolio` (`@gmitch215/folio/browser`) accepts a precompiled original module and trusted
build-time `LoopPlan`/`NativePlan` metadata. One ordinary entry call supplies its address, count
and scalar arguments. The library derives partitions, proves complete byte footprints in bounds
and without wrap or cross-lane write overlap, dispatches them to module workers and joins before
returning. Workers share the original `WebAssembly.Memory`; no snapshot, transaction log, JSPI or
per-load message is used. A two-way atomic marker handshake verifies that every worker attached to
the same physical allocation and restores the marker. Worker instantiation requires reason-free,
initialization-free compiler admission. Other modules and failed guards use the original owner
entry. The caller must exclude external memory mutation during open and execution.

The path was deployed on the **Free plan** account in run `cfw-folio-browser-72ad9035` on
2026-10-20. Chromium reported **no JSPI**, cross-origin isolation and hardware concurrency 4.
The unchanged `program(address, 67, rounds)` call automatically used 2, 4 and 8 workers over a
**268,435,456-byte** physical allocation. Every return and every byte matched the native owner in
all 20 warmup/measured calls; growth to **268,500,992 bytes** also passed. All four pools closed.
The browser session took 22.008 s; the account returned to its baseline of zero Workers and
zero Durable Object namespaces. Raw run files remain ignored under `experiments/browser/runs/`;
the sanitized evidence is `results/browser/extraction/deployed.json`, generated
by `experiments/browser/extraction/analyze.ts` from the retained run.

Three retained samples per arm give exploratory medians of 62.915 ms for the native owner,
61.650 ms for automatic one, 32.620 ms for two, 20.540 ms for four and 18.240 ms for eight:
**1.929x / 3.063x / 3.449x** against the native owner. The two-worker arm also contains a
98.035 ms sample, retained in full. These are wall-time measurements on one synthetic kernel;
they establish neither aggregate CPU reduction, energy savings nor consumer application speedup.
The local Chromium control independently passed with both JSPI entry points explicitly removed
before library load (`results/browser/extraction/without-jspi.json`).

This closes counted-loop extraction without JSPI. Arbitrary CFG regions still need explicit
continuation lowering or a suspending coordinator. A worker failure after native direct writes
joins the other workers and invalidates the pool; recovery needs a checkpoint. It must not silently
replay an arena that may already contain partial writes. `close()` joins finite work before
termination; it does not promise preemption of an arbitrary infinite program.

---

## Independent Corpus

This section tests Folio on programs it was not built around. It compares two routes on 21 kernels
from nine upstream projects (LZ4, miniz, jsmn, KissFFT, tiny-AES-c, xxHash, QOI, crypto-algorithms
and a 6502 emulator): automatic extraction of one entry, and explicit independent operations that
the caller names and runs on private contexts. The
[denominator table](results/corpus/denominators/README.md) counts build, acceptance, extraction and
acceleration separately. It then tests BLAKE3 1.8.7, a program outside the corpus, on the explicit
route, forced admission and the iteration route.

All 21 kernels build and match native returns, effects and all 8 MiB of memory. They are library
kernels. The corpus has no full application and no database workload, and nothing here says how
Folio behaves on those. Timing comes from two machines: a Ryzen 9 9900X on Linux with eight pinned
cores (Node 26.10.0) and an Apple M2 Pro (Node 26.8.2). Neither is a third-party replication, and
bootstrap intervals cover paired rounds inside one run only.

### Results by Kernel

Every cell is a paired median speedup over native at eight workers, so a value under 1 is slower
than native. Cells with two numbers read Ryzen first and M2 Pro second. Native ms is one call on the
Ryzen machine. Forced admission ran on the Ryzen machine only, and `serial` means no region was
extracted. The three reset columns are batched `TaskPool` workers on private contexts. Process CPU
ratios are in [`kernels.json`](results/corpus/kernel-results/kernels.json).

| Kernel           | Native ms | Default entry | Forced admission | Whole arena | Learned pages |  Checkpoint |
| ---------------- | --------: | ------------: | ---------------: | ----------: | ------------: | ----------: |
| LZ4 compress     |      0.01 |   0.84 / 1.05 |      108x slower | 0.44 / 2.06 |   3.11 / 3.07 | 1.14 / 2.27 |
| LZ4 decompress   |      0.01 |   0.46 / 0.51 |           serial | 0.41 / 1.64 |   2.50 / 1.97 | 1.34 / 1.94 |
| miniz compress   |      0.27 |   0.98 / 0.97 |      202x slower | 1.52 / 3.62 |   3.92 / 4.78 | 2.88 / 3.70 |
| miniz decompress |      0.03 |   0.85 / 0.94 |    2,733x slower | 0.60 / 2.04 |   2.51 / 4.26 | 1.48 / 2.71 |
| miniz CRC-32     |      0.12 |   0.95 / 0.95 |           serial | 0.86 / 2.95 |   3.88 / 5.76 | 2.03 / 3.11 |
| miniz Adler-32   |      0.02 |   0.69 / 0.73 |           serial | 0.44 / 1.88 |   2.99 / 3.84 | 1.30 / 2.18 |
| jsmn parse       |      0.10 |   0.95 / 0.96 |           serial | 0.80 / 3.26 |   4.06 / 5.05 | 1.83 / 3.11 |
| KissFFT complex  |      0.01 |   0.61 / 0.47 |           serial | 0.43 / 1.73 |   2.61 / 2.23 | 1.18 / 2.06 |
| KissFFT real     |      0.01 |   0.61 / 0.53 |           serial | 0.43 / 1.69 |   1.86 / 1.97 | 1.57 / 2.13 |
| AES-CBC encrypt  |      0.50 |   0.99 / 0.98 |           serial | 1.83 / 4.11 |   4.09 / 4.80 | 3.85 / 4.24 |
| AES-CBC decrypt  |      1.08 |   0.98 / 1.00 |      888x slower | 3.19 / 5.22 |   4.80 / 4.85 | 4.52 / 5.21 |
| AES-CTR          |      0.55 |   0.99 / 0.98 |    1,976x slower | 2.06 / 4.31 |   4.48 / 4.83 | 3.91 / 4.45 |
| xxHash32         |      0.01 |   0.54 / 0.73 |           serial | 0.43 / 1.69 |   2.48 / 2.27 | 1.40 / 2.20 |
| xxHash64         |      0.00 |   0.42 / 0.50 |           serial | 0.43 / 1.70 |   1.47 / 1.69 | 1.46 / 2.30 |
| xxHash3          |      0.01 |   0.45 / 0.51 |           serial | 0.39 / 1.67 |   1.92 / 1.97 | 1.15 / 2.61 |
| QOI encode       |      0.06 |   0.90 / 0.91 |      541x slower | 0.64 / 2.23 |   3.57 / 4.21 | 1.48 / 2.49 |
| QOI decode       |      0.04 |   0.87 / 0.90 |   45,645x slower | 0.56 / 2.17 |   3.44 / 3.73 | 1.89 / 2.31 |
| SHA-256          |      0.20 |   0.97 / 0.98 |    1,054x slower | 0.92 / 3.69 |   3.79 / 5.15 | 2.52 / 3.93 |
| SHA-1            |      0.15 |   0.95 / 0.97 |    1,402x slower | 0.91 / 3.35 |   3.97 / 4.81 | 2.25 / 3.27 |
| MD5              |      0.10 |   0.94 / 0.98 |      119x slower | 0.65 / 2.89 |   3.44 / 4.61 | 1.88 / 2.89 |
| 6502 emulator    |      0.20 |   0.96 / 0.99 |   32,090x slower | 1.00 / 3.88 |   3.93 / 5.16 | 2.34 / 3.65 |

### Automatic Extraction

**Default admission dispatches nothing.** 0 of 21 kernels have an automatic plan and 0 of 21
dispatch a worker, on either machine. With nothing else running, a single-entry call runs at 0.42x
to 0.99x of native on the Ryzen machine and 0.47x to 1.05x on the M2 Pro. The 12 kernels whose call
takes 0.04 ms or longer sit between 0.87x and 1.00x, and the slowest ratios belong to calls of about
20 microseconds or less, where the wrapper cost dominates
([default entry repeat](results/corpus/default-entry-repeat/README.md)).

**The blockers are many, and removing one does not admit a kernel.** The
[blocker histogram](results/corpus/extraction-blockers/README.md) counts, per reason, the kernels it
affects: start function 19, shared memory required 19, unsupported expression 14, global state 14,
data segments requiring initialization isolation 11, host imports 2, and no region reaching the
200,000-unit admission floor 21. Importing the memory as shared removes one reason, for 19 kernels, and
leaves the rest.

**Forced admission finds regions and no speedup.** With the threshold at zero,
[11 of 21 kernels](results/corpus/forced-admission-complete/README.md) receive regions and run
speculatively. All 11 are slower than native, by 108 to 45,645 times at width 8. Each splits work
into thousands of regions (67,600 for SHA-256, 170,390 for the 6502 emulator), and each is far
smaller than the cost of dispatching it. The other 10 stay serial. This supports the 200,000-unit
default. No compiler extension is justified by this corpus: widening the extractor would admit more
entries, and the regions would still cost more than they save. That closes this mechanism and not
the objective of finding profitable independent work in programs like these, which the explicit
boundary and the iteration route below address.

The block ciphers show why larger regions would not help. AES-CBC decrypt and AES-CTR split into
16,384 and 77,824 regions with 4,096 and 8,128 replays at widths 2, 4 and 8 alike. A replay count
that does not change with the worker count is a dependency the ordered validator found, not a timing
collision. tiny-AES-c keeps its chaining value in the context structure, and every 16-byte block
reads and rewrites it, so each region depends on its predecessor even though the cipher itself, run
as independent calls, does not. Coarser regions would carry the same dependency at each boundary, and
the graded study's all-conflicting cell (0.74x at 76 microseconds) bounds what coarsening could
reach. That is an inference from the graded cells and not a measurement on the kernel. SHA-256
forced admission makes 67,600 region dispatches per call: one per input byte (65,536), one per
completed 64-byte block that resets the buffer (1,024), one per transform (1,025) and 15 in
finalization. A model of the coordinator, replayed over its generated code, shows almost all of them
run alone: the controller reads the buffer length on every byte, and while a region is queued each
controller memory access first joins it, so 65,540 regions run at their owner after one join each and
only 2,062 run in 1,023 pairs and one batch of fourteen, none of which conflicts. That is why the
replays are zero. Each region costs 3.3 microseconds of wall time for 3.2 nanoseconds of native work,
which is the 1,054x slowdown, and the mean estimated net work is negative for every region.
`sha256_transform` is not a region at all: its body reads the stack pointer global, and the purity
check (`pureNodes` in `src/execution/extract.ts`) does not admit a global read, so its 64-round loop runs in the
coordinator through memory helpers. The same rule keeps out any function that has a stack frame. The
data does not split the 225 ms between the joins and that copy of the transform, and the model does
not trace read and write sets. The native guard
planner (`nativePlan`) accepts none of the 32 defined functions of the AES-CBC decrypt, AES-CTR and
SHA-256 artifacts, for reasons such as computed addresses, 64-bit accesses, stack-pointer globals and
calls. That closes coarsening and the unmodified prover as mechanisms for these kernels. The
[single-call grain study](results/corpus/single-call-grain/README.md)
takes the next step on the explicit route: with the chaining value passed per grain, one 64 KiB call
of AES-CBC decrypt reaches 2.1x to 2.7x at eight workers when the private context is 1 MiB, and
0.7x to 0.9x with the corpus layout of 8 MiB, because the checkpoint compares every page of the
context on every call. Default admission finds no plan for either build.

### Explicit Boundaries and Reset Policies

The alternative reuses the independent-context method from the Drupal experiments: private contexts
initialized once, reset between operations and joined in order. The
[reset study](results/corpus/reset-policies/README.md) runs three policies in one session per
machine with the same arms. `whole` copies the whole 8 MiB arena. `pages` restores the pages that
the first run of a fixed input changed. `checkpoint` compares every page with the initial copy,
rewrites the pages that differ and restores globals and table references. Kernels of 21 with a
paired median speedup at or above each bar, at eight batched `TaskPool` workers:

| Machine and reset policy | At least 1x | At least 2x | At least 3x |
| ------------------------ | ----------: | ----------: | ----------: |
| Ryzen, whole arena       |           5 |           2 |           1 |
| Ryzen, learned pages     |          21 |          18 |          13 |
| Ryzen, checkpoint        |          21 |           8 |           3 |
| M2 Pro, whole arena      |          21 |          14 |           8 |
| M2 Pro, learned pages    |          21 |          17 |          15 |
| M2 Pro, checkpoint       |          21 |          20 |           9 |

The learned-page policy is valid only for unchanged code, input and host state. The checkpoint
learns nothing from an earlier run, so it applies to varied inputs: 210 of 210 comparisons on five
input profiles match a fresh native instance
([varied inputs](results/corpus/varied-inputs/README.md)). It gives up most of the gain on small
kernels because it reads the whole arena on every restore. Process CPU as a ratio of native is 1.05
to 2.77 under learned pages on the Ryzen machine (1.11 to 2.60 on the M2 Pro), 1.30 to 4.80 under
the checkpoint (1.40 to 3.44) and 1.97 to 13.60 under whole-arena reset (1.30 to 4.36). These are
explicit independent operations. The caller names them, and nothing here discovers them.

The eight-worker arm varies between runs. The [changed-page study](results/corpus/page-reset/README.md)
reports 7.42x for AES-CBC decrypt under learned pages, and a repeat on the same machine with
identical parameters reports 4.80x. Native and one-worker arms agree within 1% (69.9 ms against
69.5 ms) and the eight-worker arm does not (9.44 ms against 14.55 ms), with a load average of 0.1 at
the start of one run and 1.41 at the other. The table shows the repeat.

The [focused repeat](results/corpus/focused-repeat/README.md) tests whether the 22 idle worker
threads of the matrix harness (30 threads in all, counting the active pool's 8) cause this. It times one active pool at a time with the serial control
paired in each round, over five independent sessions of four kernels, three reset policies and both
pool types. The idle pools are not the cause: width-8 cells with and without them differ by 0.945x
to 1.253x, and 23 of 24 pairs are within 10%. AES-CBC decrypt under learned pages reads 4.0x to 5.3x
in clean cells and reaches 7.2x once in 20 readings, in a cell with idle pools. Ordinary workers and
`TaskPool` agree (0.89x to 1.14x), so the spread is not specific to the pool. The CPU frequency
read before a run explains part of the variation (Spearman correlation down to -0.48, near zero for
AES decrypt). The evidence fits run-to-run variation of short eight-thread bursts on a shared box.
A defect specific to the learned-page policy is not ruled out, because that policy varies most
(session medians differ by up to 2.04x for the shortest kernel). For AES-CBC decrypt, quote 4x to 5x
under learned pages on this machine, with occasional readings near 7x.

### Conflict Rate, Region Size and Routing

The [graded study](results/execution/graded-conflicts/README.md) varies the share of conflicting
calls (0 to all of 64) and the work per call (about 0.1, 1.2 and 76 microseconds). At 76
microseconds, eight-worker forced speculation falls from 3.50x with no conflicts to 2.81x at 1/16,
2.09x at 1/8, 1.65x at 1/4, 1.11x at 1/2 and 0.74x with all calls conflicting. The M2 Pro agrees to
within about 13%. At 1.2 microseconds the best cell is 0.26x. Validation is at most 0.3% of wall
time in the productive cells and at most 2.2% in any cell, so ordered validation is not the limiting
cost. Dispatch and tracking are. With the call boundary held equal, shared and copied backing differ
by up to about 20% in either direction and neither is consistently faster
([backing ablation](results/execution/backing-ablation/README.md)), so the gap between those arms in
the crossover sweep came from the changed call boundary.

**Repeated conflicting shapes can be routed natively.** With the `adaptiveRouting` option, a call
shape whose last two runs mostly replayed runs natively for 16 calls and is then probed again. On a
repeated aliasing entry it moves the default route from 0.62x to 0.99x of native on the Ryzen
machine (0.61x to 0.99x on the M2 Pro) and served 337 of 360 calls natively
([adaptive routing](results/execution/adaptive-routing/README.md)). The result covers two synthetic
entries with a repeating shape. The option is off by default, and it needs a consumer whose shapes
repeat before it should be on.

### Differential Execution

Two seeds of 128 generated programs each, at widths 1, 2, 4 and 8, give
[12,456 comparisons](results/execution/differential-guards/README.md) with equal memory, returns,
ordered effects and trap or host exception identity. The campaign includes counted loops whose
stores overlap at region boundaries, so the disjointness guard refuses them: 12 refusals per seed
fall back to speculation with the native result. The grammar covers seven scalar and bulk shapes and
does not generate `memory.fill`, `memory.init`, atomics or SIMD. This is finite evidence, not a
proof.

### An Outside Program: BLAKE3

The corpus kernels are library entries, so the [BLAKE3 consumer](results/corpus/blake3-consumer/README.md)
tests a program that Folio did not shape: BLAKE3 1.8.7 (pinned archive, unmodified C on its portable
path, official test vectors pass) behind one entry that hashes several inputs, as a `b3sum` run does.
Hashing is independent across inputs and across 1,024-byte chunks. At width 8 on the Ryzen machine,
default admission finds no plan and runs the original module serially (1.00x), forced admission is
0.40x to 0.51x, and the explicit route with one task per input reaches 2.8x to 3.1x on 32 inputs of
4 MiB and 2.5x to 2.8x on 128 inputs of 256 KiB. The explicit route is limited by the calling thread
posting 128 MiB of input by copy. That route needs the caller to name one task per input.

The [feasibility study](results/corpus/blake3-feasibility/README.md) ran its analysis on an Apple M2 Pro
under load, so those timings are diagnostic, and it used an edited copy of the library. It found why
default admission refuses the input loop. The extractor does form regions (31 at threshold 0), and no
region clears the floor: the best has an estimated net work of 0 and the compress function, the
largest leaf, is at -113,909, because the estimate charges 3,600 units per tracked access and BLAKE3
does at most about 40 units of work per access. Host-call tracking runs the whole program 92x slower
than native on a 1 MiB input (774,712 hooked accesses), and the default transaction budget of 262,144
bytes is exhausted by 26 of the 100 inputs of a larger set (two of them 64 MiB), which hold 99.4% of
the bytes. The 696 replays of the forced run are all on the shadow stack, between regions of the same
iteration (a callee frame written by one region and read by the next); none touch the table, the
output or the inputs. Giving each iteration its own stack slot left all 696 in place. With the loop
body outlined by hand so that one iteration is one region, replays fell to zero. Untracked workers on
private stacks reach 3.3x on that input set, which its two 64 MiB inputs (30% each) bound at 3.3x. Any
automatic route needs one region per iteration, a private stack slot for each, rebased frame
pointers, cheap tracking and a size-aware admission estimate, since the work per iteration depends on
an input length that the static estimate cannot see. This closes tracked execution at the host-call
price as the route for this loop.

### The Iteration Route

The usage guide is [Pools](docs/modules/pools.md).

The [iteration route](results/corpus/iteration-route/README.md) makes default admission dispatch the
BLAKE3 file loop with no change to the program. `Folio.open(bytes, { memory, workers })` finds the loop
in `hash_all`: one countdown loop whose body calls into a function set that may use one stack-pointer
global and recursion. The route runs iteration 0, dispatches the rest on private stack slots with inline
marks and ordered validation, and rolls back and replays what fails, as described under Loop Iterations. A
first prototype showed that the usual read-after-write check alone is unsound with in-place writes, and
that a 64-byte write granule makes BLAKE3's 32-byte outputs conflict falsely. The marks cost about 1.4x on
one thread, above the 1.2x of an earlier version that marked only the first granule of an access.

Under default admission on the Ryzen machine at width 8 (warm calls, three sessions of nine rounds),
`run('hash_all')` reaches 2.43x to 3.13x on 32 inputs of 4 MiB (session medians 3.13, 2.43, 2.47) and
1.98x to 2.06x on 128 inputs of 256 KiB (2.06, 1.98, 2.01), at 1.7 and 2.1 to 2.2 times the CPU of the
serial run, with equal digests in every sample, no replay and no stop. The same call was 1.00x before. The
M2 Pro, loaded, gives 3.23x to 3.53x and 2.81x to 2.90x. The explicit route is still faster on the Ryzen
machine (3.0x to 3.3x) because the iteration route pays for marks, frame tracking, validation and the
timing decision. Cold use has to count the pool. `Folio.open` takes 100 to 104 ms and the first `run`
111 to 115 ms against a serial run of 146 ms, so one cold call takes 215 ms and two calls take 272 to
277 ms against 292 to 294 ms. The route pays for itself from the second call of a `Folio` that stays open.

A digest match in every sample shows equal outputs. It does not show equal linear memory. A dispatched
run leaves stack-slot residue in the stack zone and in the arena after the program memory, and memory
outside those two regions matched in the cold runs. The gate tests also compare the owner frame after the
loop with the serial frame, with late frame reads placed at iteration 5, at the last iteration of a batch
and across a batch boundary. The route matches the serial program on 1,600 generated programs (disjoint,
conflicting, framed, frame-carried and trapping shapes at widths 2, 4 and 8) and leaves the plans of the
existing corpus and fixtures byte-identical.

The [admission study](results/corpus/iteration-admission/README.md) swept 18 cells at widths 8 and 4. No
cell that dispatched lost to the serial run (every one reached 1.09x or more), and every cell where forced
dispatch lost was refused. Four refusals gave up a speedup of 1.26x to 1.49x on loops of 0.4 to 6.9 ms of
serial wall. The decision follows the measured time of iteration 0, so a loop whose first iteration is much
cheaper or dearer than the rest can be misjudged, and mixed-size loops were not swept.

The route accepts one loop shape: pointer and counter updates may sit at any top-level
position of the body, with a constant step or a step held in a local that the loop does not write, and an
accumulator that the code after the loop reads is refused. The route needs a shared host memory and
refuses a module that executes `memory.size` or `memory.grow`. An iteration that writes more than 2,048
granules (64 KiB) exhausts its undo log, and a frame-heavy iteration can dispatch without a gain (both
below). It was measured on Node only, with equal iteration sizes, and the 100-input set with two 64 MiB
inputs was not run on it. The warm medians exclude pool start.

### Two More Outside Programs

BLAKE3 could be a one-off, so two more programs went through the same route with the same method (three
sessions of nine rounds on the Ryzen machine, width 8, outputs checked against the serial run in every
sample). SHA-256 ([study](results/corpus/sha256-consumer/README.md), `B-Con/crypto-algorithms`) is hashed with
Node's digests as the oracle. LZ4 ([study](results/corpus/lz4-consumer/README.md), `lz4/lz4`) is checked by
a block decoder.

| Program | Loop                                                       | Result                                                                                                               |
| ------- | ---------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------------- |
| SHA-256 | digest context in a callee helper                          | 1.7x to 2.1x on 32 x 1 MiB and 128 x 256 KiB, 3.3 to 3.5 times the CPU                                               |
| SHA-256 | plain loop, context in the owner frame                     | 1.0x to 1.2x on 32 x 1 MiB at 5.8 times the CPU; 0.96x to 1.04x on 128 x 256 KiB, where the batch rule ends dispatch |
| LZ4     | entry as specified, run-time slot size and a running total | refused; `Folio.run` runs the original serially                                                                      |
| LZ4     | fixed slot size, no total                                  | 0.96x to 0.99x at 256 KiB and 4 MiB (undo log exhausted); 0.87x at 64 KiB                                            |

The plain SHA-256 loop became eligible when the route started accepting a pointer update in the middle of
the loop body, which the compiler emits. It dispatches and gains little, probably because the route tracks
the digest context in the owner frame byte by byte; the CPU ratio is consistent with that, and the cost was
not isolated. Admission does not predict it. LZ4 writes far more than the undo log holds, so the first batch
fails and the loop finishes serially, 1% to 4% slower than the serial run; a 64 KiB input fits the log and
the batch loses to the serial time, 13% slower. A rule that decides from the first batch cannot avoid paying
for that batch.

### Record-Level Corpus

The single-call result above ran each kernel as one entry. The iteration route works on a loop of
calls over bulk input, so 27 bulk drivers (30 in the quiet-machine rerun below, after later variants
were added) call each of the 21 unmodified entries on `n` independent records (the 21 base drivers
plus shared-state and 64-pixel QOI variants). Every output matched
serial in every sample (1,060 timed, 216 counter). The runs are single sessions on a loaded laptop
(load 5 to 8), so the timings are directional. The subsection after the four mechanisms repeats them
on the quiet Ryzen rig with three sessions per cell, 30 drivers.

| Result at record level, default admission (laptop)         | Kernels                                                                                              |
| ---------------------------------------------------------- | ---------------------------------------------------------------------------------------------------- |
| wins today, zero conflicts                                 | SHA-256 2.29x, SHA-1 1.42x, MD5 2.61x, miniz CRC-32 3.82x                                            |
| wins with an explicit private context, loses automatically | LZ4 compress, miniz compress and decompress, jsmn, KissFFT (two), AES (three modes), 6502, QOI (two) |
| cost bound or inconclusive                                 | xxHash32, xxHash64, xxHash3, LZ4 decompress, Adler-32                                                |

The laptop table is superseded where the quiet-rig subsection below differs: there automatic admission wins SHA-256, MD5, SHA-1, miniz CRC-32, AES-CTR and LZ4 compress, and the explicit private context wins 26 of 30.

None of the 21 has a true dependence between records. Inside one call 18 of 21 carry a chain, and
every single call is shorter than the 2.5 ms admission floor (the longest is 1.08 ms), which is why
the single-call route dispatched nothing. The earlier blocker list changes as follows. All 21 modules
carry a start function, and it is the linker's zeroing of the BSS segment, a build artifact the route
ignores. Shared memory, the stack-pointer global and data segments are already lifted. `call_indirect`
was the one blocker the route did not lift and it affected miniz; it is lifted for a module-local,
unexported table that nothing writes, whose type-matching entries are all instrumented module
functions. Imported tables, exported tables, any table write, a non-constant segment offset and
`ref.func` stay refused, because each one lets a callee run that the route has not instrumented.

Four mechanisms followed from the counters.

**Read granules are 64 bytes.** Padding output slots to the 32-byte write granule left 15 conflicting
pairs per batch in AES, KissFFT and LZ4 decompress for kernels that read back their own output.
Padding to 64 bytes removed them.

**Slot-private windows.** A window over a static range that each iteration writes before it reads
gives every worker slot a private copy, with validation still checking the result bytes. After the
first call, which pays one failed batch and two single-iteration probes that find the window, every
shared-state driver and both miniz drivers reach zero conflicts and zero replays without a driver
edit. The window cap moved from 16,384 to 24,576 bytes after one KissFFT driver needed 16,448.

**Linear validation.** The validator was quadratic in conflicting pairs and entries and is now linear
with identical pair counts; validation on one KissFFT driver fell from 30 ms to 2.5 ms.

**Verdict memory.** A program that stopped on a dependency, a full log or a frame-carried value is
not dispatched for 16 calls before it is probed again.

With these in place default admission wins on the shared-state SHA-256 driver (0.83x to 1.29x), LZ4
compress (1.15x), AES-CBC decrypt (1.25x) and AES-CTR (1.34x). The other kernels still lose, and the
binding term is the same one in every case: the tracked worker runs 4 to 43 times the native time per
iteration even with zero conflicts. The windows removed the conflicts and left the per-access cost,
so the windows alone do not reach the explicit ceiling of the copying routes, which an earlier design note expected they would; the in-place slice pool below the corpus tables has no copy and exceeds it on 20 of 30 drivers.
Coarsening (dispatching many records as one unit) did not help the five cost-bound programs: tracked
time per iteration stays 4.1 to 4.5 times native for xxHash32 (about 75 us against 18 us), each batch
adds about 1 ms of wake and join (the measured thread handoff is 3.14 us, so the rest of that
millisecond is in the batch protocol and was not isolated), and the read-mark scan costs 36 us per
iteration, 14 to 19 us once records are coarsened.

#### Quiet-Machine Rerun

The 30 drivers ran on the Ryzen 9 9900X rig (Node 26.10.0, CPUs 4 to 11, `nice 19`, the timing lock,
load 0.9 to 3.7), at width 8 with three sessions of five rounds after two warmups per cell. Every
sample equals the serial output. Speedups are the median over sessions of the native wall over the
arm wall, and the count in parentheses is the sessions above 1.0. The arms ran in a fresh process
each, so no arm starts on code another arm tiered up (the arm-order paragraph below says why that
matters). The raw samples and both tables are in `results/corpus/record-level-rig/`.

| Arm                       | Wins (median above 1, two of three sessions above 1) | Range of the medians                                                                                              |
| ------------------------- | ---------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------- |
| automatic admission       | 7 of 30                                              | SHA-256 2.01, MD5 1.46, MD5 with slot output 1.60, SHA-1 1.55, miniz CRC-32 1.52, AES-CTR 1.21, LZ4 compress 1.06 |
| forced admission          | 7 of 30                                              | miniz CRC-32 2.76, MD5 1.95, SHA-256 1.93, SHA-1 1.75, MD5 with slot output 1.73, LZ4 compress 1.18, AES-CTR 1.03 |
| explicit private contexts | 26 of 30, 25 of them at 1.4 or more                  | 1.48 to 3.64; Adler-32 1.05; xxHash32 0.48, xxHash64 0.29, xxHash3 0.39, LZ4 decompress 0.68                      |

The explicit arm is the ceiling of the copying record routes: private contexts with a caller-named boundary
reach 2x or more on 18 drivers, and four programs stay below 1.0 even there (these medians use the copied input; the cost-bound
paragraph below gives the rerun with shared input). Its medians do not
depend on arm order (AES-CBC decrypt 3.50 here and 3.51 in the shared process). Automatic admission
reaches 0.3 to 0.6 of the explicit ceiling on its seven winners.
Read windows with the summary lower SHA-1 from 1.67 to 1.32 and MD5 from 1.49 to 1.38 and raise
miniz CRC-32 to 1.90, and the second-chance option lifts miniz CRC-32 from 1.64 to 2.87. Three
options together give 10 winners instead of 8 (these three were measured on the tree before the
change described next, on rig load 0.9 to 3.7). Second chance also costs: KissFFT real 0.85 to 0.57
and the 6502 0.24 to 0.17, so no option changes its default.

**Arm order decides some comparisons.** The first rig sweep ran the automatic arm and then the forced
arm in one process, and the forced arm looked better than the automatic one on the same regions
(the 6502, 1.96 against 0.24, with 63 regions and no replays in both). It was the order. A tracked
iteration of the 6502 took 3.4 to 3.9 ms for roughly the first 200 ms of wall time and 0.17 ms
afterwards, because V8 runs a module's baseline code until the background optimizing compile lands
(`--no-liftoff` makes every call warm from the first, as a diagnostic). The forced arm opened its
pool after that and inherited the optimized code of the module, an inference from the order swap that
this work did not check in V8's source. A forced run alone in a fresh process is 0.16 to 0.17 for
the 6502, and forced then automatic gives forced 0.16 and automatic 1.17 to 1.39. The explicit arm
does not track and measured 2.61 in the shared process and 2.24 in a fresh one. A first call on a
pool pays this cost whatever the admission rules do. The change that came out of it, in
`IterationPool`, runs the first batch after a call that the batch rules stopped as one iteration
per worker, so a cold pool pays one slow iteration per worker and not four. On the rig, three
sessions of five rounds, it moved automatic admission on the losers from 0.26 to 0.50 (6502), 0.60
to 0.80 (KissFFT complex), 0.64 to 0.82 (QOI encode), 0.67 to 0.86 (Adler-32), 0.76 to 0.88
(AES-CBC encrypt) and 0.56 to 0.70 (miniz decompress), left the winners within their spread (AES-CTR
went from 1.15 to 1.06 and the run could not separate that from the compile landing time), and
cannot make a cold module as fast as a warm one.

A second cause keeps automatic admission under forced on CRC-32 (1.52 against 2.76), MD5 (1.46
against 1.95) and SHA-1 (1.55 against 1.75) when the module is warm. After the learning batch the
loop's remaining serial time is about 1.9 ms, under the 2.5 ms floor, so the rest of the loop runs
serially although three batches of 0.5 to 1.0 ms are on record. The second-chance option lets those
batches decide and brings automatic to within 0.9 of forced on every winner except the 6502. It
stays off, because it lost on the losers above.

### Exact Chunked Recurrences

Some recurrences that carry a value through a whole input have an exact combine, so one input splits
into chunks that run independently and join into the serial result. The CRC-32 update is linear over
GF(2): with `M` the operator for one zero byte, `crc(AB) = M^|B| crc(A) xor crc(B)`, and `M^n` comes
from repeated squaring of a 32 by 32 bit matrix. Adler-32's two sums combine from the second chunk's
length. An AES-CTR counter block is the base plus the block index, so a chunk can start at its own
counter. `src/execution/fold.ts` (exported from `@gmitch215/folio`) holds `crc32Combine`, `adler32Combine`, `ctrAdvance`,
`chunkRanges` and `foldChunks`, which run chunks on a `TaskPool` and join them in order.

The kernels are the corpus's own miniz CRC-32 and Adler-32 and its AES-CTR, compiled unchanged,
with a thin entry that takes a pointer, a length and a running state. On the task pool with eight
workers and a shared input, single streams of 64 MiB ran at:

| Kernel      | Serial median (range)     | Eight workers, median (range) | Speedup | CPU ratio |
| ----------- | ------------------------- | ----------------------------- | ------- | --------- |
| CRC-32      | 192.0 ms (185.8 to 208.8) | 45.2 ms (36.8 to 56.1)        | 4.25x   | 1.17      |
| Adler-32    | 26.2 ms (25.6 to 26.9)    | 5.2 ms (5.1 to 5.6)           | 5.00x   | 1.32      |
| AES-128-CTR | 692.6 ms (684.3 to 710.0) | 187.9 ms (142.3 to 217.6)     | 3.69x   | 1.46      |

Five runs per cell on a laptop at load 8 to 13 on 12 cores, so the figures are directional. Every
timed output equals the serial call byte for byte, and the serial call matches `zlib.crc32`, a plain
Adler loop and `node:crypto`'s `aes-128-ctr`, including a counter that wraps the full 128 bits. The
shared route wins from 1 MiB at two or more workers (1.5x to 2.0x). A copied input costs 7.1 ms for 64
MiB at eight workers against 0.4 ms shared, and a copied route at one worker on 256 MiB runs at 0.45
of serial because it moves the data three times. `TaskPool.submit` copies a `SharedArrayBuffer`
input before posting it, so the shared route gives workers the buffer when they start. `foldChunks`
slices each chunk out of the input, which is the copied route: CRC-32 at 64 MiB and eight workers
measured 3.52x that way against 4.25x shared. AES chunks
must be multiples of 16 bytes except the last, because the kernel restarts its partial block on
every call, and the helper refuses other boundaries.

This speeds up one input to a program that was never written to run in parallel, with no change
to its result. The mechanism differs from the record-level wins: the chunks are a monoid
homomorphism over the input and are not independent iterations. A recurrence with no such
structure stays serial under this route (Architectural Boundaries).

### Affine State Recovery

`src/folds/affine.ts` removes the need to write a combine by hand for one class of update functions. The
class is an exported function `f(state, pointer, length)` over a freestanding module that returns the
new state and keeps no state outside its state parameter, the shape of `crc32(crc, buffer, length)`.
`probeAffine` finds the roles of the three parameters by trial, then tests under a seeded PRNG
whether the state transition is affine over GF(2) or over Z/2^w: additivity of the state part (32
trials), recovery of the one-byte operator (w + 1 calls over GF(2), 2 over Z/2^w), independence of the
state part from the data at equal lengths (32 trials), homogeneity of the operator at lengths 1, 2, 7,
64, 1,000 and 65,537 (24 trials), additivity of the data part (32 trials) and streaming composition
over random splits (32 trials). It returns a model or a refusal that names the check that failed. The
operator for a long chunk comes from repeated squaring.

| Subject                                 | Ring    | Bits | Calls | Probe time (three sessions) |
| --------------------------------------- | ------- | ---- | ----- | --------------------------- |
| miniz `mz_crc32`, unmodified, unwrapped | GF(2)   | 32   | 552   | 15.1 to 20.5 ms             |
| CRC-32C, bitwise                        | GF(2)   | 32   | 552   | 21.9 to 25.3 ms             |
| CRC-16, table driven                    | GF(2)   | 32   | 552   | 10.9 to 11.4 ms             |
| CRC-64, table driven, i64 state         | GF(2)   | 64   | 585   | 31.3 to 42.5 ms             |
| `h = h * 31 + byte`                     | Z/2^32  | 32   | 525   | 7.0 to 7.4 ms               |
| LCG checksum                            | Z/2^32  | 32   | 525   | 6.7 to 7.4 ms               |
| FNV-1a, Adler-32, SHA-256 compression   | refused |      | 31    | under 1 ms                  |

The recovered first column of the miniz operator is `0x77073096`, the CRC-32 table entry for 1, and
the LCG multiplier is `0x19660d`, which is 1664525. FNV-1a, Adler-32 (modulus 65,521) and the SHA-256
compression over a chaining word fail the additivity check at the first trial in both rings.

`foldAffine` runs the chunks on a `TaskPool` in one of two modes, and the modes give different
guarantees. In exact mode pass 1 runs chunks from state zero and gives each chunk's affine offset, the
model predicts each chunk's start state, pass 2 runs every chunk from its predicted start, and an
ordered comparison checks each chunk's real end state against the next predicted start. Chunk 0 starts
from the real initial state, so by induction every checked start is real and the last end state is the
result without trusting the affine claim. The first mismatch makes the remaining bytes run serially
from the last real state. In audit mode one pass runs and a seeded sample of chunks reruns from its
predicted start; an error in an unsampled chunk goes undetected.

A control function that is a table CRC-32 except for one trigger value that no probe reaches shows the
difference. The probe accepts it with all five checks passing. On 8 MiB at eight workers the trigger
lies in chunk 3, exact mode recorded `mismatchAt` 3, fell back and returned the serial state in all 15
timed rounds, and audit mode with two sampled chunks returned a wrong state in 6 of 7 seeds. In a unit
test of 24 seeds at 256 KiB audit caught it in 4. Auditing all seven chunks caught it.

On the Linux rig (Ryzen 9 9900X, eight pinned cores, `nice 19`, one-minute load 0.2 to 1.4, governor
`powersave`, three sessions of five rounds after two warmups, medians of the session medians) at
eight workers:

| Subject             | Input  | Exact mode speedup | Audit mode speedup | CPU ratio, exact | Hand-derived combine |
| ------------------- | ------ | ------------------ | ------------------ | ---------------- | -------------------- |
| miniz CRC-32        | 64 MiB | 2.11x              | 2.16x              | 2.24             | 3.45x at CPU 1.31    |
| miniz CRC-32        | 8 MiB  | 1.79x              | 1.98x              | 2.41             | 2.97x at CPU 1.49    |
| CRC-32C             | 64 MiB | 2.83x              | 2.70x              | 1.99             |                      |
| CRC-16              | 64 MiB | 2.29x              | 2.25x              | 2.27             |                      |
| CRC-64              | 64 MiB | 2.11x              | 2.24x              | 2.18             |                      |
| `h = h * 31 + byte` | 64 MiB | 1.51x              | 1.58x              | 2.94             |                      |
| LCG checksum        | 64 MiB | 1.45x              | 1.64x              | 2.84             |                      |

An earlier run on a loaded laptop (Apple M2 Pro, load 5.8 to 7.1 on 12 threads) gave 2.0x to 3.2x
for exact mode at 64 MiB; the rig numbers above replace it. Every sample equalled the serial state.
Exact mode first beat serial near 64 KiB to 256 KiB at eight workers and near 256 KiB to 1 MiB at
three or four workers, and never at two, on the laptop size and width sweep; the rig did not repeat
that sweep. The cost of exactness is about a second pass: on the miniz CRC-32 exact mode reaches
2.1x where the hand-derived combine reaches 3.5x, with 2.2 times the CPU against 1.3 times. The two
Z/2^32 subjects are faster serially per byte, so the fixed costs weigh more and exact mode reaches
1.5x.

What the guarantee does not cover. Exact mode returns the state of the serial chain of calls over the
same chunk boundaries, which equals one call over the whole input only if the function composes over a
split. The probe checks composition on 32 random splits and nothing proves it, so a function whose
result depends on the call length would break it. A unit test builds one: `h = h * 31 + byte` with
one bit flipped only when a single call covers 262,144 bytes. The probe accepts it, exact mode
validates all three boundaries with no fallback, and the returned state is one bit away from the
unsplit call. Both modes assume the kernel keeps no state outside
the state parameter, because each worker keeps one instance across tasks. The probe sees lengths up to
65,537 and states and data from a PRNG. Only freestanding modules with an exported memory and a
three-parameter entry are probed. There is no rig run, no state wider than 64 bits and no block
kernel with a positive result for the register form; the next section covers state in memory. Five papers read in full infer or synthesize a
combine for a sequential loop, and all of them take source. Sato and Iwasaki [35] derive a semiring
matrix form symbolically, Farzan and Nicolet [36, 37] synthesize a join from C and check it on
bounded inputs, Raychev et al. [38] execute C++ aggregations symbolically per chunk, and Liu et al.
[39] derive combiners for C# reducers. Mytkowicz et al. [31] take a small finite state set. Three
closer papers share the sampling idea. Their method, limits and related-work passages were read, and their evaluations only in part. Jiang, Chen and Agrawal [40]
verify at compile time, on C++ source through an LLVM pass, that a loop body is a linear,
rectified-linear or finite-state function, run each chunk from several chosen initial values, and
reconstruct the function from the outputs. Xia, Jiang and Agrawal [41] check at run time that the
actual boundary value lies inside the sample range and re-execute the chunk when it does not.
Morihata and Sato [42] treat a Python loop body as a black box, infer a linear polynomial over one
of seven semirings (none is XOR or arithmetic modulo 2^w), call the method inherently unsound, and
describe a speculative use in which a sequential thread checks the parallel result. Folio's probe
resembles [42], and its sample-then-compose structure resembles [40]. The report does not claim the
idea of inferring a combine by sampling. What Folio adds is a compiled Wasm entry as the black box,
GF(2) and Z/2^w operators, state kept in memory, and validation of every chunk boundary with a
serial fallback. The zlib CRC-32 combine computes x^(8n) mod p for a known polynomial [43]. Checksum inference tools
recover a CRC or checksum algorithm from sample messages for security analysis, as Labell et al.
[44] do with program synthesis and CRC RevEng [45] does for CRC parameters. They infer the
algorithm and do not use it to split work across workers. The
earlier search of about 25 queries and the later surveys found no tool that recovers the operator
of a compiled streaming function by probing and uses it for chunk combination. The surveys did not
search binary-analysis or loop-summarization venues, so that is a search result and not a claim of
priority.

### Certified Stream Folds

The usage guide for certified folds is [Folds and Certificates](docs/modules/folds-and-certificates.md).

Exact mode validates every chunk boundary, but it compares a chunk chain with itself and never with the
unsplit call. A function whose result depends on the length of one call, such as a branch at length
262,144, returns the right state at that length and a wrong one at the length of a chunk, and the
sampling probe does not see it. The split-sensitivity study (`results/certification/split-sensitivity`)
built 21 modules around a bitwise CRC-32C: 14 differ between a chain and the unsplit call, the probe
refuses 4 of them and accepts a model for 10, and exact mode returns a wrong state on 6. The four
`n == K` hazards with K up to 100,000 return the right state at 262,144 bytes and are wrong at K. A
proof is the other way to close the gap, and it has to cover every length and every split.

`src/folds/certify.ts` is that proof for one class of function. `certifyStream(bytes, entry)` decides whether
`entry(state, ptr, len)` is, for every state, every in-memory pointer and every length of at least one
byte, the left fold of one affine byte step, and returns a certificate or the reason it refused. The
step is affine in the state over GF(2) (xor, and, shifts, rotates, sign extension, parity) or over
Z/2^w (add, multiply by a constant), or over two 16-bit residues of one modulus from 2 to 65,536,
which is how Adler-32 holds its two sums. A byte may pass through any pure function, which the checker
keeps as an opaque variable with a canonical key, so a table lookup or a multiplication on the byte
alone is allowed. The proof runs the function symbolically on forms over the state and the input
bytes. Lengths below a block (4, then 16 if 4 fails) run one at a time with concrete control. Every
other length runs as `block * q + r` with `q` symbolic and `r` taking each remainder, so branch
conditions on the length are decided by intervals of `q` or the checker refuses. A loop whose trip
count depends on `q` is summarized by induction: with the loop-carried state equal to the folded
prefix, one iteration must equal the byte step applied once per stride, the loads must be the next
bytes in order, and the trip count is solved from the exit test and checked against wraparound.
After the loops, the folded bytes must add up to the length. Internal calls run inline. A table
the module reads at a fixed address comes from its data segments, the last segment winning where
they overlap, and a table the first call builds runs concretely, once with the table empty and once
with it built. The byte step found at length 1 is the reference for every other length. A
GF(2) table indexed by state and byte must be linear in its index bits, which the checker verifies
over every index. The certificate carries the operator of the step, the module digest, the bytes
the proof read (`image`), the bytes the first call writes (`initialization`) and the byte ranges
an input must avoid (`exclusions`). A function that is not the fold, or that the checker cannot
decide, is refused with a reason.

**Residues and in-place output.** The residue ring (`zp`) holds the state as two 16-bit digits. A
form is an exact integer over the digits, the input bytes and residue atoms, and every add, subtract,
multiply and shift is refused unless an interval bound keeps the value inside [0, 2^32), so the
word equals the integer. `rem_u` by a constant p makes a residue atom whose argument is kept with
every coefficient reduced mod p and every residue of the same p inside it folded away, so two
different orders of reduction that agree mod p get one key. A shift or a mask splits a form into the
terms that are multiples of 2^s and the rest, and is refused unless the rest provably stays below
2^s. The model is the 2 by 2 digit matrix mod p, applied through `predictEnd` with raw digits above
p reduced by the first byte. A nonlinear function of the state, such as the top byte of an LCG state
or an S-box indexed by the state, is now kept as an atom too, and `Analysis.check` refuses any result
that holds one, so such an atom can reach memory and nothing else. A kernel that rewrites its input
in place gets an `output` proof: the one byte call defines `out1`, the byte stored as a function of
the state before it and the original byte, and every later length must store exactly `out1` at
the shifted state, once per byte from the pointer up to the length, with no read of a byte after it
was written. A loop does this by comparing each store of one iteration with `out1` shifted by its
window offset. When the byte step ignores the bytes, `reconstructCertified` computes the state at
every chunk start from the model and the step from state zero, so each chunk runs once and writes its
own bytes.

**Subjects.** All seven valid affine compiled subjects are certified: CRC-32C, CRC-16, CRC-64, the
multiplicative hash, the LCG, miniz's `mz_crc32` with its data-segment table, and Adler-32 over
two residues mod 65,521. CRC-16 and CRC-64 build their tables on the first call, and CRC-64 has a
64-bit state. Four kernels that rewrite their input in place are certified with an output proof: an
LCG keystream (`z2w`, the top byte of the state is an atom), xorshift32 (`gf2`), xorshift32 through a
256-entry table (`gf2`, the table is an atom keyed by the state) and a state that reads the bytes it
rewrites. FNV-1a and the SHA-256 compression are not affine and are refused. miniz's own `mz_adler32`,
which clang compiles with the zlib blocking of 5,552 bytes (a counted loop inside a counted loop), is
refused at its null-pointer test first and, past that test, for the blocking itself, so the certified
Adler-32 is the per-byte reduction. Each certificate agrees with execution
at lengths up to 1 MiB, several chain cuts, the model at 2 to 8 chunks, a repeated call and shifted
pointers, and the in-place ones also agree on the bytes after a call, after two calls cut anywhere and
after chunks run in reverse order from the states a serial run reaches. On the 21 constructed
modules all 14 split-sensitive modules are refused and all five affine ones that compose are
certified (the spike stream checker certified one).

**Red team.** The spike checkers' corpus of 804 modules, of which 594 are valid affine functions, gave
506 certified, 13 refused within the class, 75 refused outside it, and 208 of the 210 invalid ones refused.
The 13 are 2.5% of the 519 modules inside the class. The spike checkers certified 177 and 141 of the 594.
The 75 outside the class keep state in memory or globals (40, unoptimized builds), use module features
the checker refuses (12), use the pointer or length as data (8), depend on pointer alignment (7), read
outside their input (5) or write memory while they fold (3). The two invalid modules the checker
certifies are one that transforms the state on a zero-length call, which the certificate excludes and
which the recorded chain test included, and one that stores the low byte of its state over each input
byte, which the output proof certifies as an in-place rewrite and execution confirms. No certificate
in 1,096 modules disagrees with execution.

**Review.** An adversary with a fresh brief built 1,321 modules from families the red team did not use
(60 new C kernels at four optimization levels, mutants of accepted kernels, random and hand-written
expression modules). It found two accepted modules with false certificates, both from overlapping data
segments, which the checker read first-segment-wins and WebAssembly applies last-segment-wins. A reviewer
who did not write the checker read the code and confirmed that bug, a data copy left behind when a
head-test loop runs zero times, and modules with two memories. All three are fixed with regression
tests, a counted loop inside a counted loop is refused, and the analysis has an expression budget, a
30 s limit and caps on initialization writes and atoms after two shapes took about 300 s. After the
fixes, all 542 modules the adversary's pass accepts are correct, and fuzzers over loop summaries find
no wrong certificate. Both reviewers used the same model family as the author. The checker has not
been verified formally, and two rounds each found a bug, so more may remain. The study README has the
counts and the reviewer's open gaps (`results/certification/stream-certifier`).

**Third review.** The residue ring, the opaque atoms and the output proof had their own round, with a
new adversary (3,517 modules, 3,492 distinct, from C and WAT families for residues, in-place
transforms, opaque state, and mutations of accepted modules) and a new code reviewer. Neither found a
wrong acceptance in the three new mechanisms. The adversary found 75 accepted modules with false
certificates from one older cause: the checker added a load or store offset immediate to the address
as a 32-bit value, which wraps, while WebAssembly adds it as a 33-bit sum and traps; an access
through `p + i - 1` with immediate 1 trapped at pointer 0. The code reviewer found one false
certificate by reading `check`: the one-byte image used input position 100, which a block of 64
reaches, so a tail that adds a term in the state and byte 100 passed. Both are fixed with regression
tests: an access whose immediate exceeds its checked position is refused, and the image sits at
position 900. The reviewer also showed that the time limit was not enforced (chains of atoms took 62
to 84 s against 30 s) and that `guardInput` accepted a length of 2^32; the limit now covers the
whole call, the atom walks are memoized and `guardInput` checks plain integers. After the fixes
the 3,492 distinct modules give 913 accepted and correct (all that were), the 75 former false
certificates refused and none newly accepted. The adversary's ground truth could not test the value of
`out1`, only that the bytes are the same after any cut and chunk order, so a self-consistent wrong
`out1` is not excluded. Both reviewers used the author's model family. Valid folds the checker
refuses include 112 zlib-style blocked loops (a counted loop inside a counted loop) and 41 kernels
that write without reading the byte.

**Execution.** `src/folds/certified.ts` runs a certified function with no second pass. `shareCertified`
rewrites the module to import one shared memory and makes its data segments passive, and
`installPrefill` writes the segments and the table the first call would build, so no worker races
an initialization. Each worker runs `serveCertified`. `foldCertified` guards the input range against the
exclusions, submits each chunk once from state zero with the input read in place, and combines the end
states with the model; an empty input or a single chunk runs the serial call. On the quiet rig at eight
workers the six certified subjects ran 3.7x to 3.9x faster than serial at 8 MiB in most sessions and
4.8x to 6.0x at 64 MiB (median over three sessions, with sessions from 2.6x to 7.7x). Certification
took 1.8 to 7.0 ms for CRC-32C, the hash and the LCG, 93 to 105 ms for miniz and CRC-16, and 626 to
629 ms for CRC-64, which builds a 2 KiB table concretely in each of its paths. Certification is repaid
by 0.3 to 58.6 calls at 8 MiB and 0.0 to 6.4 calls at 64 MiB, and by 17 to 92 calls at 8 MiB and
2 to 10 calls at 64 MiB once the module preparation and the 330 to 360 ms pool start count
(`results/execution/certified-cost`). The one-pass probe that predates the executor reached 6.41x at
64 MiB and 8 workers for the CRC-32C at a CPU ratio of 1.03, against 3.41x at a ratio of 1.79 for the
two-pass exact mode, a repeat 6.6 hours later gave 6.83x and 3.82x, and an Apple M2 Pro at a load
average of 3.8 to 5.1 gave 7.00x at a ratio of 1.04 and 3.77x
(`results/execution/summary-onepass`, `summary-onepass-rerun`, `summary-onepass-arm64`). The kernel
there is one bitwise CRC-32C at 300 MB/s on the Ryzen and 152 MB/s on the M2 Pro, a best case for
scaling. The ranges at eight workers are wide in every study.

A repeat with CPU time over ten subjects (`results/execution/certified-cost-widened`, three sessions,
8 and 64 MiB, eight workers) adds Adler-32 and the three kernels that rewrite their input through
`reconstructCertified`, and checks the returned bytes against the serial call in every cell.
Adler-32 ran at 3.77x at 8 MiB and 6.18x at 64 MiB, and the in-place kernels at 3.4x to 3.8x and
4.7x to 4.95x. The process CPU time per call over the serial call is 1.02 to 1.10 for all ten at
64 MiB and 1.07 to 1.30 at 8 MiB, the smallest serial call (`xlcg`, 3.3 ms) having the highest ratio. Certification took 2.6 to 3.3 ms
for Adler-32 and 3.8 to 11.7 ms for the in-place kernels.

**Limits.** The residue ring takes a 32-bit state of two 16-bit residues of one modulus, so a
checksum that reduces only every few thousand bytes (zlib's blocking, a counted loop inside a counted
loop), keeps a 64-bit state in residues, uses two moduli or reads a table by a residue is refused.
The output proof covers in-place byte stores whose value is a function of the state before the byte
and the original byte; a kernel that writes without reading the byte, writes through a second
pointer, stores wider than a byte or reads back what it wrote is refused, and a state that reads the
bytes cannot be reconstructed in chunks. The proof does not cover the value of `out1` beyond its
consistency with the fold, which no independent oracle checks. The checker does not handle state held
in linear memory (unoptimized builds), imports, a start function or more than one memory, and it
refuses a function whose result depends on the alignment of its pointer. Its default class needs an
unroll of at most 16. A certificate is a claim about the module bytes under three preconditions that
the caller owns: the input lies in memory, it avoids the exclusions, and nothing else changes the
bytes the proof read.

### Independent Verifier and Fourth Adversary Round

The certifier has a second implementation, `verifyCertificate` in `scripts/research/certify-verify.ts` and its siblings. It shares no runtime code with `src/folds/certify.ts` apart from the certificate type and SHA-256. It decodes the module itself, runs the entry with concrete control and symbolic data, unrolls every loop by executing it, and re-derives the fold, the table binding and the output proof. The same model family wrote the checker and the verifier, and a model of that family reviewed the harnesses and claims of this release. No person and no model of a different family has reviewed either one, so this report does not call the verifier independent in that sense. The studies are `results/certification/stream-verifier/` and `results/certification/adversary-round-four/`.

On the 1,096 modules of the red-team corpus the checker accepts 634 and the verifier agrees on all 634 (reduced options: lengths 1 to 24 and 17 pointer-and-length probes). It also agrees on the 7 affine subjects and the 4 in-place kernels. Of 307 one-field mutants of the 11 accepted subject certificates, the verifier rejects all 245 that change the claim and accepts all 62 that claim no more than the original, such as a wider exclusion or a dropped `output.step`. These mutants change certificate fields. Module mutants went through the adversary rounds against the checker, and rounds 2 and 3 did not run through the verifier.

Round 4 generated 5,194 new modules in nine families. Mutation of the real subject binaries, structural WAT, the smallest unsafe edit and address arithmetic had no counterpart in earlier rounds. The checker accepted 1,035 and refused 4,158, and issued no false certificate: 0 of 1,035. One module ended in a V8 heap failure inside the verifier and counts in neither group. The verifier accepted 1,010 of the 1,035 and rejected 25 certificates that the checker issued and ground truth confirms (18 in `wt-diff`, 7 in `wt-addr`). It also accepted 23 borrowed certificates for modules that differ from the certified one only at a length it never runs. The hardening pass that followed made the verifier reject those 23 (`finding1.out` holds the 23 rejections). Eighteen identity-store modules still disagree between checker and verifier, and a unit test pins that. These counts are from before the hardening changes.

Three counts replace one acceptance rate. Of 14 real subjects, 11 are certified, 10 are executable (a step model lets chunks start without the ones before them) and 10 are accelerated. The seven affine folds score 7, 7, 7 and 7. The four in-place kernels score 4, 4, 3 and 3, because `xfeed` is certified, has no step and is not accelerated. The refused subjects are `fnv1a`, `sha256c` and `miniz-adler32`.

The verifier checks lengths 0 to 80 and a short list up to 1,000, seven pointer placements per length and the module's declared memory size. A defect that appears only at a longer length, at a near-wrap pointer or in a larger memory is outside it. A separate round 4 run placed the input at the top of a 4 GiB memory for 129 modules, and all 129 gave the same bytes as at 1 MiB.

Blocked Adler-32. The checker refuses clang's zlib-blocked `mz_adler32` although the fold is valid. A repair needs six pieces: a null-pointer exclusion (the function returns 1 for pointer 0), a second length form `5552*K + M`, control arithmetic on the remainder, a peeled first iteration, nested summaries with a frame per level, and a congruence atom for the unreduced sums with rules in `equal`, `subst`, `remap`, `zeroStep`, `opaque` and the image comparison. The estimate is 30 to 50 hours and the work is deferred. The two drivers it would unlock, `miniz-compress` and `miniz-decompress`, would still need an allocator certificate before either accelerates.

### Boundary-State Speculation Beyond Registers

Three follow-up studies test whether the exact mode of the previous section, which runs chunks without
access tracking and compares explicit boundary state, extends past a scalar state. Speedups come
from the Linux rig at eight workers (one-minute load 0.0 to 3.6, governor `powersave`, three sessions
of five rounds, medians of the session medians). The first runs were on a Mac at a load of 14 to 56
and are not used. Every timed sample on the rig equalled the serial state, and so did every sample
of the Mac runs (1,635 of 1,635 for state in memory, 6,075 of 6,075 for sweeps).

State in memory (`src/folds/affine-state.ts`, `probeState` and `foldState`). The entry is
`(context, pointer, length)` and the state lives in a context struct that the call reads and writes in
place. Discovery by trial splits up to 256 bytes into state, read-only parameters and scratch, groups
state bytes that interact into factors, and tests each factor over GF(2), Z/2^32 words and one
little or big endian integer with the five checks of the scalar probe. It recovered a CRC-32 context
with a magic parameter, a CRC register beside a length counter (two factors), a Fletcher pair, a
polynomial hash whose multiplier sits in the context, a last-8-bytes register, and the unmodified
tiny-AES `AES_CTR_xcrypt_buffer` (one 128-bit big-endian counter). It refused the corpus SHA-256, SHA-1,
MD5 and xxHash32 updates over their real contexts (they trap on random state, and a reachable-state
additivity check fails), a CRC with a coupled counter, and a kernel with a counter outside the
context. The adversarial CRC that flips one bit at a rare register value passes the probe, and exact
mode recorded a mismatch at chunk 3 and returned the serial state. At 64 MiB exact mode reached 1.96x
for the CRC context, 1.84x for the CRC register beside a counter, 1.34x for last-8 and 1.25x for the
polynomial hash, and lost on the Fletcher pair (0.52x, a kernel of about 0.5 ns per byte whose
fixed costs dominate). The AES-CTR fold reached 2.74x at 8 MiB. The CRC rows sit near the scalar
form's 2.1x on the same rig. Limits found: a byte that changes only on rare inputs can be missed by trial discovery, and
output a call writes and never reads (a hash value, ciphertext) is not returned, so the AES-CTR fold
returns the counter and not the ciphertext.

Recorded boundary states (`src/folds/boundaries.ts`, `recordBoundaries` and `verifyBoundaries`). A serial
run records the state every `step` bytes; the caller keeps the log. A later run executes every chunk
in parallel from its recorded start and compares each end state with the next recorded start, so a
chain that is not affine (SHA-256, SHA-1, MD5) becomes a parallel verification. By the same induction
the result is serial for any log; eleven forged, stale or wrong-width logs per subject never changed a
result. With 16 chunks on eight workers an identical rerun reached 3.2x to 3.7x at 8 MiB and 3.9x to
4.6x at 64 MiB (SHA-256 4.58x, SHA-1 4.51x, MD5 3.92x; ideal 8x; CPU ratio 1.2 to 1.4). An edit nine
tenths in kept 3.1x to 3.5x at 64 MiB and one half in kept 1.3x to 1.5x. An edit one tenth in lost
(0.72x to 0.86x), because the first mismatch forces the remainder to run serially after the wasted
parallel pass. A chain that forgets (a nonlinear hash of the last 8 bytes) kept 3.95x to 4.04x at
64 MiB through an edit anywhere that left a chunk's end state unchanged, and fell to 1.42x when the
edit changed the end state. The recording run costs a serial run (0.95x to 1.00x at 8 and 64 MiB, 0.8x
to 0.9x at 1 MiB).

Fixed-point sweeps (`scripts/research/sweeps-*.ts`, a harness with no library change). Chunks guess a
start state, run untracked in parallel, and rerun when the assumed start differs from the previous
chunk's end, until nothing changes. On 1 MiB of text at eight chunks a UTF-8 validating DFA converged
in 1 sweep (8 chunk runs; 3.54x at 64 MiB at CPU ratio 1.29), and with a sticky error flag it also
took 1 sweep (3.40x), but needed 8 sweeps at 32 chunks on 64 KiB. A quote-aware CSV scanner, a CSV
scanner with a row count, a Base64 validity DFA and a run-length decoder took 8 sweeps at eight
chunks, as did the CRC-32 and SHA-256 controls, and speedup fell to 0.24x to 0.64x at 64 MiB because
each pass copies the input and reruns most chunks. The boundary state sets agree: the UTF-8 DFA collapses to one end state within 64 bytes from
any of 256 start states, the counters do not collapse. The mechanism therefore holds for state that
resynchronises and fails for state that carries a count. Whether resynchronising DFAs are already
covered by published parallel DFA work (Mytkowicz et al. enumerate start states) was not checked
against the original papers here, so this is not offered as new.

The common structure is a predictor of chunk start states (recovered algebra, a recorded log, a
guessed fixed point) and one validator that compares explicit end state with the next start, which
keeps the result equal to serial without trusting the predictor. Whether that structure is
a contribution or a repackaging of known speculation and checkpointing work is open: the literature
reading behind it is incomplete. The rig runs cover one machine at eight workers, one input stream
per size, and no width or size sweep for state in memory or recorded boundaries.

### Slice Pool, Admission Quality and Mixed Record Sizes

The 30 drivers ran through `SlicePool` at their default record counts (`results/corpus/slice-pool-census/`, eight workers, three sessions of five rounds, fresh process per cell, quiet rig). Twenty run exact at 1.94x to 3.88x: all five hashes and checksums of independent messages (SHA-256 3.43x, SHA-1 3.56x, MD5 3.75x, CRC-32 3.34x, Adler-32 2.58x), the AES modes, LZ4 compress and decompress, JSMN, the KissFFT complex and real drivers, xxHash32, xxHash64, xxHash3, the 6502 emulator over independent images, and the slot variants of MD5, JSMN and AES-CBC encrypt. Ten fail the output check in at least one session: miniz compress and decompress, the four QOI drivers, and the `-shared` variants of JSMN, KissFFT real, AES-CBC decrypt and SHA-256, which are the file-scope statics and allocator cursors that earlier sections isolate. Four of the ten passed in some sessions and failed in others, which is what a race on shared state looks like. With `audit: true` the pool threw `SliceConflictError` on seven of eight failing drivers tried, agreed with the serial run on the four passing drivers tried, and trapped on the eighth (a Mac run for correctness only, `audit-check.txt`). Over all 30 loops, with a failed or inapplicable mode counted as serial, the geometric mean speedup is 0.98 for automatic admission, 0.56 for forced, 1.89 for the explicit private contexts, 2.10 for the slice pool and 2.72 for the best exact mode per loop. These are the baselines the route is judged against: the serial program, the tracked automatic and forced routes, the copying explicit route and the in-place declared route. The source-level baseline is the same driver compiled natively with a parallel-for over the records (`results/corpus/native-baseline/`, eight threads, same split as the slice pool): its output equals serial on 37 of 38 drivers (a KissFFT config that holds scratch is a race by design) at a geometric mean of 3.46x with 36 above 2x, against 2.80x and 31 above 2x for the best exact wasm mode per driver, which is 0.81 of native. Wasm is ahead only where records are tiny and thread hand-off dominates (wyhash 3.12x against 1.44x) and behind on digests of large records (xxHash64 1.94x against 6.39x, SHA-256 3.43x against 5.43x). The native code has no sandbox, bounds checks or linear memory, so it is an upper reference; no library's own threaded API was run.

Admission quality was scored against the measured modes (`scripts/research/admission-quality.mjs`). A loop is labeled winnable when a tracked route beats serial in at least two thirds of sessions. Automatic admission admitted 17 of 30 loops and won on 7, refused all 13 loops where no tracked route wins and refused none that could win. It also admitted 10 loops where no tracked route wins, which is the wrong-admit cost. Regret is the extra time against the best measured tracked mode: 0.172 on average, 0.329 at the 90th percentile and 0.157 weighted by serial time, against 1.565 for always dispatching and 0.186 for never dispatching; with the median estimator now the default the equal-size figure is 0.186, the same as never dispatching, so automatic admission buys little on the 30 loops beyond avoiding the large losses of forcing. A fixed rule that admits when the serial work is at least 5 ms, fitted on 20 loops and tested on the other 10 (every third loop in sorted order), admitted 13 loops including all 7 winners, and its test regret was 0.070 against 0.124 for automatic admission, though its regret weighted by serial time on the train loops was 0.398 against 0.182. That accounting favored the rule: it was charged serial time for the loops it refused, while the loops automatic refused pay a refusal path (0.87x to 0.97x on xxHash64, JSMN and QOI encode). With the same refusal cost charged to the gate, and the protected route behind it, a gate of at least 4 ms of serial work and at least 50 us per record has test regret 0.103 against 0.124 and train regret 0.110 against 0.196; the gain comes from refusing five losing loops of 3.3 to 4.5 ms. The comparison has three limits. Every driver has 128 or 64 records, so serial work is a per-record cost cut at about 39 us; no loop has serial work between 4.5 and 6.5 ms, so every threshold in that gap makes identical decisions; and the 30 drivers are 12 families, with the seven winners from six. The first tracked batch does limit the loss of a wrong admit: on the 10 loops automatic admitted where no tracked route wins, it ran at 0.81x on average (worst 0.53x) against 0.59x (worst 0.17x) for forced, which has neither the batch nor the bound stop. The supported claim is therefore that the first batch and the bound stop cap the downside of a serial-work gate. The claim that the first batch selects winners the serial time cannot is not supported on these 30 loops, and the held-out drivers below give one case where it does. One pair carries information the serial time lacks: SHA-256 and its shared-state variant have 13.1 and 13.0 ms of serial work, and automatic admitted both and got 2.01x and 0.89x. A crude count of constant-address stores and global writes does not separate them (`results/corpus/slice-pool-census/static-footprint.md`). The gate parameters, and the rule for adopting them (it misses no loop that automatic wins by more than 1.05x and its mean regret is not above automatic's), were written down before the held-out drivers of the broader workload set ran; those drivers rejected the gate. The comparison uses the measured serial work, which Folio estimates from its first iteration, so it does not cover a rule that must work from static cost.

Unequal record sizes were tested on the eight programs whose records can be cut to any length, with sizes of 1, 1/2, 1/4, 1/8 and 1/16 of the largest in a fixed pattern that makes the first record the smallest of its cycle. Automatic admission lost two of its seven winners: MD5 fell from 1.46x to 0.98x and CRC-32 from 1.52x to 0.98x. The admission record shows why. For MD5 iteration 0 took 0.0072 ms, the estimate of the remaining work was 0.92 ms against the 2.5 ms floor, and the loop ran all 128 iterations serially, while the forced route reached 1.21x. The serial probe that re-admits a refused loop takes the minimum of the recent per-iteration times, which a mix of sizes pulls low. The second-chance option did not recover them (0.98x and 0.99x) and cost SHA-256 (2.01x to 1.00x). The explicit route kept 2.5x to 3.2x on the hashes and checksums, and the slice pool kept 3.1x to 3.6x at the even grain; at a grain of four records it fell to 2.7x to 3.2x, and xxHash64 to 1.0x, because each slice is a task round trip. The probe now takes the median of its block means instead of the lower of the last two (`results/corpus/admission-estimator/`). On the same mixed sizes the median gives MD5 1.03x and CRC-32 1.10x (forced 1.21x and 1.56x), SHA-256 1.50x and SHA-1 1.23x, with no new loss. The mean and the 75th percentile do as well on MD5 and CRC-32 but admit Adler-32 and lose it (0.49x and 0.44x), so they were rejected. On the 30 equal-size drivers all four estimators admit 17 loops and win on the same 7, with regret inside the run-to-run noise (0.150 to 0.186). The median does not reach the forced route, because admission still waits for the probe blocks, and a refused loop still pays a call into the replay function per iteration, 3 to 13 percent on cheap records. The median was chosen on the same eight mixed-size programs it is scored on, with one size pattern and one machine, and sizes that change inside one running pool were tested only for MD5, SHA-256, SHA-1, miniz CRC-32 and xxHash32 with one alternation of two sizes: a call with larger records dispatches at once after calls with small ones, with no verdict carried over, and speedup rises over the next calls as the workers warm up.

### Held-Out Workloads

Six more projects were pinned and built as eight bulk drivers before anyone looked at how Folio treats them (`results/corpus/held-out-workloads/`): brotli compress and decompress, wyhash, BLAKE2, QOA encode and decode, yyjson read and md4c Markdown to HTML. Each was chosen by the written selection rule, pinned to a tag or commit with its license file read, built without editing the library, and checked against an independent reference. Record counts and sizes differ across the set (16 to 4096 records, 0.86 ms to 58.7 ms of serial work). On the rig, eight workers, three sessions of five rounds, explicit private contexts win on all eight (1.94x to 3.96x, every output equal to serial), automatic admission wins on one (BLAKE2, 1.84x) and refuses five at 0.98x to 1.00x, and it admitted two where no tracked route wins and ran at 0.82x and 0.80x against 0.13x and 0.10x forced. The in-place route is exact on BLAKE2 (3.46x) and wyhash (3.12x), the two programs without an allocator, and fails or flakes on the six that allocate, which is the class that fails in the census. The geometric mean over the eight is 1.02 for automatic admission, 2.66 for explicit private contexts and 1.35 for the slice pool. The gate fitted on the corpus (at least 4 ms of serial work and 50 us per record) fails both conditions written for it: it misses BLAKE2 at 42.4 us per record, which automatic admission wins at 1.84x, and its mean regret is 0.154 against 0.089. It is not adopted. Eight programs from six projects are a small held-out set, one winner carries the comparison, and three more projects that passed the license gate were not built.

### Ownership Certificate and the Slice Route

The usage guides are [Folds and Certificates](docs/modules/folds-and-certificates.md) for the certificate and [Pools](docs/modules/pools.md) for the slice pool.

Fixed-address scratch and allocator state are separate problems. The ownership certificate treats a driver as a proof with six obligations: state isolation, read before write, aliasing through indirect pointers and bulk operations, the final state the owner must rebuild, escaping addresses, and failure (a trap or aborted iteration publishes nothing). `certifyOwnership` in `src/ownership/index.ts` fails closed and returns a window, a copy-out rule and the premises it relied on, or a typed refusal. `verifyOwnership` re-derives the certificate. The routes that run a certified driver are the iteration pool with a per-worker shadow window (`src/ownership/redirect.ts`) and the in-place slice pool (`src/ownership/slices.ts`).

The locked gate was 8 of the 10 failing drivers certified. The result is 6 of 10, so the gate is NOT MET. The six are `aes-cbc-decrypt-shared`, `sha256-shared` (with the `prefix` option), `jsmn-parse-shared`, `kissfft-real-shared` (with its configuration premise), and `qoi-encode` and `qoi-decode` built with ARENA 65520 (the approved change from 65536). The 8-driver goal was retired on 11 November because the remaining drivers each turned out to need a program-specific invariant.

Each mechanism built for the gate unblocked one driver, with one exception. A prefix-written domain unblocked `sha256-shared`, relational bounds `jsmn-parse-shared`, a configuration premise `kissfft-real-shared`, and the group of nullable pointers, width-tracked cells, extents and an output cursor the qoi pair. The remaining drivers need content invariants of the program: Kraft completeness for `miniz-decompress`, character-class and sentinel-terminated tables for `md4c-html`, NUL padding and UTF-8 state machines for `yyjson-read`, and ring-buffer fields with 40 hasher variants for `brotli-compress`. The certification runs record `qoa-encode` and `miniz-compress` as true violations. `yyjson-read` stops at `ptr-deref (provenance)` on the character-class table load in `read_root_single`. `brotli-compress` stops at the 4,000,000-step budget inside `CreateBackwardReferencesNH40`; the budget was not raised, so that stop is a cost and not a refusal. The checker covers one pattern per mechanism, and each new pattern costs its own domain.

Each certified driver passes a gate on the slice route (`results/execution/ownership-slice-gates/`): widths 1, 2, 4 and 8, three record counts, three generators, and runs with the table pointer corrupted so that a record traps. `aes-cbc-decrypt-shared` is 72 of 72 runs equal to serial (36 trapping), `sha256-shared` 72 of 72 (36), `jsmn-parse-shared` 72 of 72 (36), `kissfft-real-shared` 108 of 108 (72), `qoi-encode` 84 of 84 (36) and `qoi-decode` 84 of 84 (36). A negative control that empties the copy-out differs at byte 66,064, 65,792, 65,536, 1,069,334, 65,550 and 65,537 for the six drivers in that order.

The qoi cursor adversary (`results/execution/ownership-cursor-adversary/`) generated 1,324 mutants: 779 refused and 545 accepted. Of the accepted, 539 equal serial on the slice route, 5 differ and 1 reads `diverges` in the merged file. The 5 differences have one cause: a mutant replaces a base pointer with a record-derived pointer, which breaks the listed premise that record pointers stay inside their regions (28 mutants break it in all, 5 of them visibly). The one `diverges` row is `notRunnable` in one file and `equal` in another, and the files do not show the cause.

The certificates rest on premises the checker does not prove: `writes` names every non-window byte a record writes, record pointers stay inside their regions, the stack pointer is the single non-delta mutable global, by position, and the loop test of the entry compares only loop counters and the record count. The router must pass real `regions` and `writes`. A false certificate for the slice route came from a store at `4096 + 5*sum` that the certificate accepted and that could land in another record's output slot. The gate found it, `wildStores` is now recorded and `ownershipSlices` refuses a certificate with wild stores, with a regression test.

Speedup on the slice route, `aes-cbc-decrypt-shared`, 256 records, 15 paired rounds with a fresh process per arm, on a quiet x86_64 Ryzen 9 9900X in a container with six CPUs and again with ten (`results/execution/ownership-slice-rig/`). Median over serial: 8 workers 4.07x (range 1.92 to 5.96) with six CPUs and 5.64x (3.38 to 6.20) with ten, 4 workers 3.19x in both, 2 workers 1.70x and 1.68x, 1 worker 0.84x and 0.83x. All 240 rows of the two slice files have correct output. The 8-worker arms are noisy: a six-CPU quota serves eight workers and the main thread. Redirecting the window costs 1.16x per thread on this machine. The redirect route on the iteration pool does not pay on the same module: at 8 workers it reads 0.76x of serial (six CPUs) and 1.10x (ten CPUs), and one worker reads 0.16x, because that route tracks every access and validates in order. The slice route is the one that pays. The speedup covers one driver.

**Audit state.** The six certificates were audited on one tree before red team round 2: census 6 of 6, the six gates and ten adversary families gave 0 accepted-and-wrong over about 15,900 mutants. The audit prompted fixes for three false-certificate classes before it ran clean: a local carried across records, a loop counter read as data, and loop tests on derived limits. Red team round 2 then found classes the audit did not: a `memory.size` read, a data-dependent early exit from the record loop, and slice base parameters read as data. Its counts are 20,000 generated modules, of which 4,301 were accepted and 253 of those accepted modules gave output that differed from serial (`memory.size` 62, data-dependent exit 59, base parameters read as data 132), and 960 router cases over 208 modules, which showed one routing hazard that comes from an incomplete `writes` list in the call and not from a certificate. Each class reproduces on a hand-written module with no random statement and is pinned by a regression test in `tests/unit/ownership/index.test.ts`. The checker now refuses all three classes, and `OWNERSHIP_CHECKER` moved to `folio-ownership-2`. Hand attacks on that first fix found five more accepted shapes that the generator cannot produce (a loop that falls off its end, and base or count values read as an address, a size or a loop bound), and red team round 3 found four more classes before the freeze: two record loops that carry a value, reverse record order, a cell read before the loop and rewritten inside it, and a record pointer plus a flagged offset. All are closed in the frozen checker. The round 2 generator rerun on an earlier state of the fixed checker accepted 3,939 of 20,000 modules and none differed from serial. The round 3 batch on the frozen tree accepted 3,070 of 20,000 and none differed, but 2,455 of those acceptances carry no attack statement and 8 of the 20 round 3 frame shapes were never accepted, so the batch does not show that the tree is free of such classes. The re-audit on the frozen tree, split across the Mac and the rig, certified all six drivers (census 6 of 6), passed the twelve gates with their negative controls and found no accepted-and-wrong module in any adversary family or in the base split. Its accepted counts equal the old tree's in every family, so those families do not exercise the new refusals, and seven base split jobs timed out at 60 s on a loaded Mac with the accepted count unchanged (cause not measured). Three rounds each found classes the one before missed, so this report calls the six certificates tested by three red team rounds and a re-audit, and does not call them audited or proved. The out-pointer stride, the premise that record pointers stay inside their regions and the stack residue stay premises. The generator rows are in `results/certification/ownership-red-team` and the re-audit logs in `results/certification/ownership-reaudit`. Rules added late in the work (summary hulls, `refineSum`, the plain cursor, relative branches and differences, `curClose`, soft caps) have had no adversary run of their own, and `curClose`, the ordering widening and the soft caps have had no rule-removal run. Tables that used qoi modules built at ARENA 65536 carry the label of the Limits table until they are remeasured. The final corpus uses the shim's arena allocator for every driver, so the window route is expected to certify none of them and the ablation will show the ownership work contributing about zero there.

### Router and Development Ablation

The usage guide is [Folds and Certificates](docs/modules/folds-and-certificates.md), and [Parallel Execution](docs/studies/parallel-execution.md) summarizes the gates.

`src/routing/index.ts` chooses a route per call in a fixed order: certified summary, certified private window in place, tracked speculation where its assumptions hold, native serial otherwise. Its certificate cache is keyed by the module SHA-256, the backend, the checker versions, the options and `ROUTER_VERSION` (now `folio-router-2`), and it caches refusals. After a plain refusal it tries the prefix domain, and a refusal of that second call keeps the plain reason. A tracked call can lower the per-record serial estimate to its own measured first iteration, and the judge ends a dispatch after two losing dispatches in a row.

This is a development result. The 38 development drivers were also the data the router constants were fitted on (a window floor of 0.8 ms and a summary minimum of 1 MiB in `routerConstants`, a tracked floor taken from the admission constants). Nothing here is a measurement on the final corpus.

On a quiet Ryzen 9 9900X (container with ten CPUs, 8 workers, ten paired rounds, fresh process per row, arms rotated) the router's geomean over the 38 drivers is 1.209 with a driver-level bootstrap interval of 1.068 to 1.395 (10,000 resamples, seed 12345) (`results/execution/router-development-sweep/`). The slowest 10% of drivers read 0.981. The probability that the geomean reaches 1.20 is 0.52. The 1,140 rows have 0 errors and 0 wrong outputs, and 0 of 1,140 samples are flagged as overlapping another container above 10% CPU. The point estimate meets the development target of 1.20 and 0.90 for the slowest tenth. The interval does not exclude 1.0.

The margin rests on a few drivers. Without `qoa-encode` the geomean is 1.182. With `sha256-shared` at 1.0 (the figure before the prefix domain) it is 1.160, and with both window drivers `sha256-shared` and `jsmn-parse-shared` at 1.0 it is 1.149. Two earlier sweeps overlapped other containers (810 and 453 of 1,140 samples flagged) and read 1.238 and 1.247. Pooled over all three sweeps (3,420 rows) the geomean is 1.227.

For the 12 development allocator drivers, whole linear memory outside the stack zone was compared between a serial run and the tracked route after each of three calls: 24 rows, 72 comparisons, 0 differing bytes, and the negative control (one flipped byte) is detected in 24 of 24 (`results/execution/router-memory-equality/`). This is one input per driver, and it is not a proof.

The five-mode ablation exists as a harness (`scripts/research/router-ablation.ts`). On the development corpus the certification decisions of the independent analyses and the shared analysis are identical on 38 of 38 drivers, and the certification times overlap across three repetitions (independent 9.9 to 10.7 s, shared 10.1 to 10.4 s), so no benefit of one shared analysis is shown or claimed. The earlier development table (Mac, load 5 to 19, router before two changes) gave geomeans of 1.127 for the unrouted route, 0.999 for the certified summary alone, 1.037 for the window alone, 1.027 for the two analyses run independently and 1.033 for one shared analysis (`results/execution/router-ablation-development/`).

Not measured. The qoi pair now certifies, and the sweep ran before the rebuild with both routed to `serial/allocator-state`. The tracked route for `allocator-state` refusals is a policy choice: soundness there rests on the iteration route's window and ordered validation and not on a certificate. The five modes were not rerun over the 38 drivers after the router changed. The gate on the frozen final corpus is NOT MET on both architectures. The router geomean over the 47 drivers is 0.899 on x86_64 (sessions 0.897, 0.900, 0.900) and 0.900 on arm64 (0.894, 0.906, 0.898), against the line 1.20. The slowest of the five slowest drivers, the pre-registered reading of the slowest tenth, is 0.594 on x86_64 and 0.561 on arm64, against 0.90; the harness `p10`, the fifth smallest, is 0.722 and 0.715 and would not pass either. The driver-level bootstrap (10,000 resamples, seed 12345) gives 0.861 to 0.935 on x86_64 and 0.858 to 0.941 on arm64, and the probability of reaching 1.20 is 0.00 on both. Pooled geomean per mode, x86_64 then arm64: serial 1.000 (control), `w1` 0.895 and 0.905, `w2` 0.910 and 0.902, `independent` 0.908 and 0.903, `shared` 0.857 and 0.875, `router` 0.899 and 0.900. In the timed rows the router ran serial for 46 of 47 drivers on both architectures: 23 refused as `unclassified-dependency` and 23 below the route floor. The one window certificate, `minimp3-mp3dec_init`, ran the window route in 21 of 30 arm64 rounds and in none on x86_64, where dispatch was lost. 41 drivers read below 1.00 on x86_64 and 42 on arm64, led by `mpack`, `nanopb`, `ryu` and `tinycbor` drivers whose serial call takes 0.002 to 0.04 ms. The cause of the serial-path overhead was not examined in this study.

**Post hoc readings.** These were computed after the outcome. They are not the pre-registered verdict, and by the pre-registration's own rule they are development readings. No geomean threshold at or above 1.00 is met: the router's best driver on x86_64 reads 1.049, and on arm64 three drivers read above 1.05 (best 1.220). Split at a serial call of 0.05 ms, the 21 drivers below it have a geomean of 0.797 on x86_64 and 0.802 on arm64 (slowest 0.594 and 0.561). The 26 drivers at or above it have a geomean of 0.991 on x86_64, with the slowest at 0.957 and none below 0.95. On arm64 their geomean is 0.988, and `cjson-cJSON_ParseWithLength` (0.828), `minimp3-mp3dec_init` (0.854) and `cjson-cJSON_ParseWithLengthOpts` (0.860) fall below 0.90. A gate of at most 10 percent slowdown on calls above 0.05 ms would be met on x86_64 and not on arm64, and it would measure harm avoided, not speedup. The 0.05 ms cut was chosen after the data.

### Final Corpus and Baselines

The final corpus was drawn once, before any Folio run on it. The seed `folio-v1.1-final-corpus` was fixed first, at most 6 drivers per project were allowed, and the draw returned 47 drivers from 10 projects: libdeflate 6, cJSON 6, tinycbor 6, mpack 6, stb 6, nanopb 5, base64 4, ryu 4, minimp3 2 and pcre2 2. Every driver builds under one freestanding shim and takes the development corpus's host ABI. The pre-registration, the candidate list and the `FROZEN` marker were committed in `c3640d4`, and the registration text records the shim digest and the manifest hash. Ten projects fall short of the target of 12, and five more (zstd, dr_libs, pffft, picohttpparser, picojpeg) were held out for a missing licence file or a pending licence decision. The shim's function list grew while compile errors were being read on the same pool the count uses, so the corpus is not an independent draw from the world of C projects. The final evaluation ran once, on Folio commit `32d3f100048809a6266488e1f32583036b049b6b` with `ROUTER_VERSION` `folio-router-2` and `OWNERSHIP_CHECKER` `folio-ownership-2`, after the adapter `router-ablation-final.ts` was committed and every frozen input hash was checked equal. It ran three sessions of ten rounds on an x86_64 rig and three on an arm64 Mac, six arms per driver, 17,484 rows including a correctness pass, with 0 wrong outputs and 0 errors. Gate 3 is met. Gates 1 and 2 are not met on either architecture in any session. The window route certified 1 of 47 drivers, which is the outcome the corpus note above expected: the ownership work contributes close to nothing on this corpus. The three Mac sessions are labelled loaded by the load rule, with 189 and 90 rows flagged in sessions 2 and 3, kept; the rig sessions are quiet. The baselines from other systems are reported unsupported on all 47 drivers, with the reason classes of the baselines study, and were not run. Any change to Folio after this outcome turns the corpus into a development set. Rows, analysis and the instrument hash are in `results/execution/final-evaluation`.

On the 38 development drivers, the built comparison arm of Morihata and Sato (coefficient inference for one reduction variable over six semirings) supports 0 of 38: every driver is `not-a-reduction` with no state entry, because the modules export only `bulk` and `bulk_chunks` and records carry no state. The Jiang artifact and the Perspective artifact each failed to build or run on these inputs (a pass that finds the loop by an IR block name that release builds do not emit, and a profiler that dies on an emulated host), so neither supports any driver. The fair comparison for the Morihata arm is on stream subjects, where Folio's affine certifier scores 11 of 14. The Morihata count comes from the raw rows of that run; the two artifact results come from its notes.

### Unmodified External Programs

Three outside programs were built unchanged at `-O2` and run as one call of `main`: aobench, 6pack with FastLZ and llama2.c (`results/execution/external-applications/`). The pass line, fixed before any Folio run, was a median of at least 1.20 over serial Wasm with an interval above 1.0 on the rig. It is not met. The automatic route stayed serial on all three (`unsupported-module`, 0 workers) and the paired speedup reads 1.002 (0.999 to 1.007), 1.002 (0.996 to 1.004) and 1.001 (0.998 to 1.003), with 0 wrong outputs in 126 timed samples. No region reaches the 200,000-unit admission threshold, and the iteration route refuses all three: the hot loops nest inside one function or inline into a larger one, and the trip counts of the generation loops cannot be computed before the loop starts. `decide()` on `main` refuses because `main(argc, argv)` does not fit the call convention, which says nothing about the programs. The five-mode ablation was not run. Forcing admission (`minimumRegionWork: 0`) took aobench to 16.8 million regions and about 0.04x of serial, and the other two programs produced no row in 600 s. This closes automatic discovery on unmodified `-O2` builds of these three programs. The objective stays open.

### What the Corpus Shows

On the 21 library kernels, default automatic extraction does not help, and forcing it makes every
extracted kernel slower. A caller-named boundary with private contexts speeds up all 21 kernels at
least slightly and 18 of 21 by 2x or more with learned pages on the Ryzen machine, with a reset cost
that depends on the policy. On BLAKE3, a program Folio did not shape, the iteration route finds the
independent iterations of one loop and reaches 2.0x to 3.1x under default admission on the Ryzen
machine. It gains 1.7x to 2.1x on a second program (SHA-256) written with the per-input work in a helper
and does not help a third (LZ4) or the plain form of the second. The explicit route raises batched
throughput over independent calls, and the iteration route lowers the latency of one call whose
iterations are independent. The evidence does not show automatic discovery of task boundaries in
general or any result on a full application. Repeats of the widest explicit arm differ by up to a factor
of about 1.5 for the long kernels and 2 for the shortest.

---

## Consumer Boundaries

### PHP Preparation Blocker

The shipping 13,401,751-byte PHP artifact has SHA256
`95447d3dd001ccbdbb392a6f5f64210380712a76cf22b00487333277414ba6e4`. The failure came from Folio's
per-access helpers. It was not a million functions in PHP. Reproduction with the unchanged
extractor hit V8's one-million defined-function limit [17]. Imports explain the difference between
Binaryen's total and the exception:

| Module                | Imported functions | Defined functions | Total functions |
| --------------------- | -----------------: | ----------------: | --------------: |
| Original PHP          |                103 |            12,378 |          12,481 |
| Previous coordinator  |             57,143 |         1,258,580 |       1,315,723 |
| Corrected coordinator |             57,143 |           191,925 |         249,068 |
| Extracted worker      |                  0 |           114,076 |         114,076 |
| Tracked worker        |                  7 |           114,077 |         114,084 |

`extract.ts` now interns load/store barrier helpers by operand types and every non-operand opcode
attribute: width, sign, offset, alignment, atomic order and result type. Only one admitted memory
is involved. Operand evaluation order, draining, native traps and bit values stay unchanged.
Generated helpers fall from **1,132,678 to 66,023**, including **7,815** memory-operation variants.
Both versions outline 56,486 functions and discover 57,038 regions. The corrected coordinator has
2,591 admitted entries and 789 analysis diagnostics; reducing instrumentation kept the regions.
Regression tests compare whole memory, observed values, opcode variants and out-of-bounds traps.

A second defect appeared during worker preparation: the compiler scanned every export for every
function. A live stack sample found repeated export-name decoding; that run was stopped and is not
a timing result. `compiler.ts` now indexes exports once by function, preserving every alias and
prototype-like name. Corrected instrumented preparation completes in **116.242 s** in one
local Node 26.8.2 run. All three generated binaries validate in V8. This is a completion observation,
not a measured preparation speedup. The legacy path still reports host/non-memory imports, while
the generalized control plan is present. Evidence: `results/compiler/php/before.json`,
`results/compiler/php/prepared.json` and `scripts/probe/php-preparation.ts`. Binary validation
alone does not establish boot or render.

### PHP Boot and Uncached Drupal Render

`results/compatibility/php-render/result.json` records a local differential using a Drupal-on-Wasm consumer's
existing interpreter factory seam, tuned PHP glue, interpreter memory settings, lazy Drupal and
driver mounts, SQLite bridge, boundary codec, ten boot shim fragments, kernel boot and page render. Its encoded SQL asset chunks seed Node SQLite through
the existing bridge. The owner keeps initialization and synchronous callbacks on raw exports;
only the existing Promise-shaped `pib_run` request enters `Folio.run()`. This changes no callback
to an asynchronous ABI.

Two defects appeared only when executing the real consumer. Binaryen moved PHP's memory import
ahead of its original 103 function imports, so the runtime correctly refused optimized
instantiation. `src/execution/import-order.ts` now restores observable original lookup order while preserving
the relative order of every Wasm index-space kind, including generated imports. An incompatible
per-kind change is rejected. Getter-order and call-index differential tests cover this fix; the
runtime binding-order guard remains. The next attempt exhausted a 4 GiB JS heap before boot:
the import proxy rebuilt all 57,038 internal region bindings per namespace lookup. `node.ts` now
caches only Folio's own namespace once. Caller namespace effects remain uncached. A regression
counts exactly one suspension wrapper per region plus the two join/poll wrappers.

With both fixes, the prepared coordinator admits `pib_run` and passes:

| Observation                                      | Native and Folio                                                                    |
| ------------------------------------------------ | ----------------------------------------------------------------------------------- |
| PHP boot                                         | PHP 8.5.2, 64-bit integers                                                          |
| Exception continuation                           | Expected caught PHP exception                                                       |
| Drupal kernel                                    | `ok=true`, database present                                                         |
| Real anonymous `/` render                        | HTTP 200, 17,699 bytes, no cookies                                                  |
| Cache state                                      | `page=MISS`, `dynamic_page_cache=MISS`                                              |
| Local SQL observations                           | 268 logical calls, 218 rows returned, 91 rows changed                               |
| Ordered SQL statement shapes, including counters | 804 statements; identical SHA256                                                    |
| Lazy ROM                                         | 11,674 files mounted; 1,844 files / 10,371,131 bytes materialized; 115 driver files |
| PHP memory after render                          | 86,638,592 bytes                                                                    |

HTML matches byte for byte after replacing only the 64 hex digits of the per-render Views DOM
nonce and `user.permissionsHash`. The raw HTML differs at those inputs. The normalized hash is
`5b6c9190cc1769951cdd60070ca6ed7eab539e493a78b1df19a3a6f78d2da2bc`. Two native-only renders also
differ byte for byte and agree after the same normalization, so those two fields vary between any
two renders and say nothing about Folio. Ordered SQL statement-shape
hash is `3055da9e6fbe632a9efaedcd6c522aa83adaf4a1325db1ba1d5a2ef8d1ad7400`. This compares
statement shapes/order and row counters, not every bound value or the complete final database.

The run uses the prepared coordinator, not the rejected original-module fallback. All three
top-level calls report control-flow extraction, one region, **zero dispatched workers**, zero
replays/fallbacks and `single-region`. Two worker threads were admitted and joined at cleanup;
their presence does not prove parallel PHP execution. The ordinary PHP heap is not proved
physically shared, and no PHP speedup, deployed Drupal distribution capacity or exhaustive callback/longjmp
coverage is claimed. This closes local boot and render compatibility. Larger useful regions,
consumer effects validation and a shared-heap or paged-memory build remain the route to acceleration.

The harness is `scripts/probe/php-render.ts`, with `FOLIO_CONSUMER` naming a checkout of the
Drupal-on-Wasm consumer. A rerun from the repository in both modes reproduced the recorded 200 status, 17,699
bytes, `MISS` and `MISS` caches, zero dispatched workers, and the same ordered SQL statement-shape
hash. Preparing the module inside that rerun takes about two minutes and is cached in `build/`.
The record holds no timing comparison, and one uncontrolled rerun is not one.

### Machine-Core Coverage and the Process Boundary

`scripts/probe/artifact-coverage.ts` collects `inspect()` from Linux-on-Wasm machine artifacts. `automatic`
means an admitted static plan; it does not measure dynamic coverage or guarantee concurrency.
None has a native direct-write guard.

| Artifact                       |  Bytes | Function exports | Automatic entries | Execution checked                                     |
| ------------------------------ | -----: | ---------------: | ----------------: | ----------------------------------------------------- |
| Machine core ABI1              |  4,303 |               12 |                 6 | Earlier queue differential still applies              |
| Katybug emitted region         | 68,467 |                1 |                 0 | Import binding and inspection only                    |
| wasm32-linux ABI process probe | 60,522 |              188 |                63 | Three libc calls; full 8 MiB memory and returns exact |

The artifact coverage record in `results/` holds the hashes, every exported function's inspection,
imports and run reports. Both process `memset` calls execute four speculative regions on two
workers; `memcpy` is serial. Unexpected syscall imports throw. These are process-memory
functions only; no Linux boot, process main, syscall test or speedup measurement ran. The lifted module's
host access helpers, mutable GOT global and i64 result leave its sole export native.

The adapter seam for such a machine is its user-instance constructor and environment, plus
dynamic-loader instance construction. They own memory, stack pointer, TLS, relocation bases,
tables, syscall callbacks, mapping guards and JSPI runner lifetime. Keep those capabilities at the
authoritative machine. The first distributed integration should be
an independent-process capsule: private memory, immutable filesystem generations, local reads,
buffered effects and one validated effect-log publication. Changed generations discard speculative
effects before irreversible output. Pipes, signals, credentials, fd offsets, partial I/O and exit
status need ordered owner acknowledgements. Queue compatibility alone does not implement this;
forwarding every syscall would add a network round trip to the hottest boundary.

Shared writable mappings follow process capsules. A lease includes permissions and mapping
generation; unmap, mprotect, fork/exec and growth invalidate its views. A direct native span needs
complete residency and bounds proofs with no remap, yield or escaping physical view. Atomics and
futexes require owner serialization or real shared backing; copied leases do not supply coherence.
These hooks belong in the machine, and Folio takes no dependency on it.

### Speedup Search on PHP and Other Consumers

Recorded 2026-10-20 on an Apple M2 Pro laptop with 12 hardware threads, Node 26.8.2. This is not the
Ryzen rig, and the machine was not quiet: the load average had a median of 3.7 during the
ten-workload set, because other runs on the same machine overlapped it. Every figure comes from alternating
rounds in one process (or, for the Drupal render, one process per sample), so each speedup is a
native time divided by the Folio time of the same round. Wall time is `performance.now()` around the
call, and CPU is `process.cpuUsage()` over all threads. Raw rows and summaries are in
`results/php/serial/` and `results/compatibility/consumers/`; the harness is `scripts/probe/consumer.ts`.

**PHP userland, shipping artifact.** Ten workloads run through `pib_run` on an artifact whose
SHA256 is `95447d3d...ba6e4`, in a native instance and in Folio pools of 1, 2, 4 and 8 workers.
Twenty paired rounds each, after two warmups; every output digest equals the native one.

| Workload (native median)                           | Speedup at 2 / 4 / 8 workers (median) | Workers dispatched | Regions enqueued |
| -------------------------------------------------- | ------------------------------------- | -----------------: | ---------------: |
| 3000 sha256 of 8 KiB (211.6 ms)                    | 1.001 / 1.003 / 1.000                 |                  0 |                1 |
| 6000 md5 + crc32 (308.5 ms)                        | 1.000 / 1.001 / 0.998                 |                  0 |                1 |
| 12 bcrypt, cost 8 (723.6 ms)                       | 1.011 / 1.009 / 1.010                 |                  0 |                1 |
| pbkdf2-sha256, 40000 rounds (194.4 ms)             | 0.992 / 0.995 / 0.991                 |                  0 |                1 |
| serialize, json round trip (96.2 ms)               | 0.970 / 0.971 / 0.974                 |                  0 |                1 |
| usort and sort, 30000 ints (79.7 ms)               | 0.961 / 0.963 / 0.972                 |                  0 |                1 |
| string functions on 4 MB (97.3 ms)                 | 1.006 / 1.005 / 1.001                 |                  0 |                1 |
| preg_match_all, preg_replace_callback (53.2 ms)    | 0.987 / 0.984 / 0.979                 |                  0 |                1 |
| array_map, array_filter, 300000 (68.9 ms)          | 0.952 / 0.949 / 0.945                 |                  0 |                1 |
| levenshtein and similar_text, 400 pairs (135.2 ms) | 0.973 / 0.974 / 0.973                 |                  0 |                1 |
| Drupal uncached `/`, n=10 (790.1 ms)               | 0.895 / not run / 0.869               |                  0 |                1 |

The one-worker arm, which runs the original module, stays within 0.990 to 1.002. CPU ratios sit at
0.99 to 1.06 for the userland rows. The Drupal row's CPU ratio is 1.68 and 1.71, and it is process
CPU between two stages, so it includes V8's background compilation of the 31 MB coordinator; the
split between compilation and execution is not measured. **No PHP speedup is shown.**

**Where the time goes.** A V8 CPU profile of the native render (one run, 1700.5 ms sampled, 802.8 ms
in wasm) is flat: `lex_scan` 7.5% of wasm time, `zendparse` 5.4%, `execute_ex` 3.4%, and 28
functions cover half of it. `results/php/serial/census-php.json` gives each of the 12,378 defined
functions the first rule that keeps it out of a worker region:

| First blocking rule                              | Functions |
| ------------------------------------------------ | --------: |
| global access (all but 78 are the stack pointer) |     9,183 |
| `call_indirect`                                  |     2,110 |
| calls an impure function                         |       463 |
| calls an import                                  |        54 |
| pure (usable as a region)                        |       567 |

Allowing the stack pointer global would make 2,698 functions pure, 654 of them with a loop and a
store. Joining the profile to that census gives the share of sampled wasm time by rule: functions
that contain `call_indirect` 44.2%, other blocked functions 40.0%, pure if the stack pointer were
allowed 6.7%, calls an import or an impure function 4.9%, pure today 3.9%. If every function in the
pure-if-stack-pointer and pure-today groups (6.7% plus 3.9%) ran on workers at no cost, the ceiling
would be 1 / (1 - 0.106) = 1.12x. That bound comes from one profile of one render recorded on the
Mac, and it assumes the pure share runs fully in parallel, which needs independent calls and not
only pure functions.

**Why almost no region runs.** `lower()` in `src/execution/extract.ts` sets the `serial` global to 1 around every
call to a non-controller function and every `call_indirect`, so a region reached through the PHP VM's
function pointers runs at its owner. A boot and an uncached render enqueue three regions in total,
all `__folio_region_328`, and each `pib_run` enqueues one. A flush also needs two regions before a
join, and the coordinator joins before every load, store and global access. Counters on three
workloads show 35 barrier crossings, one enqueue and two polls per request, so JSPI crossings do not
explain the 0.95x to 0.98x rows. Instrumentation cost in the larger module is the remaining
candidate and is not isolated.

**Mechanisms tried and closed, with the measurement:**

| Mechanism                                             | Measurement                            | Result                                                                                                                                    |
| ----------------------------------------------------- | -------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------- |
| Existing region extraction on PHP builtins            | ten workloads, n=20, 2/4/8 workers     | 0 workers dispatched, 0.945x to 1.011x                                                                                                    |
| Host `runAll` over exported PHP hash updates          | export membership of the worker module | `PHP_SHA256Update`, `PHP_MD5Update`, `PHP_CRC32Update` and `PHP_XXH64Update` are not among the 139 pure exports, so `runAll` refuses them |
| Offloading functions that need only the stack pointer | census joined to the profile           | ceiling 1.12x on this render, at no cost                                                                                                  |

These close mechanisms, not the objective. Untested mechanisms stay open: admitting `call_indirect` to pure targets
through a table-membership check (44.2% of sampled wasm time sits in functions that contain one),
private stack slices per region, speculative controller loads with replay, and a shared heap that
avoids the snapshot copy. Request-level splitting across PHP instances is outside Folio.

**Other consumers, before static admission.** The same harness, 20 pairs per arm, 1/2/4/8 workers, whole memory and every
return compared in every round:

| Consumer and case                                             | Native median | Speedup at 2 / 4 / 8        | CPU ratio         | Dispatch                       |
| ------------------------------------------------------------- | ------------: | --------------------------- | ----------------- | ------------------------------ |
| compute kernel (control, not a consumer)                      |      234.8 ms | 1.91 / 3.77 / 7.32          | 1.04 to 1.08      | 64 regions, workers as asked   |
| tinyimg 1024x1024 RGBA, `fill_rectangle`                      |       2.02 ms | 0.0018 for all              | 555x              | 64,576 regions, 0 workers      |
| tinyimg `replace_color`                                       |       2.58 ms | 0.0031                      | 318x              | 16,192 regions, 0 workers      |
| tinyimg `fill_ellipse`                                        |       1.44 ms | 0.0017                      | 590x              | 46,016 regions, 0 workers      |
| tinyimg `opacity`                                             |       0.66 ms | 0.0025                      | 405x              | 0 regions, 0 workers           |
| tinyimg `convert_channels`                                    |       6.85 ms | 0.0099                      | 102x              | 32,320 regions, 0 workers      |
| tinyimg `crop_circle`                                         |       0.90 ms | 0.0020                      | 494x              | 18,307 regions, 2 workers      |
| tinyimg invert, sepia, saturation, blur, sobel, resize, shear |    8 to 38 ms | 0.96 to 1.00                | 1.0               | no plan, serial                |
| Linux process artifact `memset` 16 MiB                        |       0.43 ms | 0.0029                      | 345x              | 4 regions, 2 workers           |
| Linux process artifact `memcpy` 16 MiB                        |       0.68 ms | 0.0026                      | 387x              | 0 regions                      |
| machine core ready queue, 302 calls                           |      0.008 ms | 0.17 batch, 0.024 per call  | 5.6x, 38x         | serial                         |
| serial recurrence, 500,000 iterations                         |       0.51 ms | 0.00023 / 0.00033 / 0.00031 | 7,141x to 14,892x | 500,000 regions, 2/4/8 workers |

The kernel control shows that the harness sees a win when one exists. The other rows are slowdowns
of two to four orders of magnitude, and no consumer case shows a speedup. Two measured causes: a
region that holds a few instructions costs more to enqueue and join than to run (the recurrence's
500,000 store regions), and a coordinator that finds no region still pays a JSPI barrier before
every load and store. `tinyimg opacity` made 4.19 million barrier crossings per call with no region,
about 64 ns each. For the serial rows the CPU ratio equals the inverse speedup, so the extra time
is computation on the coordinator thread and not waiting.

**Lone-region heuristic.** A streak heuristic (`Coordinator.bypass()` and `own()`) once moved lone
regions to the owner after the fact. It is removed. Static admission leaves such regions at the owner before the run starts,
and a paired run of the heuristic against its absence on a lone-region workload (n=20, 2 and 8
workers, `results/execution/admission/bypass-decision.summary.json`) showed the same 1.003 median speedup
and zero workers dispatched either way.

### Static Admission and the Native Fallback

Recorded 2026-10-20 on the same Apple M2 Pro (12 hardware threads, Node 26.8.2), not the rig.
The machine carried background load: the median load average of each main set was 2.9 to 4.7, and 5.6 and 8.5 in
the two reruns, whose 8-worker arms raise the average themselves. Every row below is
an alternating round in one process of the native instance, the archived build from before this change
(`results/execution/admission/old-build-src.tar.gz`, arms `old-N`) and the current build (arms
`folio-N`), with the whole memory and every return compared in every round. Raw samples and
summaries are in `results/execution/admission/`; the harness is `scripts/probe/consumer.ts` with
`FOLIO_OLD_BUILD=1`.

**Two mechanisms, measured on the old build.** The tinyimg `opacity` call made 4,194,822 barrier
crossings and 524,289 poll crossings with an empty queue. Replacing the barrier and poll imports in the
same module by plain JavaScript no-ops cost 14.1 ms of the 251 ms (the helper call and one Wasm to JS
call, 5.6%); making them `WebAssembly.Suspending` imports that return undefined cost the rest, about
53 ns per crossing (94%), against 0.63 ms native. The serial recurrence enqueued 500,000 regions of one
store each: 1.7 to 2.8 us per region for queueing, batching and validation against about 1 ns of work.

**Changes.**

- `prepare()` estimates every candidate region in instruction units: nodes weighted by trip count, calls
  included, minus 3,600 units per tracked load or store. A loop bounded by a constant uses it, a loop
  bounded by an untouched parameter or a countdown from one becomes a term in that parameter, and any
  other loop uses `assumedTripCount` (1,000). A region below `minimumRegionWork` (200,000) is not a region.
  A parameter-bounded one is compared with the threshold at each call by a generated `__folio_dispatch_N`
  (a few f64 operations) and runs at the owner when it falls short. Both options are documented in
  `AdmissionOptions`; `minimumRegionWork: 0` admits every pure region, which the unit tests use for their
  small fixtures.
- The generated barrier and poll read an imported `pending` global and cross into JSPI only while it is
  1. The coordinator raises it when a region is queued and lowers it only after the queue is empty and the
     last flush has resolved and committed, so a stale value can only cost an empty crossing. Three
     mutations of that logic each fail a test (`tests/unit/execution/coordinator.test.ts`, `tests/unit/execution/control-flow.test.ts`).
- When no region is admitted, or none has a call site, `prepare()` returns no control plan and `Folio`
  binds the original module with no Suspending imports and no coordinator. The decision is made once at
  prepare time; a unit test counts zero coordinator calls and checks the result against a raw instance.
- Cost of the admission check on an admitted region: under 10 ns per call, against 2.5 to 3.9 us of
  dispatch. A lone admitted region still pays one JSPI round trip and a native run at the owner.

**Calibration** (`scripts/probe/admission-calibration.ts`, 31 synthetic cells, 20 pairs each, every region
admitted with `minimumRegionWork: 0`; fitted by `scripts/analyze/admission.ts`). Three runs (the first two at load 3.5 to 13.8 and 5 to 6.7, the last starting at 2) agree: native speed 0.1945 ns per estimated unit; per-region overhead 3.85 us at
two workers and 2.51 us at eight; 0.65 us per tracked access, or 3,361 units (3,607 and 3,376 in the other
runs; the constant is 3,600). Break-even, where overhead plus native time over workers equals native time:
39.6k units at two workers and 14.7k at eight. Measured paired speedup by region size:

| Region work (units, native time) | 2 workers (median, min) | 8 workers (median, min) |
| -------------------------------- | ----------------------- | ----------------------- |
| 13,315 (2.5 us)                  | 0.50, 0.38              | 0.72, 0.52              |
| 53,251 (10 us)                   | 1.09, 0.99              | 2.32, 1.75              |
| 212,995 (41 us)                  | 1.65, 1.55              | 4.77, 3.48              |
| 851,971 (166 us)                 | 1.88, 1.84              | 6.57, 5.85              |
| 3,407,875 (667 us)               | 1.96, 1.93              | 7.53, 5.53              |

The first default, 500,000, was the point where overhead is at most 5% of a region's native time (396k to
406k across the three runs, rounded up). The data shows that rule forfeits profit: a 41 us region runs
4.8x faster at eight workers. The default is now 200,000, the smallest calibrated size whose two-worker
speedup exceeds 1.5x in every sample. Sites against that line (`admission-sites.jsonl`, net units):
kernel control `program` 25.0M (125x over); tinyimg's largest candidate 7,004 and every tinyimg span 7
to 14 nodes (28x under); the serial recurrence's store span 3 units and 1 access (net negative) and its
loop function net -3.59M; machine core and ABI at most 47. Region sizes between break-even and 200,000
stay native, which gives up speedup for regions of 15k to 200k units that are independent. The estimate
sums both arms of an `if` and counts a call to a non-region function as 2 units, so it can err either
way. It is a policy calibrated on one machine and one instruction mix.

**Before and after.** Native median, then speedup and CPU ratio (Folio CPU over native CPU) at 2 and 8
workers, median over n=20 rounds unless noted. `old` is the archived build, `new` the current one.

| Workload                                    |          Native | Old 2 / 8 workers                    | New 2 / 8 workers             | New p95, max (8 workers) |
| ------------------------------------------- | --------------: | ------------------------------------ | ----------------------------- | ------------------------ |
| kernel control, n=40                        |          342 ms | 1.95 / 7.41 (CPU 1.02/1.03)          | 1.99 / 7.48 (1.00/1.02)       | 61 ms, 79 ms             |
| serial recurrence, 500k                     |         0.70 ms | 0.00023 / 0.00033 (6,908x / 13,689x) | 0.963 / 0.969 (1.04)          | 0.76 ms, 0.77 ms         |
| tinyimg `fill_rectangle`                    |         2.85 ms | 0.0018 / 0.0018 (557x)               | 1.003 / 1.005 (1.00)          | 3.00 ms, 3.03 ms         |
| tinyimg `replace_color`                     |         3.68 ms | 0.0032 / 0.0032 (317x)               | 0.998 / 0.993 (1.00)          | 3.85 ms, 15.1 ms         |
| tinyimg `fill_ellipse`                      |         2.13 ms | 0.0017 / 0.0017 (578x)               | 0.998 / 0.996 (1.00)          | 2.30 ms, 3.89 ms         |
| tinyimg `opacity`                           |         0.95 ms | 0.0025 / 0.0025 (403x)               | 0.989 / 0.999 (1.02)          | 1.02 ms, 1.03 ms         |
| tinyimg `convert_channels`                  |         9.78 ms | 0.0098 / 0.0099 (102x)               | 0.999 / 0.997 (1.00)          | 10.1 ms, 11.6 ms         |
| tinyimg `crop_circle`                       |         1.34 ms | 0.0021 / 0.0021 (487x)               | 0.985 / 0.992 (1.02)          | 2.30 ms, 3.72 ms         |
| tinyimg, seven other cases                  |     12 to 54 ms | 0.96 to 1.00                         | 0.995 to 1.006 (1.0)          | in the summary           |
| process ABI `memset`, `memcpy`, chain, n=60 | 0.40 to 0.67 ms | 0.003 to 0.008 (180x to 344x)        | 0.968 to 1.009 (1.01 to 1.04) | in the summary           |
| machine core ready queue, 302 calls         |        0.010 ms | 0.024 per call (37x)                 | 0.052 per call (17.6x)        | 0.28 ms, 0.35 ms         |
| 10 PHP workloads                            |  79 to 1,062 ms | 0.971 to 1.020                       | 0.992 to 1.030 (1.0)          | in the summary           |
| Drupal uncached render, n=10                |        1,174 ms | 0.905 / 0.911 (1.63x)                | 1.016 / 0.996 (1.02)          | 1,237 ms, 1,237 ms       |

The process ABI row comes from the second set (`abi-b`), 60 pairs at 2 and 8 workers without old arms: the first
n=20 set had a native median of 0.63 ms and a native spread of 0.7 to 19.8 ms while the
old arms churned the same 16 MiB, and its one 152 ms folio-2 sample had 24 ms of CPU, so it was a stall and
not work. The PHP and Drupal rows run the original module: no PHP region reaches the threshold, so
these are untouched-native routes and **not a PHP speedup**. The spread of the paired speedup (minimum to maximum) is in each summary. Its extremes are single rounds: 0.53 for `serialize-roundtrip` at eight workers, and the tinyimg and machine-core maxima come from slow native samples. The kernel control reaches 7.48 against 7.41
for the old build (n=40, old over new wall time 1.009 at eight workers, range 0.741 to 2.547). The
first n=20 set read 6.82 against 7.36 (ratio 0.983, range 0.805 to 1.234); load there was lower and the
eight-worker arms are the noisiest, so the rerun, not either set alone, is the control. The two-worker
and four-worker ratios are 1.02 and 1.03 in both sets.

**Acceptance (at most 5% median warm overhead on nonparallel work).** Met by every tinyimg case, the
process ABI calls, the serial recurrence (3.1% to 3.7%), the lone-region kernel (0.987 and 0.991 at n=40; a
first n=20 set read 0.949 at eight workers and 0.969 at two, and the rerun does not reproduce it), the ten PHP
workloads and the Drupal render. Missed: **machine core ready queue**, 302 calls of about 33 ns each,
where `Folio.run` itself adds about 0.65 us per call (0.20 ms against 0.010 ms for the 302 calls), so
0.052x of native. The admission path adds nothing there (0 workers, 0 regions), and the cost fell from 37x to 17.6x of
native CPU. `Folio.runAll` over the same calls reads 0.17x. No other workload misses.

### Independent PHP Requests and the Drupal Render Breakdown

Recorded 2026-10-20 on a Ryzen 9 9900X (Node 26.10.0, governor `powersave`, cpus 2 to 11
under `nice 19`, ten physical cores for up to eight worker threads plus the main thread and V8's
compile threads), plus one Mac set that is labeled as the Mac. Raw rows, summaries and the machine
state are in `results/php/requests/`; the instruments are `scripts/probe/php-contexts.ts`,
`php-concurrent.ts` and `drupal-breakdown.ts`. This covers concurrent
requests (level A) and the breakdown of one render (level C). Level B, parallel work inside one
request, is a separate section below.

**Design.** A context is a worker thread with its own PHP instance (private Wasm memory, heap,
Emscripten filesystem). Only the compiled `WebAssembly.Module` crosses threads. A Drupal context
also gets its own in-memory SQLite database loaded from the read-only seed files, and its own lazy
ROM mount over the read-only `drupal-pf` layer, so two renders cannot see each other's writes or
cache entries. The four arms are native serial (one instance, requests one after another), native
concurrent (one request per instance, released together), Folio serial and Folio concurrent. The
Folio arms open the same module through `Folio.open` with the current admit plan. That plan has no
region (`no region reached 200000 net work`), so Folio binds the original module with no
coordinator and no workers: the Folio arms run untouched native PHP by construction. Each round
runs every width and arm once in rotating order. All output digests are equal across arms and
rounds (the Drupal digest equals the one from the boot and render check after the same two-field normalization).

**CPU-heavy read-only endpoints** (Ryzen rig, n=20 rounds per cell, 960 samples; every cell
records load, per-request latency, per-thread CPU, process CPU and in-thread intervals). Scaling is
the native serial wall time of N requests over the wall time of N concurrent requests, per round;
the spread is the minimum over rounds.

| Endpoint (one request)       | Instances | Native scaling (median, min) | Folio scaling (median) | Folio over native concurrent wall (median; min, max) | Throughput native concurrent | p95 latency, concurrent |
| ---------------------------- | --------: | ---------------------------: | ---------------------: | ---------------------------------------------------: | ---------------------------: | ----------------------: |
| `sha256-batch`, 95 ms        |         2 |                  1.99 (1.90) |                   2.00 |                                    1.00 (0.96, 1.05) |                       20.9/s |                   96 ms |
|                              |         4 |                  3.96 (3.83) |                   3.94 |                                    1.00 (0.97, 1.03) |                       41.7/s |                   96 ms |
|                              |         8 |                  7.72 (6.48) |                   7.69 |                                    1.00 (0.83, 1.03) |                       81.7/s |                  100 ms |
| `serialize-roundtrip`, 54 ms |         8 |                  6.70 (6.11) |                   6.79 |                                    1.01 (0.90, 1.45) |                      125.1/s |                   64 ms |
| `preg-text`, 33 ms           |         8 |                  5.12 (4.05) |                   5.67 |                                    1.01 (0.54, 1.46) |                      154.6/s |                   53 ms |

The remaining cells (widths 1, 2 and 4 of the other two endpoints) are in `cpu-rig.summary.json`.
Aggregate thread CPU of eight concurrent requests against eight serial ones is 1.00 for
`sha256-batch`, 1.17 native and 1.11 Folio for `serialize-roundtrip`, and 1.04 for `preg-text`, so
the lost scaling there is per-request CPU growth (shared cache and memory, a `powersave` governor)
and tail stalls, not idle time. Time with two or more instances active was a median 99% of the longest request's service time in
the 360 concurrent cells of this set (5th percentile 96%, minimum 84%) and 99.7% in the 60 Drupal
cells (minimum 92%), measured from timestamps taken inside each thread, so the instances ran
PHP-runtime code at the same time. Serial arms show 1.00 scaling at
every width, which is the control.

**Drupal anonymous render** (n=10 rounds, 160 samples; each cell opens fresh contexts, so every
request is an uncached render, 200, 17,699 bytes, MISS on both Drupal caches). Open time of a
context is 287 ms median (SQLite seed 31 ms, PHP boot 15 to 25 ms, kernel boot 175 to 214 ms) and
is not in the render figures.

| Instances | Native serial throughput | Native concurrent throughput | Native scaling (median, min) | Folio scaling (median) | Folio over native concurrent wall (median; min, max) | p50 / p95 latency, native concurrent | Aggregate thread CPU, concurrent over serial |
| --------: | -----------------------: | ---------------------------: | ---------------------------: | ---------------------: | ---------------------------------------------------: | -----------------------------------: | -------------------------------------------: |
|         1 |                   1.95/s |                       1.95/s |                  1.00 (0.98) |                   1.00 |                                    1.00 (0.99, 1.01) |                         512 / 518 ms |                                         1.00 |
|         2 |                   1.96/s |                       3.83/s |                  1.96 (1.93) |                   1.96 |                                    1.00 (0.97, 1.01) |                         521 / 527 ms |                                         1.02 |
|         4 |                   1.95/s |                       7.55/s |                  3.91 (3.78) |                   3.83 |                                    1.02 (0.99, 1.13) |                         528 / 538 ms |                                         1.03 |
|         8 |                   1.93/s |                      13.67/s |                  7.06 (6.69) |                   7.11 |                                    1.00 (0.92, 1.08) |                         559 / 592 ms |                                         1.05 |

**Memory.** One process per measurement (`memory-rig.jsonl`). Resident set growth per extra
context, from the one-context and eight-context runs: about 57 MB native and 59 MB Folio for a
plain PHP context (a 64 MiB Wasm memory, of which a fraction is touched), and about 256 MB native
and 248 MB Folio for a Drupal context (86.6 MB Wasm memory after a render, the SQLite database, the
inflated ROM files at about 10 MB, V8 heap and per-thread compiler state). Eight Drupal contexts
reach 2.2 GB after one render. The shared artifacts are the compiled module and the read-only seed
and ROM files; nothing is copied or snapshotted between contexts.

**What this shows.** Independent PHP requests on private instances scale to 7.1x at eight instances
for the Drupal render and 5.1x to 7.7x for CPU-heavy endpoints, with tail latency 14% above the
single-request latency at eight for Drupal. Folio adds nothing to that. The Folio arms are within a
median of 1.00 of the native arms in every cell and the spread is noise (the largest ratios,
`preg-text` at eight, run 0.54 to 1.46 in single rounds because eight workers leave two cores for
the main thread and V8's compile threads). The Folio route here is the original module, so Folio takes
no credit for this scaling, and request-level concurrency needs no Folio.

**Where the 790 ms render goes** (level C, `drupal-breakdown.ts`, 10 fresh processes per arm, five
contexts each, instance 0 cold and instances 2 to 4 warm; the cold render is what one request pays
in a fresh process, the warm one is what a long-lived isolate pays). `phpExecutionMs` is render wall
time minus SQL and ROM inflate and so includes the Wasm interpreter running Drupal's PHP, the host
imports it calls and the filesystem shims.

| Part of one uncached render                             |        Ryzen rig cold (n=10) | Ryzen rig warm (n=30) |  Mac M2 Pro cold |  Mac M2 Pro warm |
| ------------------------------------------------------- | ---------------------------: | --------------------: | ---------------: | ---------------: |
| Render wall time                                        |                       589 ms |                516 ms |           876 ms |           766 ms |
| SQL (801 calls, 267 queries)                            |               12.3 ms (2.1%) |        12.0 ms (2.3%) |   15.1 ms (1.7%) |   12.1 ms (1.6%) |
| ROM inflate (1,633 files, 8.8 MB)                       |               42.8 ms (7.3%) |        42.7 ms (8.3%) |   68.5 ms (7.8%) |   65.5 ms (8.6%) |
| Lazy Wasm compilation (cold minus warm)                 |                73 ms (12.4%) |                     0 |   110 ms (12.6%) |                0 |
| PHP execution (the rest)                                | 534 ms (90.7% incl. compile) |        462 ms (89.5%) |           797 ms |           687 ms |
| CPU on other threads (V8 background compile)            |                       337 ms |                 83 ms |           383 ms |            78 ms |
| Not in the render: SQLite seed / PHP boot / kernel boot |             31 / 25 / 214 ms |      31 / 15 / 176 ms | 49 / 34 / 262 ms | 45 / 16 / 207 ms |

The Mac set carries load 2.4 to 3.7 and ran while the rig ran, so it is labeled and not used for any
claim. The Folio arm (`folio` in the summaries) matches native here too (589 ms cold, 518 ms warm on
the rig). The 790 ms in the earlier table is a fresh-process render on the Mac; the warm figure for a long-lived
instance is 516 ms on the rig and 766 ms on the Mac. Of the render's wall time, SQL (2%) and ROM
inflate (8%) are the only parts that are host work, and **at most 8% is separable from the PHP
execution thread**: inflate is deterministic (the same 1,633 files each render) and could in
principle be done ahead of use on another thread, which bounds the gain at 1.09x, before the cost of
the first file needing to be ready. SQL cannot start until PHP issues the query. Lazy compilation
is paid once per module and is already spread over V8's background threads (337 ms of CPU on other
threads in the cold render). **No independent PHP-runtime work was identified in this breakdown**,
and about 90% of the render is the interpreter executing PHP on one thread. What would have to
change to move that fraction: PHP would have to expose independent units of work (a task boundary),
or the guest bytecode would have to be visible to a scheduler. Level C (a faster
unchanged Drupal render) is not shown.

### Work Inside One PHP Request

Recorded 2026-10-20 on the Ryzen rig (cpus 2 to 11, `nice 19`, powersave governor, Node 26.10.0) unless a
row says Mac. Raw samples, summaries and the rig records are in `results/php/intra-request/`; the
instruments are `scripts/probe/php-intra.ts` (with `php-tasks.ts` and
`php-task-bridge.ts`), `indirect-sites.ts` and `php-snapshot.ts`, summarized by
`scripts/analyze/intra.ts`. Nothing here is Folio region extraction: the Folio compiler is not
involved in any row, and the explicit API is a harness mechanism.

**Explicit parallel API, not automatic extraction (B-a).** The harness gives PHP two calls,
`task_submit($fn, $args)` and `task_join($id)`, backed by host functions the PHP shim reaches the way the
zlib bridge does (`vrzno_env('cfwTaskSubmit')`). A submit serializes the arguments, posts them to a private
PHP context in another thread and returns an id; a join blocks the owner in `Atomics.wait` and returns the
unserialized value. Values are copied and nothing is shared, the owner context runs the request in program
order, and the task contexts are plain `php-contexts.ts` contexts (shared compiled module, private heap).
Each request builds 8 independent jobs. The arms alternate per round on one pool of 9 contexts: `plain`
(the request calls its functions directly, untouched native PHP, the primary comparison), `api-inline` (the
same request through the API with no second context) and `api-W` for W = 1, 2, 4, 8 task contexts. Every
output equals the plain output in all 840 samples. n=20 per arm per workload.

| Workload (plain median)                      | api-1 | api-2 | api-4 |  api-8 (min) | api-8 wall, p95 | process CPU, api-8 over plain |
| -------------------------------------------- | ----: | ----: | ----: | -----------: | --------------: | ----------------------------: |
| 8 sha256 chains (317 ms)                     | 1.00x | 1.99x | 3.95x | 7.58x (5.09) |   43.7 ms, 61.5 |                          1.02 |
| 8 short sha256 chains (7.7 ms)               | 0.96x | 1.84x | 3.13x | 4.47x (2.75) |     1.9 ms, 2.6 |                          1.32 |
| 8 preg over 790 KB documents (500 ms)        | 0.93x | 1.40x | 1.85x | 2.14x (2.10) | 233.7 ms, 237.6 |                          1.13 |
| 8 serialize and json round trips (422 ms)    | 0.99x | 1.97x | 3.84x | 6.77x (5.92) |   62.3 ms, 67.6 |                          1.13 |
| 8 gzcompress round trips (496 ms)            | 1.01x | 2.01x | 3.86x | 7.63x (5.12) |   65.0 ms, 95.2 |                          1.01 |
| 8 mixed operations (323 ms)                  | 0.99x | 1.45x | 2.25x | 3.99x (3.60) |   81.0 ms, 85.8 |                          1.03 |
| 8 Drupal render arrays through Twig (447 ms) | 0.98x | 1.87x | 3.55x | 4.51x (3.76) |  99.2 ms, 117.9 |                          1.06 |

Overlap is measured in the workers. In every api-W sample with W of 2 or
more, the in-worker task intervals overlapped (20 of 20 samples in every cell, `maxConcurrentTasks` median
W in every cell), each task ran on its own worker thread, and the summed task thread CPU matches the
plain request's CPU (320 ms against 316 ms for the sha256 chains at api-8). Where the arguments are small,
the owner thread uses 0 to 1 ms of CPU while it waits. The api-8 minimum is 5.09x for the sha256 chains
(median 7.58x) and its p95 wall is 40% above the median, the same eight-wide stalls the concurrent
request runs show with two spare cores. The cells that scale least show the serial part of the request: in the preg workload the request
itself builds the eight documents in 187 ms of owner CPU (37% of the request), which bounds the speedup
at 2.7x, and it reached 2.14x. Copy and join costs are small next to the work: serializing and encoding
6.3 MB of arguments takes 2.8 ms and posting them 1.6 ms, the other workloads copy 256 bytes to 1.2 MB
(the Drupal render arrays, 2.3 ms to encode), and decoding results takes 0.1 ms or less. A plain context opens in 69 ms (nine in 119 ms wall, 64 MiB
Wasm memory each); a Drupal context opens in 480 ms (nine in 1.33 s). API overhead at one worker is within
7% of plain for every workload (api-1 and api-inline columns in the summaries). Short tasks still win:
tasks of about 1 ms each reach 4.47x at eight workers, with 32% more aggregate CPU.

**Library path.** The transport now lives in `src/node/tasks.ts` (`TaskPool`, `serveTasks`,
`createTaskLinks`), exported from `@gmitch215/folio`, and `php-task-bridge.ts` only adds the PHP shim
shapes and the per-task log. Two rig runs of the same instrument (`tasks/library` and `-lib-b`,
n=20 each, cpus 2 to 11) reproduce the harness at one, two and four workers (the sha256 chains reach 1.99x
and 3.89x against 1.99x and 3.95x). At eight workers the medians across the two library runs are 5.34x and
6.77x for the sha256 chains, 5.56x and 6.62x for serialize and 6.52x and 7.71x for gzcompress, against
7.58x, 6.77x and 7.63x in the earlier harness run. The Drupal render arrays reach 6.04x (one library run)
against 4.51x. The eight-wide median moves by up to 1.4x between runs of the same code, so the library path
matches the harness within that spread and the cause of the spread is not isolated. Outputs equal the plain
output in every sample. The pool passes values by copy and trusts the program to name independent tasks.
The optional audit runs every nth task again in the joining thread and fails on the first differing byte;
it detects a task that depended on state a serial run would have shared, at the cost of one serial
execution per checked task, and it is not a read and write set validator.

**Past eight workers.** The same pool at 4, 8, 10, 12 and 16 workers on a 48 job request (so every width
splits the work nearly evenly), n=20 per cell on the rig, with outputs equal to the plain run in all 840
samples. Two affinity masks: cpus 2 to 11, which is 10 physical cores, and cpus 2 to 11 plus their SMT
siblings 14 to 23 (`tasks/physical-cores` and `-smt`). Paired medians over the plain request:

| Workload (plain median)   | Mask  |    w4 |    w8 |   w10 |   w12 |    w16 |
| ------------------------- | ----- | ----: | ----: | ----: | ----: | -----: |
| 48 sha256 chains (1.92 s) | cores | 3.96x | 7.54x | 6.56x | 7.59x |  8.49x |
|                           | SMT   | 3.95x | 7.53x | 6.63x | 7.70x |  8.65x |
| 48 serialize (2.58 s)     | cores | 3.90x | 7.20x | 6.41x | 7.29x |  8.14x |
|                           | SMT   | 3.95x | 7.32x | 6.78x | 7.93x |  9.04x |
| 48 gzcompress (2.96 s)    | cores | 3.95x | 7.64x | 6.68x | 7.60x |  8.43x |
|                           | SMT   | 3.95x | 7.69x | 8.82x | 8.61x | 10.53x |
| ideal for 48 jobs         |       |  4.0x |  8.0x |  9.6x | 12.0x |  16.0x |

Scaling is within 10% of ideal through eight workers on ten cores, then flattens: twelve and sixteen workers
on ten physical cores add 10% to 13% over eight (8.1x to 8.5x at sixteen). The SMT siblings add little to the
sha256 chains (8.65x against 8.49x at sixteen) and more elsewhere (10.53x against 8.43x for gzcompress),
while summed thread CPU rises to 1.36x to 1.54x of serial at sixteen because two threads share each core.
The ten-worker cell is bimodal: in the sha256 and gzcompress runs without SMT 13 or 14 of 20 rounds sit at
6.2x to 6.8x and the other rounds at 7.2x to 9.2x, close to the ideal 9.6x, which looks like a lane sharing a
core in most rounds when ten workers and the main and V8 helper threads compete for ten cores. That
explanation is a hypothesis; placement was not recorded. The plateau therefore tracks the physical cores in
the mask and the workload's use of them, not a fixed limit at eight isolates. This is the Ryzen 9 9900X
under the `powersave` governor with other tenants possible; cpus 0 and 1 and their siblings were left out of
every mask.

**Automatic extraction (B-b): the two feasibility experiments.** Neither supports building it.

Indirect-call specialization. `indirect-sites.ts` rewrites every `call_indirect` in `php8.5.tuned.wasm`
(6,679 sites, 0 unreadable functions) so its target operand goes through a counting import, and runs the
instrumented module (digest of all three renders equals `ed8d6feb`). Counts are deterministic, so this set
ran on the Mac and is labeled as such. In the uncached Drupal render (3 renders, 13.13 million indirect
calls, 399 sites executed, 1,030 distinct targets), 20.9% of calls are at sites with one target and 27.4%
at sites with 16 or fewer, and a single site (in function 2229) makes 70.6% of all calls with 461 targets,
the most common holding 6.2%. By the purity census class of the target: 72.6% reach functions that touch
a global other than the stack pointer or an excluded node, 18.4% reach functions that themselves call
indirectly, 9.1% reach functions that would be pure if each region had a private stack slice, and 0.0%
reach a function the census calls pure. The 8-job sha256 request is the friendliest case (561,389 calls,
35 sites, 72 targets): 53.6% at monomorphic sites, 32.1% to stack-pointer-only targets, 50.1% to functions
that touch other globals. A guard on the target set is therefore cheap for about a fifth of the calls and
impossible for the dispatch site that carries most of them, and a guarded target would still have to be
worker-safe, which none is under the current rule. Closed mechanism: indirect-call specialization with
pure targets on the unchanged artifact (0.0% of dynamic targets pure; the stack-slice variant reaches 9.1%
of calls on the render). Not measured: exclusive wall time per target.

Private contexts with bounded copy cost. `php-snapshot.ts` copies one context's whole Wasm memory into a
second context that booted the same way and then runs a function and reads a global that only the first
defined. For a plain context, 20 of 20 clones ran the function and returned the owner's global; copying
64 MiB took 40.1 ms median (38.6 to 54.5, p95 42.3) plus 3.1 ms to adopt it, and the first run in the clone
took 0.2 ms. A fork costs as much as one whole task in the B-a workloads (a 1 to 62 ms job). For Drupal, 0
of 5 clones rendered: the first grew the clone's memory and detached its heap view (`TypeError` from
`copyWithin`), the other four returned an empty render (`Unexpected end of JSON input`), at 53.7 ms for 86.6
MB. The cause of the second failure was not isolated; the Drupal context keeps its ROM mount, SQLite
database and filesystem in JavaScript outside the Wasm memory (read from `php-context-drupal.ts`, not
tested), which a memory copy cannot carry. Closed mechanism: forking a Drupal context by copying Wasm
memory.

Decision. An automatic mechanism would first have to find independent PHP operations, and the explicit
API result shows the execution side is not the obstacle: eight private contexts overlapped PHP
runtime work at 7.58x. What remains untested is the recognizer: a PHP-source or bytecode-level pass that
identifies independent pure calls (such as a `foreach` of `hash()` over independent items) and routes them
through the same task contexts. It is not built, and the objective stays open.

**Claims.** PHP compatibility: shown (digests equal in every sample above). PHP concurrency (A):
shown (independent PHP requests above). Intra-request parallel PHP with an explicit API (B-a): shown, with the limits above; the
mechanism is not Folio extraction and changes the PHP source. Intra-request automatic extraction (B-b): not
shown; two mechanisms closed with numbers above. Drupal speedup (C): not shown for Folio or for any
parallel mechanism; a baked opcode cache measured 0.700x of the render, which is a different
lever and needs a cache that the consumer does not yet bake.

### Work and Span of a PHP Request

A work-span profiler for `php8.5.tuned.wasm`, recorded 2026-10-20 on an Apple M2 Pro laptop with
Node 26.8.2 (not the rig), answers a measurement question: given one recorded request and a stated set of
removed dependence classes, how long is the longest chain of dependences that remains? Work and span
are in Wasm IR nodes executed, so the trace does not depend on the machine. Time is not measured.

**Method.** `scripts/probe/worksp-instrument.ts` rewrites the module with binaryen. It bumps f64
counters once per straight-line chunk and calls a hook for every load and store. A PHP userland call
is a change of `execute_data` at the one `call_indirect` in `execute_ex`; an entry hook on `execute_ex`
separates consecutive callbacks that reuse a frame address. A segment is the work of one frame between
its child calls. `scripts/analyze/worksp.ts` keeps one 8-byte-granule shadow, builds the dependence
edges (read, write and write-after-read by class) and evaluates `finish[i] = weight[i] + max finish over
kept predecessors`. The ladder is M0 spawn and join only, M1 all conflicts, then M2 stack pointer
renamed, M3 allocator renamed, M4 refcounts as deltas, M5 output ordered, M6 host calls buffered, M7 ordered
speculation. Binding class is the class on the top span path whose edges carry the most weight; ties
report every class. M7 drops write-after-read and write-after-write edges and turns a read-after-write
edge into a replay when the writer finishes after the reader starts. Output schema `folio.worksp.v2`.

**Verification.** A script with 100 function, 50 method, 25 static and 10 callback calls gives 186
invocations (main plus 185) in count mode and trace mode. A hand count of a loop gives `21n + 7` nodes
and the instrumented module matches it. Tallies equal the hook counts exactly, including nested loads and calls, and a test covers it.
Synthetic cases A to H in `tests/unit/scripts/analyze/worksp.test.ts` fix expected values from the definitions and
check each against an independent longest-path calculation; case H recovers eight tasks dispatched
through `call_indirect` in a real Wasm module. M0 is 8.0 for a shared counter or a chain, because
spawn-only ignores data. Overlapping stack slices cannot be the `rename_sp` test, since every serial
trace reuses stack addresses. The check is a read-after-write on stack memory between unrelated
invocations, and the model is invalid if one exists.

**Count-only sizes (uncached Drupal render, first render in a fresh context, 3 repeats, identical).**
7,714.0 M IR nodes, 1,241 M loads, 566 M stores, 4,613 MB loaded, 2,187 MB stored, 24.4 M direct calls,
10.8 M `call_indirect`, 33,785 host calls, 7.45 M opcode dispatches, 291,151 userland invocations,
maximum depth 94, no `memory.copy` or `memory.fill`. Counter mode runs 4.6x slower than the original
(810 ms to 3.7 s). The full trace runs 150x to 169x slower (about 140 to 155 s) and produced a graph of
2.32 M nodes, 18.5 M edges and 48.1 M merged interval records; the analysis takes about 8 s. Two
repeats give the same ladder.

**Ladders.** Parallelism per rung; rungs after M1 are invalid under the stack check and the number in
brackets is computed with that precondition ignored (`unchecked`, not a valid model). Binding class in
the last column is the unchecked class for M2 to M6.

| Input (n)                  | M0    | M1    | M2 to M6 | M7      | binding M1 / M2 to M6 / M7                       |
| -------------------------- | ----- | ----- | -------- | ------- | ------------------------------------------------ |
| Drupal render (2)          | 20.44 | 1.000 | [1.000]  | [0.882] | stack+static / static / heap                     |
| 8 sha256 chains (1)        | 7.97  | 1.000 | [1.000]  | [1.000] | stack+static+allocator+heap / static+heap / heap |
| serial dependent chain (1) | 264.4 | 1.000 | [1.000]  | [1.000] | stack+static+heap / static+heap / static+heap    |
| serialize and json (1)     | 8.13  | 1.000 | [1.000]  | [0.510] | stack+static+heap / static+heap / heap           |
| Twig render arrays (1)     | 179.5 | 1.000 | [1.000]  | [0.799] | stack+static+heap / static+heap / heap           |

M4 equals M3 because no refcount tag was verified: a static pattern matched 270 store sites, and in
string, array and object experiments none hit the refcount address, so untagged writes stay conflicts.
The M7 values below 1.0 come from replays: a replayed segment pays its run twice. A sensitivity table
that removes one class at a time from M1 stays at 1.0 for each of stack, static, allocator, heap and host
on every input, and removing everything except one class leaves 1.0 for stack, static and heap (and 1.05
to 1.4 for allocator and host on the Drupal render).

**Cross-check with the explicit task result.** For the sha256 chains the explicit task API measured
7.58x at 8 workers (rig, n=20). The ladder predicts 7.97 only at M0, where every data dependence is
ignored, and 1.0 at every rung that keeps the recorded conflicts, with static and heap binding after
M6. The two do not agree. Private contexts remove every class at once,
including shared heap and static words that this model keeps. At segment granularity a call reads
shared interpreter state at its start and writes it at its end (for example `executor_globals`), so
one such word serializes whole calls even when a finer model would see a short critical section.
The ladder therefore bounds what the listed switches can buy, and it understates what full isolation buys.

**What the trace cannot say.** One input per shape, one machine; instruction counts, not time; host
calls cost nothing and imports other than `emscripten_memcpy_js` do not report their writes; allocator
class covers the exported entry points only; the 8-byte granule counts neighbours as conflicting; the
stack bound (32 MiB below global 0) is assumed; the refcount and `rename_alloc` preconditions are
unverified or unchecked; silent stores that restore a value are conflicts. Nothing here says a render has
a ceiling: the number belongs to this program, this input and the removed set. The class sensitivity
table says what to attack next. No class removal alone moves the Drupal render off 1.0, so the first
primitive that can matter is one that privatizes several classes together (per-task executor globals,
frame and heap state), which is the private-context mechanism of the explicit task API with a
recognizer in front of it. A negative result closes the switches of this ladder on this input, not the objective.

#### Repairing the Positive Control

The ladder first read 1.000 on the eight sha256 chains, which contradicted the explicit task result.
The cause, found on the same Mac the same day, was recorder error and not dead stack: the 817,245 stack
edges were reads of words a chunk had written itself, plus caller code charged to the wrong invocation.
Four recorder defects and one modelling gap explain them. The chunk read set kept reads of words the same chunk had already written (about 130 M on the
chain shape), and the store hook fired before its value operand, so a read inside the value looked
written. Caller code that runs after a nested activation returns, such as `array_map` between two
callbacks, was charged to the last callback, which linked sibling callbacks through the caller's C
frame. Stack edges between unrelated invocations on the small shapes fell from 184, 17, 399, 12,064
and 104,520 to 0 with the three rules (upward-exposed reads only, dead stack below the chunk's starting
stack pointer, activation exit ends its invocations). The dead-stack rule alone accounts for 0 to 7
edges, so that hypothesis is refuted as the main cause. The Drupal render, rerun with the rules, still
reports 4 stack edges, so M2 to M7 stay invalid there.

**Task rung.** `WorkSpan.taskModel` treats each outermost private invocation as one serial task on
private state. Edges kept across a task boundary are spawn, stack read-after-write, and read-after-write
of heap, output and host words (arguments, return value, effects). Everything else is private:
allocator and runtime bookkeeping (the allocator extents plus `gc_possible_root`,
`gc_remove_from_buffer` and `zend_objects_store_put`), static data, the interpreter's own state (the
SP register, the activation frame, the opline word), write-after-read and write-after-write. Time is the
larger of the longest dependence path with each task contracted and the owner thread's own work. The
owner's nodes are one per opcode with program order dropped, so control dependences are not modeled and
the figure is an upper bound with zero copy and merge cost. A site enters the private set only if the
explicit task API reproduces the serial digest (`scripts/probe/worksp-validate.ts`).

**Controls** (3 traces each, identical counts): eight sha256 chains 7.966; dependent chain 1.000;
Twig render arrays 7.054 against the measured 4.51x (owner 2.5%, longest task 12.2%); a shared
variable stays 1.000 once its site is left out, and its validation fails 3 of 3 while the other three
sites match 3 of 3. The bookkeeping words were found by reading the binding path: before the extents
were added the Twig control read 1.67 because two single words, the cycle collector buffer and the
object store, chained every render. Those extents are an assumption about what a private context owns,
not an inference from values. The refcount matcher is still absent (0 verified tags), so refcount words
stay in the heap class.

Evidence: `results/analysis/span-validation/`.

### Free-Account Consumer Harness and PHP Platform Limits

Limits were read from the live Cloudflare pages on 2026-10-20 (`/workers/platform/limits/`,
`/workers/platform/pricing/`, `/durable-objects/platform/limits/`,
`/workers/runtime-apis/webassembly/`, `/browser-run/limits/`, `/browser-run/pricing/`). They confirm the
relayed figures: 64 MiB uncompressed bundle on Free and Paid, 128 MB per isolate including WebAssembly
allocations, 1 s startup, 10 ms CPU per Free HTTP request, 30 s default CPU for a SQLite-backed Durable
Object on both plans, no threads in isolates, and on Free 10 browser minutes a day, three concurrent
browsers and one new browser every 20 s. The pages do not say what Free does past a quota.

The harness is `experiments/consumer/`. A Worker launches Browser Run, serves the page, one lane
script and one original module plus its trusted metadata per consumer, and the page runs the paired
rounds. Each round runs the native instance and every Folio arm on a fresh private memory, rotates
the arm order, and compares the whole memory and the return values to native after every call (a 64-bit
word hash each sample, SHA-256 at round 0). Run `cfw-folio-consumer-a0d5b5a6` on the Free plan account, n=30
pairs per case, 70 s of session wall time, Chromium reporting four hardware threads and no JSPI. Not
measured: CPU, because a page exposes no process CPU. The browser path uses its own
`minimumParallelWork` gate and not the static admission rule in `extract.ts`; the process ABI and tinyimg
have no counted-loop plan at all (`host or non-memory imports`, `one imported memory required`), so
they take the serial path, and the rows below show that path costs nothing measurable.

| Consumer and case                                | Native median (min, max) ms | Folio arm | Folio median ms  | Paired speedup, median (min, max)  | Dispatch (messages, JSON bytes) |
| ------------------------------------------------ | --------------------------- | --------- | ---------------- | ---------------------------------- | ------------------------------- |
| kernel control, 67 words x 524,288 rounds        | 61.75 (60.30, 62.99)        | 2 lanes   | 31.93            | 1.929 (1.77, 2.00)                 | native-shared, 2, 90            |
|                                                  |                             | 4 lanes   | 17.36            | 3.595 (2.01, 3.85)                 | native-shared, 4, 180           |
|                                                  |                             | 8 lanes   | 19.93            | 3.107 (2.65, 3.85)                 | native-shared, 8, 352           |
| process ABI memset, memcpy, chain (16 MiB, n=30) | 0.76, 1.29, 1.38            | serial    | 0.78, 1.35, 1.36 | 0.993, 0.949, 1.011 (0.61 to 1.42) | serial, 0, 0                    |
| tinyimg, 13 operations on a 1024 x 1024 image    | 1.36 to 123.59              | serial    | in summary       | 0.972 to 1.012 (0.48 to 3.0)       | serial, 0, 0                    |

The kernel control shows a deployed backend can win: 3.6x at four lanes, with eight lanes on four
threads slower than four. The serial consumers show the Folio route adds no measurable wall time on
Browser Run, with single-round extremes of 0.48x to 3.0x from a four-thread Chromium shared with
other tenants. The summary is `results/browser/consumers/deployed.json`.

PHP on the same account was measured with `experiments/consumer/php/`: a Worker and a SQLite-backed
Durable Object that boot the original `php8.5.tuned.wasm` through the consumer's own glue. CPU comes
from `wrangler tail` (`cpuTime`), startup from the upload response, and every PHP output equals the
SHA-256 chain Node computes. The summaries are `results/php/deployment/original.json`,
`results/php/deployment/combined.json` and `results/php/deployment/parts.json`.

| Question                                                               | Measured on the Free plan                                                                                                                                                                                                    |
| ---------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Does the original PHP module (13,401,751 bytes) deploy?                | Yes. Upload 13,615 KiB, startup 1 to 2 ms of 1,000 ms.                                                                                                                                                                       |
| Does the four-module prepared set (58,012,138 bytes) deploy?           | Yes. Upload 57,183 KiB (55.8 MiB) against 64 MiB, startup 3 ms. Folio's current admit plan for PHP is the original module alone, so this is a forced coordinator set.                                                        |
| PHP boot and work in a plain Worker handler                            | Returned 200. CPU 84 to 105 ms for boot and 195 to 224 ms for 20,000 hashes, against the documented 10 ms. The limit did not refuse these requests; n=4, one per deploy.                                                     |
| PHP in a Durable Object                                                | Cold boot 102 ms CPU (46 ms on a second boot), 20,000 hashes 54 to 56 ms warm (139 ms first), 200,000 hashes 511 and 523 ms. Outputs exact in every call.                                                                    |
| Isolate memory with PHP booted                                         | A streamed ballast of JS buffers reached 184 MiB before the isolate was reset (`exceededMemory`), and PHP linear memory reached 230.4 MiB. The documented 128 MB was not the observed boundary. n=1 per kind.                |
| Same, with the prepared set in the bundle                              | The ballast reached 88 MiB and PHP linear memory 142.4 MiB in both prepared deploys, roughly half to two thirds of the original-only bundle's headroom, which holds 42 MB less Wasm. n=1 per kind per deploy.                |
| Prepared modules in a clean Durable Object isolate                     | The 4.8 MB shared-memory worker module, the 8.5 MB tracked module and the 31.2 MB coordinator (57,145 imports) each instantiate with stub imports, at 129, 135 and 319 ms CPU. Nothing was run: no JSPI, host calls or plan. |
| The three prepared modules instantiated in one isolate with PHP booted | The isolate exceeded its memory limit and was reset (199 ms CPU, n=1). Which module crossed the limit was not isolated.                                                                                                      |

The relayed risk that 55.3 MiB of prepared modules cannot deploy, and the risk that startup would
pass 1 s, are both refuted by deployment. What the platform refuses is co-residence: the booted
interpreter and the prepared set do not fit one isolate, and the headroom left by the prepared bundle
is smaller than the original's. This is a platform measurement with no PHP speedup in it. Folio's PHP
route is the untouched original module, which already runs on the Free plan (the consumer's own deployment
records a 195 MiB plateau and 3 to 6 ms startup on the same plan). A deployed parallel PHP result waits for an
admitted region.

### Regeneration and Concurrent Execution on workerd

This section covers Drupal work that is many independent units: page
regeneration, imports, queue items. It also records what a self-hosted workerd allows. The
raw sets are in `results/php/regeneration/`, `results/php/sql-effects/` and
`results/portability/runtime-concurrency/`. Every timing is one machine and a stock Drupal site, and the
rig rows say so.

**Independent whole tasks scale.** Regenerating 31 pages (the front page and 30 nodes, with the page,
dynamic page and render caches emptied before each render) with W private Drupal contexts pulling from
one queue, on the Ryzen rig, n=20 pairs: 1,111 ms serial and 147 ms at ten contexts on ten cores (7.65x
median, 5.76x to 7.99x). With the SMT siblings of those cores, sixteen contexts reach 9.63x at 1.39x
the serial process CPU. Every arm reproduced the serial oracle's normalized sha256 for every url. A
fresh context pays 666 to 801 ms for its first render against 35 ms for a steady node page (19x to
23x), so the contexts need to be warm and long-lived. Memory per context is the other cost and was
not re-measured for this set. Independent requests (7.06x at eight instances) and the explicit task
API (7.58x at eight workers) show the same scaling. This is Folio's measured Drupal gain: whole tasks
that share nothing, run in private contexts.

**One workerd process runs CPU-bound requests one at a time.** On the Mac, with a JS spin loop and
workerd 2026-10-19, one Worker, four Workers behind a front Worker (a router that forwards through
service bindings) and four Workers on four sockets, all inside one workerd process, gave a self
speedup of 0.99 to 1.01 at 1 to 16 concurrent requests. The probe did not record how many isolates
workerd created for them. Four
workerd processes gave 3.84x to 3.90x at 16. The first run had a threefold base drift between arms
of unknown cause, so the second run is the reported one, and the machine load was near its core
count. This is a result about request concurrency. It does not involve Folio.

The same holds for a real Drupal payload (`scripts/probe/site-concurrency.ts`,
`results/portability/site-concurrency/`, Apple M2 Pro at load 3.4 to 8.3 with other jobs running, n=48
batches per arm over two runs). A site is one Durable Object running Wasm PHP, and a batch is 31
distinct pages, each forced to a full render. One workerd process served 23.6 requests per second
at 1 request in flight and 25.2 at 8, and the payload's own queue-depth header reads exactly the
number in flight, so it queues them. Separate workerd processes, each with its own Durable Object
file, reached 1.93x, 3.13x and 4.41x the one-process wall time at 2, 4 and 8 processes, at 1.05x,
1.17x and 1.50x the CPU. A calibrated 44 ms JavaScript loop on worker threads on the same machine
reached 1.93x, 3.79x and 7.29x, so the gap at 8 processes (4.41x) is not explained. Each hosted
process took about 0.3 to 0.4 GB of physical footprint, 2.9 GB for eight. Folio's private Drupal
contexts regenerated 31 other pages (the front page and 30 nodes, a different page set, so only the
ratios compare) at 1.97x, 3.69x and 5.11x for 2, 4 and 8 contexts at 1.00x, 1.03x and 1.32x CPU, with
a node process peak of 0.83, 1.28 and 2.18 GB. A host takes 551 to 633 ms to start serving after it
spawns, then 1.5 to 2.6 s for the first render, then about 280 ms for its next few renders and 40
to 45 ms once warm. Isolate counts were not read from workerd in either probe. Not measured: Linux,
a cgroup quota, several sites in one process.

**Hosting a site on several workerd processes.** A host that runs one workerd per site and puts
all requests through one socket serializes CPU-bound work, as the measurements above show. Scaling
needs one process per concurrent request, and each process needs its own state directory, socket
and resource limits. Two processes were never pointed at one Durable Object file, so a
multi-process site needs state that is private to each process or replicated between them. In the
measurement each process replayed its own copy of the site's data.

**The task pool and Drupal contexts run under Bun.** `src/node/tasks.ts` passes its 10 behavior checks
under Bun 1.4.4, Node 26 and Node 24. Private Drupal contexts opened under Bun 1.4.4 rendered
byte-identical normalized HTML to Node 26.8.2 on 7 urls. Bun's timings were lower (0.74x serial
render, 0.59x boot), but both runs shared a loaded machine and each ran once, so they are not a
comparison. Linux builds of Bun were not tested. Together these two results make a Bun-hosted task
executor, reached from a Worker through a binding, possible. They do not show what such an executor
does about the site's database, which the contexts need.

**Inside one render, early launch is bounded and unproven.** `HtmlRenderer::prepare` dispatches
`SELECT_PAGE_DISPLAY_VARIANT`, pre-renders main content, then builds the variant. Starting block
work right after the event is structurally valid. Blocks are `#lazy_builder` callbacks with scalar
arguments, but `renderInIsolation` and `fragments.php` return markup and tags only, without
contexts, max-age, attachments, `seenIds` or messages, so a parallel path needs that return
contract widened. The sibling profile (1.004) and the 5.7% block build plus 7.3% placeholder share
on the cold stock fixture bound a gain near 1.15x there.

A warm profile (`scripts/probe/php-blocks.ts`, `results/php/render-blocks/`, one context on an Apple
M2 Pro at load 6.7, n=20 renders per row, caches emptied before each render) places N clones of five
core block plugins (branding, main menu, breadcrumb, messages, local tasks) on the stock theme.
Render wall time is 25.8, 51.6, 71.1 and 112.0 ms at N = 0, 10, 20 and 40, which is 2.2 to 2.6 ms
per placed block, and the time from the display-variant event to the response is 20.4, 45.7, 65.3
and 106.2 ms. With perfect overlap and an assumed 0.5 ms of transfer per launched block, launching
only the blocks that do not depend on the request (branding and menu clones here) bounds the speedup
at 1.20x, 1.31x and 1.42x for N = 10, 20 and 40, for any number of remote contexts, because the
local remainder of the render is longer than the launched share. Launching every block gives 1.22x
at N = 10 with one remote context and up to 3.6x at N = 20 with eight, but that set includes blocks
that read the request, and the isolated build times sum to 1.27x to 1.49x the in-page increment, so
it is not a bound to rely on. Not measured: views and inline blocks, the node body, a real transfer
cost, a site whose blocks are mostly served from the render cache (this fixture empties it), and
the rig. No prototype exists, and a block that costs 2 to 6 ms is small against any cross-isolate
round trip on the deployed plane.

**SQL boundary census.** A statement log over 8 units each of node save, node update, user create,
term create, render and cron, in two fresh contexts, shows SQL at 0.1% to 10% of unit wall time (the
rest is PHP). Every node, user and term unit pair conflicts on an entity table, which is expected
when each unit inserts into the same tables, and `cachetags` and `cache_entity` are written by
nearly every unit. Render units conflict only on cache and counter tables. The row-level
count keys on the first non-null bound parameter, which for inserts is often a column such as
`type` and not the new row's identity, and it was not checked by hand. It neither supports nor
rules out row-level speculative commit. A node save logged 75 statements in about 8 ms. A separate
check of two saves logged 378 statements in 212 ms, and the difference is unexplained. Logging
overhead was not measured.

**Status of the routes.**

| Route                                              | Status                                                                                                                                                                                                                                                                                                                                                                          |
| -------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Warm private contexts for independent Drupal tasks | Measured: 7.65x on ten cores, 9.63x with SMT siblings; needs the host to have the cores                                                                                                                                                                                                                                                                                         |
| Baked boot image in the compiled module            | Renders equal booted in 80 of 80 locally, 70% off open plus first render; deployed as static assets 60 to 72% off a fresh matching site's first request on 8.5.2 and 8.5.12; the `/bootphase` re-boot rows are an instrument artifact; on 8.5.12 the serve path after a drop is 44% cheaper in cpuTime (555 against 989 ms, n=4); only for sites whose config equals the pack's |
| Several workerd processes per site                 | Request concurrency, not Folio; 1.93x, 3.13x, 4.41x at 2, 4, 8 processes with the real payload, 0.3 to 0.4 GB each                                                                                                                                                                                                                                                              |
| Bun-hosted task executor behind a Worker binding   | Runtime checks pass; shared database state for the contexts is unresolved                                                                                                                                                                                                                                                                                                       |
| Early launch of block rendering inside one request | Warm bound 1.20x to 1.42x for 10 to 40 launchable blocks (Mac, assumed transfer cost); no prototype                                                                                                                                                                                                                                                                             |
| SQL-level ordered commit for write workloads       | Neither supported nor ruled out; needs a hand-checked row-identity census                                                                                                                                                                                                                                                                                                       |

### Baked Boot Images

The usage guide is [Boot](docs/modules/boot.md) and the study summary is [Boot Images](docs/studies/boot-images.md).

A Wasm interpreter pays for its boot on every cold start: it builds heap state that is the same each
time. The measurements here move that state into the compiled module. A booted context's memory is
captured, the 64 KiB pages that differ from a fresh instance (the delta image) are written into a
rewritten module as active data segments with binaryen, and instantiating the module initializes
memory from them with no database read and no inflate. Everything below is the PHP 8.5.2 module
(13,401,751 bytes, sha256 `95447d3d...ba6e4`) with a stock Drupal site, on the Mac (Apple M2 Pro,
Node 26.8.2, load 4 to 7 from other jobs) unless it says deployed. Raw rows and the summary are in
`results/boot/php-852/`, the deployed probe in `experiments/bootimage/`.

**Image anatomy.** After boot the memory is 67,108,864 bytes with 174 nonzero pages (11.4 MB); 111 of
them (7.27 MB) differ from the module's own initial memory. After the first render it is 86,638,592
bytes with 790 nonzero pages (51.8 MB), 727 of them (47.6 MB) a delta. Deflated at 200,000-byte rows
they are 1.7 MB and 14.4 MB. Boot changes no global except the stack pointer's value, which equals
its initial value, and no table slot, so the module needs no global or table edit.

**Library path.** The capture, bake, restore and check steps are `src/memory/bake.ts`
(`@gmitch215/folio/boot`), and `scripts/probe/boot-image.ts` calls them instead of carrying copies.
Baking the stored boot and after-render delta images through the library reproduces the earlier
baked modules byte for byte (sha256 `a114980e...` and `83509647...`), so the bake step is
deterministic. A new capture selects the same pages, but a new boot is not byte-identical to an old
one: 701 bytes of the boot delta and about 4.3 MB of the after-render delta differ between two
boots. The library's unit tests build their modules in the test, so they cover globals, runs,
zeroed pages and refusals, which the PHP module never exercised (it changes no global or table slot).
A module with several memories is refused with `ImageMismatchError` code `memories`, and a unit test covers the refusal, so only a single memory is baked.

**Delivery.** Instantiating the baked module takes 4.8 ms (boot image) and 9.1 ms (after-render
image), against 3.7 ms unmodified. Reading the same images as 200,000-byte deflated rows from an
in-memory `node:sqlite` file, inflating and copying takes 62 ms and 302 ms, and 2 MB raw rows take
5.9 ms and 28.8 ms. Every restored memory equals the booted memory byte for byte. A local workerd
(1.20261019.1) instantiates the three modules warm in 3.5, 4.1 and 8.2 ms; memory creation does not
grow with size from 16 to 128 MiB. Process memory after loading the module is 96.8 MB, 147.8 MB and
430.4 MB above an empty Worker for the three modules, so a large baked module is not free in memory.

**What a render needs.** A memory image does not carry state that lives in JavaScript. Rendering
from it needed four things rebuilt: the handle table that `pib_init` creates (replaying the same
`EM_ASM` block), the open `/dev/urandom` descriptor, and four registered handles; no global or table
edit. With them, the front page and three node pages matched a booted context's normalized sha256 in
80 of 80 renders per image (10 fresh processes, a first and a second context each, four pages).
A different node set or promoted nodes in the seed changed nothing (one process each).

**Saving.** Open plus first render, first context in a fresh process, median of 10 processes per
arm:

| Arm                      |          ms (min to max) |        Saved | Second context |
| ------------------------ | -----------------------: | -----------: | -------------: |
| Plain boot               | 1,246.6 (1,209 to 1,375) |              |        1,033.7 |
| Baked after boot         | 1,172.8 (1,142 to 1,250) |        74 ms |          991.5 |
| Baked after first render |       372.7 (361 to 393) | 874 ms (70%) |          276.7 |

The boot image saves little because the first render is 53 ms slower with it: functions that the
kernel boot used to compile now compile during the render. The after-render image removes the first
render's cost (884 ms to 127 ms). What stays is the SQLite seed, the JS imports, the mounts and the
bridge (about 215 ms) and replay (0.3 ms). An after-render image presumes the 53 rows its own first
render wrote to seven cache and state tables, but a fresh seed, two other node sets and a seed that
already holds those rows all rendered correctly.

**Deployed.** The Free plan account accepted the 13.4, 20.7 and 61.0 MB modules (17.8 MB gzipped for the
largest) with a reported startup of 3 ms each. Instantiating in a Durable Object took 11 ms
(unmodified), 16 ms (boot image) and 46 ms (after-render image) of cpuTime, medians over 3 to 9
requests per cell, so the extra cost follows the size of the delta. Every instance held the image
(checksums of three pages equal the local values), and one object survived 11 instantiations of the
61.0 MB module over 86.6 MiB memories with no memory error. Empty memories of 16, 64 and 128 MiB took
0 to 6 ms (n=1 per cell, whole-millisecond resolution). The upload size of the largest variant,
about 64.6 MB with the other 3.6 MB of the bundle, is 2.5 MB under the 64 MiB uncompressed limit,
and a larger interpreter build would take that margin.

**On a deployed Drupal host.** The image was then put on the boot path of a Durable Object Drupal
host (a copy of its release built with the pinned PHP 8.5.2 module). The baked path skips the interpreter's constructors and `pib_init`, replays the
recorded JS-side state, then the host's own stream and handle replay and the rekey step. Locally,
on that host's real snapshot path, a cold object served the front page in 288 ms against 1,634 ms
plain, with the same normalized body, and the host's snapshot read back from Durable Object SQLite
was byte-equal to a direct memory dump (0 differing pages in both images). An image whose digest or
site context does not match falls back to the plain boot, and refuses when no plain module is
bundled.

The after-render image did not deploy: the Free plan account refused the upload with "exceeded the
uncompressed size limit of 63.9 MiB" (the bundle was 64.4 MiB). The boot image (36.6 MiB) deployed,
and the host rendered the front page from a fresh site name, which is a first boot with the site's
file pack replayed from SQLite (about 3,600 rows). Medians of cpuTime per cold object, arms
alternating in each round:

| Run | Objects per arm |             Plain boot |             Boot image | Saved |
| --- | --------------: | ---------------------: | ---------------------: | ----: |
| a   |               5 | 3,556 (2,786 to 4,243) | 2,819 (2,349 to 3,611) | 20.7% |
| b   |               3 | 3,739 (3,446 to 3,754) | 3,469 (2,598 to 3,592) |  7.2% |
| all |               8 |                  3,648 |                  2,827 | 22.5% |

The paired differences by round were 234, 1,408, -55, 511, 1,513, 270, 1,156 and -146 ms (median
390), so the baked arm was slower in 2 of 8 rounds. Wall time fell 23.8% and 5.2% in the two runs.
All 16 responses were 200 with 17,686 bytes and one normalized body hash, all 172 invocations
ended `ok`, and one CSRF token was seen across all baked and plain objects of each run. The saving
is below 25% in each run and pooled, and the spread is wide, so this build does not show a
deployed win from the boot image. It is also larger than the local boot image's 6%, and the
difference is not explained.

The control is a first boot, 2,786 to 4,243 ms, which is not the 1,264 ms hibernated cold boot the
host publishes. An attempt to produce a cold re-boot after 30 s idle found the interpreter still
retained, so the re-boot arm below forces one through `/bootphase`. The copy came from the commit
nearest the published bundle (4,255 bytes larger); no commit reproduces it.

**The after-render image as static assets.** The size limit applies to the module, and the host's
static assets do not count toward it. The 771 delta pages (48.2 MiB) were written as 13 files of
4 MiB plus an index of page numbers and a 32-bit hash per page, and the module shipped with no data
segments. At boot the object reads the files from its own `ASSETS` binding and writes them straight
into the memory view, one 4 MiB buffer at a time, so no second copy of the image sits in the
isolate. The bundle was 16,617.22 KiB against 16,616.67 KiB for the unbaked control, 0.55 KiB
larger, and the platform accepted the upload (4,763 asset files, startup 27 ms). The per-file limit
read from the platform's limits page (a summary of the page, not its full text) is 25 MiB, so the
chunks are not required by it. Fetch, copy and instantiate cost 124 to 144 ms of cpuTime per cold
object on the edge (three objects; hashing all 771 pages adds about 20 ms and found none wrong),
against 46 ms for the data-segment module and 1.6 to 2.0 s for the host's rows route. The 13
fetches are sequential and account for most of the 250 to 314 ms of wall.

First request of a fresh site, n=5 per arm, alternating, fresh deploy, one normalized body hash
and one CSRF token across arms, no memory reset (106 and 146 invocations, all `ok`):

| Run | Control cpuTime | Baked cpuTime | Saved | Control wall | Baked wall |
| --- | --------------: | ------------: | ----: | -----------: | ---------: |
| 1   |           3,375 |           945 | 72.0% |        4,175 |      2,317 |
| 2   |           2,837 |         1,139 | 59.9% |        3,607 |      2,163 |

The baked arm was faster in 10 of 10 paired rounds. Run 2 added the config key described below;
the 194 ms difference between the baked medians cannot be attributed to the key (locally it costs 1
to 6 ms), and the two runs differ in time of day, so the range seen is 60 to 72%. The control is a
first boot of a fresh site, which includes building every cache. The phase split (n=2 per arm,
cpuTime): the plain boot floor is 289 to 338 ms and the baked floor 421 to 430 ms (delivery and
adopt add 90 to 140), a warm render costs about 640 ms on the control, which also boots its kernel
there, against 67 to 70 ms baked. About 640 of the baked 1,139 ms is first-request work that a
re-boot of the same object does not pay.

**Re-boot.** After the first request, `/bootphase` drops the interpreter and the object boots again
(n=5 per arm). The control took 789 ms of cpuTime (637 to 999) and 940 ms of wall, the baked arm
637 ms (634 to 736) and 1,360 ms, so cpuTime fell 19.3% and wall rose 44.7%. The control's re-boot
was a plain boot: the host's own heap restore ran and refused with "no snapshot for this pack
generation", because the host's snapshot producer is off by default and was left off. This control
reproduces neither the 1,264 ms nor the 1,328 ms the host publishes for its re-boot; its pack mount
and caches are warm.

A later run on a second account (n=4 per arm, one deploy) put four of the 13 chunk fetches in
flight at a time, each written into memory as it arrives:

| Arm                   | First request cpuTime | Re-boot cpuTime | Re-boot wall |
| --------------------- | --------------------: | --------------: | -----------: |
| plain boot            |                 3,368 |             869 |        1,086 |
| baked, sequential     |                 1,058 |             659 |        1,315 |
| baked, four in flight |                   945 |             581 |          951 |

Four in flight brings the baked re-boot wall to the control's level (951 against 1,086 ms, ranges
877 to 1,369 and 949 to 1,265, faster in 3 of 4 rounds), so at this n the two are level. The first request saves 72% of cpuTime. The boot floor is not lower in cpuTime with
more fetches in flight (407 against 392 ms, one object each); the gain is wall time. Eight and 13
in flight were not run on the edge, and each in-flight chunk is 4 MiB of isolate memory.

The `/bootphase` instrument is not the path a served site takes after its interpreter is dropped.
It builds a second kernel from the database and ignores the kernel the image carries. A baked
object's first request writes 27 cache rows against the plain boot's 67, because the theme registry,
the discovery caches and `system.theme.files` live only in the image's memory, so the first
`/bootphase` reads about 2.4 MB and writes about 1 MB through the SQL bridge: the work the plain
boot did in its first request. The 149 extra pages are the second kernel's structures. Locally, on
8.5.12, a drop followed by an ordinary render takes 266 ms baked against 537 ms plain, with 161 KB
of bridge output against 1.195 MB, and the first request plus the first `/bootphase` totals 2,167
ms baked against 4,743 ms plain, so the cost of building those caches moved and did not grow. The
`/bootphase` rows in this section and in the 8.5.12 section therefore measure the instrument as much
as the image.

The serve path was then measured on the edge (PHP 8.5.12, host commit `f902595ccb`, Workers Paid
account, n=4 per arm, alternating, one deploy, meter read before and after each step, both Workers
deleted afterwards and the account inventory equal to the one taken first). Medians of cpuTime from
`wrangler tail`, ranges in brackets:

| Step               |             Plain boot |          Baked image |                 Saved |
| ------------------ | ---------------------: | -------------------: | --------------------: |
| First request      | 3,822 [3,699 to 3,897] | 1,035 [815 to 1,078] |    72.9% (wall 52.4%) |
| Serve after drop   |     989 [970 to 1,092] |     555 [413 to 707] |     43.9% (wall 8.9%) |
| First `/bootphase` |   1,028 [906 to 1,334] | 1,016 [876 to 1,497] | 1.2% (wall 51% worse) |

The serve step is what a host does after an eviction: drop the interpreter, then render. The baked
arm was cheaper in all 4 paired rounds (592, 447, 263 and 509 ms), and its serve step moves 161 KB
out through the SQL bridge against 1.196 MB for the plain boot. The wall time of the serve step is
level within the spread (1,014 against 1,112 ms, one baked outlier at 1,862 ms). No request returned
a 5xx, no object reset memory, all 138 invocations were `ok`, and both arms returned one normalized
body (17,686 bytes) and one CSRF token. Four idle probes were real evictions (a new module tag and a
boot counter of 1): the plain boot's cold boot took 1,751 and 2,035 ms of cpuTime, the baked arm's
682 and 799 ms through the image (n=2 per arm; the wall times were 2.3 to 8.0 s and mixed). The
first `/bootphase` keeps its wall penalty on the edge for the reason above.

Idle probes (one request per object after 30, 90 or 150 s of idle, n=12, exploratory) found the
Durable Object instance rebuilt every time and the isolate's module state intact in 11 of 12, at
47 to 771 ms of cpuTime. One plain-boot object probed at 90 s idle was evicted and re-booted cold
at 1,292 ms of cpuTime and 2,132 ms of wall, against 869 and 1,086 ms for the `/bootphase`
re-boot, so a real eviction may cost more than the simulated one. No baked object was evicted, so
what an eviction costs a baked object is not measured. The account is on the Free plan, so the run was not charged.

**Stale state.** The image holds the baking site's heap, and the first version served it to a site
whose database had changed. After the site was renamed, a cold boot from the image rendered the
baking site's name in the page title while a plain cold boot of the same database rendered the new
name, because the heap kept the config object that the bake render read and nothing invalidated
it. The image's context key (pack generation, enabled-module fingerprint, driver digest) was
identical before and after the edit, and the host's warm-interpreter flag read 1. A second key, a
digest of the 175 `config` rows read at boot (1 to 6 ms), sends such a site to the plain boot, and
every case below matched the plain boot's body:

| Edit (table the render reads)             | Key that changed   | Cold boot         |
| ----------------------------------------- | ------------------ | ----------------- |
| site name (config)                        | config digest      | plain boot        |
| promoted node, block label (node, config) | config digest      | plain boot        |
| maintenance mode (key_value)              | none               | image, body equal |
| path alias (path_alias)                   | none               | image, body equal |
| module install (config, key_value)        | module fingerprint | plain boot        |
| theme color, visible (config)             | config digest      | plain boot        |

State edits stay correct because the rekey step resets the State cache. Menu links, user data,
authenticated sessions and state in tables outside the ones above were not tested. A site boots
from the image only when its pack generation, module set, driver and config rows all equal the
bake's. Any config save, module change or driver update sends it to the plain boot, so the image
serves unconfigured sites (benchmarks, demos, a new site before its first setup change) and no
site that has changed config. A per-site bake would cost a boot and 50 MB of assets per site. The
share of real cold boots that qualifies is not known, and whether a new site's first-run claim
writes config, which would exclude every claimed site, was not tested.

**Shrinking the image.** The delta image is 771 pages (50.5 MB). The allocator is dlmalloc, 32-bit,
and the page walk reads 273,907 chunks with no anomaly; 48.85 MB of the image is live allocator
memory and 734 of the 771 pages are at least 90% live. The largest free chunk (32,944 bytes) is
smaller than a page. Dropping pages that lie wholly inside free chunks (keeping chunk headers and
the links of the free lists) removes 4 pages, 262,144 bytes, 0.52% of the image. A second search
poisoned candidate pages with 0xA5 and rendered eight steps (front page, login, filter tips, a 404,
the front page twice, a cache invalidation, the front page): 98 pages (6.4 MB, 12.7%) did not
change the output. The search is over about 1,500 trials, the effect of poisoning pages is not
additive, and the replayed allocator breaks, so the result means only that those pages were not read
on these paths. Neither drop is near the target of adding 5 to 10 MB. A cold first request is 1,286
ms plain against 310 to 340 ms for the full, the sound and the empirical image alike, so the drops
do not change the time either. Delivering the image as assets is the route that meets the size
goal.

**PHP 8.5.12.** The interpreter was rebuilt as PHP 8.5.12 (module sha256 `3fb16024...b80ce`,
14,011,467 bytes; glue `4a049fb6...bd28`, 433,029 bytes). The library results were repeated on it
against the host at commit `f902595ccb`, and the host path was run again on the same commit. A first
complete local run on the previous commit (before the interpreter pin) gave the same pass and fail
outcomes and the same render hashes.

The module imports no `__stack_pointer`. It has four mutable defined globals, and boot changes two
of them (stack end 4,416,480 and stack base 37,970,912), so this was the first time `bakeModule`'s
globals rewrite ran on real values. `applyImage` copies memory only and left the stack getters at 0
and 0; it now refuses an image that records changed globals (code `global`) or changed table slots
(code `table`) unless the caller passes `memoryOnly: true`. The page counts equal the 8.5.2 ones:
107 delta pages after boot and 771 after the first render (50,528,256 bytes). Replay through the
host's sealed `__cfwSeal` and `__cfwRoot` handles works unmodified (four handles, none failed), and
before the first PHP statement the module makes no call into the host; the one call is the
harness's replay of the recorded `pib_init` block, where a plain boot makes 2,029 calls, 9 of them
bridge calls. Renders equal a booted context in 80 of 80 for both images. The real key and salt are
absent from the image and the module in raw, base64 and hex form; with the rekey step a CSRF token
validates under the site's key in 9 of 9 reference boots and under the bake's in 0 of 9; the first
`mt_rand` value is identical across 10 replays without the step and distinct with it. The static
sweep finds 204 secret-shaped strings in each bake, 197 identical across two bakes, and the other 7
(the bake request's session id, a file-cache prefix derived from the salt, the permissions hash, a
view DOM id, the sentinel key and salt, and a render placeholder token) are all identified. The
bake request's session id stays in the image, as on 8.5.2. Open plus first render, first context,
median of 10 processes (milliseconds):

| Arm                      | 8.5.12 | Saved |
| ------------------------ | -----: | ----: |
| Plain boot               | 1343.7 |       |
| Baked after boot         | 1268.8 |    6% |
| Baked after first render |  349.7 |   74% |

The rekey step costs 11.5 ms. As data segments the baked render module is 64,539,801 bytes, which
with the rest of the bundle (3,871.58 KiB) is 1,465 KiB over the 63.9 MiB limit; the boot image fits.

On the host path (second account, Free plan, n=5 per arm, alternating, one deploy), the first
request of a fresh site took 3,709 ms of cpuTime on the plain boot and 1,039 ms with the asset
image and four fetches in flight (72.0%, wall 4,283 and 1,855 ms), against 3,368 and 945 ms on
8.5.2. The body hash and the CSRF token are the same in both arms and no object reset memory (142
invocations, all `ok`). The first `/bootphase` takes 1,034 ms of cpuTime and 1,152 ms of wall on
the plain boot and 1,128 and 1,613 on the baked arm (9% and 40% more), where on 8.5.2 the baked arm
took 581 ms. The cause is the instrument described under Re-boot. The baked arm
did use the image on that request, and the 8.5.2 module on the same host commit moves the same
bridge bytes. All ten idle probes
(30 to 150 s) found the object instance rebuilt and the module state intact, so no eviction was
observed on either arm. The deployed bundle is 17,563.04 KiB for the control and 0.71 KiB more for
the asset variant, 46.7 MiB under the limit; the data-segment variant is 67,547 KiB, 2.06 MiB over.
The host's static page serving is on by default on this commit; `/hostbody` runs the in-object render and does not go
through it, so the first request of both arms measures the same work as before and what that serving adds
to a page view is not measured. A local proof on this commit (equal bodies for four paths, token,
random values, fallback on a context mismatch, and the stale matrix) passes in every case.

**What this does not show.** The deployed saving of 60 to 72% is for the first request of a fresh
site that matches the pack, n=5 on one deploy pair per run, and the local 70% was a different
machine and instrument. The `/bootphase` re-boot rows do not describe the serving path (see the
note under Re-boot). No deployed phase split separates
pack replay from the boot (the replay, about 3,600 rows, runs in the two migrate calls before the
measured request). The earlier Durable Object probe stubs the imports and does not boot anything.
The local arms used a stock site, n=10 processes for the main arms and one for the seed variants.

**Limits of the technique.**

- **Secrets in the image.** An after-render image holds the heap of the process that produced it.
  That heap contains the site's private key (74 bytes, found in the after-render image and not in
  the boot image), the configured hash salt and the state of the userland random generator. The
  module is a published file, so anything in the image is public, and freed memory is not zeroed, so
  scrubbing after the fact does not remove the bytes. The baked copy of the key is the one read
  until something resets it. A safe image is built from a state that never held a real secret
  (throwaway values pre-seeded before the bake render), and the real values are put in on replay.
  `results/boot/replay-852/` tests this on the PHP 8.5.2 module. The real key and salt, a test
  user's name, mail and password hash and a planted session cookie are absent from the image and
  the baked module in raw, base64 and hex form, and a control bake that read real values contains
  all of them, so the scanner (`findInImage`) detects. After replay, a rekey step (set the salt in
  place, reset the state cache, flush the memory cache, call `mt_srand` with a fresh seed) makes a
  CSRF token validate in a reference boot with the site's key and fail in one with the bake's, 9 of 9
  and 0 of 9. Without it the baked sentinel key and salt are used before any request, and after the
  first render the key is the site's but the salt is still the bake's, so tokens validate nowhere.
  The bake render seeded `mt_rand`, so ten replays without the step return the same first value
  and with it ten distinct values. The step costs 14.3 ms, and the saving holds at 70.2%. One item
  fails: the bake request's PHP session id (32 hex characters, never stored) is in the image. A host
  that sets a new id at the start of each request replaces it; one that does not would hand every
  replay the same public id.
- **Memory.** The after-render image needs a memory of 1,322 pages (82.6 MiB) against 1,024
  pages (64 MiB) for the unmodified module. On the Free plan a Durable Object isolate was not reset
  at the documented 128 MB: with the unmodified module and 64 MiB of memory it held 216 MiB of live
  memory and buffers before a reset, and with 1,322 pages 194.6 MiB (n=3 objects each, one 8 MiB
  step per request; the limit lies in the last 8 MiB step). The larger memory cost 40 MiB of
  headroom (32 to 48 at that resolution) for 18.6 MiB of added memory, and the baked render module,
  which writes at least 47.6 MB into it, had the same boundary as the unmodified module, so touched
  and untouched pages cost alike. The cause of the factor of 2.1 is not determined. Billing does not
  see the memory: duration is 0.128 GB-s per active second in all three configurations, and the per
  request cost follows active time (3.4 times higher for the render module because of its
  instantiate cost). Headroom for a real site's growth past the initial pages was not measured.
- **Bundle margin.** The probe's largest variant is about 2.5 MB under the 64 MiB limit. With a
  real host's code and heap around it, the after-render image was 0.5 MiB over the Free plan account's
  63.9 MiB uncompressed limit (64.4 MiB against 63.9) and was refused, so there is no margin for a
  larger interpreter build. The PHP 8.5.12 module is 609,716 bytes larger. Shipping the
  image as static assets takes it out of the module: the bundle grew by 0.55 KiB, and the platform
  accepted 4,763 asset files with the image in 13 of them.
- **One image per module build and site configuration.** The image holds a container, plugin
  discovery and template state built against the baking site's seed. It is valid only for sites with
  the same module set and driver, so it needs a key on both digests, and it reruns for each
  interpreter build.
- **A derived artifact.** The baked module is not the interpreter that was built and signed. It needs
  a deterministic, pinned derivation and a recorded digest of its inputs.
- **Replay surface.** Replaying the JS-side state reopens the host bridge the interpreter was built
  to close, unless replay registers only the wrappers that the sealed bridge allows.

#### Initializers, Configurations and Lifecycle

**Corpus initializers.** The [initializer repeat](results/boot/initializer-repeat/README.md) times
the 21 fixed corpus initializers on the Ryzen machine with nothing else running. Restoring an image
after instantiation is 1.08x to 1.40x faster than conventional initialization, and a whole-memory
application cache is slower on every kernel (0.52x to 0.94x). An earlier run that overlapped other
work read up to 2.05x and is superseded. All 21 bake attempts refuse the module's start section, so
a fresh instance followed by `applyImage` is the route measured. Initializers this small say nothing
about the PHP image, whose saving comes from a much larger initialization.

**Configurations.** On a real Drupal host, the
[configuration study](results/boot/configurations/README.md) runs 13 selected configurations in
four arms (52 executions). A strict configuration key admits 7 of 13, and a module key plus the
consumer's configuration and entity reset admits 12 of 13. Enabling a module falls back to a fresh
boot. All 39 safe-arm first responses match native status and normalized HTML, and the
unguarded arm serves stale site-name and theme-color output. These selected cases give no
production eligibility rate.

**Lifecycle.** The [lifecycle study](results/boot/lifecycle/README.md) measures 45 Drupal
executions in 15 paired rounds on the M2 Pro, from compile through first render:

|                       |     native | image in the module |       copied image |
| --------------------- | ---------: | ------------------: | -----------------: |
| Total elapsed, median |   830.5 ms |            444.7 ms |           460.6 ms |
| Process CPU, median   | 1,412.8 ms |            806.5 ms |           814.7 ms |
| Paired speedup        |            |  1.90x [1.82, 1.97] | 1.88x [1.79, 1.91] |
| Warm second render    |    66.0 ms |             62.9 ms |            64.3 ms |

Generating the image costs 10.4 s elapsed and 11.4 s CPU. Taking the difference of the medians, the
image pays for itself after 27 boots in elapsed time and 19 in CPU, excluding shipping, storage and
retention. That is a model; fleet amortization was not measured. The current image uploads and
instantiates on the Free plan (60,406.52 KiB uncompressed, 2 ms reported startup) with stubbed
imports: Durable Object CPU is 14 ms for the original module, 49 ms baked into the module and 92 to
98.5 ms when the image is copied from assets, which also takes 432 to 543 ms of wall time. This
delivery study renders nothing, and the deployed serving results above remain the evidence for a
rendered page.

#### Replay-Safety Contract

An image replay is correct only for the state it captures, and the host owns the rest. The contract,
as tested:

| Class       | State                                                                                                    | Treatment                                                         | Evidence                                                                                                    |
| ----------- | -------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------- |
| Captured    | linear memory, mutable numeric globals                                                                   | stored in the image and restored                                  | all 52 configuration executions and 45 lifecycle executions match native                                    |
| Renewed     | key and salt, random state, settings, memory caches and cache collectors, configuration and entity state | rewritten by the consumer's renewal code before the first request | key and salt hashes match independent boots; 32 of 32 random triples and 4 of 4 login form IDs are distinct |
| Rebound     | streams and named handles                                                                                | recreated by name; unnamed handles are refused                    | one stream and four named, sealed handles replay; zero unnamable handles                                    |
| Invalidated | module set, host driver, pack, fragments, module and glue digests                                        | any change forces a fresh boot                                    | enabling a module falls back in 1 of 13 cases                                                               |
| Refused     | start function, passive segment drops, Wasm GC objects, reference or vector globals, table slot changes  | the library keeps the original bytes or refuses                   | refused in tests; 21 of 21 corpus modules refuse baking                                                     |

Copied memory retains sentinel secrets, random state and stale external handles even when
`checkBaked` reports equal segments, and explicit renewal and rebinding repair each. Configuration,
assets, driver, module set and cache generation belong in a caller-owned fingerprint, and comparing a
fingerprint does not discover those dependencies. Arbitrary live host handles, changed tables, sockets,
transactions, extension credentials and changes to the driver or fragments are outside this
evidence and need a consumer contract or a fresh boot.

**Required renewal of the session identifier.** The bake request's PHP session identifier stays in
the image. The library does not renew it, because request-scoped state lives in the embedded
application's own structures and a generic write into them would be unsafe. A host must therefore set
its own identifier at the start of every request, replays included, and a host that does not hands
every replay the same public identifier. The Drupal consumer sets the identifier from the request's
cookie, or a fresh one, before each request, and its integration test fails closed: four restored
sites serve eight requests, every request has an identifier that differs from the bake's and from every
other, the visitor is user 0 with the same session keys as a plain boot, and with the fresh-identifier
branch removed the test fails. That is one consumer and one application. Another host needs its own test of the same
three facts before it replays an image.

A module whose start function increments a word captures the value 2 and reads 3 after
instantiation, because the start function runs again over the restored heap. `bakeModule` therefore
refuses a module with a start section (`ImageMismatchError` code `start`), and `captureImage`
compares table slots by function identity, so the caller copies the table references before boot on
the same instance and a table from another instance reports every slot changed.

### Distributed Page Ownership and Writeback

The usage guide is [Memory](docs/modules/memory.md).

`src/memory/pages.ts` (`@gmitch215/folio/memory`) implements a bounded volatile directory, resident leases,
immutable page-owner transport and a reference in-memory owner. Canonical state consists of
page/version/owner references and explicit zero-page declarations, without a contiguous canonical
heap. The wasm32 domain holds up to 65,536 pages of 64 KiB. Logical growth allocates metadata only.

Acquisition locks all requested pages or none. Readers share locks; writers exclude other leases.
Scopes contain tenant, session and directory incarnation; increasing fences identify immutable
versions. Commit snapshots write views before its first await, stages every owner, rechecks expiry
after each await and publishes the full manifest in one synchronous decision. Failure or lost
response leaves the previous manifest intact. Idempotent discard fences delayed stage requests
after cleanup. Expiry does not release a busy operation's locks. Transports must impose deadlines;
a never-settling request keeps its locks and credits.

Owner storage, leases, resident pages, commit snapshots, page lists and retired-version metadata
have finite credits. Cleanup failures keep credits charged and eventually refuse further commits.
Missing materialized versions raise errors; only declared zero pages become zeros. A stale or
modified local view cannot mutate published owner versions. Escaped caller views cannot be
physically revoked and lie outside admission accounting. Credits are not RSS measurements.

Ten failure tests cover publication, conflicts, expiry across awaits, late staging, response loss,
owner failure, cleanup bounds, growth, missing pages and stale scopes. The actual native Wasm probe
(`scripts/probe/pages-probe.ts`, `results/memory/page-leases/result.json`) compares an 8 MiB logical arena
with an untouched native oracle: 6 MiB materialized over four owners with 2 MiB credit each,
512 KiB charged residence including commit snapshots, 256 KiB native region memory and 24 span
executions. Every byte and the scalar result agree. Final leases, resident bytes and garbage are
zero. This is local protocol evidence with copied pages and explicit spans. It does not cover deployed aggregate
capacity or transparent native Wasm paging.

The directory/ownership approach follows shared virtual memory [18]; fences follow generation
sequencers [19]. One trusted directory may be active per scope. Restart requires a fresh
incarnation, persisted manifest and transaction decision log, and durable or replicated owners.
The reference implementation has neither crash recovery nor durable owners. Durable Objects can
share globals and lose in-memory state on eviction [20]; names and retention cannot replace this
recovery protocol.

Arbitrary native Wasm needs a compiler address-rewriting boundary or an existing guest page ABI.
Resolve and lease bounded spans before native execution, then write back before release/remap;
no RPC occurs per native load. For unknown dynamic footprints, suspend at an instrumented fault
or use a resumable interpreter with explicit logical-to-resident translation. That is the capacity
path; allocating the whole native heap at the coordinator would restore the original quota.
General browser CFG extraction without JSPI likewise needs a continuation/state-machine pass for
locals, labels, calls, traps and ordered effects. Counted-loop dispatch does not provide that pass.

**PHP and Drupal distributions.** A census found 1,183,236 scalar memory sites in the 13,401,751-byte
PHP 8.5 artifact (active data ended at 4,206,482), plus 260 HEAP references and 21 invoke or
JS-longjmp trampolines in the 400,452-byte glue. These measurements are specific to that
artifact. A paged or shared integration must preserve initialization, stack and TLS, typed
accesses, growth, libc bulk operations and every glue HEAP access. A wasm-SjLj build removes the
JS longjmp trampolines, but synchronous vrzno Proxy callbacks still need an explicit value-based
boundary before suspension [15][4]. An earlier re-entry interpreter loaded the real PHP module and
returned PHP 8.5.2, extension API 20250925 and stack pointer 37916928, with 40,370,176 bytes of
interpreter memory plus 64 MiB of contiguous guest memory. That proves binary compatibility and
does not prove PHP boot or a Drupal render. For a Drupal distribution, an admitted backend is chosen before
execution, URL, session, headers and cache metadata are kept, and a destructive out-of-memory is
never recovered by replaying writes blindly. The local proof above covers an actual uncached
render, SQLite, ROM and one caught exception. Deployed distribution execution and broader callback and
longjmp coverage remain separate consumer checks.

**Linux-on-Wasm machines.** Mappings, protection, file descriptors and scheduling stay in the
machine. Folio supplies execution, arena and validation primitives. Independent process execution is
the natural first use; shared writable mappings and futex or atomic coherence need explicit
semantics. Folio takes no dependency on the machine, and the machine takes none on Folio.

### Elastic Memory Study

Elastic memory asks whether a Wasm guest whose linear memory exceeds the platform meter can run on pages held elsewhere. Each negative result below closes a mechanism and leaves the objective open. The PHP workloads are Drupal renders: the stock front page, and the login, admin and flush routes of Thunder, a Drupal distribution described in A Drupal Distribution on Durable Objects. The study page [Elastic Memory](docs/studies/elastic-memory.md) explains the design.

**Software translation of every access (G-tau).** Gate: median tau at most 1 on each PHP render route at default V8 tiering, where tau is the translated render over the native render minus one. Result: NOT MET. On the Mac, the full path (shadow-stack and constant-address accesses left untranslated, one inlined lookup per remaining access) costs tau 1.578 on the first uncached stock front-page render (4 pairs, range 1.122 to 1.751). Translating every access costs 3.43, exempting stack and static addresses 1.34, hoisting invariant lookups 1.28, and the module rewritten with no translation 0.01. Hoisting removed 16 of 1,907,990,706 dynamic accesses, and the stack and static classes are 61.6% of dynamic accesses (`results/execution/translation-tax/`).

On a quiet Ryzen rig, 400 rows, ten pairs per cell, tau for the full path is 1.581 (interval 1.537 to 1.617) on the stock front, 1.287 on Thunder login, 1.088 on Thunder admin, 1.184 on the repeated-render ladder and 1.155 on the flush route, which returns no HTML and is not gated (`results/execution/translation-tau-rig/`). A per-site cache reads 1.817 on the front and a per-function cache 1.709. A stack-only range check reads 1.674, and heap-prefix arenas read 1.516 (8 MiB) and 1.396 (32 MiB). The idealized bound, in which every access is in range and costs one range test, reads 1.111 (1.036 to 1.182) on the front and 1.023 on login, so a perfect hit rate that keeps a per-access range test cannot reach 1 on the stock front. Every arm's normalized HTML equals native.

The optimizing-tier arm reads tau 0.874 (5 pairs, range 0.858 to 2.043) on the Mac and 1.07 to 1.17 across the Thunder ladder. That arm was added after the default result, and Workers expose no setting for the tier, so it is exploratory and gives no pass. The generator of `summary.json` marks it `exploratory` and writes no `pass` field.

Request length does not rescue it. On the Thunder ladder at default tiering tau is 1.188 at 2.4 s native, 1.357 at 7.7 s, 1.197 at 9.6 s and 1.178 at 11.0 s, with login at 1.363, admin at 1.283, the stock front at 1.015 (9 pairs, 1 stalled) and flush at 0.885. The pre-set rule drops pairs over 50 times native as machine stalls. The ladder repeats one route (render 1 runs 851 queries, renders 2 to 7 run 164 or 196), so it is not one long request (`results/execution/translation-tax/duration/`).

**Static check elision.** Of the checked accesses on the stock front (732,848,870, 38.4% of all), sound grouping can reach at most 32.4%, which leaves 67.6% of the checked accesses in place. The built arm `g-bcd` (10.6% of checked accesses) reads 1.569 on the front against 1.524 for the comparison arm `bcd` in the same run, where the cost model predicted 1.39 to 1.41, and the cause is undiagnosed. It lowers the other routes: login 1.142, admin 0.885, ladder 1.010. With no access checked, tau is 0.039, so the checks are the tax (`results/execution/translation-check-elision/`).

Refuted mechanisms: software per-access translation as the PHP paging mechanism at default tiering, and static check elision on this module. The objective stays open. Designs that remove the test remain untried: resident pages made free by faulting, hot data pinned by construction, and late switching with retry on kill. The governor (`scripts/research/elastic-governor.ts`) is built and unit tested as the guard for that branch. The kill line used in this report is the measured one, about 203 MiB on the platform meter (host report), and the documented 128 MB sizes nothing here.

**Compressed pages on the fault path: closed.** Pages of the continuation PHP guest (96 and 115 MiB images at boot, at event 3 and at the end) compress to a median of 3.9, 3.9 and 7.8 times at 64 KiB per non-zero chunk with zstd, and 3.5, 3.5 and 5.5 with the lowest codec. The first two images are 93 to 94% zero chunks, so only 6 to 7 MiB of each holds data. The pages come from a synthetic PHP workload, not Thunder. A fault that decodes a compressed page pays only if the decoder runs faster than about 520 to 850 MiB/s, depending on the store it replaces. Inside one deployed Paid object the synchronous decoders in `node:zlib` read 257 MiB/s for inflate (range 180 to 283) and for zstd (193 to 462), 102 for pure-JavaScript zstd and 42 for pure-JavaScript inflate, on 192 chunks with a ratio of 3.0 to 3.2, seven interleaved rounds timed from the client because the in-isolate clock does not advance during synchronous work. At 257 MiB/s a compressed fault costs 2.3 to 3.1 times the CPU of an uncompressed read from the object's own storage. The mechanism is closed for the fault path. A compressed pool in the isolate remains a trade of memory for CPU, about 60% of an evicted page's memory at a ratio of 3.9 for about 3.9 ms of CPU per MiB faulted, and compression of checkpoint rows and images for storage and async restore is not tested here. A decoder above 520 MiB/s in a Worker would reopen it, and none is measured. The rows are not exported to `results/`.

**Narrow arenas: refuted.** A prediction fitted on the 8 MiB and 32 MiB heap-prefix arms put tau for 4 and 8 arenas on Thunder admin at 0.59 to 0.64. The rig read 1.75 to 2.80 for 4 arenas and 2.84 to 4.30 for 8, with the 32 MiB anchor reproducing its earlier values. The translator emits one range test per arena, and the modules grew from 53 MB to 74 and 102 MB. The rows are not exported to `results/`.

**Dynamic guard count for an epoch design.** An instrumented build of the PHP module counted the guards a design with one residency check per base local, cleared when the base is set again, one check per other pointer expression and one epoch compare after each call would pay per memory access. On Thunder admin after login that is 0.308 (4.40e9 accesses, 0.289 checks and 0.019 calls per access), on a cold stock front render 0.327 and on warm front renders 0.284 and 0.287, against a static count of 0.328 over the module ([guard-count](results/execution/guard-count/README.md)). Every counted render matched the plain render's normalized hash. Two repeats agree on the ratio to four decimals and the counts differ by up to 0.004%, for a cause that is not isolated. The flush route was not counted. A linear projection from an unchecked-access floor of 0.039 (measured locally, not recorded in `results/`) and the full range cover's 0.542 on admin ([translation-tau-rig](results/execution/translation-tau-rig/README.md)) predicted tau of about 0.18 to 0.19 on admin, or 0.35 to 0.49 if the checked bases take the page-table path. The drop criteria were set before the build: a guard rate of 0.7 or more (not met by the count), module growth over 30%, a re-check loop that does not settle, and an epoch arm above 0.40 on admin.

**Per-base epoch translation: refuted at the current shapes.** A translation was built with one residency check per base local and a global epoch re-checked after calls (41 of 41 fixtures pass, a random test of 48,000 comparisons against the untranslated module has 0 failures, and three deliberate breakages are each caught). On the rig, 10 pairs per cell, it measures tau 0.783 on admin (interval 0.747 to 0.828), 1.013 on the stock front, 0.800 on login, 0.806 on flush and 0.853 on the ladder, against 0.834 on admin for the per-access arm with the overlapping interval 0.751 to 0.872 ([epoch-arm](results/execution/epoch-arm/README.md)). That is 0.34 better on the front and 0.24 on login, about 0.05 on admin, and equal on flush and the ladder. The admin line of 0.40 was missed, and the model was wrong: group checks cover only 28% of the checked accesses on admin (14.5 million group checks at 29 accesses each absorb 421 million of 1,523 million, the rest stay per-access), and 65.9% of the group checks take the table helper. Of 271,335 static check sites left per-access, 239,718 do not read a base local (203,706 take a pointer straight from a load and 16,362 from a `local.tee`). The module is 46.7 MB, 12.4% smaller than the per-access arm. The mechanism is closed at these shapes and the objective stays open: tau toward the unchecked floor. A first-access check for pointers that come from loads is closed by construction, not by measurement: such a pointer is used once, so its check is a group of one, which the design drops, and the access still needs its own compare at any dynamic weight. The `local.tee` sites (16,362) are the only ones with a second use, and their ceiling is small. What stays open is a cheaper out-of-arena path: 40.5% of the per-access checks on admin leave the arena, and 65.9% of the group checks take the table helper call. An inline one-entry translation cache ahead of that call is untried, and a build would first pre-register its ceiling against that 40.5%. The fixtures of the epoch study found a defect that is not in this arm alone: hoisted-loop keys can evict each other on the per-access translator, so a later key's fault evicts the frame an earlier key's delta points at and the loop reads the wrong page. The cause is in the hoisted prologue alone. On a pager with a CLOCK hand, a two-key loop on two frames returned 140 where the original returns 77, and a three-key loop on two frames returned 1,470 where the original returns 777. Of 4,000 random cases, 33 of 2,497 with frames at least equal to the keys and every one of 658 with fewer frames were wrong. `scripts/research/elastic-translate.ts` now compares each key's delta with the page table after the lookups and repeats them until they agree, and traps with a distinct message after 8 rounds, so fewer frames than keys refuse instead of returning a wrong value. Every published translation number is unaffected: the translation studies ran every page resident on a host that never evicts (350 of 350 rig rows and 33 of 33 Mac rows record only page-straddle calls), the PHP module has 3 multi-key hoisted loops with at most 3 keys, all off one base within 128 bytes, and hoisted accesses are 16 of 1.9 billion on the stock front. The paged ladder and capacity runs use their own fixtures and do not use the translator. The four arms with hoisting now build to different bytes (671 to 971 bytes larger), and the three without it are byte-identical, so the byte counts recorded in `results/` are those of the translator that was timed.

**The managed plane (G-E2).** The gate asks whether the dense fixture runs in one Durable Object on the Free plan with its pages held in the object's own SQLite (variant V4) or behind a compressed pool (variant V6). The rules were fixed before day 2: dense run under 10 s at p90 with failed attempts counted as over, an unpaged comparison within 2x for a request that fits, and a time model within 20% on every cell. Day 1 (UTC 10 November) had ten completed runs, all in colo IAD, every checksum and every byte exact. Dense wall times were 5,068, 2,666 and 2,612 ms (V4) and 2,495, 3,372 and 2,914 ms (V6). Four attempts failed: three first-attempt `init` calls returned an edge HTML 404 or 500 right after `/ready`, and one `run` call returned after 1,012,567 ms against a 150 s abort. The cause of the last is not found. Day 2 (UTC 11 November): V4 dense 2,543 and 3,638 ms, V6 dense 3,749 and 3,067 ms, all exact. Every completed dense run took at most 5.1 s, and the day 1 failed attempts count as over, so the p90 rule fails. The unpaged run at 768 pages read 126.4 ms against 736.3 ms for V4 with 768 frames (5.8x, one pair, different colos) and 978.3 ms for V4 with 64 frames (7.7x). The time model fitted before day 2 over-predicts chase on V4 by 126.6% (3,587.6 ms predicted, 1,582.9 measured) and on V6 by 22.3%. G-E2 is NOT MET on days 1 and 2 (`results/execution/elastic-ladder-free-days/`).

A day 3 on the Free plan was pre-registered with a time model fitted on both days (the day 3 model, file hash recorded before any day 3 run) and was not run. It was dropped, so the gate stays open. A supplementary day 3 on a Paid account, outside the pre-registration, read: the day 3 model within 20% on 0 of 2 V4 cells and 3 of 6 V6 cells (chase cells ran faster than predicted, V4 skewed and dense V6 repeats 7 and 8 slower), dense V6 walls of 3,601, 3,137 and 5,625 ms with one failed attempt (a client-side `fetch failed` on `verify`), and a 768-page pair of 930.2 ms for V4 against 162.3 ms unpaged (5.7x). Under the Free rule that is dense p90 NOT MET and the model rule NOT MET. It neither closes nor unblocks the gate. The raw rows are not exported. The library work, the census programs and the fault study were not started: they depend on G-E2, and the consumer that motivated them, the Thunder memory work below, was closed. The Thunder end-to-end study did not start under its own rule, because its start condition requires G-tau.

### A Drupal Distribution on Durable Objects

The platform memory line and the growth governor are summarized in [Memory Accounting](docs/studies/memory-accounting.md).

Thunder is a Drupal distribution that runs on a Drupal host built on Cloudflare Durable Objects. Its cold admin and flush routes get killed above the measured line of about 203 MiB on the platform meter. The objective was to make those routes complete with Folio playing a role. It is NOT MET by any deployed fix, and the pursuit was closed on 11 November. The records below are closed mechanisms with their measurements and n, and an open objective. They do not describe a solved problem, and they do not show that the problem cannot be solved. Deploys ran on a Paid account (and on other accounts for earlier probes), each with its own cost ledger and an account inventory compared before and after. A later repeat of the guarded stack arm is incomplete: one deploy, no analysis, and nothing from it is quoted.

**Idle module charge: closed.** On the Paid account an idle instantiated PHP module reads linear memory plus 9.02 MiB on the platform meter, against 1.51 MiB for an empty module. The 7.5 MiB difference does not move when the module loses 30 percent of its function bytes, 60 percent, or its 3.7 MB of data bytes (spread 0.00 across six deploys), and the slope is 1.000 per MiB of touched memory. At most 6 to 10 percent of the 72.6 to 125.3 MiB Thunder idle offset is the idle instance. The platform published meter rows for 10 of 17 deploys, so three variants have one reading each, and code that PHP executes was not measured.

**Retained buffers: closed on the local census.** On local workerd a booted Thunder isolate retains 59 to 71 MiB outside the wasm linear memory after a full collection (compiled-code state 18.5 to 19.4, JS heap 20 to 30, the pack blob 12.4, other buffers 6 to 7, the pack index 1.3). The buffers suspected beforehand (boot image, database image, heap-store buffers) are 0. This is a local result from four boots.

**Boot garbage and the directory cache: closed at n = 2.** One boot allocates about 1 GiB of short-lived strings, 285 MiB in the installed-module mount and 235 MiB in the lazy pack mount, because path creation has no directory cache in the per-row loop. Locally a directory cache cut boot allocation from 998.5 to 776.6 MiB (one run each) and did not lower the heap high-water mark. Deployed, the patch shows no meter effect: peaks of 249 and 250 MiB against 241 and 245 for the control, and idle levels that swing inside one arm.

**The meter tracks live heap, not committed heap: shown at n = 1 per variant.** On a bare Durable Object a 40 MiB live set reads 44.16 MiB. The same set after 1 GiB of string churn reads 58.97 MiB for the first two to three minutes and 42.16 MiB from the fourth minute, while the same churn leaves 106.9 MiB committed against 43.7 used locally. A 150 MiB synchronous burst never showed in the meter. Four of eight deploys have no meter rows, and a spike held across minutes was not measured.

**Stack shrink: unsafe without a check, positive with one.** Rewritten modules with a 4 MiB stack end 28.0 MiB lower in touched memory (from the run output, not recounted for this report). Workers' native recursion depth is 1.01 to 1.16 of Node's default. A finite `array_map` recursion of 2,647 to 2,656 levels returns the right answer with the stack overrun and static data below the stack end changed, in 5 of 5 runs, so the mechanism "the native stack guards 4 MiB" is refuted. A stack-limit check pass (`scripts/research/stack-check.ts`) inserts a check before every stack-pointer lowering (12,977 checks, module size +1.30 percent for the build to ship) and turns the silent cases into clean traps with static data unchanged: about 950 harness runs at the default and 62 MB native stacks, 0 silent and 0 hangs. The nine census routes keep their masked HTML hashes. The price on the quiet rig, 340 interleaved pairs per arm over four routes, is a median guarded over unguarded of 1.000 to 1.013, with an interval top of 1.021 (the pre-run prediction of 1.5 to 9 percent missed low). The shipping build was made after the first build cut recursion depth by a median 10 percent, so that build is exploratory. A guard trap loses the request. Writes through bad pointers into static data are not covered, and no live Workers run of the guard was made.

**Paged PHP: exact, with a measured price.** A paged module with a real eviction store ran 47 Mac cells exactly at resident caps down to 33 percent of the touched size. With SQLite page rows and a pure dirty bit at a 50 percent cap, Thunder cold admin reads tau 1.958 (interval 1.930 to 1.977) and flush 1.162, exact on all 720 rig samples. Sizing the cap to the meter offset, only Thunder flush ever evicts at the high offset (63 pages, 3.9 MiB). Flush at 94.86 percent of touched pages reads tau 0.875 (0.869 to 0.888) against 0.865 for an all-resident paged control, with 355 page-row write-backs a request, and admin reads 1.313 against a control of 1.313. The store was in-memory `node:sqlite`, so the Durable Object storage cost and the row bill are not measured, and every platform time here is inferred from local tau. The earlier gap model, which needed 16.8 MiB of spill for flush, used the wrong basis. Nothing paged was deployed.

**Guarded stack arm on the platform: neither shown nor refuted.** With one deploy per arm the savings against the control were 17.9 MiB (4 MiB stack) and 33.3 MiB (4 MiB plus 256 import pages) for cold admin, against 27.7 predicted. Spread between arms exceeded the effect, and all three arms were killed above the line, with meter peaks of 222 to 248 MiB. A repeat with two or three deploys per arm counted reset markers on cold admin of 2 of 2 (control), 1 of 3 (guarded 4 MiB) and 0 of 3 (guarded 4 MiB with 256 pages), and on flush 2 of 2, 0 of 3 and 0 of 3. Every arm crossed 203 MiB on the meter, the guard never fired, and the intervals overlap in every row. In a later pair of deploys the guarded arm with the directory cache had one drive with no exceeded-memory minute and one that could not be classified because a meter row was missing (control 0 of 2). One of two is an observation and does not establish an effect.

**Open.** The meter peaks above the line fall inside requests, as live allocation, which is where a paged heap or a smaller linear window could act. The stack-limit pass, the paged runtime and the governor exist and are tested locally. Whether the guarded shrink lowers the kill rate on the platform needs more deploys than were run, and no deployed fix completes the failing routes.

### Storage Resets and the Growth Governor

The study summary is [Storage Resets](docs/studies/storage-resets.md).

This section records checks of the Durable Object storage reset ("Internal error in Durable Object storage ... caused object to be reset") on a Drupal site running on Durable Objects, and a guard for linear-memory growth. None of them identifies the cause of every reset. Several close a mechanism, and one adds a tested guard.

**Where the resets fall.** In the tails of five drives of the site and one fresh fixture, 464 requests used more than 300 ms of CPU. When an alarm handler overlapped the request, 1 of 319 ended in "Internal error in Durable Object storage ... caused object to be reset"; when none did, 25 of 145 did. A second sample of 430 requests from a later drive split 1 of 361 against 3 of 69. Among heavy requests that never waited on I/O for a full second, 22 of 220 reset, and none of 56 that did. The page matters less than the shape: status 14 of 93, modules 6 of 48, performance 3 of 65, content 0 of 33, flat across CPU bins. These are tail counts from drives that were not designed as experiments, so they locate the failures without isolating a cause.

**Bare Durable Object arms.** The platform's SQLite actor takes a synchronous alarm-manager call before any commit that moves the alarm earlier, and a failure there breaks the output gate for every write in that commit, so an alarm set `+1 ms` on every render was the leading suspect. Eight runs on a small SQLite object, with the render's write shape (2,000 small rows and a 30,000-row read) and 4 s to 6 s of synchronous CPU, reproduced a reset only when `setAlarm(+1 ms)` preceded an awaited fetch: 5 of 142 requests against 0 of 166 across the other alarm-bearing arms (hypergeometric p about 0.02, a rate of 3.5%). A 4.5 MB single commit (0 of 120), the same commit split with `sync()` every ten blobs (0 of 60) and an awaited fetch in the middle (0 of 60) did not reset ([alarm-discipline](experiments/alarm-discipline/README.md)).

**Deployed A/B: committing first did not help.** The treatment commits the event with `storage.sync()` before an alarm moves earlier, so the move travels in a commit of its own. On one deployed site on a paid account, 50 blocks alternated the treatment with the old path by request header, 150 requests per arm, each block clearing the caches and then visiting four admin pages. Storage resets read 1 of 150 for the old path and 11 of 150 for the treatment (Fisher exact p = 0.005). Memory resets read 9 and 6 (p = 0.6). The old path made 72 earlier alarm moves with no reset on any of them; ten of the treatment's 11 resets came on requests that made an isolated move, 10 of 66. So an earlier alarm move did not reset this object, and committing first made resets more frequent. The mechanism "commit the event first, then move the alarm" is closed as a fix. The family of designs in which request paths never move the alarm earlier was not an arm, and the old path reset 1 of 150, which is too few for a removal to show. The site ran a frozen copy of the application without the request-only PHP reuse of the earlier drives, so its baseline rate differs from theirs. The cause of the resets remains unidentified; the awaited durability of a large write batch, which an earlier diagnostic (a `sync()` that reached its call and never returned on failing invocations) points at, is the open lead.

**Growth governor.** `@gmitch215/folio/memory` caps `WebAssembly.Memory.grow`. The cap has to sit on `grow`, because the Emscripten glue tries the current size times 1.2, 1.1 and 1.05, floored at the request, and a cap on the requested size let a 107,548,672-byte request take linear memory to 115.25 MiB under a 104 MiB cap. On a PHP 8.5 module built with Emscripten, with a 100 MiB cap, a 64 MiB string request had all three glue attempts refused (each twice in one run, six refusals), PHP printed `[error] Out of memory`, `_run` threw `ExitStatus` with status 1 and PHP's own `catch` never ran, memory stayed at its 96 MiB boot size, and shutdown, startup and `1+1` still worked. At a 104 MiB cap the request fit after the first two attempts were refused and completed at 107,610,112 bytes; at 160 MiB it completed with a matching sha256. Every run repeated byte for byte ([growth-governor](experiments/growth-governor/README.md)). The governor guards linear memory only, so it turns a platform memory reset into a failed request and does not bound the JS-side charge. What the cap value should be for a given build is unmeasured: the request-reuse arm of one earlier build held 113.9 MiB after the full workload, which a 112 MiB cap would refuse.

**Retirement and alarm shape.** On a bare SQLite object, chains of 24 events (0.25 s of counted CPU each, 0.5 s apart, 20 chains per arm) showed the platform retiring an isolate near event 20 to 23, silently when nothing was pending. With an alarm due within about a second at that boundary, every retirement was the exact storage reset: `start-near-awaited` 9 of 20 chains, `end-near-unawaited` 6 of 20, `end-near-unawaited-no-gap` 11 of 20, and a reset on every chain that retired. With no alarm, an alarm 60 s out (`end-far-unawaited`), `sync()` followed by the near alarm at the end of the event (`end-sync-then-near`), or a start-of-event move to 5 s (`start-5s-awaited`), no chain reset in 20. A `sync()` at the end of the start shape did not avoid it (9 of 20), and a burn-only event with the same alarm move reset as often (10 of 20), so unsynced writes are not required. On first events of fresh objects an alarm 1 ms, 10 ms, 100 ms and 1 s ahead reset 14, 13, 14 and 16 of 20, and 5 s and 60 s ahead reset 0 of 20. The count of chains that retire within 24 events differs from run to run, so the per-chain rate is not a constant. All of this is on bare objects, n = 20 per arm, with nominal CPU, and shows no mechanism ([alarm-retirement](experiments/alarm-retirement/README.md)). A control of 10 idle objects waking every 3 min for four hours completed 800 of 800 light alarm runs with no failure (upper bound 0.48% at 95%, [idle-floor](experiments/idle-floor/README.md)).

**Deployed: a 5 s alarm floor.** The site now moves its alarm at least 5 s ahead on every request path, against the old move 1 ms ahead. Three deployed runs sent 300 requests per arm, in blocks that clear the caches and then visit the performance, status, modules and content pages:

- With the floor, 0, 1 and 4 of 300 requests were retried after a storage reset, and 47, 34 and 33 of 300 without it.
- The first two runs alternated the arms on one site by request header. The third ran two sites with separate objects in one window, where the one-sided Fisher test gives p = 2.6e-7 by request and 6.6e-4 by block.
- Pooled, the floor reads 5 of 900 (0.56%, Wilson 95% interval 0.24% to 1.29%), against 114 of 900 without it (12.7%, 10.7% to 15.0%). It removes about 90 to 100 percent of reset requests and does not reach zero.
- An earlier run with a 2 s floor read 7 of 300.

On these numbers the floor passes as the fix for request-path storage resets, and it is the site's default. The third run's own pre-set gate, at most 2 of 300, was not met: it read 4, and three of the four fell in the first 8 of 50 blocks after a fresh install. Without the floor, the resets follow the cache clear and the rebuild after it. Whether a longer floor removes the remainder is untested. At these rates, 300 requests per arm cannot tell a 5 s floor from a 15 s one. The per-request rows are not exported to `results/`.

The remainder is not the alarm that the request itself arms coming due near the request's end. One of the two header-alternated runs recorded, in each response, whether the request moved the alarm and by how far. With the floor, that run read 1 of 300. Of its 85 requests that moved the alarm, none reset. Of the 28 movers that ran 4 s or longer and did not reset, 26 had the alarm come due inside the request, taking the move at the request's start, which is a lower bound on the margin. The one reset was a request that made no move. Without the floor in the same run, 24 of 190 movers (12.6%) and 10 of 110 non-movers (9.1%) reset, which the run cannot separate (Fisher two-sided p = 0.45). So the excess without the floor is not confined to requests that arm the alarm either. A non-mover can still run while an alarm set by an earlier request or a firing comes due, and the header does not record that.

CPU use is the candidate that remains. On the deployed site's delay arms, a recount of the tail records of two header-alternated runs, split by the object CPU of each request, reads 9 of 426 requests at 4 s of CPU or more resetting, against 2 of 1,072 below 4 s. Bare Durable Objects were run to isolate it, with 8 resets of 15 at the heaviest setting and none for idle requests:

- An idle request of 2, 4 or 8 s of wall time, with the alarm armed at its start 1, 5, 10 or 15 s ahead, did not reset in 120 fresh objects, and none of 45 warm chains of 24 events (1,080 events) reset or retired. The alarm came due inside the request in the cells where it was set 1 s ahead, and the request still returned. An idle request cannot reproduce the reset. The rows are in the [idle-requests study](results/continuation/idle-requests/README.md).
- A request that burns CPU in slices with a timer between them reset at its first storage write after the loop (`Durable Object reset because its code was updated`), with no alarm armed as well as with one. With 0, 0.25, 0.5, 1, 2 and 4 s of nominal CPU, 10 fresh objects per cell and no alarm, the resets were 0, 0, 0, 2, 0 and 5 of 10. With a 15 s alarm armed, 3 of 5 reset at the heaviest setting and none below it. A nominal slice cost about 60 ms of measured CPU, so the heaviest setting is about 1 s of object CPU. The pre-set prediction (a knee between 0.5 and 2 s of nominal CPU) was refuted as stated: 2 s gave 0 of 15.
- Read after the fact, the heaviest setting splits on measured CPU: all 8 requests at 1,038 ms or more reset and the 7 below 1,000 ms did not. One reset at 1 s nominal had measured CPU of 128 ms and does not fit, and the two groups overlap in measured CPU, so no clean threshold shows.
- Five chains of six requests at 1 s nominal CPU reset 5 times in 30 events, once per chain, each followed by a new isolate.
- The storage-yield arm and the alarm-cadence arm did not run: the clock did not advance over storage awaits, so the smoke check failed. Whether the timer yield, and not the CPU, is what resets a bare object is open.

The bare-object rate for a heavy request (about 1 of 2) is far above the site's per-long-event rate (about 2 percent), so CPU is necessary and not sufficient. The rows are in the [cpu-bare-objects study](results/continuation/cpu-bare-objects/README.md).

**What a reset commits.** A bare Durable Object event wrote a marker row `m` and a row `y`, awaited 50 ms, then wrote a row `x` and, in a separate transaction, a row `z`, and a reset killed the event. A fresh stub read the rows back, and a second read 3 s later agreed in every trial. With n = 10 per cell:

| Kind and variant                                | Rows kept           | Reading                        |
| ----------------------------------------------- | ------------------- | ------------------------------ |
| Memory reset, memory held before the yield      | `m`, `y` (10 of 10) | `x` and `z` lost               |
| Memory reset, memory held after the last write  | all four (10 of 10) | nothing lost                   |
| CPU kill, burn between the writes and the yield | none (10 of 10)     | `m` and `y` lost with the rest |
| CPU kill, burn after the last write             | `m`, `y` (10 of 10) | `x` and `z` lost               |

Read after the fact, each kind kept what was written before the last yield and lost what came after it, except the memory reset after the last write, which lost nothing, and a CPU kill with no yield since the writes, which lost all of them. The pre-set prediction that a CPU kill after all writes keeps nothing was refuted: the two rows written before the yield survived. Storage resets, pooled over the runs that produced the `Internal error in Durable Object storage` text, kept all rows in 23 events, none in 1 and a partial set in 0, against 105, 14 and 0 of 119 in the earlier read-back. The handler shape of this test, with a yield before the second write, produced 0 of 20 such resets: 18 of 20 chains stopped at the first storage write after the yield with `Durable Object reset because its code was updated`, with `m` and `y` kept in all 18, and a supplementary arm without the yield gave the storage resets (20 of 20 chains, all four rows in 19 and none in 1). The first request after a reset took about 170 to 265 ms of client wall time, against about 40 to 60 ms for the next one on the same object, with at most 1 ms of CPU for either (the storage-reset CPU rests on 3 samples). No unreachable window was seen: 82 of 82 first reads succeeded at the first attempt. For a design that writes a marker before an effect, a marker followed by an awaited yield survived every reset kind here, and a marker followed directly by the effect can be lost with the effect repeated. The rows are in the [reset-commit study](results/continuation/reset-commit/README.md).

The flush was tested in the [sync-commit study](results/continuation/sync-commit/README.md). An event wrote a marker and a second row with `sql.exec` and then burned past the CPU limit with no later write. With no flush, both rows were lost in 10 of 10 objects. With `await storage.sync()` before the burn, both rows were kept in 10 of 10 (Wilson 95% lower bound 72.2%), and the same held with a 50 ms yield after the flush, so the flush commits and the yield is not needed. A read 3 s later agreed in every trial. This covers a CPU kill after plain writes only. A claim inside `transactionSync`, and a memory or storage reset after a flush, are not measured.

Closed here: alarm isolation by `sync()` as a fix on the deployed site, the earlier alarm move by itself as the cause of admin-page resets (a move 5 s ahead did not reset on bare objects), and the request's own alarm coming due near its end as the cause of the resets that remain under the floor. Fixed: request-path resets, by the 5 s alarm floor, to about 0.6 percent. Open: the cause of the remaining resets and of the generic storage reset, whether a longer floor reaches zero, whether the retirement result holds on the deployed site, the host charge per build that sets a governor cap, and whether request-only reuse changes the reset rate at the same drive.

### Reusing a Dropped Memory

The study summary is [Memory Accounting](docs/studies/memory-accounting.md). The figures in this section come from the Drupflare and gmux technical reports, which measured it on deployed Durable Objects, and their raw records are not in this repository. `MemoryPool` and `importMemory` in `@gmitch215/folio/memory` are the mechanism both consumers arrived at, generalized from their two implementations.

**The problem.** A dropped `WebAssembly.Memory` stays alive until V8 runs a full collection, and nothing an object does forces one. The next boot used to allocate a second heap beside it and reset the object for memory. On a deployed farmOS (paid account, 29 September), every reset after a drop, the post-claim login and `/admin/content` after a recycle among them, found the old 93 to 113 MB heap still alive. The first fix allocated a 48 MiB pressure buffer to provoke a collection and read success off a weak reference to the small wrapper object around the memory. The wrapper dies in a scavenge while the heap needs a full collection, so it reported the heap freed with the heap resident, and 3 of 4 boots after a drop still found it alive. A weak reference has to sit on the memory itself when the question is memory.

**The Drupflare mechanism.** The tuned PHP binary imports its memory (`withImportedMemory`, a post-link change that moves the memory section to an `env.memory` import and leaves everything else in place). A boot after a drop zeroes the dropped memory, which the module assumes, and instantiates into it. One `WeakRef` holds the spare, one slot per isolate. An isolate never holds two heaps for a drop. Interleaved speed against the defined-memory binary read 0.984 and 0.995 (A/A 0.998). Two consequences follow. The memory keeps the largest size any interpreter reached, since a drop cannot shrink it, so the recycle threshold sets the permanent linear size and the recycle guard counts growth since the boot and not absolute size, which would otherwise recycle on every invocation. And a second interpreter booted beside a live one is fatal once the resident one is past roughly 100 MiB, which is what the reuse keeps the shipping path out of. A probe on deployed objects (16 October) booted a second memory beside a resident one, with 19 MiB of blobs and the second memory started at 64 MiB and grown to 78.

|          resident | total at the end | trials | result                                                 |
| ----------------: | ---------------: | -----: | ------------------------------------------------------ |
|            76 MiB |          173 MiB |      4 | survived all 4                                         |
|           101 MiB |          198 MiB |      4 | all 4 reset within the 8 s hold                        |
|           121 MiB |          218 MiB |      4 | all 4 reset at the grow                                |
| 121 MiB, no blobs |          199 MiB |      4 | all 4 reset (3 in the hold, 1 on the first allocation) |

The same probe held memories in 8 MiB steps on fresh objects. Wasm memory survived at 96, 128, 160 and 192 MiB on 6 of 6 objects, and all 6 reset on the step past 200 MiB (the 224 and 256 MiB targets). Memory nobody wrote to reset at the same place (192 MiB survived 4 of 4; 224, 256 and 320 MiB reset 4 of 4), and so did byte buffers (192 survived 4 of 4; 208, 224 and 240 reset 4 of 4). The platform charges a memory at its full size, touched or not: on deployed farmOS an untouched 80 MiB memory added 84 MB to the platform reading, which is why the host picks the start size of an imported memory deliberately. Starting the interpreter at 64 MiB cost 13 to 17 MB less per fresh isolate at the same boot CPU, and the farmOS lane went from 10 of 13 with dozens of resets to 13 of 13 with none.

**The gmux mechanism.** An evicted object's next instance lands in the same isolate every time, and a 2,400-page boot there was reset 12 of 12 times, whether the machine was aborted 0, 5 or 30 s earlier or idle-evicted 75 s earlier. gmux keeps a module-scope map from object id to a `WeakRef` on each machine's memory, and a `Machine` takes the kept memory when it is no larger than the machine's start size, zeroing it unless it is resuming a snapshot. Every restore qualifies, since a snapshot is full size, and no boot does, because the kernel treats everything past its start size as RAM. A 1,600-page (100 MiB) machine checkpointed, aborted and restored exact 6 of 6 with the pool and 0 of 6 without, where the restored machine was reset once it ran (Free plan).

**What the library takes from each.** Drupflare keeps one spare slot, set when it drops an interpreter and taken at the next boot. gmux keeps a map by object id, set while a machine runs and taken at the restore. `MemoryPool` covers both with one structure: `keep(key, memory)` stores a weak reference, `claim(key, descriptor)` returns a kept memory that fits or a new one, and a fixed key is a single slot. A kept memory fits when the collector has not taken it, its shared flag and maximum match the descriptor, and it is no larger than the initial size unless `acceptLarger` allows that (the default, as in Drupflare; `false` is gmux's rule). A smaller kept memory grows to the initial size, and `zero` defaults to true with `false` for a restore that writes every byte. `claim.grown()` counts growth since the claim, which is the guard Drupflare needed. `importMemory(bytes)` is Drupflare's `withImportedMemory` made portable: it parses sections, appends the memory to the import section or creates one before the function section, copies the limits unchanged, and accepts shared memories. The unit gate covers claim and keep, zeroing, growth to the initial size, the larger and smaller kept memory, a maximum or shared mismatch, a memory the collector took, residency, growth since the claim, a checkpoint restored into a predecessor's memory, and a module instantiated twice into one allocation with its data segment rewritten.

**Limits.** Reuse avoids two allocations at once and does not compress either. A pool reaches only the isolate it lives in, so a new isolate pays the ordinary allocation. The reference is weak, so a memory the collector already took is gone and the claim allocates. A kept memory must not run after it is kept, because the successor owns its bytes. The module has to import its memory, so a build that defines one needs the `importMemory` step.

### Durable Task Lanes

A reset at the observed rate costs time and not correctness if the work survives it. `TaskTable` keeps named tasks in a Durable Object's SQLite with a lease per claim. `LanePool` hands the tasks to lane objects, and a lane that resets leaves an expired lease that the next claim takes again. A result is written once, by the first completion to match a task that is not final, so a replayed task keeps its first result. A task that reaches its attempt limit ends as failed with an error and is never dropped. The pool awaits a flush after a submit, after a claim before the lane sees the task, and after a completion before it answers, because a reset keeps what was written before the last awaited yield ([What a Reset Commits](#storage-resets-and-the-growth-governor)).

Tests cover a randomised model of the table over 60 seeds, a crash double that drops every write since the last flush, and a local workerd run with an injected lane reset replayed once. Local workerd puts the four lane objects in one isolate, so these show exactness and replay only. The pool's speed is calculated and has no completed measurement. A fit to the five valid pairs of a deployed four-lane run, whose units cost about 54 ms, gives a fixed overhead of about 430 ms for 16 tasks at four lanes (406 to 461 ms over the range of the request hop). That projects serial over pool at about 1.25 for 54 ms units, 1.7 for 100 ms, 2.3 for 190 ms and 2.5 for 234 ms, with a break-even near 50 ms. The model assumes the overhead does not grow with the unit cost, and the five pairs it is fitted to ranged from 1.08 to 1.86 ([model](experiments/lane-pool/model.ts)). The pool has not run with `storage.sync()` in the path of a deployed reset. `storage.sync()` itself kept earlier writes across a CPU kill in 10 of 10 bare objects, which is the case the pool's claim flush relies on ([lane-pool](experiments/lane-pool/README.md)).

---

## Continuation Across Invocations

Each Durable Object alarm event gets its own CPU budget, and the platform ends an event that runs past it. A Wasm guest that needs more CPU than one event allows must stop at a clean point, keep its state, and resume in a later event. The `continuation` subpath does this for any Wasm guest that meets the model below. PHP is the first guest measured with it. The usage guide is [Continuation](docs/modules/continuation.md) and the study summary is [Continuation Across Events](docs/studies/continuation-across-events.md).

This section separates two kinds of stop. A planned stop is a return the guest makes at a point it chose, and the host checkpoints it and resumes it. An unplanned loss is a reset the platform causes. Claims C1 to C9 cover planned stops. Boundaries B1 to B9 cover what no design removes. The design limits the cost of an unplanned loss to the work since the last commit.

A guest whose logical memory is larger than its `WebAssembly.Memory`, such as a translated interpreter paged through derived blocks (see [Derived Memory](#derived-memory)), uses `runPagedSlice`, which commits the logical pages that changed and restores the heap lazily from the checkpoint store. The claims below are about the whole-memory checkpoint and do not cover that path.

### Platform Facts

The platform raises a CPU warning when an event's budget nears its end. The warning is a u32 word in the guest's memory, and the guest exports its address as the i32 global `__instance_signal`. A guest that polls the word can return before the budget ends.

The signal study ran 30 events on deployed objects. Twenty returned, and the signal had fired in each of the 20. Ten reset before returning, and all ten were the first event of their object ([signal](results/continuation/signal/README.md)). The probe left a write pending while the guest ran, and the study attributes those first-event resets to that write, held across a long synchronous stretch.

The durable chain study ran 30 burn events, and none reset before returning. All 30 stopped on the signal, and the events that returned ended between 29.998 s and 32.476 s of CPU ([durable-chain](results/continuation/durable-chain/README.md)). The durable worker awaited its bookkeeping writes before it ran the guest, so no write was pending during the run, and it wrote the checkpoint after the guest stopped. The signal probe inserted a slice row and ran its synchronous burn without awaiting that write. That difference is a candidate explanation for the 10 resets, not a tested one. It compares two studies with different guests and different arms. It is not a controlled arm.

A suspended JSPI stack does not survive an isolate change. In the JSPI study, four chains each changed isolate, and none of them finished ([jspi-chain](results/continuation/jspi-chain/README.md)).

The isolate-life study ran five objects in each of four arms under a continuous CPU chain. The arms used slices of 0.1 s, 1 s and 5 s, and 1 s slices with a 10 s pause after 3 s of isolate CPU. Each arm recorded five isolate changes. The summary does not give the CPU at each move, so this report does not estimate a move rate ([isolate-life](results/continuation/isolate-life/README.md)).

### Model

A job is a deterministic Wasm guest with imports. Its execution is cut by safe points, where the guest polls the signal word or calls an import. A quiescent point is a safe point where the guest's state lives entirely in linear memory, the mutable globals and a small host state record.

The platform delivers events to one actor, and each event has a CPU budget `B`. The signal arrives `L` before the budget ends, where `L` is the lead. `P` is the largest CPU between two polls, `c_y` the CPU to stop and end an event, `c_r` the CPU to start and resume, `C_k` the CPU of one checkpoint, and `G_q` the largest CPU between quiescent points. The published studies do not measure `L`, so each claim that depends on it is conditional.

### Claims

**C1 (planned continuation is exact).** If a guest stops only at a safe point and resumes in a later event of the same isolate, with its memory, globals and table untouched, its run matches an uninterrupted run apart from the timing of import results.

_Proof._ Nothing runs between the stop and the resume, and the guest is deterministic, so every instruction sees the state it would have seen. A suspended JSPI stack keeps its frames in the engine. A parked interpreter keeps every live value in linear memory. The local exactness run covers 200 events, and its value and memory SHA-256 match the reference ([checkpoint-cost](results/continuation/checkpoint-cost/README.md)).

**C2 (no CPU termination).** If `P + c_y < L`, no event exceeds `B`.

_Proof._ The signal arrives at consumption `B - L`. The next poll comes within `P`, and stopping costs `c_y`, so the event ends by `B - L + P + c_y`, which is below `B`. A new event starts a new count, because the platform tops up the budget and does not add to it. `runSlice` clears the signal word at the start of each slice. The condition is part of the claim. The studies do not measure `L`, and 10 of 30 signal-study events reset before returning, so C2 states a condition the design depends on and not a measured guarantee.

**C3 (unbounded total CPU).** By induction on C2, each event ends below `B` and hands the job to the next event. A job of total CPU `J` therefore completes in `N` events:

```math
N = \left\lceil \frac{J}{B - L - c_y} \right\rceil
```

**C4 (native speed).** The guest runs ordinary compiled code. The added cost is the polls plus the handoff at each event:

```math
T = T_{\text{native}}(1 + \pi) + N(c_y + c_r)
```

Here `π` is the share of guest time spent in polls. In the PHP build each poll site reads the signal word, decrements a tick countdown, and branches once on the two together, so a poll is two loads, one store and one branch. For a generic C guest, `π` is one load and branch per loop back edge that is not proved short. Imports poll for free, because the host reads the word when the guest calls one. The measured poll cost is in the PHP section below.

**C5 (durable checkpoint is exact).** At a quiescent point the host writes the changed pages, the mutable globals and the host state record as one manifest, committed in one storage transaction. Every restore returns the bytes of the last committed checkpoint, or it is refused.

_Proof._ The manifest holds a hash for each page. `loadCheckpoint` checks every page against its hash before it writes any page into memory, and a failed check throws `CheckpointError` with code `hash`. The commit writes the group rows, then the manifest, then prunes old rows, all inside one synchronous span. A partial write therefore leaves the previous manifest whole.

**C6 (checkpoint cost scales with change).** Linear memory has no write barrier, so the host hashes every page against the last checkpoint and writes only the pages whose hash changed. With `M` bytes of memory, hash rate `H`, `D` changed bytes and write rate `W`:

```math
C_k = \frac{M}{H} + \frac{D}{W} + c_0
```

The hash pass costs `O(M)`, which is the price of having no page protection. The writes cost `O(D)`. Rows are the running cost of a checkpoint, so the default groups 16 pages in one row, 1 MiB.

The measured costs are as follows. On a local Node 26 runtime, a Wasm page hash ran at 3.83 to 3.95 GiB/s on 32, 64 and 128 MiB, and SHA-256 at 2.25 to 2.31 GiB/s ([checkpoint-cost](results/continuation/checkpoint-cost/README.md)). On a deployed object, a checkpoint took 7.3 ms with no change, 23.7 ms with 4 MiB changed and 78 ms with 16 MiB changed ([durable-chain](results/continuation/durable-chain/README.md)). The module's own `hashPages` is pure JavaScript, so it runs wherever the module does. In paired Node 26 runs on one machine, which is not named, `hashPages` had a median of 1.26 GiB/s on 32 MiB and 1.01 GiB/s on 128 MiB, which puts the hash pass at about 0.13 s at 128 MiB. Each run also times SHA-256 on the same buffer. The 128 MiB runs split: three ran at 1.01 to 1.32 GiB/s and two near 0.25 GiB/s, and the cause is not measured. Each run's values are in [checkpoint-cost](results/continuation/checkpoint-cost/raw-hashpages.jsonl), and the medians are in [its summary](results/continuation/checkpoint-cost/summary.json). `scripts/probe/hashpages-bench.ts` measures again, and a rerun gives new samples, not the recorded ones.

**C7 (checkpoint interval).** With unplanned losses at a mean of `M_f` CPU-seconds apart, Young's first-order interval is `tau* = sqrt(2 C_k M_f)`, and the overhead is about `sqrt(2 C_k / M_f)`. The formula sets how often a checkpoint should run inside an event. Under C9 the default commits at every budget stop, so the formula serves as a check on that default and not as a schedule. The deferred chain study bounds `M_f` from below at 261 s, and no study estimates it.

**C8 (safe replay).** Effects fall into three classes. Pure compute replays for free. A write to the object's own SQLite happens exactly once when the guest logs each import result in the same synchronous span as the write it reports, because the output gate holds outbound messages until both are durable. An external effect happens at least once, and an idempotency key derived from the job, the checkpoint epoch and the sequence makes it safe when the far side honours the key. The module does not log imports, so a guest that performs effects keeps its own log. No study in this section measures C8.

**C9 (boundary commits).** Suppose isolate moves land only between events, and every event that stops on its budget commits a checkpoint before it returns. Then a move loses no work.

_Proof._ After a move the host restores the last committed manifest, which is exact by C5. The commit covers every guest step the event ran. Between the commit and the boundary only the re-arm runs, and it is not guest state. So the restored state equals the state at the boundary.

The boundary-commit study tested this on three deployed objects running 120,000 steps, and on one local object running 30,000 steps. The local run had a simulated signal at step 5,000 and a cut in the commit of event 6. In the deployed arm the three moves each followed a commit and lost 0 steps. Final value and memory SHA-256 matched the reference in 3 of 3 deployed objects and in 1 of 1 local object. The driver stored those two match results as booleans, not as values, so the study records whether each object matched and not the values it matched on. No move in the study followed a signal stop, so C9 is not tested at that boundary ([boundary-commit](results/continuation/boundary-commit/README.md)).

The deferred protocol checkpoints only on the isolate that holds the state, and it stops each event on the signal. It lost work at its moves. In the deferred chain study, seven moves followed a signal-ended event, and each lost the whole slice since the last commit, between 33,831 and 36,456 steps. One of the seven is the `f2` move. It follows slice 1, which ran to the signal, and it is not a move after a forced abort. The forced aborts in that arm follow slices 2 and 4, and the post-signal write did not land at either one. Two of the seven are the `f4` moves. That arm checkpointed every 500 steps up to 4,000 steps and then stopped on the signal, so those moves lost the steps past 4,000. The study records this as the design as run, not a fix. The third `f4` object was reset by a deploy with 0 steps lost. That reset is not a placement move ([deferred-chain](results/continuation/deferred-chain/README.md)).

**Cost under C9.** Each event pays one commit and one handoff. A move after a signal stop loses the signal-first event's CPU. The overhead per event is

```math
\frac{C_k + h}{E} + \frac{S / M_f}{N}
```

Here `C_k` is the CPU of one commit, `h` the handoff between events, `E` the CPU of one event, `S` the CPU of the signal-first event, and `N` the number of events between signal stops, so each loss is spread over `N` events. The deferred-only protocol has `N = 1`, because every event ends on the signal. The inputs are these. `C_k` is 0.078 s, the 16 MiB checkpoint median ([durable-chain](results/continuation/durable-chain/summary.json)). `h` is 51 to 71 ms. `E` and `S` are both the signal-first event CPU, 32.475 CPU-s median over 27 events ([deferred-chain](results/continuation/deferred-chain/summary.json)). `M_f` is at least 261.2 s, the lower bound on mean CPU between moves ([deferred-chain](results/continuation/deferred-chain/summary.json)). The handoff range comes from an earlier measurement text, and no results study holds it. The budget rule in Event Budget (0.7 after a signal stop, then +2% per commit) gives `N = ln(1/0.7) / ln(1.02) = 18.01` for a full cycle. The text's range of 13 to 18 events is shown as well.

Under these inputs C9 costs 1.088 to 1.149% per event at `N = 18.01`, and 1.354 to 1.415% at `N = 13`. The deferred-only protocol costs 12.83 to 12.89% per event. The commit term is 0.397 to 0.459%, the loss term is 12.43% for deferred-only, and 0.69% and 0.96% for the two AIMD cycle lengths. Because `M_f` is a lower bound, every loss term here is an upper bound. The values come from the `eventCost` fields of [checkpoint-cost](results/continuation/checkpoint-cost/summary.json).

### Event Budget

`runSlice` gives each event a step budget `b`, which starts at 2,000 steps. Before the first signal stop, each committed budget stop doubles `b`. After a signal stop in which the guest ran `s` steps, `b` becomes the larger of the starting budget and `0.7 s`. After each later committed budget stop, `b` grows by 2%.

Each commit saves the budget and the step count in a state envelope, `{budget, measured, steps, host}`, so a restore after a move brings the budget back. A signal stop writes nothing. If the object moves before the next commit, its new budget is lost, and the next signal re-measures it at the cost of one event.

### PHP Park

**Theorem P (an interrupt park is exact).** The setup is a PHP build with the interrupt-park patch. The patch places a poll at the interrupt check of the interpreter loop. A park saves the current execute data and opline, then jumps back to the host. A resume re-enters the interpreter with the saved execute data at the saved opline.

_Lemma 1 (local completeness)._ The execute data, the opline and the heap form a complete continuation of the running activation. The Zend VM keeps its frames on the heap, so a jump out of the interpreter loop keeps every live value in linear memory.

_Lemma 2 (one activation)._ Every frame on the chain is user code, the walk reaches the host entry frame, and exactly one frame carries the flag the VM sets on a frame entered from C (`ZEND_CALL_TOP`): the outermost, the root the host entered. A poll that fails this test is refused, and the next admissible poll is tried.

_Lemma 3 (host frames)._ The resume replaces the host entry frames with the same epilogue that the trapped-call resume already uses.

_Proof._ By Lemma 2, the C frames between the poll and the host entry belong to one interpreter activation; by Lemma 1 they hold no live state; Lemma 3 reproduces the host frames. The resumed interpreter therefore runs the same instruction sequence as a run that never parked, by determinism. A parked state is a quiescent point, so C5 covers its checkpoint.

A refused stretch delays the park until the next admissible poll. The interpreter retries at every poll, not at a fixed period. A fixed period aliases with a loop whose iteration holds a number of polls that divides the period, so such a loop never reaches an admissible poll at the retry. The cost is one walk of the call chain per poll inside a refused stretch.

The PHP park study ran a workload with two refused regions, an `array_map` with a closure and a generator loop, under a local event protocol. An uninterrupted run is the reference. Each arm stopped on its budget or on the signal, committed, and restored from its store.

- The in-memory arm: 49 events, 46 budget parks, 2 signal parks, 4 restores, no cut, and the stack check passed in every event. The arm counted 77,860,147 refusals ([php-park](results/continuation/php-park/README.md)).
- The local Durable Object arm: 50 events, 47 budget parks, 2 signal parks, 4 restores, one cut, and the stack check passed in every event. The arm counted 71,195,287 refusals ([php-park](results/continuation/php-park/README.md)).

In the generator loop, the first admissible poll is the consumer's `foreach` iteration, inside the loop. The park landed there at event 42 in both arms, as the theorem predicts. Each of those parks was a budget stop after 26 refusals ([php-park](results/continuation/php-park/README.md)). Both arms' output has the same SHA-256 as the reference's ([php-park](results/continuation/php-park/README.md)).

**Poll cost.** The poll's cost is the paired ratio of the park build to a build whose poll does nothing, with the rest of the patch unchanged. The workloads ran on a Linux x86-64 machine in 11 rotated rounds, with 22 samples per workload. The median ratio was 1.018 for `fib(35)`, with a range of 1.012 to 1.079, and 1.020 for a string-array workload, with a range of 1.010 to 1.036. That is an overhead of about 1.8% and 2.0%. For a loop of 60 million iterations the median ratio was 1.002, with a range of 0.974 to 1.045, which does not resolve the cost ([php-poll-cost](results/continuation/php-poll-cost/README.md), [summary](results/continuation/php-poll-cost/summary.json)).

**Deployed: the PHP guest across Durable Object events.** The same workload ran on paid Durable Objects, with a PHP guest of 96 to 115 MiB, a stop on a step budget that starts at 10 million polls and doubles at each commit until the first signal, and a commit before every event returns. The first deployed runs found faults that the local runs could not. The budget reset to its start at every restore, because the manifest was written before the post-commit update. A checkpoint that copied the whole memory twice put an event over the memory limit at its sixth event. After streaming the checkpoint, one copy of a page group at a time, the object stayed under the memory limit. The doubled budget of 320 million polls then overran the event's CPU limit before any park, and each retry restored the same budget, so the object never advanced.

The fix is loss detection. The awaited write before `run()` stores `{k, budget}`. If an event starts and finds an attempt for the same `k` with no commit after it, the previous attempt died. It halves the budget, stops doubling, and records a `lost` event. At most `log2(b/B0)` kills occur before an event fits, unless one refused stretch alone exceeds an event (B9). The marker needs `storage.sync()` after the write. Without the flush, a killed invocation discarded the marker, and the rule never fired (a deployed run with the rule and no flush).

On the fourth deployed attempt, with the flush, one object finished with the same output SHA-256 as the uninterrupted local run (`865230fb`), with one exact restore, no `exceededMemory`, and one alarm kill. The kill paired with one `lost` record, the budget fell from 320 to 160 million polls, and the replay ran at 160 million. A second run then put three objects through the same code at once. All three finished with the same output SHA-256, and each had one exact restore, one alarm kill paired with one `lost` record, and no `exceededMemory`. The budget trace was identical in the three objects. Object b changed isolate once, at its restore, and objects a and c stayed in one. The tail counts a kill only for an alarm invocation with CPU time above zero. A request queued behind a dead alarm also reports `exceededCpu` at 0 ms CPU, and it is not a second kill. No object took a signal park, so the signal path at a deployed budget was not exercised here. The per-event records are not exported to `results/`.

### Boundaries

**B1 (no preemption without a poll).** Wasm has no asynchronous interrupt except termination. A loop with no poll and no import can only be killed, so the guest needs a poll on every loop not proved short.

**B2 (JSPI stacks do not serialize).** A planned stop through JSPI ends when the isolate ends. Only a quiescent point can be checkpointed durably. The JSPI study lost all four of its chains at an isolate change ([jspi-chain](results/continuation/jspi-chain/README.md)).

**B3 (signal timing is platform policy).** The platform sets when the warning arrives, and that policy can change. The signal study recorded the signal on 20 of its 30 events ([signal](results/continuation/signal/README.md)). If the warning stopped arriving, the fallback is a wall-clock bound. That bound is safe, but it stops compute-bound slices early.

**B4 (memory cost).** A checkpoint copies only changed pages, and it hashes the whole memory to find them. The hash pass costs `O(M)` at every checkpoint.

**B5 (wall time).** Alarm handlers have a wall-clock limit set by the platform. A slice that waits on I/O reaches that limit as well as the CPU budget.

**B6 (connections do not move).** An inbound client connection cannot move to a new isolate. A job starts from a request and then belongs to the object.

**B7 (replacement is platform behavior).** The platform replaces isolates between events. The module schedules its commits around the replacement and cannot prevent it.

**B8 (deploys reset running objects).** A deploy can reset a running object in the middle of an event. Work since the last commit is lost, which is at most one event's budget under C9. No study in `results/continuation/` measures this reset.

**B9 (a refused stretch longer than one event does not complete).** For PHP, a refused region longer than one event's CPU never reaches an admissible poll inside that event. The php-park study states this as its scope limit ([php-park](results/continuation/php-park/README.md)). The design predicts that each event restarts the region from the last commit. That replay is stated from the design and was not measured. The walk that retries at every poll is the cost of this design, and it has not been profiled.

### Limits

Several results are open, and the report states each one where it applies.

- `finalMatch` is false for all 3 sync chains in the signal study. This probe carried only a block count across events, not the guest's state, so its final value is not expected to match after a reset. The study tests signal stops and completion, not state continuity; the durable-chain and boundary-commit studies test continuity ([signal](results/continuation/signal/README.md)).
- The boundary-commit driver stored its final-value and SHA-256 matches as booleans, not values. The study shows whether each object matched and not what it matched on ([boundary-commit](results/continuation/boundary-commit/README.md)).
- The local poll cost is not resolved. In the checkpoint study, the seven pairs had a median ratio of 0.965 with a range of 0.816 to 1.165 ([checkpoint-cost](results/continuation/checkpoint-cost/README.md)). A generic C guest's poll cost has no study here.
- The deployed PHP runs are four objects with one workload, and the three objects of the second run ran an identical budget trace, which is what a deterministic guest gives. They show recovery from one kill per object and not recovery from repeated kills, and no signal park occurred. The tail CPU sum exceeds the platform's GraphQL CPU figure by a wide margin in every deployed run, and the cause is not resolved.
- The 10 resets in the signal study are attributed to a pending write by contrast with the durable chain. That contrast spans two studies and is not a controlled arm.
- The JavaScript hash rate comes from five paired runs per size on one unnamed Node 26 machine. The 128 MiB runs split between about 1 and about 0.25 GiB/s, and the cause is not measured ([checkpoint-cost](results/continuation/checkpoint-cost/README.md)).
- `M_f` is bounded below at 261.2 s, and `L` is not measured, because the kill line is not in the raw ([deferred-chain](results/continuation/deferred-chain/summary.json), [durable-chain](results/continuation/durable-chain/summary.json)). The move rate is bounded above at 3.83e-3 per CPU-s at 95% ([deferred-chain](results/continuation/deferred-chain/summary.json)). C2, C3 and C7 therefore rest on a bound or an unmeasured input.

### Reproduce

Each study README gives its own commands. The shared steps are these:

```sh
node experiments/continuation/export.ts
node scripts/analyze/continuation.ts
node scripts/research/evidence.ts
```

---

## Derived Memory

Folio's other features keep memory as bytes. This section asks how much of a Wasm program's linear memory can be stored as something smaller that rebuilds it exactly, and what reading it back costs. The module page is [Derived](docs/modules/derived.md), and the study summary is [Derived Memory](docs/studies/derived-memory.md). The engine that measured it, its sources and its published database are in [experiments/derived-engine](experiments/derived-engine/README.md).

Two kinds of figure appear here and stay apart. Offline figures come from one run of a C engine that priced pages, encoded and decoded them and replayed access traces in a simulator; no runtime served memory that way. Implementation figures come from the library in `src/derived`, measured on the same chains and in local workerd and deployed Workers.

### The Engine Run

| item              | value                                                                                              |
| ----------------- | -------------------------------------------------------------------------------------------------- |
| machine           | paisley-park, AMD Ryzen 9 9900X (12 cores, 24 threads), NVIDIA RTX 4070                            |
| wall time         | 85.5 hours, 2026-11-25 to 2026-11-28                                                               |
| artifacts fetched | 96,184 (658 GiB) from 83 sources                                                                   |
| distinct binaries | 56,852, in 2,766 families, 1,529 runnable                                                          |
| snapshots priced  | 78,916 (4,054.6 GiB raw), every page round-tripped, 40.7 million round trips, 0 failures           |
| workload adapters | 230; 456 runs, 451 ran to completion, 424 verified against a recomputed check                      |
| published         | 3,311 objects (433.2 GiB) and the final database, public at `https://folio-derived.gmitch215.dev/` |

Pricing codes each 4 KiB page against a ladder: raw, zstd level 1 per page, liveness, exact tiers (zero, constant, module image, parent page, sparse and bitmap exception lists), predictors (temporal, delta, stride, match, lookup and word-width variants with a Rice-coded residual), and an oracle that takes the cheapest exact form per page. A selector trained on training families picks a form without trying all of them and is priced on held-out families. The test split is frozen: discovery and selector training never read it.

### What the Offline Run Measured

| population                              | zstd-1 per page | oracle, standalone | oracle, incremental |
| --------------------------------------- | --------------- | ------------------ | ------------------- |
| corpus runs, Q3 and above (28 families) | 3.42x           | 74.5x              | 151.1x              |
| checked workloads, Q4 (48 families)     | 4.06x           | 5.18x              | 14.79x              |
| both, pooled by bytes (75 families)     | 3.65x           | 11.8x              | 32.5x               |

Expansions are raw bytes over coded bytes. Standalone prices a page alone and incremental may reference the parent snapshot. Corpus runs are mostly zero pages and the module image, which is why their oracle is large; workloads that do real work mutate more memory and land near zstd.

| finding                                                                                     | figure                                                                                                           |
| ------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------- |
| initial memory that is zero, byte-weighted over 1,900 families                              | 80.4% (the rest is the data image)                                                                               |
| pages whose best form is zero, or the module image                                          | 77.3%, 22.3% (every other predictor wins under 0.2%)                                                             |
| savings a fixed catalog of two keeps against the oracle, then six within 0.24% of its bytes | 95.8% of savings, then 1.0024x                                                                                   |
| decoder for the six-predictor catalog                                                       | 69.7 to 76.6 KB of Wasm, 4.3 to 5.1 us per page in every V8 tier                                                 |
| learned selector against the oracle on held-out families                                    | 2.52x standalone, 2.23x incremental; a staged fixed policy reaches 1.0003x                                       |
| page-hash checkpoints against derived checkpoints, over 19,335 snapshots in 3,269 chains    | 29.8x against 419.5x (chain medians 18.1x and 882.8x)                                                            |
| derived encoding is the smallest checkpoint form                                            | 85.9% of corpus checkpoints, 81.4% of workload checkpoints                                                       |
| pages unchanged between consecutive snapshots                                               | 99.8% over all runs, 96.0% for Q3 corpus runs, 82.9% for checked workloads                                       |
| replay determinism, dynamic runs                                                            | 192 of 5,334 replays identical, 1,682 differ; modules that import no clock, random or poll call matched 45 of 59 |
| dlmalloc recognized, dead share                                                             | 244 of 325 corpus families and 44 of 138 workload families; median dead share 0.03% and 5.9%                     |
| bytes readable without decoding, touched pages kept native against direct                   | 2.92x against 36.8x (corpus), 4.25x against 9.10x (workloads), 18 families each                                  |
| restart-point predictors against the random-access gap                                      | recover 95.9% of the bytes random access loses; one word in 210 ns, a 64-word window in 400 ns                   |
| search on a GPU, 1.15 billion programs                                                      | recovered all 7 planted operators in 35 of 35 lab runs; on real memory the best net saving is 1.2% to 1.9%       |

### PHP Heaps

The engine measured Drupal, Thunder and varbase request-boundary snapshots, taken by Drupflare's local harness on its PHP build, as a separate population.

| site    | snapshots | oracle | zstd-1 per page |
| ------- | --------- | ------ | --------------- |
| Drupal  | 68        | 34.0x  | 4.54x           |
| Thunder | 62        | 28.7x  | 3.71x           |
| varbase | 29        | 7.29x  | 3.23x           |

| question                                        | result                                                                                                                               |
| ----------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------ |
| liveness against the allocation ledger          | zero falsely dead ranges on 366 of 366 valid snapshots                                                                               |
| live bytes typed as Zend objects                | 82.95% pooled over 273 snapshots; 11 of 21 classes under 80%                                                                         |
| object-aware coding against whole-image zstd-19 | 1.095 of the baseline, larger, on 134 held-out snapshots; 1.079 with metadata free and the baseline's own coder on the residue       |
| references to shipped artifacts and the module  | 0.99 to 1.06 of the baseline                                                                                                         |
| references to same-site training snapshots      | 0.55 (16-byte strings), 0.84 (whole allocations) on 95 held-out snapshots; 0.66 and 0.89 with the held-out image's own chain removed |

Whole-image zstd-19 with long-distance matching reaches 6x to 10x on these heaps, against 3.2x to 4.5x for zstd-1 per page. Restoring a boundary snapshot at the smallest legal size would remove a median 23.69 MiB (Drupal, maximum 48.44) and 8.75 MiB (Thunder). Drupflare's local harness restored 12, 27 and 12 snapshots at the smaller extent and matched an unrestored control on responses and database state in all 51; light requests keep the saving, and admin and write chains grow back to the control's size.

### Registered Gates

Decision rules D1 to D20 were fixed before the data they read. A missed rule closes the mechanism it names and leaves the objective open.

| id  | rule                                                                        | result                                                                                                                                                             |
| --- | --------------------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------------------------ |
| D1  | catalog size by bytes saved net of decoder cost                             | K=6                                                                                                                                                                |
| D2  | ship the learned selector within 1.10x of the oracle                        | not met: 2.52x and 2.23x                                                                                                                                           |
| D3  | liveness hooks for an allocator in 25% of families at 20% median dead share | not met: recognition passes, dead share does not                                                                                                                   |
| D4  | derived pages join the live tier at 3x expansion and bounded request time   | no verdict from the engine                                                                                                                                         |
| D5  | derived encoding as a checkpoint representation chosen per checkpoint       | adopted                                                                                                                                                            |
| D6  | a discovered predictor enters at 5% net savings on held-out families        | not met: 1.2% to 1.9%                                                                                                                                              |
| D7  | split cold PHP extensions first above 3 code bytes per module byte          | not met: 1.54 to 2.34                                                                                                                                              |
| D8  | prototype a live direct tier if 80% of reads hit random-access pages        | not met: 8.4%                                                                                                                                                      |
| D11 | a restart-point predictor recovers 50% of the random-access gap             | met: 95.9%                                                                                                                                                         |
| D12 | prototype random-access mechanisms at 5x over touched-native                | not met: 1.2x to 4.7x                                                                                                                                              |
| D13 | zero falsely dead ranges against the allocation ledger                      | met: 366 of 366                                                                                                                                                    |
| D14 | explain 80% of live PHP heap bytes                                          | split: 83.0% pooled, 11 of 21 classes under 80%                                                                                                                    |
| D15 | artifact references cut total bytes by 10%                                  | not met as registered: 0.99 to 1.06; same-site references 0.66 and 0.89 with other chains only, whole allocations passing 0.90 pooled by 0.009 and varbase failing |
| D16 | object-aware encoding 20% smaller than the best byte baseline               | not met: 1.095                                                                                                                                                     |
| D17 | specialized discovery with runtime-specific validation                      | not measured in the engine run                                                                                                                                     |
| D18 | equivalent requests and durable state after restoring at a smaller extent   | equivalent on 51 of 51 restores in the engine run; exceptions and host I/O were not compared                                                                       |
| D19 | a smaller linear-memory extent and a lower net isolate charge               | smaller extent on every restore; the charge was not measured in the engine run                                                                                     |
| D20 | D10's thresholds hold in production placement                               | not measured                                                                                                                                                       |

D9 and D10 are acceptance gates for an implementation with request-time clauses, which this report reads as costs: the result is the capacity a holder adds and whether a route completes, because a slow route that finishes beats one the platform kills. D9 asked that a derived owner cost at most 1.25x the median request when default-on and 2x under pressure against native and block-compressed paging, and D10 asks that a deployed Thunder route recover at least 16 MiB of metered memory at no more than 1.25x the median. They were measured on the library below.

### The Library

`@gmitch215/folio/derived` is the engine's codec as a library. `experiments/derived-engine/wasm/derived_codec.c` includes the engine's `codec.c` unmodified and adds the member dispatch, two fixed arenas and the exports. It builds to two Wasm modules embedded as base64: a 71,423-byte decoder and a 392,281-byte encoder that adds zstd's compressors. `experiments/derived-engine/wasm/source.json` pins the hash of each source and of each module per compiler, and a unit test fails when an embedded module is not the bytes a recorded build produced.

| part             | what it does                                                                                                                         | decision it carries                                                                                                                                                                   |
| ---------------- | ------------------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| page codec       | codes a 4 KiB page as the smallest of zero, constant, module image, parent page, 32-bit and 64-bit word deltas, zstd level 1 and raw | the encoder tries every member and keeps the smallest, because the learned selector cost 2.52x the oracle; module and parent compete only when the caller supplies the page they name |
| block            | one 64 KiB Wasm page as a zero, key, delta, zstd, xor or raw block                                                                   | the whole-block zstd candidate exists because per-page frames cannot see repeats across the sixteen pages of a block                                                                  |
| checkpoint store | `CheckpointStore` over keyframe and delta rows                                                                                       | each delta is coded against the page's previous version; a group is rewritten as a keyframe after `maxChain` deltas or when its delta bytes outweigh its keyframe row (`maxBloat`)    |
| holder           | `SyncHolder` for `ElasticRegion`                                                                                                     | chunks of 64 KiB and more are held as zstd blocks by default                                                                                                                          |
| extent restore   | `planExtent`, `applyExtent`, `lowerMemoryMinimum`                                                                                    | the engine's top-chunk rule and four mstate words, from the layout facts the build reports                                                                                            |
| pricing          | `priceChain` and `scripts/research/derived.ts price`                                                                                 | the engine's report shape for a user's own chain                                                                                                                                      |

The catalog omits the engine's match, lookup-table, stride and median predictors and its per-region lags. The engine's match predictor needs an anchor index over the parent memory and the others need per-region discovery that a runtime does not do. Checkpoint chains put a bound on what match could add: see the next subsection.

On Workers the codec compiles from embedded bytes, which the platform allows at module scope and refuses inside a request. The Durable Object test in `tests/integration/derived` compiles it at module scope in local workerd and restores exactly across forced aborts.

### Implementation Measurements

Every figure in this subsection is from the library, on the chains the engine used or on the platform, and each study lives under `results/memory/derived-*`.

**Fidelity and cost** ([derived-codec](results/memory/derived-codec/README.md)). Over 1,746,495 pages from the corpus pool, every image of the imported chains and synthetic pages, the library's frames equal the native codec's sizes (1,954,244,638 bytes, equal to the native minimum), pick the native minimum member in every case and round-trip through the codec and the decoder, with no mismatch and no tie. The pages cover zero 509,622, zstd 724,386, temporal 401,956, raw 50,853, w32 37,313, module 12,021, w64 6,349 and constant 3,995. On the final modules the decode median is 1.21 us per page and the 99th percentile 5.7 us, and the encode median is 14.3 us, in V8's default tier on the Ryzen 9 9900X. The first fast-path build failed the p99 limit at 20.56 us because w64 escape codes of 127 bits read bit by bit; the final modules read them in words.

**Checkpoint stores** ([derived-checkpoints](results/memory/derived-checkpoints/README.md)). Over 32 imported chains (49 segments) the final store writes 6.87 times fewer bytes than the plain page store byte-weighted and 8.03 times at the chain median, holds 4.76 and 4.57 times fewer at the end of a chain, and restores exactly in 2,232 of 2,232 checks. The first design held 2.18 times fewer. The whole-block zstd form cut stored bytes by about 26% and a rule that rewrites a group once its deltas outweigh its keyframe cut them by about 33% at the price of 13% more written bytes. The engine's match predictor would have covered at most 1.46% of the derived stream. A booted gmux machine checkpoints into 40,660 and 35,411 bytes for its second and third checkpoints, against 375,754 and 355,779 for packed pages deflated, and restores and continues.

**A derived holder under a request trace** ([derived-owner](results/memory/derived-owner/README.md)). Replaying a 133 MiB PHP heap through `ElasticRegion` over 14 requests, a holder that keeps each 64 KiB chunk as one zstd frame stores 29.2 MiB, per-page derived frames store 36.0 MiB, and the smaller of the two stores 28.6 MiB at about three times the CPU, against 127 MiB raw. Block compression has the least codec time at every frame budget. With a quarter of the heap resident a request gains 2.1 to 2.7 plain requests of codec time at the median, and with half resident 3% to 4%, against 144% to 197% at the 90th percentile. Three times total expansion needs about 6% of the heap resident, where block paging adds about 11 requests at the median.

**Restoring into a smaller memory** ([derived-extent](results/memory/derived-extent/README.md)). `planExtent` on a Drupal boundary returns the engine's recipe: 249 pages for 1,024, with the same four mstate words. On the platform meter the 1,024-page memory reads 74,413,391 bytes and the 249-page memory 28,276,048, in all three rounds, a difference of 44.0 MiB that is 90.8% of the 48.4 MiB planned. The guest was not running. Drupflare's harness then restored 16 boundaries through `planExtent` and `applyExtent`: the target page count equals its own rule on 65 of 65 shrinking restores, every patched word matches, the applied image is byte-equal to its own, and bodies, status sequences, rows written and exceptions equal the unrestored control. Host I/O equals the control at statement level on 284 of 320 window pairs, and the control differs from itself on 3 of 80. The plan needs the whole live memory: trimmed to the break it targets a page above the view, so `planExtent` now refuses a view that is not whole pages.

**Soak** ([derived-soak](results/memory/derived-soak/README.md)). 100,000 commits of a 4 MiB memory left RSS between 177 and 195 MiB, the codec's Wasm memory and persistent pool constant, 8 to 32 rows in the store, a slowest commit of 132 ms and an exact final restore.

**A paged interpreter** ([derived-pager](results/memory/derived-pager/README.md)). The shipped PHP interpreter, translated so every checked load and store goes through a 64 KiB page table, ran a program whose heap reached 237.7 MiB in 21.8 MiB of physical memory (256 frames) with its evicted pages held as derived blocks. It returned the checksum of the all-resident run in each of 42 matrix runs, at 333.8 MiB of heap as well. The evicted pages took 224.9 MiB raw, 32.9 MiB in the derived store, and 2.0 or 8.0 MiB in memory with a 2 or 8 MiB pool and the rest in SQLite rows (6,733 rows written for the 2 MiB pool in the inline shape, 2,026 in the call shape). Against 4.24 s native, the inline shape took 5.12 s with every page resident, 5.48 s over the derived store and 6.31 s over the tiered store. The call shape, whose module is 4.4 MB larger than the shipped one against 30.4 MB for the inline shape, took 6.58, 6.65 and 7.25 s. Drupflare's local workerd harness then ran the same module on a Thunder cache flush, which reaches 85.9 MiB of heap, at 512 frames over the derived store. Status, normalized body hash and database digest equal the native control. It took 12.0 to 12.5 s against 2.9 to 3.2 s native, for 72.75 MiB of pages. The 37.8 MiB of physical memory counts the frames and their page tables. It leaves out the 22.4 MiB in the derived store, which is isolate memory the residency estimate does not see, so the figure overstates the saving against 91.0 MiB of native linear memory. With the store counted, the net resident saving was 4, 17 and 25 MiB at 768, 512 and 384 frames (consumer's measurement, local, stock Drupal, n=3). Cold admin (peak 61.9 MiB) and the configuration export (56.8 MiB) completed at 256, 512 and 768 frames over raw, derived and tiered stores, the tiered ones with the page-write cap raised, and the flush completed at all three frame counts. Status, normalized body hash and database digest equal the native reference on every completed cell, with one exception: the flush at 768 frames and above shows one or two extra `key_value` state rows in the database digest (`system.theme.files`, and `twig_extension_hash_prefix` at 1,024 frames). Native runs are identical to each other on those rows, and the flush request itself is statement-identical at 512 and 768 frames. The flush deletes both rows and Drupal writes them back on first use, in a post-flush page fill that runs 5 s after the flush. The elastic arms take 8 to 12 s, so the fill finishes before the digest is read, while a native flush ends in 3 to 4 s and the digest is read before it. The comparison measured unequal work and does not count as an exactness failure of the flush response, which is equal. For cold admin and the export the reference is a fresh native boot, because the resident control renders a different byte order, and the translated module is the unpatched tuned build while the control runs the ledger85 build. The tiered store ran about three times slower than the derived store even with no spill, because it ran the full derived search on every write-back. It now encodes like the derived store, which brings it level in Node (5.5 s against 6.3 s before) and cut the 256-frame flush in workerd from 102.3 s to 36.5 s with an 8 MiB pool. Compiled size, read as Node RSS with eager compilation, is 128 MiB for the shipped module, 460 MiB for the inline shape and 248 MiB for the call shape, which is not the platform's isolate accounting. The platform meter is not measured. The translation page is a choice: a build with 4 KiB pages (`pageShift` 12, a page table over the first 1 GiB) runs the interpreter exactly in Node over the derived, tiered and raw stores, and the pager, stores and checkpoint support it. A store that keeps one object per 4 KiB page costs about 15 MiB of JS heap on a 238 MiB heap, so the 4 KiB path holds frames in shared slabs with an index. The effect of 4 KiB pages on a Thunder route is not measured. For a route that outlasts one event, `runPagedSlice` in the continuation module checkpoints such a guest by its logical pages instead of its physical memory: a commit saves the heap pages the pager wrote and the identity pages whose hash moved, and a restore copies the identity pages back and reads the heap from the checkpoint store on first touch, each page verified. It passes its tests on a small translated guest across simulated isolate changes (the end state equals an uninterrupted run), and the guest's park point, the alarm wiring and the decision to use it belong to the host.

### Gates After the Implementation

| gate     | rule                                                                                             | result                                                                                                                                                                                                                                                  |
| -------- | ------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| F1       | library sizes equal native on at least 1,000,000 pages                                           | met: 1,746,495 pages, 0 mismatches                                                                                                                                                                                                                      |
| F2       | decoder at most 80 KB                                                                            | met: 71,423 B (the encoder module is 392,281 B)                                                                                                                                                                                                         |
| F3       | decode median at most 6 us, p99 at most 20 us, encode median at most 30 us                       | met: 1.21, 5.7 and 14.3 us                                                                                                                                                                                                                              |
| F4       | derived store size against the plain store, no target                                            | written 6.87x and 8.03x fewer; stored 4.76x and 4.57x fewer; every restore exact                                                                                                                                                                        |
| F5       | no non-identical restore                                                                         | met: no mismatch in any run                                                                                                                                                                                                                             |
| F6       | surface and docs                                                                                 | see Reproduce                                                                                                                                                                                                                                           |
| D4       | request time at most 1.25x at the median with 3x expansion                                       | 3x total expansion needs about 6% of the heap resident, at about 11 extra requests at the median; the 1.25x median clause holds with half resident, where memory is 1.3x smaller                                                                        |
| D8, D12  | live direct tier and random-access mechanisms                                                    | not met, unchanged; no live tier was built                                                                                                                                                                                                              |
| D9       | acceptance against native and block-compressed paging                                            | a 133 MiB heap holds in 29.2 MiB as zstd blocks, 28.6 MiB as the smaller of blocks and per-page frames and 36.0 MiB as per-page frames alone; CPU is a cost, lowest for blocks                                                                          |
| D17      | specialized discovery                                                                            | not run; reopens only if a runtime decode loss appears that the catalog cannot absorb                                                                                                                                                                   |
| D18      | equivalent responses, database state, exceptions, host I/O and request sequences after restoring | met on responses, database state, exceptions and request sequences; host I/O equal at statement level on 284 of 320 window pairs, and the control differs from itself on 3 of 80; reported by the Drupflare session, raw records not in this repository |
| D19      | lower extent and lower net isolate charge                                                        | met at the restore point (44.0 MiB lower); after regrowth, a platform run on stock Drupal (50 drives) recovers 24.7 MiB at the median on the front route and 1.2 to 6.8 MiB on admin routes                                                             |
| D10, D20 | Thunder route meter and production placement                                                     | D10 measured once on the platform: only admin recovers 16 MiB at 1.25x (22.1 MiB; 12.8 MiB without the first control drive); D20 open                                                                                                                   |

A missed gate closes the mechanism it names and leaves the objective open.

### Version 1.3.1

Codec v2 adds the members `xr`, `wr`, `zref`, `shuffle` and `dm`, a `bytes` objective that searches every member, and checkpoint peak bounds. The gain on real chains is small. Codec v1 already stores 34 to 38 percent of the naive frame baseline, so the displaced-match bounds leave more bytes than v1 stores. The `bytes` objective writes 5 to 6 percent less and stores about 1 percent less, at 9 to 11 times the commit time, and `dm` is 0.48 percent of Drupal frame bytes and 0.31 percent of Thunder's. The checkpoint store is the result that held, at 4.76 times fewer bytes held and 6.87 times fewer written than the plain page store over 32 chains. [Derived Memory Limits](docs/studies/derived-memory-limits.md) holds the tables and the paths under `results/memory/`.

The swap subpath packages the paged path of the library as one API: the pager and stores, the translation pass with call, inline and hybrid shapes, a touch-trace arm, residency, a planner, `swapRegion` and `createSwap`. The trace arm records every access of a translated run, and `replayTrace` drives the real pager over a store that keeps nothing. Over three access patterns at 4, 8 and 16 frames, the replayed `hard`, `soft`, `evictions` and `writebacks` equal the real run in all nine cells, and in three more cells over a write table (local, synthetic guests, 2,000 accesses each). The traced run took about 12 times the native time in the study's run (median 81.94 ms against 6.95 ms, n = 5, spread 60 to 121 ms traced on one Mac). A replayed writeback is an upper bound when a write leaves a byte unchanged and the layout has no write table. [Swap Trace](results/memory/swap-trace/README.md) holds the raw files, and [Paged Interpreter Costs](docs/studies/paged-interpreter-costs.md) holds the cost of the check on every access.

The hybrid shape, `passiveData` and `Pager.adopt` are tested on synthetic modules only. The consumer's hybrid patch was not available to compare against, so equivalence with that arm is not shown. The planner has no per-fault cost, because no measurement in the repository gives one.

### What This Does Not Show

- **PHP under the swap API.** The hybrid shape, passive data and adopt have not run on the PHP interpreter, and the replay equality is shown on synthetic guests, not on a real interpreter.
- **Request time on a platform.** The owner replay measures codec time against a plain adapter's mean time per request. The plain runs differ from their golden transcript at two body hashes, so those means are indicative.
- **KV and R2 effects after a restore.** The host I/O comparison covers database and module-file calls; no local counter existed for the others.
- **A running guest after a smaller restore.** The platform reading is the memory at the moment of restore. Admin and write chains regrow to the unrestored size within a few requests.
- **Long chains in a Durable Object.** The soak runs in process. The Durable Object test has fourteen epochs.
- **Generalization of the chains.** Thirty-two chains from one PHP build and one kernel, many of them short. The byte-weighted figures are dominated by the long gmux chains.
- **A catalog beyond the engine's.** The library has no match, lookup, stride or median predictor, and no per-region discovery.

### Reproduce

```sh
bun run build:derived
bun run test
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

The studies' READMEs give the paisley commands for the replay, the chain runs and the owner replay, and `experiments/derived-extent` gives the metered run.

---

## Historical Copied-Memory Results

These predate physical sharing and are evidence for a managed capacity workaround. They are
not shared backing.

| Experiment                                                     | Result                                                                                             |
| -------------------------------------------------------------- | -------------------------------------------------------------------------------------------------- |
| 256 MiB virtual space, 16 MiB executor cache, 4x 64 MiB owners | 67,108,864 words exact; dirty eviction and boundary tests                                          |
| Resident checked paging                                        | 6.532 ms native, 32.627 ms checked, 4.995x paired tax, n=7                                         |
| Local workerd per-page fetch                                   | 24,584 exchanges, 3,268 ms, exact                                                                  |
| Local duplex streams                                           | four executor fetches, same 24,584 exchanges, 7,339 ms, exact; fewer requests, slower on localhost |
| Mutable stencil, 4 MiB, 8 epochs, 16 mixes                     | 172.73 ms serial, 50.99 ms four owners; 3.396x, CPU ratio 1.003                                    |
| Stencil, 32 MiB stream                                         | 78.83 ms serial, 31.71 ms four owners; 2.537x paired                                               |
| Stencil, tiny 16 KiB                                           | 0.198 ms serial, 0.556 ms four owners; parallelism loses                                           |
| Flat 48-pass 16 MiB sum                                        | 38.632 ms ordinary, 357.478 ms per-load checked                                                    |
| Translate once per page                                        | 39.179 ms; 1.014x of the matched ordinary loop                                                     |
| Validate a contiguous span once                                | 38.660 ms; 1.0002x                                                                                 |
| Irregular bounded indexing                                     | 4.872 ms ordinary, 8.271 ms checked, 4.888 ms whole-span guarded                                   |

The stencil work uses explicit partitions and epoch barriers. The paging prototypes have no durable
fencing or recovery and no coherent arbitrary concurrent writers. Fast spans need complete range,
residency and permission proofs, no escaping physical views, and no remapping or yield inside the
lease. Burrow's earlier deployed eight 96 MiB isolates show aggregate capacity; resets near 190 to
200 MiB are empirical and carry no entitlement, so admission follows the provider's published memory
contract [16]. A copied ownership backend needs bounded frames and credits, tenant and epoch checks
at every owner, acknowledged dirty writeback before eviction, explicit missing-page errors,
zero-page manifests, growth semantics and checkpoints for owner loss, with no SQL write per load,
store or fault.

---

## Architectural Boundaries

A limit is listed here only with the reason Folio cannot route around it, and what a caller or a
different program would have to supply. A negative measurement closes a mechanism. It does not
close the objective, and each entry names the work that stays open. Three properties of the design
produce every boundary below. The contract is that the result equals the serial run byte for byte,
so Folio may reorder and overlap work but may not change what a program computes. Speculation
parallelizes only when the value a worker assumed equals the value the serial run would have
produced. Dispatch costs time, so a unit of work smaller than the cost of tracking and handing it off
loses however independent it is.

**A chain through the state of one message.** SHA-1, SHA-256 and MD5 over one message, AES-CBC
encryption, and the 6502 emulator's cycle state each feed the output of one step into the next. A
trace of one record per kernel with a shadow dependence simulation (`wasm-interp --trace`, 21
modules, no unparsed lines) finds the carried value in the digest words, the previous ciphertext
block and the machine registers. Folio cannot break it for three reasons. A speculative worker that
starts block `k+1` needs block `k`'s output as its input, and predicting a chaining value costs as
much as computing it, so every speculation would fail validation. Splitting the message into
independent parts, as a tree hash does, computes a different function and a different digest.
Pipelining the steps across threads fails on cost: a one-way handoff between two Node threads
measured 3.14 us with `Atomics.wait` (median, range 2.97 to 3.68) and 51 ns with both sides spinning,
and an object in production has one thread, so spinning is not available. The loop body between two
dependent steps is 83 wasm operations in SHA-256 and 34 in SHA-1, which would need 38 ns per
operation to cover a waiting handoff. The same message count helps when there are many messages: a
loop over independent records is the record route, and the corpus wins on it (Record-Level Corpus).
What stays open is a program that exposes the independence, such as a batch API.

**A recurrence with an exact combine.** CRC-32, Adler-32 and the AES-CTR counter look like chains
and are not boundaries, because their update is linear or closed-form over the input. The chunked
helper joins chunk states exactly (Exact Chunked Recurrences). AES-CBC decrypt carries an IV that is
a copy of the previous ciphertext block, and renaming it removes the chain. The hand-derived combines
need the algebra written down. For a streaming update function whose state is affine over GF(2) or
over Z/2^w, Folio now recovers the operator from the binary by probing (Affine State Recovery), and
refuses Adler-32, FNV-1a and a SHA-256 compression because they are affine over neither ring. xxHash32
and xxHash64 are a rotate and multiply recurrence with no combine known to this work, so a long single
xxHash stream stays serial. That stays open.

**A choice that needs a measurement.** No signal available before the first batch separates the
loops that win from the loops that lose. With the tracked iteration timed alone on one worker the
winners' tracked-to-native ratio ranges from 1.0 to 5.8 and the losers' from 3.4 to 6.5, and only
the three shared-state variants, over 9.6, separate (the bound stop already covers them). A tracked
iteration that runs alone does not see the cost that appears when eight run together, which in one
program was 2.1 to 2.7 ms against 0.36 ms alone. Folio therefore pays one tracked batch to learn
whether a loop wins. With the bound stop, the verdict memory and the short first batch the wrong-admit
slowdown in the 30-driver set has a mean of 1.79x and a 90th percentile of 2.52x on a loaded laptop,
and a recalibration of the margin against an exact baseline lost marginal winners and was not
applied. A caller who names the boundary skips the measurement, which is why the explicit route has
no such cost. A loop whose whole remaining serial time is under the 2.5 ms floor does not dispatch
either: the fixed cost of waking and joining workers, about 1 ms per batch, is larger than the
time left to save. The sub-floor loops are the five cost-bound programs below.

**Cost-bound programs.** xxHash32, xxHash64, xxHash3, LZ4 decompress and Adler-32 have independent
records and no true dependence, and still do not win under automatic admission. The tracked worker
runs 4.1 to 4.5 times the native time per iteration on xxHash32 (about 75 us against 18 us), each
batch costs about 1 ms to wake and join, and the read-mark scan costs 31 to 37 us per iteration,
4 to 5 us with the summary. Read windows and the summary brought tracked time to 1.3 to 4.1 times
native depending on the program and put xxHash32 forced above 1.0 in 15 of 15 samples on a loaded
laptop (the rig measured 0.72 to 0.81 for the same configuration), and no program newly wins under
automatic admission, because the loops are too short to pay for a probe.
Coarsening several records into one unit did not help: it lowered the dispatch count and left the
per-iteration tracking term unchanged.

The single-call corpus arm that reaches 2.48x on xxHash32 runs repeated calls of one input embedded in the module, so no input crosses a thread and it pays no copy. The explicit route with private contexts is also below 1.0 for xxHash and LZ4 decompress at the record level, and
the reason lies in the route. A private context needs every task's records copied into
the worker's memory, and three terms stacked on that copy. `TaskPool.submit` copied each
`SharedArrayBuffer` input, which `{ share: true }` removes. The checkpoint restore compared and then
copied back the previous task's input pages, bytes the task rewrites anyway, which the `overwrite`
ranges of `restore()` skip. What is left is the copy into the worker. Per-worker phase timers show
it: at 4,096 records of 128 KiB the workers spend 219 ms summed in the write against 55 ms in the
kernel, and a copy microbenchmark on the same machine moves about 17 GB/s with one thread and
about 18 GB/s with eight, so the copy does not scale with workers. Native xxHash32 reads the same
512 MiB at about 14 GB/s and xxHash64 at about 26 GB/s (the native wall of each rig cell), so a route that first copies the data cannot
beat serial on these kernels. The kernels themselves do scale
when they read in place (the slice pool below reaches 3.6x on xxHash32 reading the same bytes), so
the limit is the copy. On the rig (eight workers, three sessions of five rounds,
fresh process per cell, every sample exact), going from the default copy to shared input to shared
input with skipped restore moved xxHash32 at 4,096 records from 0.22 to 0.53 to 0.92, xxHash3 from
0.17 to 0.42 to 0.72, xxHash64 from 0.11 to 0.29 to 0.50 and Adler-32 from 0.56 to 1.34 to 2.15.
LZ4 decompress barely moved (0.48, 0.48, 0.55). Its inputs are small, and at 4,096 records the
restore of the output side (63 ms summed) and the copy of the outputs back to the owner (69 ms) are
the largest worker terms next to 53 ms of kernel.

A route that keeps the records where the serial program put them has no copy and no reset. One
shared memory holds the records, the caller declares them independent, each worker instantiates the
unmodified module on that memory with its own 64 KiB stack (the one mutable global of these modules
is the stack pointer), and each runs a slice of the bulk entry. That route reached 2.7x to 3.6x on
xxHash32, 1.7x to 2.3x on xxHash64, 2.4x to 3.3x on xxHash3, 3.1x to 4.9x on Adler-32 and 2.1x to
3.2x on LZ4 decompress at 64, 512 and 4,096 records, with outputs equal to the serial run in every
sample. It first ran as a research harness arm (`C21_ARMS=inplace`) and is now `SlicePool` in
`@gmitch215/folio`; the independence is the caller's declaration with no tracking, and the
optional audit replays the slices serially. Its own limits: it refuses a module with a mutable global
other than the stack pointer, it runs a config block's setup once through the pool, and a program that
writes shared statics would race and fail the output check (the audit finds it). The boundary is therefore in the private
copy and in the cost of tracking, which a caller who declares independence and shares one memory
does not pay.

**Speculation on inconsistent state.** A worker reads memory that another iteration is changing,
so its view can be a state no serial run produces. A loop that walks a pointer chain can then
never end: the SQLite page cache's hash-chain walk did this in 9 of 13 attempts on 16 records.
Validation cannot catch a loop that does not return, and a worker cannot be stopped from the
outside with a result the owner can trust. The stall guard compiles a poll into every loop head so
the owner can set a stop word, trap every in-flight iteration and roll the batch back from the undo
logs. On the quiet rig it costs 0.9 to 1.2 percent of worker time on BLAKE3, 4.6 to 4.9 percent on
CRC-32, 6.2 to 6.7 percent on SHA-256 and 8.3 to 11.2 percent on MD5 (medians of 40 paired rounds at
widths 2 and 4, `results/corpus/stall-guard-overhead/`). The rule set before the run was a default
of on at 5 percent or less on all four, so it stays off. It is required for a module with
pointer-chasing loops over shared state. It cannot be armed after the fact, because the poll must
be in the lowered code, and Folio does not guess.

**An automatic decomposition of a database.** SQLite is a program with no loop the route can
accept as built (94 functions with atomic access in the stack route, `memory.grow`). A patched
build is admitted and runs 2.2 times slower than serial, with the 2,048-entry undo log exhausted
after 13 regions. The explicit decomposition is exact and fast (SQLite on Durable Object Lanes)
because the caller supplies a merge: partial counts, sums and minima over a row-id range combine
by rules that come from SQL semantics. Folio sees bytes and operations, not the meaning of an
aggregate, and a merge it cannot prove equal to the serial computation would break the contract.
Queries with a dependence between rows, a recursive CTE or a `CREATE INDEX`, do not decompose.
The declared merge is the limit of what the route can accept without semantic knowledge.

**The managed plane.** Four limits come from the platform, and Folio reports them without working
around them. A service-bound Worker lane shares a thread with its caller, so lanes serialize
(Lane Concurrency); Durable Object lanes overlap and are the route. A lane that tracks every access
costs 17 to 29 times the serial time per record with run-encoded sets and 43 to 1,000 times with
tuples, so per-record dispatch does not pay on a lane, and the managed wins are coarse explicit
units (the range kernel, SQLite shards). One isolate holds 128 MB, which bounds the owner and each
lane. The lease reaches the immutable content that a mount adds (18 to 19 MiB of a measured
host's cost) and no further: memory that a host's own object state holds, and the residue an
object inherits from an earlier instance, belongs to the host.

What would move these boundaries is named in each paragraph: a source that exposes independent
records, a declared merge or combine, a cheaper per-access track, and a host that lets a lane
overlap. None of them is a measurement Folio can take away.

---

## Correctness Boundary

Every route in this report is described by two lists: what the engine checks, and what it takes from the caller or from a model of the program. A wrong assumption in the second list costs time on the routes that validate and returns a wrong result on the routes that do not, and the table names which.

| Route                                                | The result equals                                               | The engine checks                                                                                                                                 | Taken as given                                                                                                                                 | When the assumption is wrong                                                                                                                              |
| ---------------------------------------------------- | --------------------------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------------------------------- | ---------------------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------- |
| iteration route, automatic and forced                | the serial run, byte for byte in program memory                 | every iteration's reads and writes at 64 B and 32 B granules, in iteration order, with an undo log and serial replay of the conflicting iteration | the module is deterministic given its memory and the values its imports return; speculative iterations end                                     | a conflict rolls back and replays, so time is lost and the result is not; a loop that does not return needs the opt-in stall guard                        |
| task pool                                            | what the caller's tasks return                                  | nothing by default; `audit` reruns every nth task serially and compares the output bytes                                                          | tasks are independent and keep no state the serial program would share                                                                         | a wrong result, caught only on audited tasks (`TaskConflictError`)                                                                                        |
| slice pool                                           | the serial run of the same slices, if the calls are independent | nothing by default; `audit: true` replays every slice serially on a copy and compares each returned value and every byte below the stacks         | the calls are independent, and the module keeps at most a stack pointer global                                                                 | a wrong result; the audit throws `SliceConflictError` on seven of eight failing corpus drivers tried and the eighth traps                                 |
| exact chunked recurrence, scalar and state in memory | the serial chain of calls over the same chunk boundaries        | each chunk's real end state against the next chunk's predicted start, in order; a mismatch finishes serially                                      | the function composes over a split; no state outside the state parameter or the 256 byte window; every state byte changes on some probed input | exact mode returns the serial result whatever the model says; audit mode samples chunks and misses an error in an unsampled one                           |
| recorded boundary states                             | the serial chain over the same boundaries, for any log          | each chunk's end state against the next recorded start                                                                                            | the function is deterministic in its context window and data                                                                                   | a forged, stale or wrong-width log shows as a mismatch and never changes the result                                                                       |
| declared merge (SQLite shards)                       | the merge the caller declared, not the serial run               | a sampled differential audit                                                                                                                      | the merge is correct and the shards are independent                                                                                            | a wrong merge returns a wrong result on unsampled calls                                                                                                   |
| managed range lanes                                  | the serial run                                                  | the owner is the only committer and recomputes escapes from the returned read set                                                                 | the lane runs the tracked module as shipped                                                                                                    | an escape widens the footprint and retries up to three rounds, then falls back to a snapshot or to serial execution; fuel exhaustion discards the overlay |

What "equal to serial" excludes. Equal means equal program memory and equal return values for a deterministic program. A dispatched iteration run also leaves stack-slot residue in the stack zone and in the arena after the program memory (Mechanism and Correctness), and that was checked on cold runs only. It does not cover a program whose result depends on thread identity, time or addresses of allocations (an allocator cursor changes heap addresses, which is why the allocator-heavy corpus drivers fail the slice pool's check and run at most with slot-private windows on the tracked route), on a host import whose effect is not repeatable, or on memory growth during the run, which the iteration route refuses. Host effects that cross an asynchronous import run once and in call order on the routes that support them, and that guarantee is separate from this table. The models differ in strength: the iteration route validates the actual bytes, the exact recurrences validate only the boundary state they predicted, and the slice pool validates nothing unless asked.

## Limits and Open Questions

Each row names its status: open work, a reporting rule, or a claim this report does not make. [Limits](docs/limits.md) lists the limits a user of the library meets.

| Question                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       | Status                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| PHP preparation exceeded V8's function cap because Folio emitted a helper per memory site.                                                                                                                                                                                                                                                                                                                                                                                                                                                     | Resolved: 12,378 original defined functions; corrected coordinator 191,925 defined, 66,023 helpers, all binaries validate. Boot/render is a separate check.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| `module UUID` counts distinct module instances. It is not a native V8 isolate identifier, and named objects can share an isolate. Managed rows report the identities they measured and no more.                                                                                                                                                                                                                                                                                                                                                | Reported as measured; no native isolate identity exists for managed runs                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| A Free plan run was previously missing.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        | Resolved for browser automatic extraction: run `cfw-folio-browser-72ad9035`, 256 MiB, no JSPI, all bytes/returns exact, baseline restored. Earlier DO kernel figures remain measurements from a different account.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| Managed medians use two samples per arm and include preparation, admission, a serial oracle and close. Warm and cold phases and a snapshot curve to 32 MiB exist (see Costs, Snapshot Limits and State Loss). First-use and later operations are separated at width four with attributed CPU and bytes (see Costs, Snapshot Limits and State Loss). Still missing: widths other than four, CPU for the large-snapshot runs, the sparse encoding on a deployed lane, a deployed run at the 31 MiB default, and a price per completed operation. | Open                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| Managed Workers have no aggregate CPU measurement and Folio has no energy measurement on any route.                                                                                                                                                                                                                                                                                                                                                                                                                                            | Not claimed; energy is open                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| 7x on managed Workers needs a small serial fraction. Nothing here shows it, and nothing here proves a 1.6x ceiling either.                                                                                                                                                                                                                                                                                                                                                                                                                     | Not claimed in either direction                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   |
| Node's 7.519x remains a synthetic kernel result.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                               | Machine-core coverage now recorded: core 6/12, lifted region 0/1, process artifact 63/188; three real process-memory calls exact. Full process and CMS speedup remains unmeasured.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| The managed snapshot backend still needs its canonical heap to fit its owner.                                                                                                                                                                                                                                                                                                                                                                                                                                                                  | Page leases/writeback now implemented and locally tested with native spans. Transparent arbitrary-Wasm paging, remote owner adapters and durable recovery are still required for a managed capacity fallback.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| Browser Run has no JSPI in the measured managed configuration.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                 | Counted-loop automatic extraction implemented and deployed; general CFG continuation lowering remains open. Separate product and allowance limits still apply.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| No automatic PHP speedup exists on any backend. Explicit speedups do: independent tasks on private contexts (7.65x) and a baked boot image (72% off a first request).                                                                                                                                                                                                                                                                                                                                                                          | Open. Ten userland workloads (n=20) and the Drupal render (n=10) dispatch zero workers on Node, on an M2 Pro and not the rig. Closed: existing regions on builtins and host `runAll` over exported hash updates, and indirect-call specialization to pure targets and forking a Drupal context by Wasm memory copy. Open: private stack slices (ceiling 1.12x on the profiled render), speculative controller loads, shared heap, an automatic recognizer for the explicit task API.                                                                                                                                                                                                                                                                                                                                                                                                                              |
| Independent PHP requests: do they scale, and does Folio add to that?                                                                                                                                                                                                                                                                                                                                                                                                                                                                           | Shown for concurrent requests, not for work inside one request. Ryzen rig, n=20 (CPU endpoints) and n=10 (Drupal render): 7.06x median at eight instances for the Drupal render (min 6.69), 5.1x to 7.7x for the CPU endpoints, tail latency 14% above single-request at eight. Folio arms run the original module (the admit plan has no region) and match native at 1.00 median. Not shown: any gain from Folio, any parallel work inside one request, energy. Instruments `php-contexts.ts`, `php-concurrent.ts`; results `php/requests/`.                                                                                                                                                                                                                                                                                                                                                                     |
| Does the uncached Drupal render contain independent sibling work for a parallel mechanism?                                                                                                                                                                                                                                                                                                                                                                                                                                                     | Not found under the task rung for one-parent sibling sets: ten sets, best 1.004, with the profiler's four controls passed on three traces each. The binding dependence is heap value flow between consecutive siblings (render arrays and return values). Not shown for unions of sets across parents, sets under 2% of the work or with a refcount matcher; the fine trace is n=1, owner nodes keep program order, and the model treats the allocator, the cycle collector buffer and the object store word as private context state, an assumption added until the Twig control passed. Open.                                                                                                                                                                                                                                                                                                                   |
| Is the work-span profiler a valid instrument?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  | Controls pass at the task rung: 8 sha256 chains 7.97 (expected 7.2 to 8.8), dependent chain 1.000, Twig arrays 7.05 (a zero overhead bound above the measured 4.51x), shared variable 1.000 with its validation failing. The 817,245 stack edges in the first ladder were reads of words a chunk had written itself and caller code charged to the last callback, not dead stack. Open: a refcount matcher, an allocator epoch model, a rig run of the fine trace.                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| How much of the uncached Drupal render is independent of the PHP thread?                                                                                                                                                                                                                                                                                                                                                                                                                                                                       | At most 8% (ROM inflate), plus 2% SQL that PHP triggers, plus 12% lazy compile in a cold process that V8 already spreads over background threads. About 90% is PHP execution on one thread with no independent unit identified. Zend compilation is 22% to 33% of the `off` render (112 to 166 ms of 508 ms, n=20 and n=5 contexts), so execution that no cache removes is about 296 to 350 ms. See "Work Inside One PHP Request".                                                                                                                                                                                                                                                                                                                                                                                                                                                                                |
| Does an explicit task boundary overlap real PHP work inside one request, and does automatic extraction?                                                                                                                                                                                                                                                                                                                                                                                                                                        | Explicit API shown, not Folio: 8 independent operations on private contexts run 7.58x (sha256 chains), 7.63x (compression), 6.77x (serialize), 4.51x (Drupal render arrays through Twig), 3.99x (mixed), 2.14x (preg with a 37% serial setup) at 8 workers against untouched native PHP, n=20 per arm on the Ryzen rig, outputs equal in all 840 samples, process CPU ratio 1.01 to 1.13 (1.32 for 1 ms tasks). Automatic extraction not shown: 0.0% of dynamic `call_indirect` targets in a Drupal render are pure, 70.6% of calls go through one site with 461 targets, and cloning a Wasm memory costs 40 ms per fork and fails for Drupal (0 of 5). Open: a PHP-source or bytecode recognizer feeding the task contexts, and what share of real Drupal work such a pass could mark independent.                                                                                                               |
| How parallel is an uncached Drupal render under a stated set of removed dependence classes?                                                                                                                                                                                                                                                                                                                                                                                                                                                    | Measured once per shape on a laptop in IR nodes executed: 291,151 userland invocations, 7.7 G nodes. Spawn and join only gives 20.4, every recorded conflict gives 1.000, and the rungs after M1 are invalid because 817,245 stack read-after-write edges join unrelated invocations; with that check ignored they stay at 1.000 (static binds, then heap) and speculation falls to 0.882 from replays. M4 equals M3 because 0 refcount tags were verified. The sha256 chains give 7.97, 1.000 and 1.000 against the measured 7.58x of private contexts: no agreement, and the model keeps shared static and heap words that private contexts copy. One input per shape, no time, host calls free, 8-byte granules. Open: a dataflow-aware refcount matcher, an allocator epoch model, silent-store removal, finer than whole-call segments.                                                                      |
| Is the work-span trace affordable?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                             | Counter mode costs 4.6x and the full trace 150x to 169x (about 150 s) on the Drupal render, with 48.1 M merged intervals, 2.3 M nodes and 18.5 M edges at 8-byte granules; interval merging per segment kept the trace inside memory without sampling or caps. Not measured on the rig or for other inputs at full size.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| The consumer harness found no consumer speedup, and Folio no longer slows the consumers it cannot split.                                                                                                                                                                                                                                                                                                                                                                                                                                       | Before static admission tinyimg, the Linux process artifact, the machine core and a serial recurrence ran 0.0002x to 1.0x of native with up to 14,892x the CPU. Now none has an admitted region and each runs the original module at 0.96x to 1.03x with a CPU ratio near 1 (tinyimg, process ABI, serial recurrence and PHP, n=20 to 60, M2 Pro, not the rig). The kernel control keeps 7.48x at eight workers against 7.41x for the old build (n=40). On the 21-kernel independent corpus default admission also dispatches no worker. Missed: the machine core ready queue at 0.052x per call, where each call is about 34 ns and `Folio.run` adds about 0.65 us. The 200,000 threshold is calibrated on one machine and gives up speedup for independent regions of 15k to 200k units. Open: the same calibration and paired rerun on the Ryzen rig.                                                          |
| A Free plan run of the harness or of PHP was not made.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         | Resolved for the platform. Browser Run on the free account runs the paired harness (n=30): kernel control 3.6x at four lanes, process ABI and tinyimg 0.97x to 1.01x through the serial path, outputs exact, CPU not measurable in a page. The original PHP module and the 55.8 MiB prepared set both deploy (startup 1 to 3 ms) and the original boots and runs PHP workloads with exact output in a Durable Object. Refused: a booted interpreter plus the prepared set in one isolate (`exceededMemory`), and the documented 128 MB is not the observed isolate boundary (184 MiB of buffers, 230.4 MiB of PHP memory, n=1). Open: any deployed PHP speedup (Folio's PHP route adds nothing), an executed prepared coordinator on the target, and the same harness on the managed Durable Object backend. See "Free-Account Consumer Harness and PHP Platform Limits".                                         |
| Does a baked boot image shorten a deployed cold start?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         | Measured on a Durable Object Drupal host (PHP 8.5.2 and 8.5.12): the first request of a fresh site that matches the pack costs 60 to 73% less cpuTime and the serve path after a drop 44% less (n=4 per arm), at 0.71 KiB of bundle growth with the image as static assets. Not shown: the share of real sites whose config equals the pack's, an eviction cost beyond n=2 per arm, what the host's static page serving adds to a page view, a per-site bake, and any gain for a site whose config has changed (it boots plain). Billing: a Durable Object is billed for requests, duration and storage, so the wall time saved is the billed saving; the cpuTime saved is not a billed meter on an object. A local lifecycle cohort (15 paired rounds, 1.90x) and a Free-plan delivery study add to this; see Initializers, Configurations and Lifecycle.                                                        |
| Can a baked image hold no secret?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              | A throwaway key and salt in the bake and a rekey step on replay pass every test, and the real values are absent from the image. The bake request's PHP session id stays in the image and the library does not renew it: the host must set a new id at the start of each request, which a Drupal consumer does and tests (see the Replay-Safety Contract). Open: any other host. The Replay-Safety Contract lists what is renewed, rebound, invalidated and refused. Extension credentials, sockets, transactions and changed drivers are untested.                                                                                                                                                                                                                                                                                                                                                                |
| Does automatic extraction help on independently built programs?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                | No on 21 library kernels from nine projects. Default admission dispatches no worker, and forced admission makes all 11 kernels that receive regions 108 to 45,645 times slower than native. That closes the extraction mechanism on a single call of each kernel. At record level, a loop of independent records, default admission wins on 7 of 30 drivers (1.06x to 2.01x) and an explicit private-context boundary on 26 of 30 (rig, three sessions; see Record-Level Corpus). A database workload speeds up only through a caller-declared decomposition (SQLite shards), and the automatic route refuses SQLite or runs 2.2 times slower. Open: a full application, and automatic discovery of independent task boundaries.                                                                                                                                                                                  |
| Does default admission dispatch a loop in an outside program?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  | Yes for one loop shape, with qualifications. On BLAKE3 over several inputs the iteration route reaches 2.0x to 3.1x on the Ryzen machine and 2.8x to 3.5x on the M2 Pro, against 1.00x without it. Tracking at the host-call price had run that loop 92x slower than native. SHA-256 gains 1.7x to 2.1x with the per-input work in a helper and 1.0x to 1.2x, at 5.8 times the CPU, in the plain loop. LZ4 gains nothing (0.87x to 0.99x), because its output exceeds the undo log. The explicit route reaches 2.5x to 3.3x on BLAKE3. Open: other loop shapes and programs, iterations of unequal size, and an admission rule that anticipates a loop whose iterations track expensively.                                                                                                                                                                                                                        |
| Does forced admission beat automatic admission on the same regions?                                                                                                                                                                                                                                                                                                                                                                                                                                                                            | Not shown. An earlier rig comparison that said yes (the 6502, 1.96 against 0.24, same 63 regions) ran the forced arm second in one process and inherited the optimized code the automatic arm had warmed. With a fresh process per arm the 6502 is 0.17 forced and 0.53 automatic. Forced does beat automatic on CRC-32 (2.76 against 1.52), MD5 (1.95 against 1.46) and SHA-1 (1.75 against 1.55), because the loop's remaining serial time falls under the 2.5 ms floor after the learning batch. The second-chance option closes that gap and lost on the losers, so it stays off. The inference that V8 shares optimized code between pools of one module was not checked in V8's source.                                                                                                                                                                                                                     |
| Can admission refuse every loop that loses before it pays for a batch?                                                                                                                                                                                                                                                                                                                                                                                                                                                                         | No. Calibrating a tracked iteration before the first batch did not separate winners (ratio 1.0 to 5.8) from losers (3.4 to 6.5), and an exact serial baseline lost marginal winners at every margin tried. After the bound stop, verdict memory and short first batch the wrong-admit slowdown has a mean of 1.79x and a 90th percentile of 2.52x on a loaded laptop, and on the rig the 6502, KissFFT, QOI encode, miniz decompress and AES-CBC encrypt sit at 0.53 to 0.89 under automatic admission. Open: a measured A/B of windows inside the counted batch, and a cheaper per-access track. See Architectural Boundaries.                                                                                                                                                                                                                                                                                   |
| Do xxHash32, xxHash64, xxHash3, LZ4 decompress and Adler-32 speed up under any route?                                                                                                                                                                                                                                                                                                                                                                                                                                                          | Yes, on a route that keeps the records in one shared memory: all five reach 1.7x to 4.9x on the rig (xxHash32 2.7 to 3.6, xxHash64 1.7 to 2.3, xxHash3 2.4 to 3.3, Adler-32 3.1 to 4.9, LZ4 decompress 2.1 to 3.2), exact in every sample, with the caller declaring the records independent and each worker given its own stack. The explicit route that copies each task's records into a private context reaches 0.1 to 1.2 with the default copy (the high end is Adler-32 at 64 records) and 0.5 to 2.2 once the input is posted without a copy and the restore skips the bytes the task rewrites (Architectural Boundaries). No automatic route wins on these five. Coarsening, windows, the summary and second chance each closed as a mechanism. The in-place route is `SlicePool`; open is a combine for the xxHash recurrence and admission that picks the in-place route without a caller declaration. |
| Should the stall guard be on by default?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       | No. Overhead on the rig is 0.9 to 1.2% (BLAKE3), 4.6 to 4.9% (CRC-32), 6.2 to 6.7% (SHA-256) and 8.3 to 11.2% (MD5) of worker time, above the 5% rule. It is required for a module with pointer-chasing loops over shared state, where without it the iteration route hung in 9 of 13 SQLite attempts.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                            |
| Can managed Workers carry the Node iteration result?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                           | Not the shared-memory route: that needs one shared allocation, `Atomics` and threads, which managed Workers lack. Explicit coarse units run on Durable Object lanes with ordered validation or a declared merge: range kernel 1.98x to 2.00x at 65,536 rounds and SQLite shards 2.0x to 9.7x, both exact. Service-bound Worker lanes serialize at 100 ms of CPU per call, and the earlier 2.8x overlap of a 4 ms probe does not reproduce. Per-record dispatch on a lane costs 17 to 29 times the serial time, so loops of small records do not transfer (Managed Corpus Transfer). Open: bounding a general region's footprint before it runs, CPU and price per completed operation, and more than one account and location.                                                                                                                                                                                    |
| Do explicit independent operations on private contexts speed up the same kernels?                                                                                                                                                                                                                                                                                                                                                                                                                                                              | Yes, with a caller-named boundary: 18 of 21 reach 2x or more under learned-page reset and 8 of 21 under the checkpoint reset (Ryzen, eight workers). The eight-worker arm varies by up to 1.5x between runs of the same machine. Not shown: discovery of the boundaries, or any result on a full application.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| Does adaptive routing belong in the default?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                   | Not shown. It recovers native speed on two synthetic repeated-shape entries (0.62x to 0.99x of native) and is off by default. Open: a consumer whose call shapes repeat.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| Can a managed owner keep in-memory state between requests?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     | No. State is replaced between separate requests with the object identifier unchanged, and none of 56 direct calls inside one invocation lose state. Open: why owners that run the workload themselves lose state after a 65 second wait.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                          |
| Is any figure replicated beyond the two measuring machines?                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    | No. Timing comes from a Ryzen 9 9900X and an Apple M2 Pro, and bootstrap intervals cover paired rounds inside one run. Open: a third machine.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                     |
| The stream certifier proves GF(2), Z/2^w and two-residue folds and an in-place byte rewrite. Blocked checksums (zlib's Adler-32), state held in linear memory, imports, writes that do not read the byte or go through a second pointer, and a value of the rewrite beyond its consistency with the fold are outside it, and a refusal says nothing about the function.                                                                                                                                                                        | Open                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| The certifier had two adversary rounds and two code reviews, all by the author's model family, and each found a false certificate that is now fixed. Its ground truth is sampled execution and it has no formal verification, so a certificate is evidence of a proof by a checker that may still have bugs.                                                                                                                                                                                                                                   | Open                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                              |
| The certified route's speedups come from six compiled kernels and one bitwise CRC-32C probe on one rig, and their session ranges at eight workers reach 2x.                                                                                                                                                                                                                                                                                                                                                                                    | Reporting rule                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| The 101 library and probe tests in the earlier record came from a log that was read and not re-run by the auditors. The current gate is listed under Reproduction and Verification.                                                                                                                                                                                                                                                                                                                                                            | Superseded                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |

Free and Paid show no measured difference in memory semantics, and nothing here argues that
upgrading changes the cross-isolate barrier.

Limits added by the v1.1 work:

| Question                                                                                                                 | Status                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |
| ------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Do the review of the harnesses and the review of the claims in this release come from outside the author's model family? | No. A model of the author's family reviewed the harnesses and the claims, as it wrote the checker, the verifier, the ownership checker and the router. No person or other model reviewed them. Open                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| Does the stream verifier prove the certificate for all lengths and pointers?                                             | No. It checks lengths 0 to 80 and a short list up to 1,000, seven pointer placements and the declared memory size. 18 identity-store modules still disagree with the checker, pinned by a test. Open                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| Does ownership certify the allocator drivers of the corpus?                                                              | 6 of 10 development drivers certify, and the locked line was 8, NOT MET. Each remaining driver needs a program-specific invariant. `qoa-encode` and `miniz-compress` are true violations. Every final-corpus driver uses the shim's arena allocator, so the window route is expected to certify none of them. Open                                                                                                                                                                                                                                                                                                                                                        |
| Are the six certificates audited on the shipping tree?                                                                   | No. The audit before red team round 2 read 0 accepted-and-wrong over about 15,900 mutants, and round 2 then found three classes it had missed. Round 3 then found four more before the freeze. The checker is fixed for all seven and now reads `folio-ownership-2`. The re-audit on the frozen tree found no accepted-and-wrong module, but its accepted counts equal the old tree's in every family, so those families do not test the new refusals. Rules added late have no adversary round. Two loop-test shapes and the premise that record pointers stay inside their regions stay open, and the router and not the checker would have to enforce the second. Open |
| Which tables used the qoi modules built with `ARENA=65536`?                                                              | The corpus, boot and memory studies that name the qoi drivers: forced admission, slice pool census, record-level rig, kernel results, admission estimator, contexts, held-out workloads, reset policies, default entry repeat, boot corpus, initializer repeat and large arena. Each is labelled or remeasured. The qoi modules changed from `79abe333`, `ba2e79da`, `ad377d84` and `2bb54e07` to `f0764c9c`, `fd031cb1`, `d2c6655f` and `fe9df554`, and no tracked row records a digest, so which rows used old bytes rests on dates. Open                                                                                                                               |
| Does the router meet its development target?                                                                             | Point estimate 1.209 and slowest tenth 0.981 on a quiet rig, interval 1.068 to 1.395, probability of 1.20 or more 0.52, below 1.20 without `qoa-encode` (1.182) and without the prefix route for `sha256-shared` (1.160). The final-corpus gate is NOT MET: router geomean 0.899 on x86_64 and 0.900 on arm64 against 1.20, slowest of the five slowest drivers 0.594 and 0.561 against 0.90, so the development figures above did not carry over. Open                                                                                                                                                                                                                   |
| Is software translation a usable paging mechanism for the PHP render?                                                    | No at default tiering. Per route tau is 1.581 (front), 1.287 (login), 1.088 (admin) and 1.184 (ladder) on a quiet rig, and 1.578 on the Mac. The optimizing tier reads 0.874 and cannot be set on Workers, so it is exploratory. Closed as mechanisms: per-access translation and static check elision on this module. Open: late switching with retry on kill, and designs that remove the test                                                                                                                                                                                                                                                                          |
| Does the managed page plane meet G-E2?                                                                                   | No on days 1 and 2: dense p90 fails because failed attempts and a 1,012 s call count as over, the unpaged pair reads 5.8x, and the time model misses chase. Day 3 was pre-registered and not run, and the supplementary Paid day misses the day 3 model on 3 of 8 cells. The 1,012 s call has no found cause. Open                                                                                                                                                                                                                                                                                                                                                        |
| What is the translated module's memory fit on Workers?                                                                   | Unmeasured. The documented 128 MB and the measured kill line of about 203 MiB are unreconciled, and the platform meter reading is the measured one. Open                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                  |
| Does any deployed fix complete the failing Thunder routes?                                                               | No. Closed mechanisms: the idle module charge, retained buffers, boot garbage with a directory cache, and committed heap as the meter's basis. The guarded 4 MiB stack is safe locally and not shown on the platform at n = 2 to 3 per arm. Paged PHP is exact and priced locally and was not deployed. On 21 November a deployed A/B of committing before an alarm move showed more storage resets than the old path (11 of 150 against 1 of 150), and a `memory.grow` governor turns an oversized request into a failed one with the memory unchanged. The objective is NOT MET and open                                                                                |
| Does handing a dropped memory to the next guest lower the memory an isolate holds?                                       | It removes the second heap and does not shrink the first. On a deployed farmOS every reset after a drop found the old 93 to 113 MB heap alive; with the memory reused the isolate holds one, at speed 0.984 and 0.995 against the defined-memory binary (A/A 0.998). A 100 MiB machine restored exact 6 of 6 into its predecessor's memory and 0 of 6 into a new allocation. A reused memory keeps the largest size any guest gave it, and the pool reaches only its own isolate. See Reusing a Dropped Memory                                                                                                                                                            |
| Do the unit counts of this report describe the release tree?                                                             | The unit project has 101 spec files. The last complete run on the release tree, on 12 November, passed 1,496 tests in 101 files. The run on 10 November passed 1,151 tests in 72 files, before the final ownership changes                                                                                                                                                                                                                                                                                                                                                                                                                                                |

Limits added by derived memory:

| Question                                                                       | Status                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                      |
| ------------------------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| Can a running guest's heap be held derived behind its own loads and stores?    | Yes, through a translated module and a pager. Nothing traps when a page is missing, so the module is rewritten to check every access. The PHP interpreter then ran a 238 to 334 MiB heap in 22 MiB of frames plus a derived pool with the same output in Node, and a Thunder cache flush completed exactly at 512 frames on Drupflare's local workerd. Open: the platform meter, the module's compiled size, and time (tau 0.2 to 0.7 on the synthetic program, about 2 to 3 on the flush).                                                                                                                                                                                                                                                                                                                                                                                 |
| How much memory does a derived holder add on the PHP trace?                    | A 133 MiB heap holds in 29.2 MiB as zstd blocks and 28.6 MiB as the smaller of blocks and per-page frames, so the form matters by 2%. Three times total expansion needs about 6% of the heap resident, at about 11 extra requests at the median. Time is a cost, lowest for blocks.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                         |
| How much smaller than the plain store does the checkpoint store hold?          | 4.76x byte-weighted and 4.57x at the chain median, and it writes 6.87x and 8.03x fewer. The varbase chains hold 3.3x.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                       |
| What does a restore into a smaller memory save after the guest regrows?        | Measured on the platform for stock Drupal, five routes, five drives per arm, reported by the Drupflare session. At the median the meter reads 79.4 MiB against 104.1 on the front route (24.7 recovered), and 118.8 against 125.0, 135.3 against 142.1, 142.9 against 144.1 and 125.6 against 128.6 on four admin routes (1.2 to 6.8 recovered), at 0.87 to 1.08 times the wall time. A restore whose route ended small (44 to 52 MiB of linear memory) reads 25 to 40 MiB under the control. A restore that regrew to 64 MiB reads the same as the control, which happened on 9 of 15 drives of the three lighter routes and on all 10 of the two heaviest. Only the front route clears 16 MiB. The meter moves in steps and sits 35 to 85 MiB above linear memory. Thunder has not been run. Only the top chunk returns, so heavy boundaries save 1.2 to 2.8 MiB locally. |
| Does the derived codec change a request's latency on a platform?               | Not measured. The owner replay reports codec time against an adapter mean that is itself indicative.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                        |
| Does a Thunder route recover 16 MiB of metered memory within 1.25x the median? | Measured once on the platform for one Thunder install with the restore arm, five drives per arm per route, reported by the Drupflare session. Only admin passes the rule: 22.1 MiB recovered at 0.99 times the wall time. The control on admin is bimodal (135, 106, 106, 131 and 125 MiB against 102, 100, 103, 104 and 104 for the restore), and without the first control drive, which carries spare memory over from the previous route, the recovery is 12.8 MiB. The other routes recover 4.3 MiB (front), 12.3 MiB (performance), 0.7 MiB (admin-config) and -3.9 MiB (admin-modules), and the last two end at 65 to 67 MiB of linear memory in both arms. The boundary was a light front page (486 pages, 30 MiB), a smaller restore than the earlier local batches. Production placement (D20) is not measured.                                                    |
| Does a discovered or specialized predictor beat the catalog at runtime?        | Not run (D17). The search cleared at most 1.9% net on held-out families.                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                                    |

Work that the evidence points to and no row above closes: general browser extraction without JSPI,
transparent distributed paging with durable recovery, automatic parallelism inside an ordinary PHP
request, and complete consumer process and effects integration. The task and reset results do not
close these.

---

## Reproduction and Verification

From the repository root, with Node 26 on `PATH`, Bun, and an LLVM toolchain with `wasm-ld`:

```sh
bun install
bun run build:c
bun run typecheck
bun run test
bun run test:integration
bun run build
node examples/basic.ts
bun scripts/analyze/run.ts
```

`bun run build:c` compiles the four C fixtures in `tests/c/` with the existing freestanding
LLVM and clang flags, without Emscripten. Builds strip `node_modules/.bin` from `PATH` because
binaryen's `wasm-opt` there changed a 511-byte fixture into a 458-byte one; a regression test
covers it. Measurements run on the Ryzen rig through `scripts/rig/run.sh`, which holds the timing
lock and applies `nice 19` with a fixed CPU mask. Local probes and the live deploy:

```sh
node experiments/cloud/host-probe.ts
node experiments/cloud/local.ts
node experiments/managed/prepare.ts
node experiments/managed/local.ts
node experiments/deploy.ts managed
node experiments/cleanup.ts NAME KIND
```

Live deploys read `FOLIO_CLOUDFLARE_ACCOUNT_ID` and `FOLIO_CLOUDFLARE_API_TOKEN` (falling back to
`FREE_CLOUDFLARE_*`), snapshot the account's scripts, namespaces, KV, R2 and D1 first, and compare them afterwards.
Free plan consumer harness: `node experiments/consumer/prepare.ts` and `node experiments/consumer/php/prepare.ts`
stage the assets, `node experiments/consumer/local.ts CONSUMER PAIRS OUT.json` runs the page in a local
Chromium, `node experiments/deploy.ts consumer|php|prepared` deploys, measures and tears down, and
`experiments/consumer/analyze.ts` and `experiments/consumer/php/analyze.ts RUN OUT.json` write the summaries.
Storage-reset arms: `experiments/alarm-discipline/` (`bare.ts` against the deployed `worker.mjs`, and `ab.ts` with `analyze.ts` on a Drupal site that meets the contract in its README). Growth governor: `PHP_WASM=... PHP_GLUE=... PHP_BASE=... node experiments/growth-governor/php-grow-cap-check.mjs ARM LABEL`.
Real-artifact comparison: `node scripts/probe/integration-probe.ts TINYIMG.wasm MACHINE-CORE.wasm`.
Consumer harness: `node scripts/probe/consumer.ts scripts/probe/consumers/tinyimg.ts OUT.jsonl 20 1,2,4,8`
(`FOLIO_OLD_BUILD=1` adds the archived pre-admission build), then `bun scripts/analyze/paired.ts SET FILE.jsonl`.
Admission: `node scripts/probe/admission-calibration.ts OUT.jsonl`, `node scripts/probe/admission-sites.ts OUT.jsonl CONSUMER.ts...`
and `bun scripts/analyze/admission.ts SET`. PHP: `FOLIO_CONSUMER=... node scripts/probe/php-workloads.ts OUT.jsonl 20`,
`php-render-pairs.ts` and `purity-census.ts MODULE.wasm OUT.json`. Regeneration, runtime and SQL checks: `FOLIO_CONSUMER=... node scripts/probe/php-regen.ts OUT.jsonl PAIRS WIDTHS NODES` (on the rig through `scripts/rig/php-regen.sh SET NAME`), `tasks-runtime.ts`, `workerd-concurrency.ts DIR PAIRS` and `php-sql-census.ts OUT.jsonl UNITS`; `bun scripts/analyze/run.ts` writes their summaries. Concurrent PHP: `FOLIO_CONSUMER=... node scripts/probe/php-concurrent.ts cpu|drupal OUT.jsonl`, `php-concurrent.ts memory OUT.jsonl cpu|drupal native|folio COUNT` and `drupal-breakdown.ts OUT.jsonl`, on the rig through `scripts/rig/php-concurrent.sh SET` and `drupal-breakdown.sh SET`, then `bun scripts/analyze/run.ts`. Work inside one request: `FOLIO_CONSUMER=... node scripts/probe/php-compile.ts OUT.jsonl 20 5`, `php-intra.ts OUT.jsonl 20 1,2,4,8 [WORKLOADS]`, `indirect-sites.ts OUT.jsonl 3` and `php-snapshot.ts OUT.jsonl 20`, on the rig through `scripts/rig/php-intra.sh SET` (steps `compile intra intra-drupal snapshot`).
The iteration route studies run through `scripts/research/iteration-diff.ts`, `iteration-admission.sh`, `blake3.sh`,
`lz4.sh`, `sha256.sh` and `grain.sh`, and the ordinary-lane probe through `node experiments/rpc/prepare.ts` and `node experiments/rpc/run.ts`
(with `FOLIO_RPC_MODE=transfer` for the transfer measurement) on a Free account. The managed lane
studies run from `experiments/concurrency`, `experiments/ranges` and `experiments/sqlite-lanes`
(each README holds the commands and the price estimate to make before a run), and
`scripts/research/lane-evidence.ts` exports a raw run to `results/managed/` with the account,
credential, address and host fields removed. The record-level corpus runs through
`scripts/research/c21-kernels.ts`, `c21-bench.ts`, `c21-rig.sh` and `c21-arms.sh` (the C21 section of
`scripts/README.md`), the stall-guard overhead through `scripts/research/stall-overhead.ts`, and the
exact chunked recurrences through `src/execution/fold.ts` (`tests/unit/execution/fold.test.ts`).
The scaling record is `results/execution/scaling/`: 207 raw samples, a deterministic summary, the runner
log and the exact measured `source.tar.gz`. The final placement run keeps 56 measured samples and
16 warmups in `results/execution/placement/`. `results/verification/core/result.json` and
`results/verification/managed/result.json` index the earlier gates, with their logs beside them.
The summaries in `results/*/summary.json` regenerate byte for byte from the raw samples with
`scripts/analyze/`, apart from the row order of `results/memory/sharing/summary.json`, which sorts
its input files.

Current gate on Node 26.8.2 (run 2026-11-02): typecheck passes for the library and eight experiment
projects (`cloud`, `managed`, `browser`, `consumer`, `rpc`, `ranges`, `concurrency` and
`sqlite-lanes`), `prettier --check .` is clean, and the library builds with `tsc -p
tsconfig.build.json`, including the fold and slice modules. The unit project ran **925 tests** in 56
files on 2026-11-04 (after the residue ring, the in-place output proof and the third review; all passed). It now has 101 spec files. The last
complete run on the release tree, on 2026-11-12 on Node 26.8.2 with `vitest run --project unit`, passed 1,496 tests in 101 files in 50 s (the log is not part of the repository). The run on 2026-11-10 passed 1,151 tests in 72 files, before the final ownership changes.
An earlier full run on 2026-11-03 (911 tests) had one timing-sensitive iteration probe test fail, and
two of five later runs of its file failed one such test, a different one each time; the other three
passed all 125 tests. They failed while the machine was running other work and the cause was not
isolated. The integration project ran
**23 tests** in 6 files, against the local workerd (892 in 61 files under `vitest run --project unit
--project integration --coverage` on 2026-11-02, with 869 unit tests then). Coverage on that run is
91.89% of statements, 87.57% of branches, 94.83% of functions and 93.79% of lines; `slices/worker.ts`
runs in a worker thread outside the coverage provider's realm, like the other worker files. The corpus
lanes project (`experiments/corpus-lanes`) is not in the typecheck script because it imports a
generated artifact that needs the corpus build. The seven examples in `examples/` run on this tree, `examples/slice-pool.ts` among them.
`examples/basic.ts` reports four workers and four
native-shared regions with zero replays and fallbacks, and `examples/iteration.ts` reports 31 dispatched
iterations, no replay and digests equal to the serial run. The generated documentation builds with
0 errors and 137 nonfatal documentation warnings. The integration project runs the host probe, the capability probe
and all 39 managed rows in local workerd (1.20261019.1). `worker.ts`, `browser/worker.ts`,
`iteration/worker.ts` and `slices/worker.ts` run outside the coverage provider's instrumented realm.
The dedicated Free plan browser extraction deployment passed and restored its baseline; the general
e2e workflow itself was not dispatched during this work. The real PHP/Drupal probe is additional
consumer evidence outside these tests. The compiler, runtime, probes and the pre-fix
extractor are retained in `results/compatibility/sources/source.tar.gz`, which also holds the
first copy of the Drupal harness that `scripts/probe/php-render.ts` replaces.

Evidence accounting comes from `node scripts/research/evidence.ts`. The index in `results/index.json`
preserves 315 historical artifacts (21,297,310 bytes) unchanged. The verifier checks 89 studies and
1,332 artifacts (124,560,209 bytes): 87 `manifest.json` records and the 2 `artifacts.json` records of the
boot configuration and lifecycle studies. The v1.1 exports added twelve studies: the stream verifier and
the fourth adversary round under `results/certification`, and under `results/execution` the ownership slice gates, the slice rig,
the cursor adversary, the router development sweep, memory equality and development ablation, the translation tau rig and check elision, the free-plan ladder days and
the external applications. Eleven studies were added after the eleven below: the split
sensitivity, checker red team, real-loop census and stream certifier studies under
`results/certification`, and the footprint, one-pass summary (with its repeat and its arm64 run),
break-even, certified-route cost and widened certified-route cost studies under `results/execution`. The eleven v1.1 studies (lane concurrency, range lanes,
sharded SQLite lanes, the record-level rig, the stall guard overhead, the boundary-state rig runs,
the explicit route copy cost, the slice pool census, the admission estimator, the held-out
workloads and the native baseline) carry manifests written by
`scripts/research/export.ts --manifest`, so their bytes and hashes are inside the same gate.
`results/execution/source/manifest.json` lists sources under another schema and is not a study.
`--summaries` compares 203 summary files and finds all equal. The earlier split (175 regenerated from raw samples and 8 lane studies' exporter output that the comparison copies unchanged) was not recounted for this release, and the translation tax summary has no regenerator in `scripts/analyze/`, so its generator run is the check that covers it. The published v1.0.0 package resolves to
`b2b67f8f9656ee50c22f44941a6b831a39a77123`. The studies of the Independent Corpus section run through
`scripts/research/` (see its README), most of them on the Ryzen rig through `matched.sh`,
`backing.sh` and `focused.sh`.

Rig footprints on the Ryzen rig stayed small (control 752 KiB, placement 1020 KiB, the earlier rigs
200 to 264 KiB), with 133 GiB free on `/` and over 25 GiB of available RAM afterwards. No server
setting, package installation, unrelated service restart or protected mount access was involved.

The derived-memory studies under `results/memory/derived-*` are summarized by `node scripts/analyze/derived.ts`, which also writes their manifests, and verified by `node scripts/research/evidence.ts`. `bun run build:derived` rebuilds the two embedded Wasm modules from `experiments/derived-engine/wasm` (it needs `clang` and `wasm-ld`), and a unit test fails when the embedded bytes are not the output of a compiler recorded in `source.json`. The engine's own gate is `make CUDA=1 test-all` in `experiments/derived-engine` on Linux. The chain, fidelity and owner runs ran on the Ryzen rig through Node 26 against read-only copies of the imported chains, and their READMEs list the commands. The rig has no `wasm-ld`, so three unit files that compile C to Wasm do not run there; every other unit and integration test, the build, the surface check, the analyzers and the evidence check did.

---

## Related Work

Two surveys read the closest systems and one searched three of the mechanisms. The papers were read as page images or text copies unless a line says otherwise, and no figure below was cross-checked against a second copy. A negative search result means no match in the queries run, and it is not a claim of priority.

| Dimension         | Perspective [25]                                                   | Privateer [26]                                 | Yusuf et al. [27]                      | APOLLO [28]                              | Folio                                                                    |
| ----------------- | ------------------------------------------------------------------ | ---------------------------------------------- | -------------------------------------- | ---------------------------------------- | ------------------------------------------------------------------------ |
| input             | C and C++ source in LLVM                                           | C and C++ source plus a runtime                | native binary at run time              | LLVM IR of C source                      | unmodified Wasm binary                                                   |
| independence      | speculation-aware memory analysis and profile assertions           | object profile, separation by heap tag         | runtime binary analysis and profiling  | online profile builds a prediction model | compiler finds regions and loops; a caller may declare calls independent |
| validation        | heap checks and per-access logs for what the planner cannot remove | shadow byte per private byte, separation check | loop exit points, no memory check seen | predicted address ranges and values      | byte-granular tracking, undo log, ordered validator                      |
| rollback          | checkpoint                                                         | checkpoint                                     | phase                                  | chunk backup                             | undo log to the conflicting iteration, replay                            |
| profitability     | compile time, fixed-cost planner                                   | compile time, from a profile                   | abstract interpretation of the loop    | model build and code generation succeed  | measured at run time from the first tracked batch                        |
| reported headline | 23.0x geometric mean, 12 programs, 28 cores                        | 11.4x, 5 programs, 24 cores                    | 2x to 3x, three Polybench kernels      | no headline speedup read                 | see the corpus sections                                                  |

Perspective is the direct pressure on the tracked route. It reports 23.0x on 28 cores against 11.5x for Privateer in the same run (the Privateer paper itself gives 11.4x on 24 cores) and attributes the gain to minimizing unnecessary memory access monitoring and checks through planning, selected transforms and a lightweight runtime, with cheap speculative assertions also named as a source. Folio tracks every access of an unmodified binary during the run and validates each region once, in order, at commit, so a planner that proves a loop private would remove most of what Folio pays. The slot-private windows and the in-place slice pool are small steps toward that, and the 7 of 30 automatic winners show how far the tracked route is from it. Privateer already used a shadow byte for every private byte, so the per-byte tracking is not new. Folio adds the binary input, the undo log with replay in iteration order, and the Wasm and V8 setting. Yusuf et al. speculate on binaries and validate by loop exit, with no memory check seen in the pages read, so binary speculation is not new in kind; the surviving claim is unmodified Wasm over isolates with one shared memory and byte-exact validation. Perspective has public [CPF source](https://github.com/PrincetonUniversity/cpf) and an archived [evaluation artifact](https://zenodo.org/records/3606885). Their source instructions and archive listing were verified, but neither was built or run for this evaluation. There is no head-to-head run against Perspective, Privateer or the binary work here; the native parallel-for baseline is the only source-level comparator.

APOLLO profiles its first chunk of iterations for addresses and trip counts, not time, and its next step is whether a model builds. Perspective and Privateer decide at compile time. The closest run-time decision that measures time is an Oracle patent [34] that compares measured parallel and serial times per iteration; it was read through its description and the start of its claims, which normalize measured times per iteration across invocations, and its claims were not read in full. No work found measures a first tracked batch and decides on the ratio. The admission-quality scoring in the corpus section shows that claim is weak on this corpus: a threshold on measured serial work picks the same winners.

Janus [30] runs private per-thread storage on binaries with static analysis and run-time checks, so the private stack of the slice pool has a binary precedent. The slice pool drops the checks and leaves independence to the caller, with an optional serial audit; no work with that combination was found. Mytkowicz et al. [31] enumerate start states for finite-state machines and Qiu et al. [32] speculate with ordered validation and name serial validation as their bottleneck, which is the structure of Folio's ordered check. Self-adjusting computation [33] propagates changes through a recorded computation. The recorded-boundary route is a persisted, hash-chain version of those ideas with early cutoff on equal end state; no match was found for that form, and the validator's share of wall time at eight workers is not measured here.

Derived memory sits beside page-granular compressed memory, snapshot systems and checkpoint compression. Google's far-memory system compresses cold OS pages with LZO and reports a median ratio of 3x with a spread of 2x to 6x, 31% of cold memory incompressible, and decompression at 6.4 us at the median and 9.1 us at the 98th percentile [47]. Meta's TMO reports savings of 20% to 32% of total memory across millions of servers, and 7% to 12% of resident memory through a compressed backend across five applications [48]. Both work at the OS page with one compressor and decode on first touch. zswap stores same-value pages with a zero length [49]. Zippads compresses objects of 128 bytes or less and reports a 1.63x higher ratio than a compressed-hierarchy baseline in simulation [46], at a different layer from a page. REAP reports that more than 97% of the pages of 7 of 10 serverless functions are identical across invocations and stores the working set without compression [50]. Hou et al. delta-compress dirty pages against the previous checkpoint interval and report up to 92% traffic reduction on one workload and little on another at one-second and longer intervals [51]. None of these six stores a per-page choice among zero, module image, earlier version, word delta, zstd and raw, and none restores a heap into a smaller memory. That is a statement about these sources, not about the field. The papers were read as text extractions and no figure was cross-checked against a second copy; [49] was read through a summary and gives no figure.

## References

Numbers appear in order of first use. Sources with a pinned commit or tag name it.

[1] Node.js, `node_messaging.cc` sender, v26.10.0: <https://github.com/nodejs/node/blob/v26.10.0/src/node_messaging.cc#L371>

[2] Node.js, `node_messaging.cc` receiver, v26.10.0: <https://github.com/nodejs/node/blob/v26.10.0/src/node_messaging.cc#L196>

[3] V8, backing-store lifetime contract, as vendored in Node.js v26.10.0: <https://github.com/nodejs/node/blob/v26.10.0/deps/v8/include/v8-array-buffer.h#L40>

[4] V8, "WebAssembly JavaScript Promise Integration": <https://v8.dev/blog/jspi>

[5] L. Hammond, M. Willey and K. Olukotun, "Data Speculation Support for a Chip Multiprocessor" (the file name says ASPLOS 1998; sections 3 and 4 read in full): <https://ppl.stanford.edu/papers/hydra_ASPLOS98.pdf>

[6] Cloudflare, Durable Objects pricing: <https://developers.cloudflare.com/durable-objects/platform/pricing/>

[7] Cloudflare, Workers timing behavior: <https://developers.cloudflare.com/workers/runtime-apis/performance/>

[8] workerd, `jsg/ser.c++`, commit 781048b: <https://github.com/cloudflare/workerd/blob/781048bc05cb205c92e503c1062ef3266ab959b5/src/workerd/jsg/ser.c%2B%2B>

[9] workerd, `api/worker-rpc.c++`, commit 781048b: <https://github.com/cloudflare/workerd/blob/781048bc05cb205c92e503c1062ef3266ab959b5/src/workerd/api/worker-rpc.c%2B%2B>

[10] workerd, `api/messagechannel.c++`: <https://github.com/cloudflare/workerd/blob/main/src/workerd/api/messagechannel.c%2B%2B>

[11] workerd, `node/worker_threads.ts`: <https://github.com/cloudflare/workerd/blob/main/src/node/worker_threads.ts>

[12] LLVM, Polly architecture: <https://polly.llvm.org/docs/Architecture.html>

[13] LLVM, runtime checks of pointers: <https://llvm.org/docs/Vectorizers.html#runtime-checks-of-pointers>

[14] P. Kraft, A. Waterland, D. Y. Fu, A. Gollamudi, S. Szulanski and M. Seltzer, "Automatic Parallelization of Sequential Programs" (NewAge), arXiv 2018: <https://arxiv.org/html/1809.07684>

[15] Emscripten, setjmp and longjmp: <https://emscripten.org/docs/porting/setjmp-longjmp.html>

[16] Cloudflare, Workers memory limits: <https://developers.cloudflare.com/workers/platform/limits/#memory>

[17] V8, `wasm-limits.h`, pinned commit 010de10e, function limit (also reproduced by Node 26.8.2): <https://chromium.googlesource.com/v8/v8/+/010de10eb8885dded6f9e71cd2f3d5b376cae6ee/src/wasm/wasm-limits.h>

[18] K. Li and P. Hudak, "Memory Coherence in Shared Virtual Memory Systems": <https://css.csail.mit.edu/6.824/2014/papers/li-dsm.pdf>

[19] M. Burrows, "The Chubby Lock Service for Loosely-Coupled Distributed Systems," OSDI 2006, section 2.4: <https://static.googleusercontent.com/media/research.google.com/zh-CN//archive/chubby-osdi06.pdf>

[20] Cloudflare, Durable Objects in-memory state, including co-tenancy and eviction: <https://developers.cloudflare.com/durable-objects/reference/in-memory-state/>

[21] J. G. Steffan and T. C. Mowry, "The Potential for Using Thread-Level Data Speculation to Facilitate Automatic Parallelization," HPCA 1998 (first page read): <https://users.cs.utah.edu/~rajeev/cs7810/papers/steffan98.pdf>

[22] G. S. Sohi, S. E. Breach and T. N. Vijaykumar, "Multiscalar Processors," ISCA 1995 (first two pages read): <https://ftp1.cs.wisc.edu/sohi/papers/1995/isca.multiscalar.pdf>

[23] P. Rundberg and P. Stenstrom, "An All-Software Thread-Level Data Dependence Speculation System for Multiprocessors," Journal of Instruction-Level Parallelism 3 (the journal index says October 2001, the paper is dated January 2002; first five pages read): <http://www.jilp.org/vol3/rundberg-jilp.pdf>

[24] A. Raman, H. Kim, T. R. Mason, T. B. Jablin and D. I. August, "Speculative Parallelization Using Software Multi-threaded Transactions," ASPLOS 2010 (first five pages read): <https://www-new.llvm.org/pubs/2010-03-ASPLOS-SpeculativeParallelization.pdf>

[25] N. Apostolakis, Z. Xu, G. Chan, S. Campanoni and D. I. August, "Perspective: A Sensible Approach to Speculative Automatic Parallelization," ASPLOS 2020 (pages 1 to 12 read as images): <https://liberty.princeton.edu/Publications/asplos20_perspective.pdf>

[26] N. P. Johnson, H. Kim, P. Prabhu, A. Zaks and D. I. August, "Speculative Separation for Privatization and Reductions," PLDI 2012 (pages 1 to 4 read as images): <https://liberty.princeton.edu/Publications/pldi12_privateer.pdf>

[27] M. Yusuf, M. El-Mahdy and E. Rohou, runtime speculative on-stack parallelization of for-loops in binary programs (IEEE Letters of the Computer Society 2018, doi 10.1109/LOCS.2018.2872454) (pages 1 to 4 read): <https://feng.stafpu.bu.edu.eg/Electrical%20Engineering/836/publications/Marwa%20Yusuf%20Abdelraouf%20Mohammed_LOCS2872454.pdf>

[28] J. M. Martinez Caamaño, "Fast and Flexible Compilation Techniques for Effective Speculative Polyhedral Parallelization," PhD thesis, Universite de Strasbourg, 2016 (pages 64 to 76 read as images; the 20x in section 6.1 is a spread between the maximum and minimum speedup on Needle, not a headline result; the peer-reviewed APOLLO paper was not found): <https://publication-theses.unistra.fr/public/theses_doctorat/2016/MARTINEZ_FERNANDEZ_Juan_Manuel_2016_ED269.pdf>

[29] T. Grosser et al., "Polly - Polyhedral optimization in LLVM," IMPACT 2011 (read in full): <https://polly.llvm.org/publications/grosser-impact-2011.pdf>

[30] L. Zhou and T. M. Jones, Janus, CGO 2019 (first three pages read): <https://www.cl.cam.ac.uk/~tmj32/papers/docs/zhou19-cgo.pdf>

[31] T. Mytkowicz, M. Musuvathi and W. Schulte, "Data-Parallel Finite-State Machines," ASPLOS 2014 (first three pages read): <https://microsoft.com/en-us/research/wp-content/uploads/2016/02/asplos302-mytkowicz.pdf>

[32] J. Qiu, Z. Sun, A. H. Sabet and Z. Zhao, BoostFSM, ASPLOS 2021 (first two pages read): <https://par.nsf.gov/servlets/purl/10222360>

[33] R. Ley-Wild, U. A. Acar and M. Fluet, "A Cost Semantics for Self-Adjusting Computation," POPL 2009 (first two pages read): <https://software.imdea.org/~rleywild/publications/popl09/popl09.pdf>

[34] Oracle, "Runtime profitability control for speculative automatic parallelization," US 8,359,587 B2 (read through the description and the start of the claims; claim 1 is a compilation method, so its run-time claims were not confirmed): <https://patents.google.com/patent/US8359587>

[35] S. Sato and H. Iwasaki, "Automatic Parallelization via Matrix Multiplication," PLDI 2011 (read in full): <https://static.aminer.org/pdf/20170130/pdfs/pldi/ouvrqimgy57rdti1ghtsjn89ovlzqxfk.pdf>

[36] A. Farzan and V. Nicolet, "Synthesis of Divide and Conquer Parallelism for Loops," PLDI 2017 (read in full): <https://www.cs.toronto.edu/~azadeh/resources/papers/pldi17.pdf>

[37] A. Farzan and V. Nicolet, "Phased Synthesis of Divide and Conquer Programs," PLDI 2021 (read in full): <https://victornicolet.github.io/papers/pldi21.pdf>

[38] V. Raychev, M. Musuvathi and T. Mytkowicz, "Parallelizing User-Defined Aggregations Using Symbolic Execution," SOSP 2015 (read in full): <https://microsoft.com/en-us/research/wp-content/uploads/2016/02/143-raychev.pdf>

[39] Liu, Zhang, Zhou, McDirmid, Guo and Moscibroda, "Automating Distributed Partial Aggregation," SoCC 2014 (author copy read in full): <https://www.microsoft.com/en-us/research/wp-content/uploads/2016/02/main-8.pdf>

[40] P. Jiang, L. Chen and G. Agrawal, "Revealing Parallel Scans and Reductions in Recurrences through Function Reconstruction," PACT 2018, doi 10.1145/3243176.3243204 (read: abstract, sections 1 to 4, related work, conclusion and artifact appendix; the artifact is at github.com/pengjiang030/pact2018_artifact, GPL-3.0, last commit 2018-09-04, not built): <https://doi.org/10.1145/3243176.3243204>

[41] Y. Xia, P. Jiang and G. Agrawal, "Enabling Prefix Sum Parallelism Pattern for Recurrences with Principled Function Reconstruction," CC 2019, doi 10.1145/3302516.3307354 (introduction and background read; the evaluation targets GPUs): <https://doi.org/10.1145/3302516.3307354>

[42] A. Morihata and S. Sato, "Reverse Engineering for Reduction Parallelization via Semiring Polynomials," PLDI 2021, doi 10.1145/3453483.3454079 (read: abstract, introduction, sections 2, 5 and implementation, related work on [40]): <https://pldi21.sigplan.org/details/pldi-2021-papers/54/Reverse-Engineering-for-Reduction-Parallelization-via-Semiring-Polynomials>

[43] M. Adler, zlib `crc32.c`, `crc32_combine` through `x2nmodp` (develop branch, read 2026-11-03): <https://github.com/madler/zlib/blob/develop/crc32.c>

[44] L. Labell, J. Chandler and K. Fisher, "Automatic Discovery and Synthesis of Checksum Algorithms from Binary Data Samples," PLAS 2020 (read: abstract and introduction; the rest searched for parallelism and binary input): <https://www.eecs.tufts.edu/~chandler/checksums2020.pdf>

[45] CRC RevEng, version 3.0.6 (README read 2026-11-03): <https://reveng.sourceforge.io/>

[46] P.-A. Tsai and D. Sanchez, "Compress Objects, Not Cache Lines: An Object-Based Compressed Memory Hierarchy," ASPLOS 2019, doi 10.1145/3297858.3304006 (read: full text through a text extraction of the author's PDF)

[47] A. Lagar-Cavilla et al., "Software-Defined Far Memory in Warehouse-Scale Computers," ASPLOS 2019, doi 10.1145/3297858.3304053 (read: full text through a text extraction of the Google-hosted PDF)

[48] J. Weiner et al., "TMO: Transparent Memory Offloading in Datacenters," ASPLOS 2022, doi 10.1145/3503222.3507731 (read: full text through a text extraction)

[49] Linux kernel documentation, "zswap" and "zram": <https://www.kernel.org/doc/html/latest/admin-guide/mm/zswap.html> (read 2026-11-28 through a fetch summary, not the raw page)

[50] D. Ustiugov, P. Petrov, M. Kogias, E. Bugnion and B. Grot, "Benchmarking, Analysis, and Optimization of Serverless Function Snapshots," ASPLOS 2021, doi 10.1145/3445814.3446714 (read: full text through a text extraction of the EPFL copy)

[51] K.-Y. Hou, K. G. Shin, Y. Turner and S. Singhal, "Tradeoffs in Compressing Virtual Machine Checkpoints," VTDC 2013 (read: full text through a text extraction)
