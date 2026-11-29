# Derived Extent

Does restoring a Drupal boundary snapshot into the smaller memory that `planExtent` computes lower what the platform meter charges an object, and by how much of the planned reduction?

## Instrument

`experiments/derived-extent` (Node 26 driver, one Worker on the paid plan, Durable Object class `Arm`). The page is the first boundary snapshot of a Drupal 11 request chain captured by Drupflare's local harness: 64 MiB of linear memory, 1,024 Wasm pages. `planExtent` read its dlmalloc state, passed all seven checks and returned a target of 249 pages (15.6 MiB), a reduction of 50,790,400 bytes, with the same four mstate words, fencepost and target as the engine's P10 recipe for that snapshot. `applyExtent` built the 249-page image.

Both images ship in the Worker as derived blocks, 2,448,867 bytes (1,024 pages) and 2,445,022 bytes (249 pages). A request to an arm creates a `WebAssembly.Memory` of the arm's page count, decodes the blocks into it with the library's decoder, hashes the result and keeps the memory in the object. The arms are `idle` (the same Worker, no memory), `full` and `extent`. A second Worker, `noop`, has no library and no assets. Each arm in each of three rounds runs in a fresh object, 65 s apart, so one minute row of the meter belongs to one drive. The meter is `durableObjectsPeriodicGroups`, the maximum `memoryUsageBytes` of the row that overlaps the drive.

## Rows

`raw.jsonl` has one `plan` row (the pages, sizes, hashes, patches and checks), twelve `reading` rows (worker, arm, round, pages, hash of the memory, meter bytes, rows and `exceededMemoryErrors`) and one `inventory` row. The account's Workers, Durable Object namespaces, KV, R2 and D1 listings were equal before and after, and both Workers were deleted.

## Reproduce

```sh
node experiments/derived-extent/prepare.ts image.mem manifest.json experiments/derived-extent/assets
node experiments/derived-extent/drive.ts
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

`prepare.ts` needs a raw memory image and its manifest with the allocator layout. The driver needs `CLOUDFLARE_ACCOUNT_ID` and `CLOUDFLARE_API_TOKEN` and never prints or writes them or the Worker URL.

## Scope

One boundary of one site, at the moment of restore: the memory holds the restored bytes and no guest is running. The guest regrows on admin and write chains, which this study does not follow on the platform. Every reading is the maximum of one minute row, and the three rounds are identical to the byte. The library idle reading includes both block assets, so the decoder's own charge is not separated from them. The request-time `ms` of the driver reads 0 because the Workers clock does not advance during synchronous work, so no timing comes from this study.

## Findings

The meter reads 74,413,391 bytes (70.97 MiB) for the 1,024-page arm and 28,276,048 bytes (26.97 MiB) for the 249-page arm, in all three rounds. The difference is 46,137,343 bytes (44.00 MiB), 90.8% of the 50,790,400 bytes planned. The library Worker with no memory reads 6,851,037 bytes (6.53 MiB) and the Worker without the library 1,310,744 bytes (1.25 MiB). The memory hashes returned by the object equal the hashes of the full image and of the extent image. No `exceededMemoryErrors` occurred.
