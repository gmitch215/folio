#!/bin/bash
# usage: dobuild.sh <recipe>...   starts the recipes in one capped container (foreground)
source ~/.bashrc > /dev/null 2>&1
B=~/folio-wasi-build
mkdir -p $B/out $B/work
exec docker run --rm --network none --memory 6g --cpus 4 -u "$(id -u):$(id -g)" -e HOME=/tmp \
	-v $B/src:/src:ro -v "$DERIVED_ROOT/adapters/lib/wasi/recipes:/recipes:ro" -v $B/out:/out -v $B/work:/work \
	folio-wasi-sdk:34 bash /recipes/build_all.sh "$@"
