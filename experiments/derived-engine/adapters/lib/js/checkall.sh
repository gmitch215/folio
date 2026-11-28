#!/bin/sh
# on paisley-park: runs the engine-equivalent checker on every adapter output under /tmp/a-<id>-<size>
A=$DERIVED_ROOT/adapters
for d in /tmp/a-*-[sml]; do
	case "$d" in /tmp/a-_* | /tmp/a-pytest*) continue ;; esac
	node $A/tools/check_manifest.ts --adapters $A "$d" 2>&1 | head -2
done
