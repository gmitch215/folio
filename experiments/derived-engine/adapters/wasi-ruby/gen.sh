#!/bin/sh
# regenerates golden/<size>.out with native ruby on paisley-park
cd $DERIVED_ROOT/adapters/wasi-ruby
for s in s m; do ruby prog.rb $DERIVED_ROOT/adapters-data/wasi-shared $s | grep -v '^@@FOLIO:' > golden/$s.out; done
for s in s m; do sha256sum golden/$s.out | cut -d" " -f1 > golden/$s.sha256; done
