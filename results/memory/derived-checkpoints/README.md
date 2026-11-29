# Derived Checkpoints

How many bytes does a derived checkpoint store write and keep on real linear-memory chains, against the plain page store, and what do commit and restore cost?

## Instrument

`scripts/research/derived-checkpoints.ts` family of harnesses (Node 26.10, Linux, in-memory `node:sqlite`, one chain per process under `nice -n 19`, the box shared with other work) over the 32 multi-image chains imported from Drupflare's and gmux's local harnesses: Drupal and Thunder request chains, varbase chains and three gmux machine chains. A chain that restarts its process is split at the size drop, giving 49 segments. Each image is loaded into a `WebAssembly.Memory` and `saveCheckpoint`ed in order into the store under test; the last image of every segment, and every fourth image of one, is restored into a fresh memory and compared byte for byte.

The module image is the instantiate image of the module the chain ran (99.6% of its pages equal the boot image on the PHP chains; the gmux kernel has no active data segments, so its image is empty). `A` is the plain `sqlCheckpointStore`, 64 KiB pages. Run 4 compares the first design (`D0`, no whole-block zstd and no bloat rule), the defaults of that time (`D1`, `maxBloat` 1, zstd 6) and two isolating configurations. Run 6 adds the XOR block and tries `maxBloat` 0.5 (`N1`), 0.25 (`N2`), 1 (`N3`) and zstd level 9 (`N4`). Run 5 is one long single-process chain at `maxChain` 16 without the bloat rule, for restore against depth. The gmux rows come from a booted machine checkpointed three times (idle shell, after a command, mid-pipeline), with the kernel and BusyBox builds of the gmux repository.

## Rows

`raw.jsonl` has a `segment` row per run, segment and configuration: bytes written, bytes stored at the end, rows, block counts and bytes by kind, commit and restore times per checkpoint, and exactness. `gmux-machine` and `gmux-strategy` rows hold the machine checkpoints.

## Reproduce

```sh
node scripts/research/derived-checkpoints-export.ts raw.jsonl run4=DIR run5=DIR run6=DIR
node scripts/analyze/derived.ts
node scripts/research/evidence.ts
```

## Scope

The varbase chains rewrite much of a heap between requests, and no store here does much for them. The byte-weighted figure is dominated by the long gmux chains, whose memory is mostly zero; the chain median is the less flattering figure and both are reported. Times come from a shared box and carry load noise. The registered gate counted 28 chains and the data has 32 multi-image chains, so the gate is read over all 32. Chains here are four to twenty-four checkpoints long; behavior over thousands of commits is in [derived-soak](../derived-soak/README.md). The gmux machine is 127 MiB, not the 64 MiB of gmux's own checkpoint table, and the Katybug and fork-heavy sequences were not run through the machine harness.

## Findings

Against the plain store, the final configuration (`N2`: eight deltas at most, `maxBloat` 0.25, whole-block zstd level 6, the XOR block) writes 6.87 times fewer bytes byte-weighted, 8.03 times at the chain median, and holds 4.76 times fewer bytes at the end of a chain byte-weighted and 4.57 times at the chain median. The weakest chain is 2.18 times. Written bytes meet the registered 5x. Stored bytes do not meet it under either aggregation. By family, stored and written ratios are 4.7 and 8.1 on the Drupal and Thunder chains, 3.3 and 4.6 on the varbase chains and 79.5 and 46.0 on the gmux chains. All 2,232 restores in run 6 equal the checkpointed memory byte for byte.

The first design (`D0`, per-page frames and `maxChain` only) held 2.18 times fewer bytes and wrote 5.97 times fewer. In run 4 the whole-block zstd form alone (`D3` against `D0`) cut written and stored bytes by about 26%. The bloat rule alone (`D2` against `D0`) raised written bytes by about 13% and cut stored bytes by about 33%, and it raised written bytes on five chains by 3% to 26%. Run 6 varied the rule: `maxBloat` 0.5 held 4.65 times fewer than plain, 0.25 held 4.76 and 1 held 4.50, with written ratios 7.07, 6.87 and 7.30. Zstd level 9 held 4.69 times fewer than plain at a higher commit time. The XOR block holds 1.9% of block bytes at `maxBloat` 0.5 and 4.9% of delta-row bytes, from 0.2% on one varbase chain to 37.6% on one Thunder chain, and never appears in a keyframe row because a keyframe has no parent. The engine's match predictor would have covered at most 1.46% of the derived stream on any chain, 0.3% at the median, which is under the 2% the plan required to port it.

Commit wall time in run 6 has a median of 488 ms over segments for the final configuration, with eight varbase segments above one second at the median, a slowest median of 2.6 s and a slowest single commit of 3.5 s; encoding the changed pages is the cost. Restore wall time is at most 205 ms. In the one long chain at `maxChain` 16, restore stayed between 52 and 88 ms from zero to sixteen delta rows, with one sample at most depths. On the gmux machine the derived blocks of the second and third checkpoints are 40,660 and 35,411 bytes, against 375,754 and 355,779 for packed pages deflated, and the first checkpoint is 1,305,059 bytes against 1,138,393. Each restored memory equals its checkpoint and the machine continues; the machine's own kernel has no active data segments, so its first checkpoint has no module predictor.
