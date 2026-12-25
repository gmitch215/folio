# Derived Pager

Does a PHP interpreter run to the same output when its linear memory is paged through derived blocks held in memory, and what does that cost in memory and time?

## Instrument

`scripts/research/derived-pager-php.ts` (Node 26.8, macOS, one process per cell). The shipped PHP 8.5 interpreter (14,216,041 bytes) is translated by the Binaryen pass in `scripts/research/elastic-translate.ts` so every checked load and store goes through a 64 KiB page table, in two shapes: inline (44,590,928 bytes, with a write table that tracks dirty pages) and call (18,607,583 bytes). The pager (`elastic-pager.ts`) keeps a fixed number of 64 KiB frames, 256 here (16 MiB), and evicts with a CLOCK hand. Evicted pages go to a store:

- `raw`: a map of 64 KiB copies, which moves memory and saves none.
- `derived`: `DerivedPageStore`, one derived block per page (zero, raw or whole-block zstd level 1), in memory.
- `tiered`: `TieredPageStore`, derived blocks in memory up to a pool size, then the oldest dirty blocks go to SQLite rows through `node:sqlite`.

The program builds 1,500 or 3,000 PHP strings, one in three incompressible (`mt_rand` words), the rest repeated text, then hashes them. The control arm gives the module enough frames to keep every page resident. The native arm runs the shipped module with no translation and no pager.

## Rows

`raw.jsonl` has a `run` row per cell and repeat (shape, store, string count, pool size, output, wall time, logical and physical memory, store bytes and peak, fills, write-backs, spill rows) and a `module` row per module size.

## Reproduce

```sh
node scripts/research/derived-pager-php.ts matrix results/memory/derived-pager/raw.jsonl 3
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

The matrix needs the Drupflare worker tree for the interpreter, its glue and `php-wasm` (`DRUPFLARE_WORKER`), and the call-shaped module built into `/private/tmp/folio-pager-call` by `build-elastic.ts --arm=call`. The native rows were appended by running the `native` arm three times.

## Scope

A synthetic program on one machine under Node, not workerd, so there is no platform meter figure. The compression ratios depend on the content: a third of the strings are incompressible, and a real Drupal heap compressed 3.2 to 4.5 times per page in the engine's measurements, against 6.8 times here. Memory figures are the physical wasm memory (frames, tables and the fixed regions) plus the store, and leave out the module's compiled code. Time is the PHP run only, with boot excluded. The Thunder, Drupal and gmux figures in the technical report come from Drupflare's local workerd harness and are not in this repository.

## Findings

Every run of every arm returned the same checksum as the all-resident control at each string count: 42 matrix runs plus 3 native runs, one output per count.

With 256 frames, 1,500 strings and a 237.7 MiB logical heap, the physical memory is 21.8 MiB (inline) or 21.6 MiB (call), against 305.8 MiB when every page is resident. The evicted pages take 224.9 MiB in a raw store (99.1 MiB in the call shape, which writes back fewer pages), 32.9 MiB in the derived store, and 2.0 or 8.0 MiB in the tiered store with a 2 or 8 MiB pool and the rest in SQLite: 6,733 rows written and 3,408 read for the 2 MiB pool in the inline shape, 2,026 and 3,408 in the call shape. At 3,000 strings (333.8 MiB logical heap) the derived store holds 66.0 MiB and a 4 MiB pool spills 12,273 rows (inline) or 4,615 (call).

Median wall time against 4.24 s native (4.02, 4.24 and 4.45 s): the inline shape takes 5.12 s with every page resident, 5.42 s over a raw store, 5.48 s over the derived store and 6.31 s over the tiered store with an 8 MiB pool. The call shape takes 6.58 s resident, 6.65 s derived and 7.25 s tiered. With 3,000 strings the derived store takes 10.5 s inline and 13.5 s call, and the 4 MiB tiered pool 12.7 s and 15.1 s. The translation accounts for most of the extra time here, paging for little, because the program touches its strings once.
