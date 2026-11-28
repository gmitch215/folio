#!/bin/sh
# First end-to-end run in a temporary ROOT under E2E_BASE: 8 seeded synthetic modules go through
# resolve, fetch, extract, static, store, codegen, dyn (docker), price, rows, snap_stats and an analysis
# run. The real ROOT is never touched, R2 is off (credentials removed), the daemon runs in the temp ROOT.
# Usage: DERIVED_BIN=build-e2e/derived sh tests/e2e_pipeline.sh
BIN=${DERIVED_BIN:?set DERIVED_BIN to the derived binary}
here=$(cd "$(dirname "$0")" && pwd)
Q="node $here/e2e_query.ts"
BASE=${E2E_BASE:?set E2E_BASE to a scratch directory}
N=${E2E_MODULES:-8}
TIMEOUT=${E2E_TIMEOUT:-2400}
mkdir -p "$BASE" || exit 2
ROOT=$(mktemp -d "$BASE/pipe.XXXXXX") || exit 2
unset CLOUDFLARE_ACCOUNT_ID CLOUDFLARE_R2_KEY_ID CLOUDFLARE_R2_SECRET_ACCESS_KEY CLOUDFLARE_API_TOKEN
export DERIVED_ROOT="$ROOT"
OUT="$ROOT/e2e-report.txt"
echo "root: $ROOT" | tee "$OUT"

sec() { {
	echo
	echo "### $1"
} | tee -a "$OUT"; }
run() { "$@" 2>&1 | tee -a "$OUT"; }

busy() {
	"$BIN" status --json | $Q busy
}

sec "gen-synthetic"
run "$BIN" gen-synthetic "$N" --seed 100
# real binaries with active data segments (the synthetic modules only have passive ones): imported as the
# validation group, so their rows go to rows-validation
FIX=${E2E_FIXTURES:-$(dirname "$(dirname "$BIN")")/tests/fixtures}
mkdir -p "$ROOT/importsrc"
for f in tinyimg.wasm fixture.wasm dm.wasm; do [ -f "$FIX/$f" ] && cp "$FIX/$f" "$ROOT/importsrc/$f"; done
# a runnable command with an active data segment and a bounded loop: its fuel ladder has roots whose
# parent is the instantiate image
if command -v wat2wasm > /dev/null 2>&1; then
	cat > "$ROOT/importsrc/initdata.wat" << 'WAT'
(module
  (memory (export "memory") 1)
  (data (i32.const 1024) "instantiate image data segment, a little text to price")
  (func (export "_start") (local $i i32)
    (block $done (loop $l
      (br_if $done (i32.ge_u (local.get $i) (i32.const 3000000)))
      (i32.store (i32.and (i32.mul (local.get $i) (i32.const 4)) (i32.const 65532)) (local.get $i))
      (local.set $i (i32.add (local.get $i) (i32.const 1)))
      (br $l)))))
WAT
	wat2wasm "$ROOT/importsrc/initdata.wat" -o "$ROOT/importsrc/initdata.wasm"
fi
run "$BIN" import "$ROOT/importsrc"
run "$BIN" set shard_age=10 analysis_every=60 cpu_slots=4
run "$BIN" corpus list

sec "daemon start"
(setsid nohup nice -n 19 "$BIN" daemon >> "$ROOT/daemon.out" 2>&1 &)
T0=$(date +%s)
sleep 5
run "$BIN" status

sec "wait for the pipeline"
QUIET=0
while :; do
	NOW=$(date +%s)
	if [ $((NOW - T0)) -gt "$TIMEOUT" ]; then
		echo "TIMEOUT after $TIMEOUT s" | tee -a "$OUT"
		break
	fi
	B=$(busy 2> /dev/null || echo 99)
	echo "t=$((NOW - T0)) busy=$B $("$BIN" status --json | $Q progress 2> /dev/null)" >> "$OUT"
	if [ "$B" = 0 ]; then QUIET=$((QUIET + 1)); else QUIET=0; fi
	[ "$QUIET" -ge 6 ] && break
	sleep 5
done
TQ=$(date +%s)
echo "pipeline quiet after $((TQ - T0)) s" | tee -a "$OUT"

sec "wait for an analysis that saw every snapshot"
n=0
while [ $n -lt 15 ]; do
	NEWEST=$(ls -t "$ROOT"/reports/analysis-synthetic-*.json 2> /dev/null | head -1)
	if [ -n "$NEWEST" ] && [ "$(stat -c %Y "$NEWEST")" -gt "$TQ" ]; then break; fi
	n=$((n + 1))
	sleep 15
done
ls -l "$ROOT"/reports/ 2>&1 | tee -a "$OUT"

sec "status"
run "$BIN" status
sec "progress"
run "$BIN" progress
sec "errors"
run "$BIN" errors
sec "report"
run "$BIN" report
sec "reap --dry-run"
run "$BIN" reap --dry-run
sec "tail 60"
run "$BIN" tail 60

sec "stop"
run "$BIN" stop
sleep 2
run "$BIN" status
sec "containers left"
docker ps -a --filter name=derived-test --format '{{.Names}} {{.Status}}' 2>&1 | tee -a "$OUT"
sec "files"
for d in keep/rows keep/init-rows keep/synthetic keep/synthetic/rows keep/rows-validation keep/samples spool/out reports; do
	echo "$d: $(ls "$ROOT/$d" 2> /dev/null | wc -l) entries" | tee -a "$OUT"
done
ls -l "$ROOT"/keep/snap_stats.jsonl "$ROOT"/keep/synthetic/snap_stats.jsonl "$ROOT"/keep/synthetic/groups.tsv 2>&1 | tee -a "$OUT"
head -c 600 "$ROOT"/keep/synthetic/snap_stats.jsonl 2> /dev/null | tee -a "$OUT"
echo | tee -a "$OUT"
echo "done" > "$ROOT/E2E_DONE"
echo "report: $OUT"
sec "instantiate images"
$Q instantiate "$ROOT" 2>&1 | tee -a "$OUT"

sec "workload quality, checkpoint, requalify"
$Q quality "$ROOT" 2>&1 | tee -a "$OUT"
run "$BIN" requalify
run "$BIN" checkpoint --hours 0
ls -l "$ROOT"/reports/checkpoint-0h.json "$ROOT"/keep/catalog/0h 2>&1 | tee -a "$OUT"
grep -m1 -o '"q":[0-9]*,"parent":[0-9]*,"chain":[0-9]*' "$ROOT"/keep/synthetic/snap_stats.jsonl 2>&1 | tee -a "$OUT"
head -3 "$ROOT"/keep/synthetic/domains.tsv 2>&1 | tee -a "$OUT"
