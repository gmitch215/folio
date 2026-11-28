#!/bin/sh
# on paisley-park: runtest.sh <id> <size> [instrumented-module]; sandbox run, contract check, page diff
A=$DERIVED_ROOT/adapters
o=/tmp/a-$1-$2
sh $A/tools/sandbox.sh "$1" "$2" "$o" $3 || {
	echo "sandbox exit $?"
	exit 1
}
node $A/tools/check_manifest.ts "$o"
node $A/lib/js/pagediff.ts "$o"
node -e "const m=JSON.parse(require('fs').readFileSync('$o/manifest.json','utf8'));console.log(JSON.stringify(m.metrics));console.log(m.correctness.ok, m.boundaries.map((b)=>[b.name,b.t_ms]))"
