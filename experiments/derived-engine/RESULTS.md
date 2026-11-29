# Results

What the derived-memory engine measured in its one run. Every figure here comes from the engine's
database, its final analysis pass or the measurement records it wrote. They are offline
measurements: pages priced, encoded, decoded and compared, access traces replayed in a simulator. No
runtime served memory this way during the run, so nothing here is a request-time cost.

Counts come from `tools/census.ts`, run on the published database. Ratios are expansions (raw bytes
over coded bytes, higher is smaller) unless a row says share. Bracketed ranges are 95% bootstrap
intervals over families.

## The Run

| item             | value                                                                   |
| ---------------- | ----------------------------------------------------------------------- |
| machine          | paisley-park: AMD Ryzen 9 9900X (12 cores, 24 threads), NVIDIA RTX 4070 |
| started          | 2026-11-25 08:10 UTC                                                    |
| stopped          | 2026-11-28 21:44 UTC                                                    |
| wall time        | 85.5 hours (3.6 days)                                                   |
| engine uptime    | 82.8 hours                                                              |
| analysis passes  | 100                                                                     |
| discovery epochs | 335                                                                     |
| R2 objects       | 3,311 (433.2 GiB)                                                       |

## Inputs

| item                                    | count            |
| --------------------------------------- | ---------------- |
| corpus sources                          | 83               |
| fetch items                             | 98,156           |
| fetched                                 | 96,184 (658 GiB) |
| discarded at fetch (HTTP 403, oversize) | 1,971            |
| distinct binaries extracted             | 56,852           |
| binary families                         | 2,766            |
| runnable binaries                       | 1,529            |
| workload adapters                       | 230              |
| workload runs (ok, verified)            | 456 (451, 424)   |
| workload families                       | 169              |

### By Source

| source          | items  | fetched | GiB fetched |
| --------------- | ------ | ------- | ----------- |
| npm search      | 66,174 | 64,202  | 473.3       |
| Pyodide         | 14,656 | 14,656  | 32.3        |
| Wasmer registry | 10,758 | 10,758  | 65.9        |
| npm packages    | 4,070  | 4,070   | 49.1        |
| conda           | 968    | 968     | 8.6         |
| GitHub releases | 865    | 865     | 27.2        |
| local imports   | 636    | 636     | 0.01        |
| URL lists       | 27     | 27      | 0.05        |
| archives        | 2      | 2       | 1.25        |

### By Toolchain and Split

| toolchain      | binaries |
| -------------- | -------- |
| unknown        | 27,037   |
| Rust           | 16,856   |
| wasm-bindgen   | 6,502    |
| Emscripten     | 3,941    |
| wasi-sdk       | 1,507    |
| Go             | 857      |
| AssemblyScript | 137      |
| .NET           | 13       |
| Swift          | 2        |

Splits by family hash: 42,607 train, 5,629 validation, 8,183 test (frozen), 433 unassigned. The
largest domains are mixed (37,844), runtimes (15,584), dev tools (1,467) and ML (1,088). The 500
synthetic modules are known-answer fixtures and count in no breadth figure.

### Workloads

The largest workload families by run count: PolyBench/C 12, hash-wasm 10, Drupflare 9, sql.js 9,
Folio 8, brotli 6, QuickJS 6, zstd 6. Drupflare's PHP heaps (Drupal, Thunder and varbase) also
supplied 159 training captures of request-boundary snapshots, kept in their own population.

## Snapshots

78,916 snapshots priced, 4,054.6 GiB raw. Quality levels: Q1 is an instantiate image, Q2 a short run,
Q3 at least 2^26 fuel and 256 changed pages, Q4 a workload that passed its recomputed check, Q5 an
imported chain.

| population                                    | snapshots | raw GiB |
| --------------------------------------------- | --------- | ------- |
| corpus runs (fuel, growth and replay ladders) | 19,621    | 2,844.1 |
| synthetic known-answer modules                | 21,985    | 706.3   |
| instantiate images                            | 34,163    | 368.1   |
| checked workload runs (Q4 2,311, Q2 354)      | 2,665     | 96.9    |
| imported chains (validation group)            | 269       | 24.7    |
| PHP training captures                         | 213       | 14.6    |

The headline populations below exclude the validation group, instantiate images, synthetic modules
and the frozen test split. In that population the corpus runs split into Q1 34, Q2 15,433 and Q3
1,858 snapshots.

## Throughput

| work                   | rate                                                        |
| ---------------------- | ----------------------------------------------------------- |
| extract                | 1,474 artifacts per hour                                    |
| static analysis        | 785 binaries per hour                                       |
| pricing                | 955 snapshots per hour, every page round-tripped            |
| M13 direct-access pass | 941 per hour over the run; about 4,270 per hour at 10 slots |
| GPU predictor search   | 4,142 programs per second (median epoch), 14,645 (p90)      |
| GPU search, total      | 1.15 billion programs, 1.24 trillion page evaluations       |

Rates are completions over each stage's active window, so they include waits on upstream stages.

## Storage

The bucket is public at `https://folio-derived.gmitch215.dev/` with keys served as written, under
`derived/v1/`. The root lists nothing; the `shards` table in the archived database holds every key.

| kind                           | objects | GiB    |
| ------------------------------ | ------- | ------ |
| snapshot packs                 | 595     | 291.07 |
| binary packs                   | 283     | 125.43 |
| page rows                      | 534     | 7.95   |
| discovery samples              | 386     | 5.49   |
| synthetic rows                 | 37      | 1.42   |
| M13 rows                       | 552     | 1.07   |
| validation rows                | 17      | 0.42   |
| capture rows                   | 3       | 0.12   |
| static, dyn, codegen and other | 900     | 0.08   |
| archive: database and reports  | 4       | 0.20   |

The database is `derived/v1/runs/1/state/engine-20261128T214254Z.db.zst` (209 MB, 1.45 GB
uncompressed), with host paths rewritten to `$DERIVED_ROOT`. The final report, status and analysis
are under `derived/v1/runs/1/reports/20261128T214254Z/`.

## How Derivable Memory Is

### Executed Memory (M3)

| population                | families | zstd-1 per page   | exact tiers, incremental | oracle, standalone | oracle, incremental |
| ------------------------- | -------- | ----------------- | ------------------------ | ------------------ | ------------------- |
| corpus runs, Q3 and above | 28       | 3.42 [2.72, 6.31] | 29.4 [11.0, 298]         | 74.5 [31.6, 274]   | 151.1 [68.3, 455]   |
| checked workloads, Q4     | 48       | 4.06 [3.44, 5.79] | 7.16 [5.41, 8.09]        | 5.18 [4.03, 8.83]  | 14.79 [11.2, 17.8]  |
| both, pooled by bytes     | 75       | 3.65 [3.05, 4.93] | 13.2 [8.6, 25.7]         | 11.8 [6.9, 31.0]   | 32.5 [20.9, 61.6]   |

Standalone prices a page alone; incremental may reference the parent snapshot. The oracle is the
cheapest exact representation per page and bounds every practical selector. Corpus runs are mostly
zero pages and the module image, so their oracle is large; workloads that do real work mutate more
memory and land closer to zstd.

Below Q3, corpus runs are short: 15,467 snapshots whose oracle costs 0.10% of raw. They are reported
apart because they would dominate any pooled figure.

### Instantiate-Time Floor (M1)

Before any code runs, 80.4% [71.2%, 90.6%] of initial linear memory is zero and 19.6% is the data
image, byte-weighted over 1,900 families. Instantiate images (34,163) are priced but kept out of the
headline figures.

### What Wins (M5, M6)

Over all priced pages, the best representation is zero for 77.3% and the module image for 22.3%;
every other predictor wins under 0.2% each. A fixed catalog of two predictors keeps 95.8% of the
oracle's savings. Six come within 0.24% of the oracle's bytes, and thirteen match it. The compiled
catalog decoder is 69.7 to 76.6 KB of Wasm and decodes a page in 4.3 to 5.1 us in every V8 tier.

A selector trained on train families and priced on validation families costs 2.52x the oracle
standalone and 2.23x incremental. A staged fixed policy reaches 1.0003x.

### Checkpoints

Over 19,335 snapshots in 3,269 chains, page-hash checkpoints reach 29.8x (chain median 18.1x) and
derived checkpoints 419.5x (chain median 882.8x). Counting increments only, 125.0x against 467.6x.
Derived encoding is the smallest representation on 85.9% of corpus checkpoints and 81.4% of
workload checkpoints. A parent-implicit bitmap baseline wins 32.5% of corpus checkpoints, so the
encoder chooses per checkpoint.

### Mutation and Determinism (M8, M9)

99.8% of pages are unchanged between consecutive snapshots across all runs; 96.0% for Q3 corpus runs
and 82.9% for checked workloads. Of 5,334 dynamic runs, 4,146 ran to exit; 192 replays matched and
1,682 differed. Modules that import no clock, random or poll call matched 45 of 59 replays; modules
that import one matched 147 of 1,815.

### Allocators (M4)

dlmalloc was recognized in 244 of 325 corpus families and 44 of 138 workload families. The median
dead share is 0.03% on the corpus and 5.9% on workloads. Recognition is common; reclaimable dead
memory is not.

### Direct Access (M13)

Across 18 profiled families each, expansion with touched pages kept native is 2.92x for the corpus
and 4.25x for workloads. With touched pages in a direct form it is 36.8x and 9.10x, a paired ratio
of 4.69 and 1.89. On the Drupal site workload, 0.4% to 1.4% of reads land on pages whose best form is
direct. A restart-point variant of the word-width predictors reads one word in 210 ns and a 64-word
window in 400 ns, and recovers 95.9% of the bytes random access loses against the oracle.

### Discovery (M7, M11, M12)

The GPU search evaluated 1.15 billion programs. On the synthetic lab it recovered all 7 planted
operators in all 35 runs. On real memory, no discovered program saves more than its own decoder cost
by the required margin on families it was not promoted against: the best net savings are 1.2% to
1.9%, and the union of all ten candidates 3.8%. The catalog frontier sits at about 391 ns per page.

### Breadth (M10)

56,341 distinct hashes, 33,212 distinct enough (under Jaccard 0.9), 2,256 families with 65.0
effective families, and 662 executable families. 124 workload families reached Q4 across 36
domains, 13 of them with five or more independent codebases.

## PHP Heaps

Drupflare runs Drupal, Thunder and varbase on a PHP interpreter compiled to Wasm. The engine measured
its request-boundary snapshots as a separate population.

| site    | snapshots | workload families | oracle | zstd-1 per page |
| ------- | --------- | ----------------- | ------ | --------------- |
| Drupal  | 68        | 6                 | 34.0   | 4.54            |
| Thunder | 62        | 5                 | 28.7   | 3.71            |
| varbase | 29        | 4                 | 7.29   | 3.23            |

| question                                                     | result                                                                                                                      |
| ------------------------------------------------------------ | --------------------------------------------------------------------------------------------------------------------------- |
| liveness against the allocation ledger                       | zero falsely dead ranges on 366 of 366 valid snapshots                                                                      |
| share of live bytes typed as Zend objects                    | 82.95% pooled over 273 snapshots; boot snapshots 60.8%, 11 of 21 classes under 80%                                          |
| unknown live bytes                                           | 21.7% of live payload, led by plain allocations of 4 MiB, 64 KiB, 2 MiB and 8 MiB                                           |
| object-aware coding against whole-image zstd-19              | 1.095 of the baseline (larger) on 134 held-out snapshots                                                                    |
| the same with metadata free                                  | 1.06 on 73 and on 95 held-out snapshots: the field transform loses before metadata                                          |
| the same with the leftover bytes on the baseline's own coder | 1.079 metadata free on 73 (Drupal and Thunder): the coder is not the cause                                                  |
| references to shipped artifacts and the module               | 0.99 to 1.06 of the baseline at 16-byte granularity                                                                         |
| references to same-site training snapshots                   | 0.55 (16-byte strings), 0.84 (whole allocations) on 95 held-out snapshots; 0.66 and 0.89 with same-chain references removed |
| whole artifacts, rebased compiled structures                 | no measurable gain                                                                                                          |

Whole-image zstd-19 with long-distance matching reaches 6x to 10x on these heaps, against 3.2x to 4.5x
for zstd-1 per page. The references to same-site snapshots reuse snapshots from other request chains
too: a control that drops every reference from the held-out image's own chain (15 reference images,
one per capture directory) moves the strings from 0.55 to 0.66 and whole allocations from 0.84 to
0.89 pooled, with 0.88 on Drupal, 0.87 on Thunder and 0.94 on varbase. Whole artifacts reach 1.00 and
rebased compiled structures 0.999. Dropping references of the same route class as well changes no
figure by more than 0.006.

### Smaller Restores

Linear memory above the last indispensable allocation is free. Restoring a boundary snapshot at the
smallest legal size would remove this much, by site:

| site    | median reduction | max reduction | persistent allocation share |
| ------- | ---------------- | ------------- | --------------------------- |
| Drupal  | 23.69 MiB        | 48.44 MiB     | 98.3%                       |
| Thunder | 8.75 MiB         | not recorded  | 97.2%                       |
| varbase | 0.56 MiB         | not recorded  | not recorded                |

Drupflare's local harness restored 12 boundary snapshots at the smaller extent and ran the following
requests 87 times per arm against an unrestored control. All 12 matched on status, rows written,
normalized bodies and database digest, and passed allocator and ledger checks after the restore and
after three more requests. Light requests keep the saving (Drupal boot: 40.5 MiB after three requests
against 64.0 MiB); admin and write chains grow back to the control's size. The restore needs the
interpreter module to declare a smaller memory minimum.

A second batch covered the harder cases:

| case                                                                                      | restores | result                                                                |
| ----------------------------------------------------------------------------------------- | -------- | --------------------------------------------------------------------- |
| heavy boundaries (`/admin/modules` on Drupal and Thunder, end of the Thunder write chain) | 27       | all equal the control; saving 1.2 to 2.8 MiB                          |
| restore from a stored image in a fresh process                                            | 12       | all equal a same-process control                                      |
| growth toward the 108 MiB memory cap                                                      | n/a      | highest reached 105.81 MiB; the one refusal is identical in every arm |

On heavy boundaries the saving is small because only the top chunk returns: 16 to 22 MiB of free
chunks sit below it. A stored image needs the replay records and the allocation ledger beside the
memory: Drupal 50.4 MB of memory and 30.5 MB of ledger events, Thunder 52.4 MB and 33.0 MB. The
isolate total was 4.4 to 5.9 MiB lower at the restore point and 2.9 to 3.6 MiB lower after three
more requests. One write chain recorded 1 to 4 more rows written in some runs, traced to an extra
firing of a debounced background alarm inside the request window; its size is not fully explained.

## Gates in Detail

| id  | deciding numbers                                                                                                                                                                                                       | verdict               |
| --- | ---------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- | --------------------- |
| D1  | K=2 keeps 95.8% of savings at 4.39x the oracle's bytes; K=6 1.0024x; K=13 pays back only above 235 MB to 21 GB of state                                                                                                | K=6                   |
| D2  | selector over oracle on validation families: 2.52 standalone, 2.23 incremental (needs 1.10)                                                                                                                            | not met               |
| D3  | recognition 75.1% and 31.9% of families (needs 25%); median dead share 0.03% and 5.9% (needs 20%)                                                                                                                      | not met               |
| D4  | touched-native expansion 2.92x corpus, 4.25x workloads, 1.19x to 1.42x on the Drupal site (needs 3x); request time not measured                                                                                        | no verdict            |
| D5  | derived smallest on 85.9% and 81.4% of checkpoints; per-checkpoint choice                                                                                                                                              | adopted               |
| D6  | lab recall 100% (needs 50%); net savings 1.2% to 1.9% on promotion families (needs 5%)                                                                                                                                 | not met               |
| D7  | code charge on the platform meter 1.54 to 2.34 bytes per module byte (trigger 3)                                                                                                                                       | not met               |
| D8  | 8.4% of reads on random-access pages (needs 80%); materialized-only ratio 2.85 (needs 2)                                                                                                                               | not met               |
| D9  | needs a runtime implementation                                                                                                                                                                                         | not measured          |
| D10 | needs a metered deploy of an implementation                                                                                                                                                                            | not measured          |
| D11 | 95.9% of the gap recovered at 64 words (needs 50%); without the two largest contributors 88.0%                                                                                                                         | met                   |
| D12 | direct over touched-native 1.16 to 4.69 (needs 5); write absorption not built                                                                                                                                          | not met               |
| D13 | 366 of 366 valid ledger-backed snapshots, one torn snapshot excluded as invalid ground truth                                                                                                                           | met                   |
| D14 | 82.95% pooled; per-site peaks 76.8% to 92.1%; 11 of 21 classes under 80%                                                                                                                                               | split                 |
| D15 | 0.99 to 1.06 for artifact references (needs 0.90); same-site references 0.55 and 0.84, 0.66 and 0.89 with other-chain references only (the 0.90 rule holds pooled for whole allocations by 0.009 and fails on varbase) | not met as registered |
| D16 | 1.095 on 134 held-out snapshots, 1.098 on the pre-registered 73 (needs 0.80); 1.079 with metadata free and the baseline's coder on the leftover bytes                                                                  | not met               |
| D17 | no specialized discovery run                                                                                                                                                                                           | not measured          |
| D18 | 51 of 51 restores equivalent on responses and database state, heavy boundaries and stored images included; exceptions and host I/O not compared                                                                        | partial               |
| D19 | smaller extent on every restore; isolate total 2.9 to 5.9 MiB lower locally; net charge on the platform meter not measured                                                                                             | partial               |
| D20 | depends on D10                                                                                                                                                                                                         | not measured          |

## What This Does Not Show

- **Request-time cost.** Every cost here is per page or per read, priced offline or simulated from
  sampled traces. The simulator's thinned trace brackets its own overhead estimate, and in-guest
  histograms on the Drupal site put the true overhead 2.4x to 3x above its lower figure. A runtime
  implementation has to measure this.
- **Memory charged by a platform.** Expansion is raw bytes over coded bytes. What a host charges
  depends on what stays resident, which only a deployed implementation shows.
- **Generalization of references.** Reference-based results reuse snapshots of the same site. The
  control with other-chain references used one reference image per capture directory, not every
  training image, and does not test references across sites.
- **Breadth targets.** The corpus reached 56,341 hashes and 2,256 families, short of 100,000 and
  5,000; 662 executable families met its target of 500.

## Reproducing

```sh
curl -O https://folio-derived.gmitch215.dev/derived/v1/runs/1/state/engine-20261128T214254Z.db.zst
zstd -d engine-20261128T214254Z.db.zst -o engine.db
node tools/census.ts engine.db
```

`derived report` and `derived m13 report` rebuild the report sections from the same database.
