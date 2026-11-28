#!/bin/sh
# usage: runcheck.sh <id> <size>...  (sandbox run, manifest check, pages changed, metrics)
id=$1
shift
for s in "$@"; do
	o=/tmp/b-$id-$s
	start=$(date +%s)
	sh "$DERIVED_ROOT/adapters/tools/sandbox.sh" $id $s $o 2>&1 | grep -v -i -E "warning|trace-warnings" | cut -c1-600
	node "$DERIVED_ROOT/adapters/tools/check_manifest.ts" --adapters "$DERIVED_ROOT/adapters" $o
	node "$DERIVED_ROOT/adapters/lib/wasi/pagediff.ts" $o | tail -2
	node -e "const m=JSON.parse(require('fs').readFileSync('$o/manifest.json','utf8'));const x=m.metrics;console.log('  wall',x.wall_ms,'rss',Math.floor(x.host_rss_peak/1048576),'MB peak_pages',x.peak_pages,'ok',m.correctness.ok,'boundaries',m.boundaries.map((b)=>b.name),'total',$(($(date +%s) - start)),'s')"
	du -sh $o/mem | cut -f1
done
