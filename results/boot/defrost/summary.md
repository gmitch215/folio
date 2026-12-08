# Defrost scan microbenchmark

Node v26.8.2 on darwin arm64, CPU "Apple M2 Pro". Load average 2.55 4.37 5.62 at start, 3.48 4.47 5.63 at end. 15 timed repeats after 3 warm-ups per row. Times are milliseconds.

Dirty pages are the image bytes XOR a random nonzero mask, so every byte of a dirty page differs. "scan" hashes every live page and compares it with the image hashes. "scan+copy" is `restoreChanged`, which does the same scan and copies the pages whose hash differs. Times cover the Node 26 run on this Mac only. They are not a claim about any other runtime.

| memory | dirty | page | dirty pages | scan min / median / max | scan+copy min / median / max | runs off |
| --- | --- | --- | --- | --- | --- | --- |
| 64 MiB | 0.5% | 64 KiB | 5 | 15.44 / 15.52 / 15.73 | 15.57 / 15.83 / 21.20 | 0 |
| 64 MiB | 2.0% | 64 KiB | 20 | 15.42 / 15.48 / 16.66 | 15.72 / 15.88 / 16.42 | 0 |
| 64 MiB | 10.0% | 64 KiB | 102 | 15.42 / 15.50 / 15.90 | 17.07 / 17.17 / 18.38 | 0 |
| 64 MiB | 25.0% | 64 KiB | 256 | 15.39 / 16.18 / 23.73 | 20.43 / 20.75 / 22.33 | 0 |
| 64 MiB | 0.5% | 4 KiB | 82 | 16.36 / 17.00 / 19.76 | 16.03 / 16.86 / 18.97 | 0 |
| 64 MiB | 2.0% | 4 KiB | 328 | 15.93 / 16.05 / 16.99 | 16.31 / 16.50 / 18.60 | 0 |
| 64 MiB | 10.0% | 4 KiB | 1638 | 15.98 / 16.07 / 16.21 | 17.78 / 18.11 / 19.17 | 0 |
| 64 MiB | 25.0% | 4 KiB | 4096 | 15.93 / 16.02 / 16.46 | 20.58 / 20.81 / 22.29 | 0 |
| 88 MiB | 0.5% | 64 KiB | 7 | 21.19 / 21.28 / 22.45 | 21.38 / 21.44 / 22.47 | 0 |
| 88 MiB | 2.0% | 64 KiB | 28 | 21.18 / 21.30 / 30.93 | 21.60 / 21.69 / 23.04 | 0 |
| 88 MiB | 10.0% | 64 KiB | 141 | 21.16 / 21.21 / 21.31 | 23.42 / 23.49 / 24.36 | 0 |
| 88 MiB | 25.0% | 64 KiB | 352 | 21.19 / 21.39 / 22.18 | 26.95 / 27.15 / 29.72 | 0 |
| 88 MiB | 0.5% | 4 KiB | 113 | 22.02 / 22.22 / 48.41 | 21.98 / 22.06 / 22.20 | 0 |
| 88 MiB | 2.0% | 4 KiB | 451 | 22.58 / 23.12 / 31.78 | 22.76 / 23.05 / 25.07 | 0 |
| 88 MiB | 10.0% | 4 KiB | 2253 | 21.96 / 22.40 / 24.02 | 24.48 / 24.74 / 26.16 | 0 |
| 88 MiB | 25.0% | 4 KiB | 5632 | 21.94 / 22.40 / 29.19 | 28.36 / 28.41 / 29.13 | 0 |

Rows with a found count other than the dirtied count: 0 of 480.
