#!/bin/sh
# regenerates golden/<size>.out with native php on paisley-park
cd $DERIVED_ROOT/adapters/wasi-php
for s in s m; do php prog.php $DERIVED_ROOT/adapters-data/wasi-shared $s | grep -v '^@@FOLIO:' > golden/$s.out; done
for s in s m; do sha256sum golden/$s.out | cut -d" " -f1 > golden/$s.sha256; done
