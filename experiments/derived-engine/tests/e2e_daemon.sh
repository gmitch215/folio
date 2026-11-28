#!/bin/sh
# Starts the DM_TEST daemon in a temp ROOT under E2E_BASE and drives it through its lifecycle.
# Usage: DERIVED_BIN=build/derived-test sh tests/e2e_daemon.sh
BIN=${DERIVED_BIN:?set DERIVED_BIN to the DM_TEST build of derived}
BASE=${E2E_BASE:?set E2E_BASE to a scratch directory}
mkdir -p "$BASE" || exit 2
ROOT=$(mktemp -d "$BASE/e2e.XXXXXX") || exit 2
export DERIVED_ROOT="$ROOT"
PASS=0
FAIL=0

ok() {
	PASS=$((PASS + 1))
	echo "ok   $1"
}
bad() {
	FAIL=$((FAIL + 1))
	echo "FAIL $1"
}
check() { if eval "$2"; then ok "$1"; else bad "$1"; fi; }

wait_for() {
	n=0
	while ! eval "$1"; do
		n=$((n + 1))
		[ "$n" -gt $(($2 * 5)) ] && return 1
		sleep 0.2
	done
	return 0
}

start() { (setsid nohup nice -n 19 "$BIN" daemon >> "$ROOT/daemon.out" 2>&1 &) }

here=$(cd "$(dirname "$0")" && pwd)
query() { "$BIN" status --json | node "$here/e2e_query.ts" "$@"; }
stage_n() { query stage testsleep "$1"; }
alive() { query daemon-alive; }
pid() { cat "$ROOT/state/daemon.pid" 2> /dev/null; }
is_alive() { [ "$(alive)" = 1 ]; }
is_dead() { [ "$(alive)" = 0 ]; }
hb_ok() { [ "$(query heartbeat-ok)" = 1 ]; }
stage_is() { [ "$(stage_n "$1")" = "$2" ]; }

echo "root: $ROOT"
check "status works with no daemon and no db" '"$BIN" status | grep -q "NOT RUNNING"'
check "status says it never started" '"$BIN" status | grep -q "never started"'

start
check "daemon comes up" 'wait_for is_alive 10'
check "status shows the daemon running" '"$BIN" status | grep -q "daemon: running pid"'
check "a second daemon is refused" '"$BIN" daemon 2>&1 | grep -q "already running"'
check "heartbeat is recorded" 'wait_for hb_ok 12'
sleep 3
check "discovery is built (the log has no not-built line)" '! "$BIN" tail 200 | grep -q "discovery is not built"'
check "progress works" '"$BIN" progress | grep -q "^fetch "'
check "report works" '"$BIN" report | grep -q INTERIM'
check "errors works" '"$BIN" errors >/dev/null'
check "reap --dry-run works" '"$BIN" reap --dry-run | grep -q "dry run"'
check "tail shows the daemon start" '"$BIN" tail 20 | grep -q "daemon started"'
check "corpus add refuses a missing file with a real error" 'out=$("$BIN" corpus add /nonexistent.yaml 2>&1); [ -n "$out" ] && ! echo "$out" | grep -q "not built yet"'

"$BIN" pause fetch > /dev/null
check "pause shows in status" 'wait_for "\"\$BIN\" status | grep -q \"fetch .*paused\"" 5'
check "pause is mirrored in ctl/flags.txt" 'wait_for "grep -q pause:fetch \"$ROOT/ctl/flags.txt\"" 8'
"$BIN" resume > /dev/null
check "resume clears it" '! "$BIN" status | grep -q "fetch .*paused"'

"$BIN" set cpu_slots=4 > /dev/null
check "set is stored" '"$BIN" get cpu_slots | grep -q "(changed)"'

"$BIN" testjob sleep 2 8 > /dev/null
check "two jobs start" 'wait_for "stage_is running 2" 10'
DPID=$(pid)
kill -9 "$DPID"
sleep 0.5
check "kill -9 leaves the daemon dead" 'is_dead'
check "kill -9 leaves the leases in the db" '[ "$(stage_n running)" = 2 ]'
check "status reports the dead daemon" '"$BIN" status | grep -q "NOT RUNNING"'

start
check "daemon restarts" 'wait_for is_alive 10'
check "the log records the recovered leases" 'wait_for "\"\$BIN\" tail 50 | grep -q \"recovered 2 leases\"" 5'
check "recovered jobs run again" 'wait_for "stage_is running 2" 10'
check "recovered jobs finish" 'wait_for "stage_is done 2" 30'

"$BIN" testjob sleep 1 6 > /dev/null
check "graceful stop job starts" 'wait_for "stage_is running 1" 10'
T0=$(date +%s)
"$BIN" stop > /dev/null
T1=$(date +%s)
check "graceful stop waited for the in-flight job" '[ $((T1 - T0)) -ge 2 ]'
check "daemon is gone after stop" 'is_dead'
check "the in-flight job finished" '[ "$(stage_n done)" = 3 ] && [ "$(stage_n running)" = 0 ]'
check "state says stopped" '"$BIN" status | grep -q "NOT RUNNING"'

start
check "daemon starts again" 'wait_for is_alive 10'
"$BIN" testjob sleep 1 25 > /dev/null
check "long job starts" 'wait_for "stage_is running 1" 10'
T0=$(date +%s)
"$BIN" stop --now > /dev/null
T1=$(date +%s)
check "stop --now returns fast" '[ $((T1 - T0)) -le 10 ]'
check "stop --now leaves the daemon dead" 'is_dead'
check "stop --now leaves the lease for recovery" '[ "$(stage_n running)" = 1 ]'

check "the logs exist" '[ -s "$ROOT/logs/engine.log" ]'

echo "e2e_daemon: $PASS passed, $FAIL failed (root $ROOT)"
[ "$FAIL" -eq 0 ]
