# Checkpoint Peak

How much memory above a post-gc baseline do `saveCheckpoint` and `loadCheckpoint` peak at, before and after the bounded-peak change? The change copies each page through a view instead of a copy, and loads the pages in batches.

## Instrument

`scripts/research/checkpoint-peak.ts`, which runs each measured operation in a fresh child process. The peak is the kernel's high-water resident set (`maxRSS`) minus the same value after three gc calls. Run with:

```sh
node --expose-gc scripts/research/checkpoint-peak.ts
```

The defaults are 1,161 pages and three trials. Each cell of the table is the median of three fresh processes.

## Inputs

A generated 1,161-page memory, 72.6 MiB: a quarter zero pages, half small structured words and a quarter random bytes. Two stores are measured: a plain SQL store and a derived store (`sqlDerivedCheckpointStore`, using the page codec). Both use a file database with statements cached by query text.

The arms are:

- `legacy`: `copiesPages` is hidden, so `saveCheckpoint` slices each page as before, and `loadCheckpoint` loads every page at once.
- `bounded`: `copiesPages` is used on save, and `loadCheckpoint` runs with `batchPages: 16`.
- `bounded-gc`: as `bounded`, and the study collects after each write or batch.

## Artifacts

| File | Role |
| --- | --- |
| `run.log` | The output of the default run: one line per trial, then the summary table with medians and wall time. |

## Results

Peak above baseline, MiB, median of three trials. Wall time is the median in milliseconds.

| Operation | Store | Legacy | Bounded | Bounded with gc | Wall ms (legacy, bounded, bounded-gc) |
| --- | --- | --- | --- | --- | --- |
| save | plain | 154.9 | 86.0 | 22.8 | 214, 197, 362 |
| save | derived | 141.5 | 66.9 | 23.7 | 913, 930, 1004 |
| load | plain | 144.1 | 60.9 | 1.9 | 133, 98, 181 |
| load | derived | 94.8 | 26.5 | 1.3 | 136, 114, 192 |

The saved copy of the image is gone: the bounded save no longer holds about 70 MiB, and the bounded load no longer holds the full image. The remaining 67 and 86 MiB on a save, and 27 and 61 MiB on a load, are row buffers waiting for the collector. With a collection after every write or batch, the peak falls to 23 MiB on a save and 1 to 2 MiB on a load. The live bound is one batch plus one group row. The peak a deployed isolate sees depends on when V8 collects.

## Controls

The legacy arm is the control, run through the same code with the bounded path switched off. Each trial is a fresh process, so memory V8 kept from an earlier run cannot hide a peak. The derived codec is created and warmed before the baseline is taken.

## Scope

Local only: macOS, Node 26.8.2, one page count. Wall time is unchanged within noise. The consumer's own figures (save 94.8 and load 89.4 MiB through the derived store) came from another harness and are not directly comparable. The study does not measure a Workers isolate, and the figure for a deployed isolate depends on the collection timing described above.

The default `loadCheckpoint` path is unchanged and still holds the whole image. The bound needs `batchPages`.

## Reproduce

```sh
node --expose-gc scripts/research/checkpoint-peak.ts > results/memory/checkpoint-peak/run.log
```

Not rerun by this export. The run writes its databases under `build/research/checkpoint-peak/`, which is ignored by git.

Verify the artifact with `node scripts/research/evidence.ts`.
