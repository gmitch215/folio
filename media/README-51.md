# Derived-Memory Engine

A measurement engine for WebAssembly linear memory. It collects Wasm binaries at scale, runs them,
snapshots their memory and prices every page under a ladder of representations, from plain zstd to
an oracle that picks the cheapest exact predictor per page. The question it answers is how much of a
program's memory can be derived from something smaller, and what reading it back costs.

It ran once, for 85.5 hours between 2026-11-25 and 2026-11-28, on paisley-park (AMD Ryzen 9 9900X,
NVIDIA RTX 4070). It fetched 96,184 artifacts, extracted 56,852 distinct binaries, priced 78,916
memory snapshots (4,054 GiB raw) and wrote 3,311 objects (433.2 GiB) to a public bucket. The numbers
are in [RESULTS.md](RESULTS.md). Building, deploying and operating it are in [MANUAL.md](MANUAL.md).

These are measurements of what the engine simulated and priced offline. They are not results from a
runtime that serves memory this way. The library builds on them: the page codec, derived checkpoint
stores, holders and extent restore of `@gmitch215/folio/derived` compile from this engine's `codec.c`,
and [Derived Memory](../../docs/studies/derived-memory.md) reports what that implementation measured
on the same chains and on the platform.

## How It Works

One C daemon, with CUDA for predictor search, keeps its whole state in a SQLite database and survives
restarts. Work moves through stages as leased jobs. A failed job retries with backoff; a job rejected
by design ends `discarded` with its reason and is never retried.

| stage     | what it does                                                                                                       |
| --------- | ------------------------------------------------------------------------------------------------------------------ |
| resolve   | turns corpus sources (npm, PyPI via Pyodide, Wasmer, conda, GitHub releases, URL lists, archives) into fetch items |
| fetch     | downloads with resume, size caps and sha256                                                                        |
| extract   | finds Wasm in raw files, archives, base64 text and data URIs; refuses path traversal and archive bombs             |
| static    | parses every module: sections, imports, toolchain, the instantiate image, a MinHash family signature               |
| store     | packs each binary as an independent zstd frame                                                                     |
| codegen   | measures V8 code size per module byte (lazy, Liftoff, TurboFan) on a stratified sample                             |
| dyn       | runs WASI commands in a locked-down container up a fuel ladder and a growth ladder, with a determinism replay      |
| adapt     | runs checked application workloads (adapters) and ingests their snapshot chains                                    |
| price     | prices every live page of a snapshot under every representation and round-trips the winner                         |
| m13       | measures direct access: which bytes read without decoding a page, and at what cost                                 |
| discovery | searches a predictor DSL on the GPU against the pages nothing in the catalog handles well                          |
| analysis  | builds regime ladders, selector and catalog curves and the report, every two hours                                 |
| upload    | seals shards and packs and uploads them to R2 with verification                                                    |

### Families and Splits

Breadth counts more than volume: a hundred applications from different domains say more than a
hundred thousand builds of one library. Each binary's function-shape hashes get a 64-permutation
MinHash; binaries at estimated Jaccard 0.5 or more join one family, and at 0.9 or more a binary is a
near-duplicate. A family hash fixes its split: 70% train, 15% validation, 15% test. Expensive stages
cap work per family. The test split is frozen: discovery and selector training never read it.

### Pricing

Each 4 KiB page is priced standalone and against its parent snapshot. The ladder:

- **raw** and **zstd-1 per page**, the byte baselines;
- **liveness**, with dead allocator ranges removed where an allocator is recognized;
- **exact tiers**: zero, constant, module image, parent page, and sparse or bitmap exception lists;
- **predictors**: temporal, delta, stride, match, lookup, and word-width variants, each with a
  Rice-coded residual;
- **oracle**: the cheapest exact representation per page, an upper bound;
- **selector**: a decision tree trained on train families that picks a representation without trying
  all of them, priced on held-out families.

Every chosen representation is decoded and compared byte for byte. The run verified 40.7 million
round trips with zero failures.

### Discovery

Pages whose best catalog cost is still worse than 2x feed a sample pool (600,000 samples, at most 2%
per family). The GPU evaluates short postfix programs over lags of the current page, the parent page
and the module image, scored by exact coded bits. Search is exhaustive by program size, then beam and
evolutionary. A program enters the catalog only after it wins on validation families, beats its own
decoder cost and round-trips every page it wins. A synthetic lab plants operators the DSL can build
and checks that the search finds them.

### Direct Access (M13)

M13 asks whether a load can read the right byte while its page stays in a smaller form. Direct-access
predictors (affine, quadratic, index xor, periodic tables) and the exact tiers read one byte without
decoding the page. Instrumented runs count reads and writes per page and sample an access ring, and a
simulator replays that ring under LRU, LFU and Belady caches at several frame budgets.

### Adapters

An adapter is a workload with a pinned module, a `run` script and a golden output. The engine runs it
in a container with no network, a read-only root and no capabilities, recomputes the golden check,
and keeps memory snapshots at named boundaries. A run that passes its check and changes enough pages
is quality level Q4. [adapters/README.md](adapters/README.md) catalogs all 230.

### Storage and Safety

Results go to R2 as zstd shards and packs that a reader can fetch with one range request each. The
spool is deleted only through a single checked path: a regular file, owned by the engine, on the
spool's device, registered when written and verified in R2 first. There is no recursive deletion
anywhere in the engine. A governor pauses stages on low disk, memory pressure, host load, competing
network traffic or GPU use by others.

## Claims and Results

Outcomes M1 to M13 are what the engine measures. Gates D1 to D20 are decision rules fixed before the
data they read; a gate that fails closes the mechanism it names, not the question behind it. D1 to D7
were amended once, on 2026-11-25, before their deciding data; both texts are in the source records.

### Outcomes

| id  | measures                                          | result                                                                                                     |
| --- | ------------------------------------------------- | ---------------------------------------------------------------------------------------------------------- |
| M1  | zero and data-segment share of initial memory     | 80.4% zero, 19.6% data image, byte-weighted over 1,900 families                                            |
| M2  | V8 code bytes per module byte                     | 1,933 modules measured; no summary figure computed                                                         |
| M3  | the regime ladder on executed memory              | Q3+ corpus: zstd-1 3.42x, oracle 74.5x standalone, 151.1x incremental. Q4 workloads: 4.06x, 5.18x, 14.79x  |
| M4  | allocator recognition and dead share              | dlmalloc in 75.1% of corpus families, median dead share 0.03%; 31.9% of workload families, 5.9%            |
| M5  | best-predictor shares and selector transfer       | zero 77.3%, module 22.3% of pages; held-out selector costs 2.52x the oracle standalone                     |
| M6  | savings of the best fixed catalog of K predictors | K=2 keeps 95.8% of the oracle's savings; K=6 is within 0.24% of the oracle's bytes                         |
| M7  | verified predictors found by search               | none clears its decoder cost on held-out families                                                          |
| M8  | changed bytes per page between snapshots          | 99.8% of pages unchanged; 82.9% unchanged in checked workloads                                             |
| M9  | determinism under replay, supplied input          | 192 replays identical, 1,682 differ; clocks and randomness account for most                                |
| M10 | breadth                                           | 56,341 hashes, 2,256 families (65.0 effective), 662 executable families                                    |
| M11 | bytes against decode time                         | catalog frontier at about 391 ns per page                                                                  |
| M12 | discovery recall on planted operators             | 35 of 35 operator runs recovered                                                                           |
| M13 | bytes readable without decoding, and access cost  | touched pages native: 2.9x corpus, 4.2x workloads; touched pages direct: 36.8x and 9.1x (18 families each) |

### Gates

| id  | rule (short)                                                                            | result                                                                                                         |
| --- | --------------------------------------------------------------------------------------- | -------------------------------------------------------------------------------------------------------------- |
| D1  | choose catalog size K by bytes saved net of the catalog's own decoder cost              | K=6 for isolate-scale state                                                                                    |
| D2  | ship the learned selector only within 1.10x of the oracle                               | not met: 2.52x standalone, 2.23x incremental                                                                   |
| D3  | build liveness hooks for an allocator in 25% of families with 20% median dead share     | not met: recognition passes, dead share does not                                                               |
| D4  | derived pages join the live memory tier at 3x median expansion and bounded request time | no verdict: expansion straddles 3x, request time unmeasured                                                    |
| D5  | derived encoding as a checkpoint representation, chosen per checkpoint by total bytes   | adopted: derived is smallest on 85.9% of corpus checkpoints                                                    |
| D6  | a discovered predictor enters the catalog at 5% net savings on held-out families        | not met: 1.2% to 1.9%; the lab recall clause is met                                                            |
| D7  | split cold PHP extensions first if code exceeds 3 bytes per module byte on the meter    | not met: 1.54 to 2.34                                                                                          |
| D8  | prototype a live direct tier if 80% of reads land on random-access pages                | not met: 8.4%                                                                                                  |
| D9  | runtime acceptance against native and block-compressed paging                           | not measured; measured on an implementation                                                                    |
| D10 | metered memory recovered on the Thunder route within 1.25x p50                          | not measured; needs a deployed implementation                                                                  |
| D11 | a restart-point predictor recovers 50% of the random-access gap at 64 words             | met: 95.9%                                                                                                     |
| D12 | prototype random-access mechanisms at 5x over touched-native expansion                  | not met: 1.2x to 4.7x                                                                                          |
| D13 | zero falsely dead ranges against the allocation ledger                                  | met on 366 of 366 valid ledger-backed snapshots                                                                |
| D14 | explain 80% of live PHP heap bytes, or report the unknown class                         | split: 83.0% pooled over 273 snapshots, under 80% on 11 of 21 classes                                          |
| D15 | artifact references cut total bytes by 10% after metadata                               | not met as registered; same-site references reach 0.66 (strings) and 0.89 (allocations) with other chains only |
| D16 | object-aware encoding 20% smaller than the strongest byte baseline                      | not met: 1.095 of the baseline                                                                                 |
| D17 | specialized discovery with runtime-specific validation                                  | not measured                                                                                                   |
| D18 | equivalent requests and durable state after restoring at a smaller extent               | 51 of 51 restores equivalent, including heavy boundaries and stored images                                     |
| D19 | a smaller linear-memory extent and a lower net isolate charge                           | smaller extent shown; charge not measured                                                                      |
| D20 | D10's thresholds hold in production placement                                           | not measured                                                                                                   |

What a result means:

- **met** or **not met**: the registered rule was evaluated on its registered population.
- **no verdict** or **split**: the data exists but does not settle the rule, for the reason given.
- **not measured**: the rule needs a runtime implementation or a metered deploy, which this engine
  does not do.

[RESULTS.md](RESULTS.md) has the deciding numbers, populations and caveats for each row.

## Files

| path        | contents                                                                                          |
| ----------- | ------------------------------------------------------------------------------------------------- |
| `src/`      | the engine, by concern: `core`, `pipeline`, `scheduling`, `control`, `discovery`, `research`      |
| `cuda/`     | the GPU screening kernel                                                                          |
| `tests/`    | unit tests mirroring `src/`, shared helpers in `support/`, e2e scripts and fixtures               |
| `wasm/`     | the wasm32 wrapper around `codec.c` that the library embeds, with pinned source and output hashes |
| `adapters/` | workload adapters and their shared hosts                                                          |
| `corpus/`   | corpus definitions and resolved URL lists                                                         |
| `deploy/`   | systemd unit and setup scripts, as templates                                                      |
| `tools/`    | code-size probe, census and research tools                                                        |
| `vendor/`   | `fetch.sh` pins and downloads SQLite, zstd, cJSON and libyaml                                     |
| `derived`   | the control wrapper, local or over ssh                                                            |
