# Derived Memory Limits

What did the derived-memory engine fail to deliver on real memory images and real request traces, after the offline run priced them?

[Derived Memory](derived-memory.md) covers the engine run, the library and the gates that closed. This page keeps the results that came out smaller than the projection, slower than the baseline or unchanged from it. Every figure is local unless a row says deployed, and every row names the number of runs where the record has one.

## What Was Tried

The engine priced pages offline, then the library implemented the parts that survived and measured them on the same kinds of chains. Four follow-ups tested what the offline figures promised:

- A bound on how many bytes a displaced-match frame could save, against what codec v1 stores.
- Codec v2, which adds objectives and a displaced-match member, on Drupal and Thunder chains.
- The derived checkpoint store on a booted gmux machine, in Node and on a deployed Durable Object.
- A holder and a paged interpreter that keep cold memory as derived blocks while a program runs.

## What the Instrument Read

### Offline Projections Against Measured Chains

The offline engine reported ratios of raw bytes over coded bytes on its corpus. The library's store ratios are against the plain page store on a different set of chains, so the two rows are not a like-for-like pair.

| Source                                                                                                                             | Population                                                | Page-hash checkpoints          | Derived checkpoints                                          |
| ---------------------------------------------------------------------------------------------------------------------------------- | --------------------------------------------------------- | ------------------------------ | ------------------------------------------------------------ |
| [Engine run](https://github.com/gmitch215/folio/blob/master/experiments/derived-engine/RESULTS.md), offline                        | 19,335 snapshots in 3,269 chains                          | 29.8x (chain median 18.1x)     | 419.5x (chain median 882.8x)                                 |
| [derived-checkpoints](https://github.com/gmitch215/folio/blob/master/results/memory/derived-checkpoints/README.md), library, local | 32 chains, 49 segments, Drupal, Thunder, varbase and gmux | plain page store, the baseline | stored 4.76x fewer bytes, written 6.87x fewer, byte-weighted |

The displaced-match bound asks how far a smarter frame could go. It sums the bytes a block copied from a parent, module or earlier child page would save against a naive exception frame, and it is a frame-level estimate. The matcher ran once per family under a 16-byte window, a 32-byte minimum match and 64 hits a window.

| Family  | Pairs | Changed pages | Bound gain over the naive frame |
| ------- | ----- | ------------- | ------------------------------- |
| Drupal  | 54    | 169,440       | 44.11%                          |
| Thunder | 23    | 149,794       | 50.85%                          |
| gmux    | 28    | 14,888        | 65.53%                          |

Codec v1 already stores 34 to 38 percent of the naive baseline. On the same pairs the bound leaves more bytes than v1 stores:

| Family             | Naive baseline bytes | Bytes left after the bound's gain | Codec v1 block bytes | v1 over naive |
| ------------------ | -------------------- | --------------------------------- | -------------------- | ------------- |
| Drupal (31 pairs)  | 317,053,628          | 171,574,386                       | 120,784,994          | 38.10%        |
| Thunder (23 pairs) | 362,866,408          | 178,338,083                       | 125,283,431          | 34.53%        |

The bound is against the naive frame and not against v1, so it is not a saving over what the library stores. A saving over v1 needs a v1 encode of the far-copy frames, which was not run. Far copies, four or more blocks back, supply 27.5 percent of the Drupal baseline, 31.1 percent of the Thunder baseline and 64.4 percent of the gmux baseline, and they are the part v1's whole-block candidate cannot reach. The 64-hit cap binds on 2.4 to 7.8 percent of windows ([derived-displaced-bound](https://github.com/gmitch215/folio/blob/master/results/memory/derived-displaced-bound/README.md), one run per family).

### Codec v2 on Drupal and Thunder Chains

Local, a Linux box under an 8 GiB address-space limit, each objective once per chain (59 Drupal images over 5 chains, 25 Thunder images over 2 chains). Commit time is the median of per-chain medians.

| Family  | Objective | Written MiB | Stored MiB | Commit median ms | Restores exact |
| ------- | --------- | ----------- | ---------- | ---------------- | -------------- |
| Drupal  | v1        | 225.80      | 72.39      | 303.6            | 21 of 21       |
| Drupal  | fast      | 221.41      | 71.16      | 298.0            | 21 of 21       |
| Drupal  | bytes     | 212.87      | 71.74      | 2,760.1          | 21 of 21       |
| Thunder | v1        | 187.95      | 40.87      | 734.7            | 8 of 8         |
| Thunder | fast      | 185.51      | 40.58      | 748.0            | 8 of 8         |
| Thunder | bytes     | 178.82      | 40.31      | 8,144.6          | 8 of 8         |

The `bytes` objective writes 5 to 6 percent less than v1 and stores about 1 percent less, at 9 to 11 times the commit time. The `dm` member, the displaced match, is 0.48 percent of Drupal frame bytes and 0.31 percent of Thunder frame bytes under `bytes`, and it moves written and stored totals by less than 0.01 percent. All 174 restores of the first set and all 116 of the second matched the checkpointed image by size and SHA-256. The gmux family is not in these results, because one codec instance reserves about 6.3 GB of address space and two 256 MiB gmux memories did not fit the limit ([derived-codec-v2](https://github.com/gmitch215/folio/blob/master/results/memory/derived-codec-v2/README.md)).

### The gmux Arm

One booted 127.4 MiB machine and five checkpoints in Node, 9 repetitions, interleaved. Medians in ms. The deployed arm used a smaller 50 MiB machine, so its bytes are not comparable to the Node bytes.

| Measure, local                  | Shipping page store | Derived, `fast`                                           |
| ------------------------------- | ------------------- | --------------------------------------------------------- |
| Stored bytes after checkpoint 5 | 29,777,480          | 1,411,827                                                 |
| Rows at the end                 | 19                  | 191                                                       |
| Commit, checkpoint 1 and 5      | 60 and 48           | 221 and 120                                               |
| Restore, checkpoint 5           | 21                  | 122 through `loadCheckpoint`, 25 through the chunked path |

The `bytes` objective stores 1,237,504 bytes at the end and commits the first checkpoint in 1,593 ms. On the edge, five fresh Durable Objects restored exactly and took 730 ms of CPU for the keyframe commit and 237 ms for the delta, medians of 5 events. Those figures include the machine's own unwind and state encoding, so they are an upper bound on the store. No edge timing was measured for the shipping store, and no edge timing difference is claimed ([derived-gmux-arm](https://github.com/gmitch215/folio/blob/master/results/memory/derived-gmux-arm/README.md)).

### Live Capacity

A holder keeps cold chunks derived and only the touched chunks resident. The `dfs` trace is a 133 MiB PHP heap over 14 requests at 64 KiB chunks, replayed on a Linux box. A plain request averages about 363 ms there, from runs whose output differs from the golden transcript at two body hashes, so that mean is indicative. Medians of added codec time per request:

| Holder                  | Stored    | At 12.5% frames | At 25%   | At 50% |
| ----------------------- | --------- | --------------- | -------- | ------ |
| raw, 127 MiB held       | 126.9 MiB | 0               | 0        | 0      |
| zstd block per chunk    | 29.2 MiB  | 3,013 ms        | 756 ms   | 11 ms  |
| per-page derived frames | 36.0 MiB  | 8,923 ms        | 2,398 ms | 45 ms  |
| `derived-best`          | 28.6 MiB  | 9,454 ms        | 2,715 ms | 50 ms  |

Faults, evictions and write-backs are the same in every holder at each budget, so the holders differ only in how they encode. At 12.5 percent of the heap resident the holders add 8 to 26 times a plain request's time at the median. A holder lowers the bytes held and raises the time of each request, and the working set still has to fit the frames. At 50 percent frames the zstd block holder adds 3 percent at the median and 144 percent at the 90th percentile, and `derived-zstd` adds 4 and 197 percent ([derived-owner](https://github.com/gmitch215/folio/blob/master/results/memory/derived-owner/README.md), one run per cell).

The paged interpreter shows the same shape on a synthetic program. A 237.7 MiB heap ran in 21.8 MiB of physical memory over 256 frames, with 32.9 MiB in an in-memory derived store, and returned the all-resident checksum in all 42 matrix runs. The store is isolate memory, so the saving is smaller than the frames alone suggest. [Paged Interpreter Costs](paged-interpreter-costs.md) has the rows ([derived-pager](https://github.com/gmitch215/folio/blob/master/results/memory/derived-pager/README.md), Node on a Mac, n=3).

## What Does Not Carry Over

- The offline ratios are an upper bound from an oracle. The library's store reaches 4.76 times fewer bytes held than the plain page store, and the engine's own checkpoint figure was measured on another population.
- The displaced-match bound is against a naive frame. Against v1 it leaves more bytes than v1 stores, and the `dm` member changed the stored totals by 0.005 percent.
- The `bytes` objective saves 1 to 6 percent of bytes for 9 to 11 times the commit time. Whether it earns a place as a default is a decision these rows do not make.
- The gmux arm saves a large share of stored bytes and costs rows, commit time and `loadCheckpoint` time, which is about 6 times the shipping restore.
- A holder gives capacity at a time cost and leaves the working set unchanged. It does not reduce what a program needs resident to run at its normal speed.

## What Stays

The checkpoint store held. Over 32 imported chains of Drupal, Thunder, varbase and gmux memory, the final configuration writes 6.87 times fewer bytes than the plain page store byte-weighted and 8.03 times at the chain median, and holds 4.76 and 4.57 times fewer at the end of a chain. The weakest chain is 2.18 times. By family, stored and written ratios are 4.7 and 8.1 on Drupal and Thunder, 3.3 and 4.6 on varbase and 79.5 and 46.0 on gmux. All 2,232 restores of the last run are exact, restore takes at most 205 ms, and commit has a median of 488 ms because it encodes every changed page ([derived-checkpoints](https://github.com/gmitch215/folio/blob/master/results/memory/derived-checkpoints/README.md), local, one chain per process).

The gmux arm repeats the result on a booted machine: 1.41 MB stored against 29.8 MB in Node after five checkpoints, and 1.4 to 1.5 MB against about 52 MB for the recorded full image on the edge. Every restore was exact in both. The smaller restore into a reduced memory is covered in [Derived Memory](derived-memory.md).

## Where the Data Is

| Record                                                                                                                          | What it holds                                                       |
| ------------------------------------------------------------------------------------------------------------------------------- | ------------------------------------------------------------------- |
| [experiments/derived-engine](https://github.com/gmitch215/folio/tree/master/experiments/derived-engine)                         | the offline engine run and its `RESULTS.md`                         |
| [results/memory/derived-displaced-bound](https://github.com/gmitch215/folio/tree/master/results/memory/derived-displaced-bound) | bound rows by family, source kind and distance, and v1 stored pairs |
| [results/memory/derived-codec-v2](https://github.com/gmitch215/folio/tree/master/results/memory/derived-codec-v2)               | chain rows for `v1`, `fast`, `bytes` and `dm`, and codec timings    |
| [results/memory/derived-gmux-arm](https://github.com/gmitch215/folio/tree/master/results/memory/derived-gmux-arm)               | local and deployed rows and the edge tail events                    |
| [results/memory/derived-checkpoints](https://github.com/gmitch215/folio/tree/master/results/memory/derived-checkpoints)         | the 32-chain store comparison                                       |
| [results/memory/derived-owner](https://github.com/gmitch215/folio/tree/master/results/memory/derived-owner)                     | holder replays over the PHP request traces                          |
| [results/memory/derived-pager](https://github.com/gmitch215/folio/tree/master/results/memory/derived-pager)                     | the paged interpreter matrix                                        |
