#!/usr/bin/env bash
# replays each crash input of one target once and prints "file, top frames, summary", sorted by the
# frames so that inputs hitting the same stack sit together
# usage: triage.sh <target> <crash dir>
set -uo pipefail

target=$1
dir=$2
build=${OUT:-$(cd "$(dirname "$0")" && pwd)/build}
log=${FUZZ_ROOT:?set FUZZ_ROOT to a scratch directory}/logs/triage-$target.log
mkdir -p "$(dirname "$log")"

for f in "$dir"/*; do
	[ -f "$f" ] || continue
	"$build/$target" -runs=1 "$f" > /dev/null 2> "$log"
	frames=$(grep -E '^ *#[0-9]+ ' "$log" | head -3 | sed -E 's/^ *#[0-9]+ 0x[0-9a-f]+ in //' \
		| tr '\n' '|')
	summary=$(grep -m1 -E '^SUMMARY|runtime error' "$log")
	printf '%s\t%s\t%s\n' "$(basename "$f")" "$frames" "$summary"
done | sort -t$'\t' -k2
