# Paged Interpreter Costs

What does it cost to run a PHP interpreter whose linear memory is paged through a fixed set of frames, in time and in resident memory?

The [Elastic Memory](elastic-memory.md) and [Derived Memory](derived-memory.md) pages show that a translated interpreter completes a heap far larger than its frames with exact output. This page records the price: the check on every access, the faults and the store, the resident memory once the store is counted, and one change to the translation that did not lower the time.

## What Was Tried

The shipped PHP 8.5 interpreter (14,216,041 bytes) was translated by a Binaryen pass so every checked load and store goes through a 64 KiB page table. It has two shapes. The inline shape (44,590,928 bytes) puts the lookup in the access and keeps a write table of dirty pages. The call shape (18,607,583 bytes) calls a helper on a miss. A pager keeps a fixed number of frames and evicts with a CLOCK hand into one of three stores: a map of raw copies, an in-memory derived block per page, or derived blocks in memory up to a pool size with the oldest dirty blocks spilled to SQLite rows.

The program builds 1,500 or 3,000 PHP strings of 64 KiB, one in three incompressible, and hashes them. The control gives the module a frame for every page. The native arm runs the shipped module with no translation. The runs are Node 26 on a Mac, one process per cell, three repetitions, with the interleaving and the cell list in the study README.

A second study ran the call shape with the dirty write table on a tuned interpreter, 2,000 strings and 512 frames, three runs per arm.

## What the Instrument Read

### The Check on Every Access

All figures are local, 1,500 strings, median of 3. The multiplier is the all-resident wall over the native wall of 4,240 ms (4,017, 4,240 and 4,445), computed here from the rows.

| Shape  | Module bytes | All-resident wall | Multiplier over native | With the derived store, 256 frames |
| ------ | ------------ | ----------------- | ---------------------- | ---------------------------------- |
| inline | 44,590,928   | 5,124 ms          | 1.21x                  | 5,481 ms, 1.29x                    |
| call   | 18,607,583   | 6,583 ms          | 1.55x                  | 6,650 ms, 1.57x                    |

On PHP renders the check costs more. Tau is the translated render over the native render, minus one. The full path (`bcd`) reads 1.581 on the stock front page, 1.287 on a Thunder login and 1.088 on a Thunder admin route, ten pairs per cell on a quiet Linux box, which is about 2.1 to 2.6 times native. The registered gate of a median tau of at most 1 on each route was not met. The same study reads 0.039 with no access checked, so the checks are the tax ([translation-tau-rig](https://github.com/gmitch215/folio/blob/master/results/execution/translation-tau-rig/README.md), [translation-check-elision](https://github.com/gmitch215/folio/blob/master/results/execution/translation-check-elision/README.md), [Elastic Memory](elastic-memory.md#translating-every-access)).

### Faults and Store Time

Same program, 256 frames (16 MiB), 1,500 strings, a 237.7 MiB logical heap, median of 3 with the range.

| Shape  | Store                       | Wall ms (range)        | Hard faults | Write-backs | Spill rows written and read |
| ------ | --------------------------- | ---------------------- | ----------- | ----------- | --------------------------- |
| inline | raw copies                  | 5,421 (5,233 to 5,426) | 3,520       | 6,843       |                             |
| inline | derived, in memory          | 5,481 (5,338 to 5,514) | 3,520       | 6,843       |                             |
| inline | derived, 8 MiB pool, SQLite | 6,309 (6,264 to 6,452) | 3,520       | 6,843       | 6,498 and 3,246             |
| inline | derived, 2 MiB pool, SQLite | 6,648 (6,447 to 6,678) | 3,520       | 6,843       | 6,733 and 3,408             |
| call   | raw copies                  | 6,619 (6,550 to 6,723) | 3,483       | 2,050       |                             |
| call   | derived, in memory          | 6,650 (6,632 to 6,846) | 3,483       | 2,050       |                             |
| call   | derived, 8 MiB pool, SQLite | 7,254 (7,217 to 7,276) | 3,483       | 2,050       | 1,936 and 3,241             |
| call   | derived, 2 MiB pool, SQLite | 7,249 (7,132 to 7,261) | 3,483       | 2,050       | 2,026 and 3,408             |

At 3,000 strings (333.8 MiB logical heap) the in-memory derived store takes 10,521 ms inline and 13,468 ms call. A 4 MiB pool with SQLite takes 12,748 ms inline and 15,056 ms call, with 12,273 and 4,615 spill rows written. That size has no all-resident or native control.

The time over the all-resident run is 357 ms for the in-memory derived store, 1,185 ms for the 8 MiB pool and 1,524 ms for the 2 MiB pool in the inline shape. The translation accounts for most of the extra time against native, and paging for little, because the program touches each string once. A program that revisits its pages is not covered by this run. Every one of the 42 matrix runs returned the all-resident checksum, and the three native runs returned the same output.

### Resident Memory With the Store Counted

The physical memory of the run is the same 21.8 MiB (inline) or 21.6 MiB (call) in every arm, and it leaves out the store. It covers frames, page tables and the fixed regions. It leaves out the compiled code of the module. The store is isolate memory when it lives in memory, so the resident total is the sum, computed here:

| Store, inline, 1,500 strings | Store MiB | Frames and tables MiB | Sum MiB |
| ---------------------------- | --------- | --------------------- | ------- |
| raw copies                   | 224.94    | 21.8                  | 246.7   |
| derived, in memory           | 32.93     | 21.8                  | 54.7    |
| derived, 8 MiB pool          | 7.97      | 21.8                  | 29.8    |
| derived, 2 MiB pool          | 1.96      | 21.8                  | 23.8    |

The native run holds 238.1 MiB, and the all-resident translated run 305.8 MiB. A raw store moves memory and saves none. The rows beyond the pool live in SQLite and cost the spill time above.

A consumer measured the same effect on a Thunder cache flush through Drupflare's local harness. Counting the derived store, the net resident saving was 4, 17 and 25 MiB at 768, 512 and 384 frames against 91.0 MiB of native linear memory (consumer's local run, stock Drupal, n=3). The 37.8 MiB of frames and page tables at 512 frames leaves out the 22.4 MiB derived store, which the residency estimate does not see, so that figure overstates the saving against 91.0 MiB. The record is in the [Technical Report](../../TECHNICAL_REPORT.md#derived-memory), and its raw rows are not in this repository.

### The Call Shape With the Write Table

The call shape was given the dirty write table to see whether it would match the inline shape. Wall time in ms, three runs each, interleaved, other work shared the Mac:

| Arm               | Run 1 | Run 2  | Run 3 | Median | Hard fills | Write-backs | Store peak MiB |
| ----------------- | ----- | ------ | ----- | ------ | ---------- | ----------- | -------------- |
| call, CRC         | 9,005 | 9,080  | 9,196 | 9,080  | 4,578      | 2,662       | 131.13         |
| call, dirty table | 9,053 | 13,566 | 9,215 | 9,215  | 4,615      | 8,183       | 256.94         |
| inline, dirty     | 7,511 | 7,135  | 7,134 | 7,135  | 4,615      | 8,183       | 256.94         |

The 13,566 ms run coincides with a load spike on the machine. The output was the same in all nine runs.

## What Does Not Carry Over

- The call shape with the dirty table is not faster than the call shape with CRC checks. The medians are 9,215 and 9,080 ms and the three runs overlap. The dirty arms wrote back 8,183 pages against 2,662 and held a store peak of 256.94 MiB against 131.13 MiB. The pager's `verify` option, which writes back only changed pages, was not exposed by the runner and was not tested, and why the call shape shows no gain is not established ([elastic-call-dirty](https://github.com/gmitch215/folio/blob/master/results/memory/elastic-call-dirty/README.md)).
- The inline shape runs faster than the call shape, 5,124 against 6,583 ms all-resident in the pager matrix and 7,135 against 9,080 ms in the write table study, and its module is 44.6 MB against 18.6 MB. The two shapes trade time for module size, and the studies do not pick one.
- The multipliers come from a synthetic program on one Mac under Node, not workerd, so there is no platform meter figure. A third of its strings are incompressible and the derived store compresses the heap 6.8 times here. That ratio is not a figure for a real Drupal heap.
- The compiled module counts against the isolate. The pager study leaves it out of the memory figures.

## When It Is Worth It

Paging is a slow overflow tier. It fits a program that does not run otherwise, because its heap passes the isolate's memory limit and nothing smaller will hold it. Three conditions decide whether it pays:

1. The program exceeds its limit with the store counted. The net saving can be small, so a program near the limit may not fit.
2. The working set fits the frames. The synthetic program touches its strings once and takes 3,520 hard faults over 1,500 strings. A program that cycles through more pages than it has frames faults on each pass.
3. The all-resident multiplier is acceptable. It is 1.21x to 1.55x on the synthetic program and about 2.1x to 2.6x native on the PHP renders measured.

The records show the interpreter completing an oversized heap with exact output at these costs. They do not show a program that gets faster, and they do not show a platform meter figure for the translated module.

## Where the Data Is

| Record                                                                                                                        | What it holds                                                                   |
| ----------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------------------- |
| [results/memory/derived-pager](https://github.com/gmitch215/folio/tree/master/results/memory/derived-pager)                   | the 45 runs of the matrix, its summary and the module sizes                     |
| [results/memory/elastic-call-dirty](https://github.com/gmitch215/folio/tree/master/results/memory/elastic-call-dirty)         | the nine runs of the call-shape write table study and its runner                |
| [results/memory/swap-trace](https://github.com/gmitch215/folio/tree/master/results/memory/swap-trace)                         | replay against the real pager on synthetic guests, and the trace arm's slowdown |
| [results/execution/translation-tau-rig](https://github.com/gmitch215/folio/tree/master/results/execution/translation-tau-rig) | tau by route and arm on the PHP renders                                         |
| [Technical Report](../../TECHNICAL_REPORT.md#derived-memory)                                                                  | the consumer record of net resident saving, with no rows in `results/`          |
