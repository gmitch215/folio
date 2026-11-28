#!/bin/sh
# regenerates golden/<size>.out and .sha256 with the native lua built from the same source (recipes/lua.sh)
cd $DERIVED_ROOT/adapters/wasi-lua
for s in s m; do
	~/folio-wasi-build/out/lua/lua.native prog.lua $DERIVED_ROOT/adapters-data/wasi-shared $s | grep -v '^@@FOLIO:' > golden/$s.out
	sha256sum golden/$s.out | cut -d" " -f1 > golden/$s.sha256
done
