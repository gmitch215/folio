# Defrost

What does it cost to find and restore the pages of a boot image that changed, and do the chunked images a consumer publishes apply to the same bytes Folio hashes?

## Instrument

`scripts/research/defrost-scan.ts` times the defrost scan and the scan with copy against `src/memory/defrost.ts`. The scan hashes every live page and compares the hash with the image hash. The scan with copy is `restoreChanged`, which runs the same scan and copies the pages whose hash differs. Usage:

```sh
node scripts/research/defrost-scan.ts raw.jsonl summary.md
```

The parity check reads two published chunked images, parses each index with `parseImageIndex`, applies it into a fresh `WebAssembly.Memory` with `applyImageChunks`, and hashes and byte-compares every indexed page against its chunk file. The check is a one-off script that reads files outside this repository, so it is described here and not copied. The chunk format and its parser are in `src/memory/image-chunks.ts`.

## Inputs

The scan generates its own memory. Each row sets a memory size (64 or 88 MiB), a page size (64 KiB or 4 KiB) and a dirty fraction (0.5, 2, 10 or 25 percent). Dirty pages are the image bytes XOR a seeded nonzero mask, so every byte of a dirty page differs. Each configuration runs 3 warm-up and 15 timed repeats.

The parity check reads the `index.json` and chunk files of two images, `pack` and `claimed`. Both are version 2 indexes with three chunk files each.

## Artifacts

| File | Role |
| --- | --- |
| `raw.jsonl` | One row per configuration: memory, dirty fraction, page size, dirty page count, found count, timings. 480 rows. |
| `summary.md` | The scan table from the same run, with min, median and max per arm. |
| `parity.json` | The parity result for both images. |

## Results

Scan only, at 64 KiB pages: about 15.5 ms per 64 MiB and about 21.3 ms per 88 MiB, medians across the dirty fractions. Both are nearly flat in the dirty fraction. The copy adds time in proportion to the dirty pages. At 25 percent dirty, 64 MiB at 4 KiB pages, the scan with copy has a median of 20.8 ms against 16.0 ms for the scan alone.

Parity, from `parity.json`:

| Image | Version | Byte length | Extent pages | Chunk files | Indexed pages | Hash mismatches | Byte mismatches |
| --- | --- | --- | --- | --- | --- | --- | --- |
| pack | 2 | 19,333,120 | 295 | 3 | 86 | 0 | 0 |
| claimed | 2 | 19,660,800 | 300 | 3 | 91 | 0 | 0 |

The 177 indexed pages hash to the same values in the consumer's index and in `pageHash`, so the two implementations agree on the published data.

## Controls

The scan arm is the control: it hashes every page and finds the dirty set without copying. Every row found the dirtied page count, 0 of 480 mismatched, and no run went off its expected count. Each row is a median of 15 timed repeats after warm-up.

## Scope

The timings come from Node 26.8.2 on an Apple M2 Pro Mac (darwin, arm64). The load average was 2.5 to 3.5 during the run, so the timings are not isolated and only the ratios inside one run should be read. No other runtime was measured, and no Workers number is in this study.

The copy decision is the 32-bit page hash alone. `pageHash` is linear modulo 2^32 with multiplier 31, so a change of +1 at word 0 and -31 at word 1 keeps the hash, and that page is not copied. The unit test `a page whose change keeps its 32-bit hash is not copied` pins this limit. `restoreChanged` is therefore exact only up to hash collisions. Random dirt collides rarely; a structured change can collide.

## Reproduce

The scan is reproducible from the repository root:

```sh
node scripts/research/defrost-scan.ts results/boot/defrost/raw.jsonl results/boot/defrost/summary.md
```

Not rerun by this export: the scan command above, which produced these files from the source tree, and the parity check, which needs the consumer's `index.json` and chunk files. The parity check's inputs are not in the repository.

Verify the artifacts with `node scripts/research/evidence.ts`.
