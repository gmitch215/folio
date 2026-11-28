#!/bin/sh
# on paisley-park: golden.sh <id>... runs each adapter's native golden script, then writes .sha256 files
A=$DERIVED_ROOT/adapters
for i in "$@"; do
	if [ -f "$A/$i/golden.ts" ]; then (cd $A/$i && node golden.ts) || exit 1; fi
	node $A/lib/js/mk_sha_golden.ts "$i"
done
