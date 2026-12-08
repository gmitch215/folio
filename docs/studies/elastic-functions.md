# Elastic Functions

Can a caller tell another Durable Object to run a named function over arguments in that object's own memory, and get the result back, for a function that fails or runs too slowly in the caller?

An elastic function is that call. The callee holds the function's memory and no pages are shared with the caller. This differs from [Elastic Memory](elastic-memory.md), which pages one guest's own memory. Elastic functions were investigated and not built. This page records what the existing measurements say, the gate that was set, and why it is not met.

## What Was Tried

The library already has the nearest piece. `LanePool` and `serveLane` run a task, which is a function name and an argument, on a lane object. The task table and its lease live in the coordinator's SQLite, the first result wins and the body runs at least once. The [Workers module page](../modules/workers.md) describes it. The investigation asked whether the measurements of lanes, pages and pools support building an elastic call on top of it, and it ran no new deployed work.

Four sets of records bear on the question:

- Two deployed runs of the lane pool at four Durable Object lanes, [lane-pool-check1](https://github.com/gmitch215/folio/blob/master/results/managed/lane-pool-check1/README.md) and [lane-pool-check2](https://github.com/gmitch215/folio/blob/master/results/managed/lane-pool-check2/README.md).
- A deployed overlap study of four lanes at once, [lane-concurrency](https://github.com/gmitch215/folio/blob/master/results/managed/lane-concurrency/README.md).
- The platform costs of a hop and of a page write, [platform-ladder](https://github.com/gmitch215/folio/blob/master/results/execution/platform-ladder/README.md) and [managed-envelope](https://github.com/gmitch215/folio/blob/master/results/execution/elastic-memory/managed-envelope/README.md).
- A fit of the pool's overhead to the five valid pairs of the first run, `experiments/lane-pool/model.ts`.

## What the Instrument Read

### The Lane Pool

Both runs used client wall time of one request against one deployed Worker on a Workers Paid account, one run each, on one day. The line was registered before the first run: a median gain of at least 1.2x over 10 pairs, outputs equal to serial, and every injected reset replayed exactly once.

| Run                                                             | Result                                                                                                                                                    |
| --------------------------------------------------------------- | --------------------------------------------------------------------------------------------------------------------------------------------------------- |
| lane-pool-check1, 10 timed pairs                                | rejected; the serial arm returned HTTP 500 after 7.5 to 8.2 s in 5 of 10 pairs, so the 4.27 gain in the rule's output is not valid                        |
| lane-pool-check1, the five pairs where both arms returned 200   | serial over pool 1.21 as a median, range 1.08 to 1.86; a descriptive figure over a subset chosen by the serial arm's success, not an estimate of the gain |
| lane-pool-check1, sleep runs (one lane sleeps 1.6 leases)       | the lane reset and the task was replayed exactly once in 3 of 3 runs                                                                                      |
| lane-pool-check1, burn runs (one task burns past the CPU limit) | no lane reset in 0 of 3 runs, because the burn was sized from a slow draw and never reached the limit                                                     |
| lane-pool-check2, calibration                                   | stopped; the same 16-unit call on a fresh object took 1,461 ms once and returned HTTP 500 after about 7.4 s twice; 0 timed pairs and 0 fault runs ran     |

The cost of one unit on a fresh object was bimodal in the first run: 9 of 15 calibration calls ran at 0.03 to 0.31 ms a pass and 6 ran at 1.0 to 1.8 ms. The four reused lane objects were never slow in 11 pairs. The cause of the two speeds is not identified. The 500 pages carry code 1101, an uncaught exception in the Worker, and the records do not name the exception. The 5 s CPU limit fits the walls and is not confirmed.

### The Pool Overhead Model

No timed pair of the deployed pool exists, so its speed is a calculation. `experiments/lane-pool/model.ts` fits a fixed overhead to the five valid pairs of the first run under three assumed hop costs.

| Assumed hop | Unit cost fitted | Fixed overhead for 16 tasks | Serial over pool at 54, 100, 190 and 234 ms units |
| ----------- | ---------------- | --------------------------- | ------------------------------------------------- |
| 198 ms      | 56.6 ms          | 461 ms                      | 1.21, 1.70, 2.28, 2.47                            |
| 244 ms      | 53.7 ms          | 427 ms                      | 1.25, 1.72, 2.30, 2.48                            |
| 272 ms      | 52.0 ms          | 406 ms                      | 1.27, 1.74, 2.30, 2.49                            |

The break-even is near 50 ms a unit. The model assumes the overhead does not grow with the unit cost, and the five pairs it fits ranged from 1.08 to 1.86. It is a projection and carries no measured gain.

### Overlap Between Lanes

Deployed, one account, one coordinator location, 12 repetitions after one warmup. The overlap index is 1.0 for full overlap and 4.0 for four calls that run one after another.

| Lane type                                        | Index at about 100 ms and 380 ms of CPU | Lane CPU over wall |
| ------------------------------------------------ | --------------------------------------- | ------------------ |
| four service-bound Workers                       | 4.07 and 3.87                           | 0.27               |
| four Durable Object instances, default placement | 1.42 and 1.42                           | 0.94 and 0.98      |
| four Durable Object instances, location hints    | 1.86 and 1.81                           | 0.57 and 0.83      |

Durable Object lanes are the type that overlap. This is the placement the pool uses.

### Moving Pages Between Objects

| Measure                                                                | Result                                        | Source                                 |
| ---------------------------------------------------------------------- | --------------------------------------------- | -------------------------------------- |
| Hop between objects                                                    | 7 to 10 ms                                    | platform-ladder, one account, one colo |
| Colocated 64 KiB read-modify-write cycle                               | 0.07 to 0.40 ms                               | platform-ladder                        |
| 192 MiB fixture with every page held by one of four page-owner objects | 25.5 ms per page operation, 15,360 operations | managed-envelope, one run              |

These come from different fixtures on different days. The repository holds no paired measurement of pages held by a peer against pages in the object's own SQLite, so the page above makes no ratio between them.

### Corpus Kernels on Managed Lanes

The Technical Report records that corpus kernels that win on the iteration route lose on managed lanes, because the lane cost is per tracked address ([Managed Corpus Transfer](../../TECHNICAL_REPORT.md#managed-corpus-transfer)). That study ran in-process lanes on a laptop and was directional. No deployed corpus kernel measurement exists. These kernels are speed cases.

## Why It Stopped

The gate that was set: elastic functions earn code when a named function fails or is too slow in the caller today and is measured on a deployed lane. This is a recorded decision, set when the investigation closed, and no registered study carries it.

It is not met, for two reasons:

- No such function was named. The candidates written down (image derivatives over large sources, archive parsing, large hashing, search shards) are hypotheses, and none was measured.
- The deployed lane speed is unmeasured. The pool stopped at calibration with an HTTP 500 before a timed pair existed, and the five-pair fit is a projection.

Nothing was built for the call itself. The library has no elastic function API.

## What Would Reopen It

1. A named function with a failing or too slow caller-side run, recorded with its peak memory.
2. A deployed lane run of that function, with a timed pair against the caller, after the HTTP 500 of lane-pool-check2 is diagnosed. A pair counts when both arms return 200.

A speed gain on the corpus kernels does not qualify. They are speed cases and not capacity cases.

## Where the Data Is

| Record                                                                                                                | What it holds                                               |
| --------------------------------------------------------------------------------------------------------------------- | ----------------------------------------------------------- |
| [results/managed/lane-pool-check1](https://github.com/gmitch215/folio/tree/master/results/managed/lane-pool-check1)   | 10 pairs, 6 fault runs, calibration, every request          |
| [results/managed/lane-pool-check2](https://github.com/gmitch215/folio/tree/master/results/managed/lane-pool-check2)   | the 9 requests of the stopped run, with the full 500 bodies |
| [results/managed/lane-concurrency](https://github.com/gmitch215/folio/tree/master/results/managed/lane-concurrency)   | the overlap cells and scrubbed tail events                  |
| [results/execution/platform-ladder](https://github.com/gmitch215/folio/tree/master/results/execution/platform-ladder) | hops, writes and the memory meter                           |
| [results/execution/elastic-memory](https://github.com/gmitch215/folio/tree/master/results/execution/elastic-memory)   | the managed envelope with four page-owner objects           |
| [experiments/lane-pool](https://github.com/gmitch215/folio/tree/master/experiments/lane-pool)                         | the registered lines, the harness and `model.ts`            |

See also [Parallel Execution](parallel-execution.md) for the router and the lane studies that sit around this one.
