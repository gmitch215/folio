# Cold Ladder

What does a cold request cost on a deployed Drupal site, and what does the first use of a route cost on top of a warm object?

## Instrument

A deployed Worker that runs a Drupal site as a Durable Object, driven by a Bun client from the consumer's harness. The harness is outside this repository. The Worker was deployed to a paid Cloudflare account, driven for eight samples of six steps, read back from Workers Observability, and deleted afterwards. The run log records that the account inventory was equal before and after the run.

The site was migrated once, with a second migrate call that reported `already migrated`. Each of the eight samples then sends six fetches in order (`front-cold`, `login-first`, `register-first`, `login-again`, `register-again`, `front-again`) and checks each reply. The `front-cold` step carries `cold: true`. The log does not say how the harness forces that cold boot.

The Worker name is replaced by the label `ladder` in every file of this study.

## Inputs

The study reads the run as recorded. The inputs are a Drupal site with a front page and two account routes, `/user/login` and `/user/register`, served by a Worker that boots PHP inside a Durable Object. The migration ran 74 chunks and wrote 3,612 rows.

## Artifacts

| File | Role |
| --- | --- |
| `run.log` | The harness output: deploy, migration, sample checks, per-step CPU time, paired differences and cleanup. |
| `events.json` | The sanitized Workers Observability events for the run and the harness's `sent` rows. 106 events and 48 sent rows. |

## Results

CPU time per driven fetch, milliseconds, eight samples each (`run.log`):

| Step | Min | Median | Max |
| --- | --- | --- | --- |
| `front-cold` | 2198 | 2558 | 4108 |
| `login-first` | 220 | 248 | 335 |
| `register-first` | 105 | 129 | 202 |
| `login-again` | 84 | 91.5 | 163 |
| `register-again` | 73 | 87.5 | 142 |
| `front-again` | 85 | 102 | 176 |

Paired on the same sample, first use minus repeat, milliseconds:

| Pair | Min | Median | Max |
| --- | --- | --- | --- |
| login route first use | 132 | 159.5 | 183 |
| register route first use | -12 | 37 | 111 |
| front page cold boot plus first render | 2094 | 2422.5 | 4001 |

The `front-cold` row is the fetch only. A cold boot may be charged to the alarm that woke the object, and the Observability window holds no alarm events (`alarm events in the window: n=0`), so the boot cost is not separated from the fetch.

## Controls

The `again` steps repeat each route after its first use, and the paired rows compare each first use with that repeat on the same sample. The harness checked all 48 replies (`valid replies 48`, `missing 0`, `duplicate 0`). The `bootedInFill` field of each reply is `true` on `front-cold` and `false` on the other five steps.

## Verification

`events.json` was written by removing fields from the raw Observability export, as described under Sanitizing. The per-step minimum, median and maximum, and the three paired rows, were recomputed from `events.json` by matching each sent row's tag with the event carrying that tag. All six rows and all three pairs equal the values in `run.log`.

## Sanitizing

`run.log`: the Worker name is replaced by `ladder` in the deploy and delete lines, and the scratchpad path of the raw events file is replaced by `<scratch>/rcs/rcs3-events.json`. Nothing else changed.

`events.json` keeps the timestamp, level, type, event size, Worker label, Durable Object label, event and entrypoint type, outcome, wall and CPU time, request method, path, search tag, response status, and the statistics of the query. The raw export also carried the caller's network and location fields, request and ray identifiers, the account identifier, the query's account and user identifiers, script version ids and the Durable Object id. Those were dropped. The Durable Object id is replaced by an ordinal label. Worker names and hosts in tags and messages are replaced by `ladder` and `<host>`. The `sent` rows keep their step, tag, timing and body fields, without the `origin` host.

## Scope

One site, one deploy, one paid account, n=8 per row. The numbers are CPU time per fetch, not wall time. The events file shows one Durable Object id for all 106 events, so the events do not separate the objects that the log's per-object pairing refers to. The pairing follows the sample order that the harness recorded.

Plan limits: the account was on a paid plan for this run, so the free-plan daily row cap did not apply. An earlier attempt on a free-plan account stopped with the platform error `Exceeded allowed rows written in Durable Objects free tier` on 2026-10-22, according to the project's notes. That run's log is not in `results/`.

The body field `rowsWritten` reads 112 on the first `front-cold` reply and 47 on each later reply. The harness reports these values from the guest, so they are not a platform meter.

## Reproduce

Not rerun by this export. The harness needs the consumer's Drupal build, a Cloudflare account with the Workers and Durable Object plans, and deploy credentials. None of these are in the repository, and the run log records the account only as paid and inventory-equal before and after. The steps the log records are a deploy, a wait for the object namespace, the migration, eight sample passes, a wait of four minutes for Observability ingest, the event export and a delete.

Verify the artifacts with `node scripts/research/evidence.ts`.
