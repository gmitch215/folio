# corpus

The source lists that the derived engine imports, and the validation set it reports separately.

## Files

- `derived-v1.yaml`: the v1 source list. Each entry has an `id`, a `kind` (`local`, `github-releases`, `npm`, ...), a `domain`, a `tier`, an `expect` count and a `lineage`. The engine reads it through `derived corpus add` (see [MANUAL.md](../MANUAL.md)).
- `validation.yaml`: the validation group. `kind: local` paths are relative to `DERIVED_ROOT`, so `keep/import/validation/<name>` is read from the engine's data root. This group is never used for selector training or discovery.
- `lists/`: resolved download lists for the sources that name a list file.
- `resolve-github.sh`: writes `lists/github-<repo>.txt` for each row of `lists/github-repos.tsv` (`repo` and an asset regex, tab-separated). It needs `gh` and `jq`, and runs on the Mac.

## List formats

- `github-*.txt`: one asset per line, `download-url<TAB>size<TAB>sha256`. Assets that share a sha256 are kept once, newest release first.
- `wasm-r3-bench.txt`: one download URL per line.

## Not committed

- `validation/`: about 1.7 GB of binaries. It is the local copy of the `validation.yaml` paths. Rebuild it by running `derived import` against the sources in `validation.yaml` under `DERIVED_ROOT`.
- `lists/github-ruby.wasm.txt`: 3,485,232 bytes, over the 1 MiB limit for committed files. `derived-v1.yaml` (the `ruby-wasm-releases` entry) reads it. Regenerate it with `resolve-github.sh lists/github-repos.tsv`; the `ruby/ruby.wasm` row writes this file.
