# Fuzz Harnesses

libFuzzer harnesses for the engine's parsers. Each target reads untrusted input (WebAssembly
binaries, coredumps, codec payloads, corpus YAML, registry JSON, memory images) and checks that the
parser rejects it or returns a valid result without a memory error.

| Target              | Entry point                                                      | Input                                              |
| ------------------- | ---------------------------------------------------------------- | -------------------------------------------------- |
| `fuzz_wasm`         | `dm_static_analyze`, `dm_static_to_json`, `dm_static_init_image` | a `.wasm` module                                   |
| `fuzz_coredump`     | `dm_coredump_load`                                               | a coredump file                                    |
| `fuzz_codec`        | `dm_codec_decode`                                                | a predictor byte, a context byte, the encoded page |
| `fuzz_corpus`       | `dm_corpus_parse`                                                | a corpus YAML file                                 |
| `fuzz_resolve_json` | `dm_resolve_source` (npm)                                        | a registry document, served from the offline cache |
| `fuzz_alloc`        | `dm_alloc_recognize`                                             | a mode byte, then a raw memory image or a coredump |

## Build

Needs clang with libFuzzer support (clang 18 is tested) and OpenSSL headers.

```sh
tests/fuzz/build.sh # OUT=<dir> to change the build directory
tests/fuzz/seeds.sh # FUZZ_ROOT=<dir> for the seed and corpus root
```

`build.sh` builds the vendored libraries with `make vendor`, then the harnesses with AddressSanitizer
and UndefinedBehaviorSanitizer. `seeds.sh` writes the seed corpora under `FUZZ_ROOT/seeds` from the
fixtures, the WAT sources (through `wat2wasm`), `wasmtime` coredumps and the files in `seeds-src/`.

## Run

```sh
tests/fuzz/run.sh fuzz_codec 1200   # one target, seconds, output in FUZZ_ROOT/logs
tests/fuzz/triage.sh fuzz_codec <crash dir>
```

`run.sh` passes `-jobs=1 -workers=1 -rss_limit_mb=2048` and a per-target `-max_len`. The corpus
grows under `FUZZ_ROOT/corpus/<target>`. Crash inputs land in `tests/fuzz/crashes/<target>/`.
`triage.sh` replays each crash once and groups the inputs by their top three stack frames.

## Notes

- `fuzz_resolve_json` compiles `src/resolve.c` with `DM_TEST` and sets `dm_test_offline`, so an
  uncached URL fails without a request.
- `fuzz_codec` decodes under one fixed context (lags 3 and 1152, two memories, four page indexes).
  Contexts that vary the lags are not covered.
