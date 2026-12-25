# Memory64 Growth

How far does a deployed isolate let a memory grow, for wasm32, memory64 and shared memories, and does touching the pages change the answer?

## Instrument

`experiments/memory64/` deployed to a Free plan account as one Worker with one Durable Object class. Each arm ran in its own object. A module declares a memory with a 4 GiB (wasm32) or 6 GiB (memory64) maximum and starts at one page. The arm grows it by 256 pages (16 MiB) per step, logging a `try` line before the step and a `held` line after. Arms ending in `1` also store one byte in every 4 KiB of each new step. `wrangler tail` ran for the whole session.

| Arm | Memory                                         |
| --- | ---------------------------------------------- |
| a   | memory64 module memory                         |
| b   | shared memory64 module memory                  |
| c   | `new WebAssembly.Memory({ index: 'i64' })`     |
| d   | JavaScript-created wasm32 shared memory        |
| e   | wasm32 module memory (baseline for a)          |

## Reproduce

```sh
npx wrangler deploy -c experiments/memory64/wrangler.jsonc
npx wrangler tail folio-memory64-probe --format json > tail.jsonl &
PROBE_URL=<worker url> node experiments/memory64/drive.mjs runs/memory64
npx wrangler delete folio-memory64-probe
```

## Results

| Arm | Touched | Last size held | Ended                    |
| --- | ------- | -------------- | ------------------------ |
| a   | no, yes | 240 MiB        | `memory.grow` returned -1 |
| b   | no, yes | 240 MiB        | `memory.grow` returned -1 |
| d   | no, yes | 240 MiB        | `memory.grow` returned -1 |
| e   | no, yes | 240 MiB        | `memory.grow` returned -1 |

Every arm held 240 MiB and was refused the step to 256 MiB. None reset: the tail shows 18 events, all `ok`, no exceptions, a longest CPU time of 200 ms (the touched arms). The ceiling is the same for wasm32 and memory64, shared and not shared, so a memory64 module that declares 6 GiB reaches 240 MiB, not more.

Arm c constructed a one-page memory with a numeric `initial` and `index: 'i64'`. A BigInt `initial` threw `TypeError: Cannot convert a BigInt value to a number`, as Node 26 does. This differs from an earlier observation that the constructor refused the option. The probe did not import the memory into a memory64 module, so it does not show that the memory is i64-typed. Arm a compiled a memory64 module, which implies the runtime has the feature on.

## Limits

One Free plan account, one day. The Paid plan was not measured. The 256 MiB figure is a refusal of `memory.grow`, not a memory meter reading, and the touched arms show the isolate stays up at 240 MiB touched.
