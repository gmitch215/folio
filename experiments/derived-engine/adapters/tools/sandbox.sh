#!/bin/sh
# runs one adapter exactly as the engine's adapt stage does
# usage: sandbox.sh <adapter-id> <s|m|l> <out-dir> [instrumented-module]
set -eu
id=$1 size=$2 out=$3 prof=${4:-}
root=$DERIVED_ROOT
case "$id" in *[!A-Za-z0-9._-]* | '')
	echo "bad adapter id" >&2
	exit 2
	;;
esac
case "$size" in s | m | l) ;; *)
	echo "size must be s, m or l" >&2
	exit 2
	;;
esac
case "$(realpath -m "$out")" in "$root"/* | /tmp/*) ;; *)
	echo "out must be under $root or /tmp" >&2
	exit 2
	;;
esac
mkdir -p "$out" "$root/adapters-data"
rt=$root/runtimes
set -- --rm --network none --read-only --tmpfs /tmp:size=1g --tmpfs /work:size=1g,exec --memory 4g --cpus 2 --pids-limit 256 \
	-u "$(id -u):$(id -g)" -e HOME=/tmp -e FOLIO_SIZE="$size" -e FOLIO_OUT=/out \
	-v "$root/adapters:/a:ro" -v "$root/adapters-data:/d:ro" -v "$(realpath "$out"):/out" \
	-v "$rt:/opt/folio:ro" \
	-v /usr/lib/x86_64-linux-gnu/libatomic.so.1:/usr/lib/x86_64-linux-gnu/libatomic.so.1:ro \
	-e PATH=/opt/folio/node/bin:/opt/folio/bun/bin:/opt/folio/wasmtime/bin:/opt/folio/workerd/bin:/usr/bin:/bin \
	-e FOLIO_PYODIDE=/opt/folio/pyodide
if [ -n "$prof" ]; then
	set -- "$@" -v "$(realpath "$prof"):/p/module.wasm:ro" -e FOLIO_PROFILE_MODULE=/p/module.wasm
fi
exec timeout 1800 docker run "$@" ubuntu:24.04 "/a/$id/run" --size "$size" --out /out
