#!/bin/sh
A=$(cd "$(dirname "$0")/../.." && pwd)
for id in "$@"; do
	rsync -a --exclude 'node_modules' "$A/$id/" "$DERIVED_HOST:$DERIVED_ROOT/adapters/$id/"
done
rsync -a "$A/lib/" "$DERIVED_HOST:$DERIVED_ROOT/adapters/lib/"
