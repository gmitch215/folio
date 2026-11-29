# Derived Soak

Does a derived checkpoint store leak memory, grow its rows or lose exactness over 100,000 commits?

## Instrument

`scripts/research/derived-soak.ts` on Node 26.10 on Linux (Ryzen 9 9900X, `nice -n 19`, the box shared with other work). A 64-page (4 MiB) memory of structured words with one page in three left zero is checkpointed 100,000 times into `memoryDerivedCheckpointStore({ maxChain: 8 })` with `maxBloat` at the 1.0 it had then. Each commit first writes 16 random bytes into the memory. Fifty samples record the process RSS and heap, the codec's Wasm memory and persistent pool, the store's counters and the slowest commit since the previous sample. At the end the last checkpoint is restored into a fresh memory and compared with the live one.

## Rows

`raw.jsonl` has fifty `sample` rows and one `final` row.

## Reproduce

```sh
node scripts/research/derived-soak.ts results/memory/derived-soak/raw.jsonl 100000 64 16
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

The run took 1,379 s.

## Scope

One memory shape and one edit rate, in process with no SQL, on one machine. A Durable Object's row and CPU behavior is in the workerd test and is not measured here.

## Findings

All 100,000 commits succeeded and the final restore equals the live memory. RSS stayed between 177 and 195 MiB and the JavaScript heap between 7 and 11 MiB. The codec's Wasm memory stayed at 1,835,008 bytes and its persistent pool at 1,490,592 bytes from the first sample to the last. The store held between 8 and 32 rows at the samples, and 43,989 group rewrites kept it there. The slowest commit between samples was 132 ms.
