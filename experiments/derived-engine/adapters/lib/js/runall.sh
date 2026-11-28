#!/bin/sh
# on paisley-park: runall.sh <log> <id>:<sizes>...  e.g. runall.sh /tmp/x.log pyodide-numpy:sml
log=$1
shift
for spec in "$@"; do
	id=${spec%%:*}
	sizes=${spec#*:}
	for s in $(echo "$sizes" | sed 's/./& /g'); do
		echo "== $id $s $(date +%T)" >> "$log"
		sh "$DERIVED_ROOT/adapters/lib/js/runtest.sh" "$id" "$s" >> "$log" 2>&1
	done
done
echo "== all done $(date +%T)" >> "$log"
