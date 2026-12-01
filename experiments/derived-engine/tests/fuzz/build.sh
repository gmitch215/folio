#!/usr/bin/env bash
# builds the libFuzzer harnesses and the codec seed generator; OUT holds every product
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
eng=$(cd "$here/../.." && pwd)
out=${OUT:-$here/build}
cd "$eng"
mkdir -p "$out/obj" "$out/vendor"

make vendor CC=clang BUILD="$out/make" -j4 > /dev/null
vendor=$(ls "$out"/make/vendor/*.o)

sanitize=address,undefined
cflags="-std=gnu17 -O1 -g -fno-omit-frame-pointer -D_GNU_SOURCE -Wall -Wextra -Wno-format-truncation \
	-Wno-unused-parameter -fno-sanitize-recover=all -iquote src -iquote src/core -iquote src/pipeline -iquote src/scheduling -iquote src/control -iquote src/discovery -iquote src/research -isystem vendor/zstd/lib \
	-isystem vendor/cjson -isystem vendor/yaml $(pkg-config --cflags openssl 2> /dev/null || true)"

for f in pipeline/wasm discovery/minhash core/util core/codec core/codec2 pipeline/coredump pipeline/alloc; do
	clang $cflags -fsanitize=fuzzer-no-link,$sanitize -c "src/$f.c" -o "$out/obj/$(basename "$f").o"
done
# resolve.c is built with DM_TEST so its offline seam (dm_test_offline) exists in the harness
clang $cflags -DDM_TEST -fsanitize=fuzzer-no-link,$sanitize -c src/pipeline/resolve.c -o "$out/obj/resolve.o"

link() { clang -fsanitize=fuzzer,$sanitize -fno-sanitize-recover=all -o "$out/$1" "$out/obj/$1.o" \
	"${@:2}" $vendor -lcrypto -lpthread -lm; }

for h in fuzz_wasm fuzz_coredump fuzz_codec fuzz_corpus fuzz_resolve_json fuzz_alloc; do
	clang $cflags -fsanitize=fuzzer-no-link,$sanitize -c "tests/fuzz/$h.c" -o "$out/obj/$h.o"
done

link fuzz_wasm "$out/obj/wasm.o" "$out/obj/minhash.o" "$out/obj/util.o"
link fuzz_coredump "$out/obj/coredump.o" "$out/obj/util.o"
link fuzz_codec "$out/obj/codec.o" "$out/obj/codec2.o" "$out/obj/util.o"
link fuzz_corpus "$out/obj/resolve.o" "$out/obj/util.o"
link fuzz_resolve_json "$out/obj/resolve.o" "$out/obj/util.o"
link fuzz_alloc "$out/obj/alloc.o" "$out/obj/wasm.o" "$out/obj/minhash.o" "$out/obj/coredump.o" \
	"$out/obj/util.o"

clang $cflags -fsanitize=$sanitize -c tests/fuzz/seedgen_codec.c -o "$out/obj/seedgen_codec.o"
clang -fsanitize=$sanitize -o "$out/seedgen_codec" "$out/obj/seedgen_codec.o" "$out/obj/codec.o" \
	"$out/obj/util.o" $vendor -lcrypto -lpthread -lm

echo "built: $(ls "$out" | grep '^fuzz_' | tr '\n' ' ')"
