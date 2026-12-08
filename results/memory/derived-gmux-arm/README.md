# Derived gmux Arm

Does the derived checkpoint store, with its codec in `fast`, `bytes` and `v1` objectives, write and hold fewer bytes than the shipping page store on a real gmux machine image, both in Node and when deployed to a free Cloudflare account, and what does that cost in rows, commit time and restore time?

## Verdict

The derived store holds about 20 times fewer bytes than the shipping page store in Node, and about 35 times fewer than the recorded full image on the edge. It writes 3 to 20 times more rows and costs more CPU to commit and to restore. The deployed arm covers the derived store at `fast` only. Every restore was exact.

## Instrument

The gmux experiment is `experiments/machine-checkpoint-derived/` in the gmux repository. Its scripts are `scripts/capture.ts` (builds the checkpoint chain), `scripts/phase1.ts` (local Node arms), `scripts/phase2.ts` (deployed Worker run) and `scripts/tail-events.ts` (reduces `wrangler tail` output). The Worker source is `src/worker.ts` and `src/path.ts`. The derived store is the library's `sqlDerivedCheckpointStore` with `objective: 'fast'` by default, and the library's codec is the one in this repository at the codec v2 port.

Phase 1 ran under Node 26.8.2 on a shared laptop, with `node:sqlite` in memory for both stores. Phase 2 ran one Durable Object class, with the codec compiled into the bundle (12,674.65 KiB, 3,787.36 KiB gzipped).

Chain: one booted 127.4 MiB machine (133,562,368 bytes, 2,038 pages), then five checkpoints, each continuing from a restore of the one before. The steps were an idle shell, a command, a mid-pipeline job, the job after it finished, and six files written. The mid-pipeline job finished after restore with the expected SHA-256. The host-state blob is 120,684 to 126,920 bytes per checkpoint and goes into both stores. The module image is 0 bytes, because the gmux kernel has only passive data segments.

Deployed machine: 800 pages (51,904,512 bytes), the size the recorded deployed checkpoint runs boot. A 127 MiB machine does not fit an isolate beside the store. Phase 1 and Phase 2 byte figures are therefore for different machines.

## Results, Local (Phase 1)

Repetitions: n = 9, arms interleaved inside each repetition. Byte rows were identical in all nine repetitions.

Stored bytes after each checkpoint:

| arm           | after 1    | after 2    | after 3    | after 4    | after 5 (end) | rows at end |
| ------------- | ---------- | ---------- | ---------- | ---------- | ------------- | ----------- |
| shipping      | 12,540,382 | 16,800,514 | 20,018,198 | 24,927,499 | 29,777,480    | 19          |
| derived fast  | 1,303,139  | 1,316,707  | 1,341,220  | 1,364,695  | 1,411,827     | 191         |
| derived bytes | 1,147,371  | 1,160,170  | 1,182,959  | 1,202,021  | 1,237,504     | 191         |
| derived v1    | 1,303,139  | 1,330,428  | 1,373,002  | 1,415,511  | 1,427,940     | 179         |

Commit time, median in ms (min to max in the source):

| checkpoint | shipping | derived fast | derived bytes | derived v1 |
| ---------- | -------- | ------------ | ------------- | ---------- |
| 1 idle     | 60       | 221          | 1,593         | 215        |
| 2 command  | 46       | 106          | 277           | 103        |
| 3 pipeline | 47       | 110          | 305           | 105        |
| 4 wait     | 47       | 112          | 324           | 109        |
| 5 files    | 48       | 120          | 367           | 124        |

Restore time, median in ms. `loadCheckpoint` is the library call, which decodes every page and then verifies every hash. "Chunked" is the path the deployed Worker uses, 16 pages at a time into the target without a hash check.

| checkpoint | shipping | fast, loadCheckpoint | fast, chunked | bytes, loadCheckpoint | bytes, chunked | v1, loadCheckpoint | v1, chunked |
| ---------- | -------- | -------------------- | ------------- | --------------------- | -------------- | ------------------ | ----------- |
| 1          | 13       | 119                  | 19            | 130                   | 21             | 119                | 18          |
| 3          | 18       | 122                  | 21            | 137                   | 23             | 119                | 20          |
| 5          | 21       | 122                  | 25            | 130                   | 25             | 121                | 21          |

Rows written per checkpoint are the same in all repetitions: shipping 5 to 9, derived fast 18 to 129, derived bytes 18 to 129, derived v1 18 to 129. The derived counts are SQLite `changes` in Node, which do not count index writes. The edge counts do.

## Results, Deployed (Phase 2)

Five fresh Durable Objects. Each booted the machine, started a background job, took checkpoint 1 mid-pipeline, aborted, confirmed a new instance, restored, finished the job, took checkpoint 2, aborted again, confirmed a new instance, and restored. All five restores matched the SHA-256 exactly, and the shell answered after the final restore.

| step                    | rows written        | block bytes            | host-state bytes | stored after                                  |
| ----------------------- | ------------------- | ---------------------- | ---------------- | --------------------------------------------- |
| table creation          | 5                   |                        |                  |                                               |
| checkpoint 1 (keyframe) | 101 (all five)      | 1,407,743 to 1,492,693 | 73,680 to 74,103 | 50 rows, 1.41 to 1.50 MB, plus 1 manifest row |
| checkpoint 2 (delta)    | 32 to 34 per object | 14,772 to 16,736       | 67,289 to 67,868 | 65 to 66 rows, 1.43 to 1.51 MB, plus manifest |

Run total: 673 rows written (the Worker's own cursor sum), about 1,795 rows read. The composite primary key `(g, epoch)` writes an index row for each group row, so a group row counts twice.

Edge CPU time per invocation, from `wrangler tail`, in ms (median; n is the number of events received):

| step                    | n   | cpuTime | wallTime |
| ----------------------- | --- | ------- | -------- |
| boot (to first prompt)  | 5   | 258     | 264      |
| checkpoint 1 (keyframe) | 5   | 730     | 828      |
| restore 1               | 4   | 130     | 131      |
| finish (`wait; cat`)    | 5   | 2,577   | 2,583    |
| checkpoint 2 (delta)    | 5   | 237     | 259      |
| restore 2               | 5   | 123     | 123      |

These include `Machine.checkpoint()` (the stack unwind), `encodeSnapshot`, page hashing, the commit and `storage.sync()`. They are not the store alone. In Node, `Machine.checkpoint()` alone took 49 to 107 ms on the 127 MiB machine.

Edge commit path: the Worker commits through page views with the store's `commit`, and restores through `restoreChunked`. Those were chosen because a first `saveCheckpoint` copies every page, and `loadCheckpoint` decodes every page before writing any. The Node restore columns above use `loadCheckpoint` and the chunked path, so both are shown.

## Comparison With Recorded Figures

Recorded figures come from `results/memory/derived-checkpoints/` in this repository and from the gmux technical report. They are a synthetic store-only probe on a 64 MiB image, not paired with this run.

| quantity                     | recorded                     | this run, derived fast                                             |
| ---------------------------- | ---------------------------- | ------------------------------------------------------------------ |
| checkpoint, 5% dirty, packed | 7 ms, 2 rows                 | delta checkpoint of a 50 MiB machine: median 237 ms, 32 to 34 rows |
| checkpoint, full image       | 301 ms, 34 rows              | keyframe checkpoint: median 730 ms, 101 rows                       |
| restore, packed / full       | 4 ms / 112 ms                | 123 to 130 ms                                                      |
| stored bytes, full image     | 27 rows of 2 MB, about 52 MB | 1.4 to 1.5 MB in 65 to 66 rows after two checkpoints               |

Phase 1 first-checkpoint shipping payload, 12,387,088 bytes, matches the recorded 12,387,060 packed bytes. The derived first-checkpoint payload is 1,155,703 bytes for `fast` and `v1`, and 999,935 for `bytes`. The recorded derived figure was 1,305,059 blocks (1,138,393 packed-deflated), from a different run of the same machine.

## Scope

Read the stored-byte row as the finding. Read the timing rows as an upper bound on the store, because the edge figures include the machine's own unwind and state encoding and cannot be split from the store on the edge.

No shipping, `bytes` or `v1` edge CPU time was measured. The shipping edge figures are the recorded ones. No edge timing difference between derived and shipping is claimed.

Phase 1 timings are Node wall time on a shared laptop with a load average of 4 to 7 from other work. The interleaving and the spreads above are the answer to that load. Five checkpoints per arm cannot carry a correlation, so none is claimed between commit time and stored bytes. Derived commit time follows the number of changed pages, not stored bytes.

On the edge, the keyframe commit of the 50 MiB machine did not run the isolate out of memory, because the commit hands the store page views, not copies. A first `saveCheckpoint` copies every page, and that path was not tested on the edge.

The account meter did not record Durable Object rows during the run. The Worker's cursor sum (673 rows written) is the figure to use. The rows written were 673 of the planned cap of 20,000, and the planned estimate was about 950. The run was priced before deploy, with a stop limit of 3,000.

The deployed arm stores 1.4 to 1.5 MB after two checkpoints and writes 133 to 135 rows per object. The shipping store's edge row counts were not measured here.

## Reproduce

Not rerun by this export. The chain and the deployed Worker belong to the gmux repository, and the deployed run needs an account.

```sh
# from the gmux repository, experiments/machine-checkpoint-derived
node scripts/capture.ts <chain-dir>
REPS=9 CONFIGS=shipping,derived-fast,derived-bytes,derived-v1 node scripts/phase1.ts <chain-dir> <out>/phase1.json
node scripts/phase2.ts <out>/phase2.json <tail-log>      # deployed, needs an account
node scripts/tail-events.ts <tail-log> <out>/phase2-tail-events.json
node scripts/research/evidence.ts                        # in this repository
```

The chain directory and the tail log are not in either repository. The raw tail log holds the Worker's address, so it is not kept.
