#!/bin/sh
# on the Mac: push.sh <id>... rsyncs adapters (and lib) to paisley-park
cd "$(dirname "$0")/../.." || exit 1
rsync -a lib/ "$DERIVED_HOST:$DERIVED_ROOT/adapters/lib/"
for i in "$@"; do rsync -a "$i"/ "$DERIVED_HOST:$DERIVED_ROOT/adapters/$i/"; done
