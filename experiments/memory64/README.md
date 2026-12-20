# Memory64

How far can a deployed isolate grow a memory64 memory, with and without touching the pages, and does a shared memory64 memory behave differently?

## Layout

| Path                           | What it is                                                                       |
| ------------------------------ | -------------------------------------------------------------------------------- |
| `worker.mjs`, `wrangler.jsonc` | a Durable Object with one arm per query string; modules are compiled at start-up |
| `drive.mjs`                    | runs the arms in order and keeps each arm's stream                               |

## Arms

Each arm runs in its own Durable Object, so an isolate that resets takes one arm with it. Every step logs a `try` line before it grows and a `held` line after, so a `wrangler tail` that ends on a `try` line shows the step the isolate died on.

| Arm | What it does                                                                                   |
| --- | ---------------------------------------------------------------------------------------------- |
| `a` | a memory64 module that declares 6 GiB, grown in 16 MiB steps until refused or reset            |
| `b` | the same with a shared memory64 memory                                                         |
| `c` | `new WebAssembly.Memory({ index: 'i64' })` with a number, a BigInt and a BigInt with a maximum |
| `d` | a JavaScript-created wasm32 shared memory grown to its 4 GiB limit                             |
| `e` | a wasm32 module memory grown to its 4 GiB limit, the baseline for `a`                          |

Arms `a`, `b`, `d` and `e` run twice, as `0` and `1`. Arm `1` stores one byte in every 4 KiB of each new step, so the platform has to back the pages.

## Run

```sh
export CLOUDFLARE_ACCOUNT_ID=... CLOUDFLARE_API_TOKEN=...
npx wrangler deploy -c experiments/memory64/wrangler.jsonc
npx wrangler tail folio-memory64-probe --format json > tail.jsonl &
PROBE_URL="<the deployed worker url>" node experiments/memory64/drive.mjs runs/memory64
npx wrangler delete folio-memory64-probe
```

The probe writes no storage rows. Records live in the results study for it.
