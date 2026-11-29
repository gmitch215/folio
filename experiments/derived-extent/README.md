# Derived Extent

Does restoring a heap snapshot into the smaller memory that `planExtent` computes lower what the platform meter reads for a Durable Object, and by how much of the planned reduction?

## Arms

| Arm      | Worker  | What the object does                                                                                   |
| -------- | ------- | ------------------------------------------------------------------------------------------------------ |
| `idle`   | library | nothing; the Worker has the codec compiled at module scope and both block assets bundled               |
| `full`   | library | creates the snapshot's own memory (1,024 pages) and decodes the full image into it                     |
| `extent` | library | creates the planned memory (249 pages) and decodes the extent image, patched by `applyExtent`, into it |
| `idle`   | noop    | a Worker with no library and no assets                                                                 |

Each arm in each round runs in a fresh object. The object keeps the memory after the request, so the meter's one-minute row for that object holds it. The response carries the SHA-256 of the memory, which the driver compares with the hash `prepare.ts` computed for the same image.

## Files

| File                             | Role                                                                                              |
| -------------------------------- | ------------------------------------------------------------------------------------------------- |
| `prepare.ts`                     | reads a raw memory image and its manifest, plans the extent, writes the two block assets          |
| `worker.ts`, `wrangler.jsonc`    | the library Worker, the `Arm` class, the assets as Data modules                                   |
| `noop.ts`, `wrangler.noop.jsonc` | the Worker without the library                                                                    |
| `drive.ts`                       | deploys both Workers, runs the arms, reads the meter, retires the Workers, compares the inventory |

## Running

`prepare.ts` runs where the image is. The driver needs the paid account's `CLOUDFLARE_ACCOUNT_ID` and `CLOUDFLARE_API_TOKEN` in the environment; it prints neither them nor the Worker URL.

```sh
node experiments/derived-extent/prepare.ts image.mem manifest.json experiments/derived-extent/assets
node experiments/derived-extent/drive.ts --dry # prints the price and the stop limits
node experiments/derived-extent/drive.ts
```

| Variable    | Default  | Meaning                                           |
| ----------- | -------- | ------------------------------------------------- |
| `ROUNDS`    | `3`      | Rounds of every arm                               |
| `GAP_MS`    | `65000`  | Gap between drives, so one meter row is one drive |
| `SETTLE_MS` | `150000` | Wait after the last drive before the meter read   |

A run sends 12 requests to two Workers and writes no rows. The driver takes an inventory of the account's Workers, Durable Object namespaces, KV, R2 and D1 before it deploys and after it retires the Workers, and prints whether they are equal.

## Output

The driver prints one line per drive and writes `runs/run-<time>.json`, which is ignored by git. The sanitized record is [results/memory/derived-extent](../../results/memory/derived-extent/README.md).

## Limits

The meter reading is the maximum of the minute row that overlaps a drive, and the Workers clock does not advance during synchronous work, so the request time the Worker reports is 0. The study measures the memory at the moment of restore. It does not run the guest.
