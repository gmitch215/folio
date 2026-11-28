#!/bin/sh
# regenerates golden/<size>.out with node on paisley-park (the program is portable between node and qjs)
cd $DERIVED_ROOT/adapters/wasi-quickjs
for s in s m; do node prog.js $DERIVED_ROOT/adapters-data/wasi-shared $s | grep -v '^@@FOLIO:' > golden/$s.out; done
for s in s m; do sha256sum golden/$s.out | cut -d" " -f1 > golden/$s.sha256; done
