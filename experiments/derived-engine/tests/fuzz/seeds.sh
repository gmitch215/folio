#!/usr/bin/env bash
# builds the seed corpora under FUZZ_ROOT/seeds from the engine fixtures, the corpus YAML, the
# hand-written registry documents in seeds-src/ and wasmtime coredumps; run after build.sh
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
eng=$(cd "$here/../.." && pwd)
build=${OUT:-$here/build}
fuzz_root=${FUZZ_ROOT:?set FUZZ_ROOT to a scratch directory}
seeds=$fuzz_root/seeds
wasmtime=${WASMTIME:-$HOME/.wasmtime/bin/wasmtime}
for d in wasm coredump codec corpus resolve_json alloc; do mkdir -p "$seeds/$d"; done

# wasm: the fixtures and the WAT fixtures assembled here (a WAT file wat2wasm refuses is skipped)
for w in "$eng"/tests/fixtures/*.wasm; do cp "$w" "$seeds/wasm/top-$(basename "$w")"; done
for w in "$eng"/tests/fixtures/wat-dyn/*.wasm; do cp "$w" "$seeds/wasm/dyn-$(basename "$w")"; done
for w in "$eng"/tests/fixtures/wat/*.wat; do
	wat2wasm --enable-all "$w" -o "$seeds/wasm/wat-$(basename "$w" .wat).wasm" 2> /dev/null \
		|| echo "skipped $(basename "$w")"
done

# coredumps: each dynamic fixture runs with a small fuel budget; a trap writes the dump
cp "$eng/tests/fixtures/wat-dyn/pattern.coredump" "$seeds/coredump/pattern.coredump"
for w in "$eng"/tests/fixtures/wat-dyn/*.wasm; do
	for fuel in 2000 200000; do
		timeout 30 "$wasmtime" run -W "fuel=$fuel" \
			-D "coredump=$seeds/coredump/$(basename "$w" .wasm)-$fuel.coredump" "$w" \
			> /dev/null 2>&1 || true
	done
done

# alloc: a leading mode byte; 0x02 reads the rest as a coredump, 0x03 also passes the static analysis
for c in "$seeds"/coredump/*.coredump; do
	printf '\002' | cat - "$c" > "$seeds/alloc/cd-$(basename "$c")"
	printf '\003' | cat - "$c" > "$seeds/alloc/cds-$(basename "$c")"
done

# codec: one seed per predictor and variant
"$build/seedgen_codec" "$seeds/codec" > /dev/null

# corpus: the two shipped corpus files; the harness mutates from there
cp "$eng/corpus/derived-v1.yaml" "$eng/corpus/validation.yaml" "$seeds/corpus/"

# resolve_json: each document under each version selector byte
for j in "$here"/seeds-src/resolve_json/*.json; do
	for sel in 0 1 2 3; do
		printf "\\x0$sel" | cat - "$j" > "$seeds/resolve_json/$(basename "$j" .json)-$sel"
	done
done

echo "seeds: $(find "$seeds" -type f | wc -l) files under $seeds"
