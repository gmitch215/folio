#!/usr/bin/env bash
# runs one harness for SECONDS (default 1200) with the spec's limits; output and corpus stay in FUZZ_ROOT
# usage: run.sh <target> [seconds]   e.g. run.sh fuzz_codec 1200
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
target=$1
secs=${2:-1200}
build=${OUT:-$here/build}
fuzz_root=${FUZZ_ROOT:?set FUZZ_ROOT to a scratch directory}
case $target in
	fuzz_wasm) maxlen=2097152 ;;
	fuzz_coredump) maxlen=4194304 ;;
	fuzz_codec) maxlen=8192 ;;
	fuzz_corpus) maxlen=65536 ;;
	fuzz_resolve_json) maxlen=1048576 ;;
	fuzz_alloc) maxlen=524288 ;;
	*)
		echo "unknown target $target" >&2
		exit 2
		;;
esac

name=${target#fuzz_}
mkdir -p "$here/crashes/$name" "$fuzz_root/corpus/$name" "$fuzz_root/logs" "$fuzz_root/work/$name"
# libFuzzer's -jobs mode writes the worker output to fuzz-0.log in the working directory
cd "$fuzz_root/work/$name"
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
nice -n 19 "$build/$target" -jobs=1 -workers=1 -max_total_time="$secs" -max_len="$maxlen" \
	-rss_limit_mb=2048 -print_final_stats=1 -artifact_prefix="$here/crashes/$name/" \
	"$fuzz_root/corpus/$name" "$fuzz_root/seeds/$name" \
	> "$fuzz_root/logs/$name.log" 2>&1
