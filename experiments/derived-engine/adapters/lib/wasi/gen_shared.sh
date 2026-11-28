#!/bin/sh
# builds adapters-data/wasi-shared on paisley-park: the text corpus and the verified corpus modules
set -eu
D=$DERIVED_ROOT/adapters-data/wasi-shared
mkdir -p "$D"
find /usr/lib/python3.12 -name '*.py' | LC_ALL=C sort | xargs cat | head -c 8388608 > "$D/corpus.txt"
for f in python-3.12.0.wasm ruby-3.2.2.wasm php-cgi-8.2.6.wasm qjs.wasm; do
	cp ~/folio-wasi-build/dl/$f "$D/$f"
done
sha256sum "$D"/*
