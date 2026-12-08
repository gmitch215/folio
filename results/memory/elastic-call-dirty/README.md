# Elastic Call Dirty

Does the call shape of the translation pass, given the dirty write table, run faster than the call shape with CRC checks on a real PHP interpreter? And does the inline shape with the dirty table do better?

## Null result

The call shape with the dirty write table is not faster than the call shape with CRC on this workload. Its median wall time is 9,215 ms against 9,080 ms for call with CRC, and the three runs overlap. The inline shape with the dirty write table is faster than the call arm: its median is 7,135 ms, about 21 percent less wall time. The dirty arms wrote 3.1 times as many pages as the CRC arm. The pager's `verify` option, which writes back only changed pages, was not exposed by the runner, so this study did not test it. Why the call shape shows no gain is not established.

## Instrument

- `scripts/research/elastic-translate.ts`: the translation pass. Its `dirty` option is accepted by the call shape and the inline shape. The call shape adds a second helper, `folio_xl_w`, which calls `slow_w` on stores when the write table is set.
- `scripts/research/elastic-pager.ts`: the pager that answers `folio.slow`, `folio.slow_w` and `folio.stack_miss`, fills the write table and returns the write-back delta.
- `scripts/research/derived-pager-php.ts`: `program(n)` builds the PHP guest that makes the strings, and `runArm` runs one arm. The arm is selected by the `PAGER_ARM` environment variable (`call`, `calldirty`, or `dirty` for the inline shape with the dirty table), and the arm directory by `PAGER_DIR`.
- `run.ts`: the runner. Its imports are relative to this repository.

The translation test `tests/unit/scripts/research/elastic-translate.test.ts` pins the output bytes of the inline, inline with dirty, and call arms by hash, so a change to the translator that alters the bytes fails the gate.

## Inputs

The guest makes 2,000 strings of 64 KiB, runs 512 frames, and uses `RawPoolStore`. The three arms run the same translated binary, a tuned PHP 8.5 interpreter with 4,876 exports, in three repetitions each, interleaved, one process per run. Other work shared the Mac during the runs.

The arm binaries were built by a scratch script that is not in this repository. It translated the tuned interpreter in the three shapes, with `pageShift` 16, `tableBits` 16 and the write table placed after the call tables.

## Artifacts

| File | Role |
| --- | --- |
| `raw.jsonl` | Nine rows, one per run: shape, repetition, wall time, logical and physical memory, store peak, hard fills, write-backs and the output. |
| `run.ts` | The runner. Its two import paths were rewritten from absolute paths to paths relative to this study. |

## Results

Wall time in milliseconds, three runs each, from `raw.jsonl`:

| Arm | Run 1 | Run 2 | Run 3 | Median |
| --- | --- | --- | --- | --- |
| call, CRC | 9005 | 9080 | 9196 | 9080 |
| call with dirty | 9053 | 13566 | 9215 | 9215 |
| inline with dirty | 7511 | 7135 | 7134 | 7135 |

Counts, identical in every run of an arm:

| Arm | Hard fills | Write-backs | Store peak MiB |
| --- | --- | --- | --- |
| call, CRC | 4578 | 2662 | 131.13 |
| call with dirty | 4615 | 8183 | 256.94 |
| inline with dirty | 4615 | 8183 | 256.94 |

The output, `sum=2880756213 n=2000 bytes=130951424`, is the same in all nine runs. The 13,566 ms run coincides with the load spike; the other two call-with-dirty runs are 9,053 and 9,215 ms.

## Controls

The call arm with CRC is the control. Its hard fills and write-backs are the same in all three of its runs, and all nine runs print the same output, so the arms compute the same result. The translation test pins the bytes of the three arms, so the timing comparison rests on equal generated code paths for each shape.

## Scope

Timing is on one Mac, one workload and n=3 per arm, with other work running on the machine. The runner does not use the pager's `verify` option, so the dirty arms write back every page the write table marks, whether or not its bytes changed, and a run with `verify` could change both the write-back counts and the wall times. This study did not measure that. The result is for this workload and this binary only.

## Reproduce

Not rerun by this export. The arm binaries are scratch builds from the tuned interpreter, which is not in the repository. To run an arm once the binaries exist:

```sh
PAGER_DIR=<arms directory> PAGER_ARM=<call|calldirty|dirty> node results/memory/elastic-call-dirty/run.ts 2000 512
```

The translator's byte pin is checked by `bunx vitest run --project unit tests/unit/scripts/research/elastic-translate.test.ts`.

Verify the artifacts with `node scripts/research/evidence.ts`.
