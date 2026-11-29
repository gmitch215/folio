# Experiments

Executable probes for runtime capabilities, native sharing, managed execution, boot images, storage
resets, memory accounting and continuation across alarm events. Each folder has a README with its
question, how to run it, what it produces and its limits. Sanitized records live under [results](../results/README.md). Each harness keeps its METHOD.md;
raw deployment logs and resource snapshots stay in ignored `runs/` for cleanup and recovery.

| Harness                                        | Question                                                                                                                 | Environment                                       |
| ---------------------------------------------- | ------------------------------------------------------------------------------------------------------------------------ | ------------------------------------------------- |
| [Cloud](cloud/README.md)                       | Which runtime capabilities and host transports are available?                                                            | workerd and deployed isolates                     |
| [Managed](managed/README.md)                   | What do copied snapshots and ordered validation cost?                                                                    | Durable Objects                                   |
| [Browser](browser/README.md)                   | Can agents share an arena and extract counted loops without JSPI?                                                        | Chromium and Browser Run                          |
| [Consumer](consumer/README.md)                 | How do unchanged applications route and compare with native execution?                                                   | Chromium, isolates and Node                       |
| [Boot Images](bootimage/README.md)             | How do captured images behave during delivery, startup and replay?                                                       | workerd and Durable Objects                       |
| [Ordinary Worker Lanes](rpc/README.md)         | Do service-bound Workers overlap CPU work, and what does range transfer save?                                            | Deployed Workers (Free)                           |
| [Range Lanes](ranges/README.md)                | Do learned byte ranges over service bindings cut bytes and wall against snapshots?                                       | workerd and Workers (Free)                        |
| [Concurrent Lane Calls](concurrency/README.md) | Do four lane calls issued at once overlap, and which lane type or placement restores it?                                 | Deployed Workers (paid)                           |
| [Lane Pool](lane-pool/README.md)               | Does a durable lane pool gain wall time on independent CPU units and replay a lane that resets?                          | Durable Objects (paid)                            |
| [SQLite Lanes](sqlite-lanes/README.md)         | Does sharding a SQLite table across Durable Object lanes speed up queries with an exact merge?                           | Durable Objects (paid)                            |
| [Corpus Lanes](corpus-lanes/README.md)         | Do corpus kernels run as range lanes over Durable Objects, and at what cost per record?                                  | workerd and Durable Objects                       |
| [Elastic](elastic/README.md)                   | Can the dense 192 MiB fixture complete on the Free managed plan with a 64 KiB executor memory?                           | Durable Objects (Free)                            |
| [Elastic Limits](elastic-limits/README.md)     | What do the platform's storage calls, stub hops, CPU caps and memory meter cost?                                         | Workers and Durable Objects (Free)                |
| [Elastic Ladder](elastic-ladder/README.md)     | Can one Durable Object run the 192 MiB dense program with its pages in its own SQLite, and at what cost?                 | Durable Objects, Free plan and Paid plan accounts |
| [Alarm Discipline](alarm-discipline/README.md) | Does moving an alarm earlier inside an event reset the object, and does committing first stop it?                        | Durable Objects (paid)                            |
| [Alarm Retirement](alarm-retirement/README.md) | Which alarm shapes turn an isolate retirement into a storage reset, and does an alarm floor avoid it?                    | Durable Objects (paid)                            |
| [Idle Floor](idle-floor/README.md)             | What fraction of small commits on an idle SQLite Durable Object fail with a reset over several hours?                    | Durable Objects (paid)                            |
| [Memory Ladder](memory-ladder/README.md)       | Which allocations count toward the Durable Object memory limit, and does a dropped one still count?                      | Durable Objects (paid)                            |
| [Commit Ladder](commit-ladder/README.md)       | Does one event's commit size reset a SQLite Durable Object, and does a blocked event lower the threshold?                | Durable Objects (paid)                            |
| [Growth Governor](growth-governor/README.md)   | Does capping `memory.grow` make an oversized guest request fail cleanly instead of overgrowing?                          | Node and the shipped php-wasm module              |
| [Continuation](continuation/README.md)         | Do alarm events, JSPI chains, SQLite checkpoints and boundary commits keep a Wasm guest exact?                           | Durable Objects, Node 26                          |
| [Continuation PHP](continuation-php/README.md) | Does an interrupt park in a PHP build keep the stack, memory and output exact across stops and restores?                 | Node 26 and a local Durable Object                |
| [Derived Engine](derived-engine/README.md)     | How much of a Wasm program's linear memory can be derived instead of stored, and at what read cost?                      | C and CUDA on one Linux host                      |
| [Derived Extent](derived-extent/README.md)     | Does restoring a heap into the smaller memory `planExtent` computes lower the platform meter's reading, and by how much? | Durable Objects (paid)                            |
| [Shared Tools](lib/README.md)                  | Account access, metering, bundling and lifecycle helpers                                                                 | Node 26                                           |

## Local Runs

```sh
bun run build:c
node experiments/cloud/local.ts
node experiments/cloud/host-probe.ts
node experiments/managed/prepare.ts
node experiments/managed/local.ts
node experiments/browser/extraction/prepare.ts
node experiments/browser/extraction/local.ts
```

Node 26 runs the drivers. Workers are TypeScript bundled by Wrangler, and each Worker
project has its own tsconfig. Browser assets are compiled before serving them to Chromium.

## Deployments

`node experiments/deploy.ts KIND` runs the selected bounded probe. It reads
`FOLIO_CLOUDFLARE_ACCOUNT_ID` and `FOLIO_CLOUDFLARE_API_TOKEN`, with the
`FREE_CLOUDFLARE_*` CI pair as fallback. It snapshots Workers, Durable Object namespaces,
KV, R2 and D1 before provisioning and verifies the baseline after retirement and deletion.
`node experiments/cleanup.ts NAME KIND` resumes cleanup after an interrupted driver.

Read the harness METHOD.md for request, storage and session bounds before a live run.
Browser Run has a daily session allowance. Durable Object rows are shared across all activity
in the account, and usage meters may lag. A fresh resource name does not reset account quotas.

## Evidence

Publish sanitized records under `results/<topic>/<study>/`, with short role names and a README.
Keep timestamps, source hashes, configuration, sample counts and environment in metadata.
Label local and deployed results separately. Preserve raw bytes and include failures and resets.
Source archives retain the measured implementation.
