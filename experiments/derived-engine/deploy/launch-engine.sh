#!/usr/bin/env bash
# launch-engine.sh: preflight and launch of the derived-memory engine daemon on paisley.
# Default is a dry run that prints the plan and changes nothing. --go syncs, builds, runs the
# selftest, adds the corpus and starts the daemon.
#   --corpus FILE   corpus yaml under corpus/ to add
#   --threads N     cpu_slots          --net-rate R   net_rate (4M, 800K, ...)
#   --no-gpu        gpu off            --no-dyn       dyn_parallel 0
#   --reap          reap_mode on (default dry)        --run-label L   label of a new run
# Start path, chosen on the host: unit mode when derived-engine.service exists (--go prints the sudo
# command and does not start anything), else a systemd-run --user scope with a memory cap and CPU
# quota, else setsid.
set -uo pipefail

HERE=$(cd "$(dirname "$0")" && pwd)
# the engine source is the directory above deploy/; the host keeps its synced copy in ROOT/engine
ENGINE=$(cd "$HERE/.." && pwd)
DERIVED=$ENGINE/derived
ROOT=${DERIVED_ROOT:?set DERIVED_ROOT to the engine root on the host}
HOST=${DERIVED_HOST:?set DERIVED_HOST to the ssh host}
GO=0
CORPUS=""
THREADS=""
NETRATE=""
GPU=on
DYN=on
REAP=dry
LABEL=""
UNIT=derived-engine
UNIT_WASMTIME=${DERIVED_UNIT_WASMTIME:-}
UNIT_USER=${DERIVED_UNIT_USER:-}
# the memory cap the daemon is told to respect (setting mem_cap, default 7G); the scope allows 1G more
MEM_CAP_G=${DERIVED_MEM_CAP_G:-7}

while [ $# -gt 0 ]; do
	case "$1" in
		--go) GO=1 ;;
		--corpus)
			CORPUS=${2:?--corpus needs a file}
			shift
			;;
		--threads)
			THREADS=${2:?--threads needs a number}
			shift
			;;
		--net-rate)
			NETRATE=${2:?--net-rate needs a rate}
			shift
			;;
		--no-gpu) GPU=off ;;
		--no-dyn) DYN=off ;;
		--reap) REAP=on ;;
		--run-label)
			LABEL=${2:?--run-label needs a label}
			shift
			;;
		-h | --help)
			sed -n '2,12p' "$0"
			exit 0
			;;
		*)
			echo "unknown flag $1" >&2
			exit 1
			;;
	esac
	shift
done

case "$THREADS" in '' | *[!0-9]*) [ -z "$THREADS" ] || {
	echo "--threads must be a number" >&2
	exit 1
} ;; esac

REMOTE_CORPUS=""
if [ -n "$CORPUS" ]; then
	case "$(cd "$(dirname "$CORPUS")" 2> /dev/null && pwd)/$(basename "$CORPUS")" in
		"$ENGINE"/corpus/*) REMOTE_CORPUS=$ROOT/engine/corpus/${CORPUS##*/corpus/} ;;
		*)
			echo "the corpus file must live under $ENGINE/corpus/ so that sync carries it" >&2
			exit 1
			;;
	esac
fi

echo "== derived-memory engine: $([ $GO = 1 ] && echo launch || echo dry run) =="
echo "ROOT $ROOT on $HOST"
[ -z "$CORPUS" ] || { [ -f "$CORPUS" ] || echo "note: corpus file $CORPUS is missing on this machine"; }

# #region preflight
echo
echo "-- preflight --"
read -r -d '' REMOTE_SCRIPT << 'REMOTE'
source ~/.bashrc >/dev/null 2>&1
ROOT=$1
CORPUS=$2
UNIT=$3
UNIT_WASMTIME=$4
UNIT_USER=$5
if systemctl cat "$UNIT.service" >/dev/null 2>&1; then
	MODE=unit
else
	# a non-interactive ssh session has no user bus variables; the manager is there when linger or a login keeps it
	export XDG_RUNTIME_DIR=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
	export DBUS_SESSION_BUS_ADDRESS=${DBUS_SESSION_BUS_ADDRESS:-unix:path=$XDG_RUNTIME_DIR/bus}
	if systemctl --user show-environment >/dev/null 2>&1; then MODE=scope; else MODE=plain; fi
fi
echo "STATE mode=$MODE"
echo "host $(hostname), $(uname -sr), $(nproc) cpus"
if [ -d "$ROOT" ]; then echo "ok   ROOT exists"; D=$ROOT; else echo "warn ROOT does not exist yet; --go creates it"; D=$(dirname "$ROOT"); fi
free_gb() { df -B1G --output=avail "$1" 2>/dev/null | tail -1 | tr -d ' '; }
R=$(free_gb "$D")
S=$(free_gb /)
if [ "${R:-0}" -ge 300 ]; then echo "ok   ${R} GB free on ROOT's filesystem (need 300)"; else echo "FAIL ${R:-?} GB free on ROOT's filesystem (need 300)"; fi
if [ "${S:-0}" -ge 30 ]; then echo "ok   ${S} GB free on / (need 30)"; else echo "FAIL ${S:-?} GB free on / (need 30)"; fi
if [ "$MODE" = unit ]; then
	echo "info unit mode: $UNIT.service exists; the daemon runs as $UNIT_USER with its own rootless docker,"
	echo "info   so the docker, ubuntu:24.04 and ~/.wasmtime checks are skipped (not checkable as $(id -un))"
	# the service user's home is closed to the operator, which is the point; only a visible file is checked
	if [ -x "$UNIT_WASMTIME" ]; then echo "ok   $UNIT_WASMTIME is executable"
	elif [ -x "$(dirname "$(dirname "$(dirname "$UNIT_WASMTIME")")")" ]; then echo "FAIL $UNIT_WASMTIME is not executable"
	else echo "info $UNIT_WASMTIME is inside $UNIT_USER's closed home; check: sudo -u $UNIT_USER $UNIT_WASMTIME --version"; fi
	if [ -d "$ROOT" ] && command -v getfacl >/dev/null 2>&1; then
		ACL=$(getfacl -p "$ROOT" 2>/dev/null)
		if echo "$ACL" | grep -Eq "^user:$UNIT_USER:rwx"; then echo "ok   ROOT's ACL grants $UNIT_USER rwx"; else echo "FAIL ROOT's ACL does not grant $UNIT_USER rwx"; fi
		if echo "$ACL" | grep -Eq "^default:user:$UNIT_USER:rwx"; then echo "ok   ROOT's default ACL grants $UNIT_USER rwx (new entries)"; else echo "FAIL ROOT has no default ACL for $UNIT_USER (new entries would not be shared)"; fi
		if echo "$ACL" | grep -Eq "^default:user:$(id -un):rwx"; then echo "ok   ROOT's default ACL grants $(id -un) rwx"; else echo "warn ROOT's default ACL does not name $(id -un)"; fi
	elif [ -d "$ROOT" ]; then echo "FAIL getfacl is missing, the ACL on ROOT cannot be checked"
	else echo "warn ROOT does not exist yet, so its ACL cannot be checked"; fi
	if systemctl is-active --quiet "$UNIT.service"; then echo "info $UNIT.service is already active"; echo "STATE active=1"; fi
	echo "info R2 variables come from the unit's environment file, so they are not checked here"
else
	if docker info >/dev/null 2>&1; then echo "ok   docker is reachable"; else echo "FAIL docker is not reachable"; fi
	if docker image inspect ubuntu:24.04 >/dev/null 2>&1; then echo "ok   ubuntu:24.04 is present (never pulled)"; else echo "FAIL ubuntu:24.04 is not present"; fi
fi
if [ "$MODE" = scope ]; then
	LINGER=$(loginctl show-user "$(id -un)" -p Linger --value 2>/dev/null)
	if [ "$LINGER" = yes ]; then echo "ok   user manager lingers, so the scope outlives the ssh session"; else echo "warn Linger=${LINGER:-?}: the user manager can stop with the last login and take the scope with it"; fi
	CTL=$(cat "/sys/fs/cgroup/user.slice/user-$(id -u).slice/user@$(id -u).service/cgroup.controllers" 2>/dev/null)
	case " $CTL " in
		*" memory "*) case " $CTL " in *" cpu "*) echo "ok   user cgroup delegates memory and cpu ($CTL)" ;; *) echo "warn user cgroup controllers: $CTL; CPUQuota may not apply" ;; esac ;;
		*) echo "warn user cgroup controllers: ${CTL:-unknown}; MemoryMax may not apply" ;;
	esac
fi
if G=$(nvidia-smi --query-gpu=name,memory.used,memory.total --format=csv,noheader 2>/dev/null); then echo "ok   gpu: $G"; else echo "warn nvidia-smi failed (discovery would stay off)"; fi
if [ "$MODE" != unit ]; then
	if W=$(wasmtime --version 2>/dev/null); then echo "ok   $W"; else echo "FAIL wasmtime is missing from PATH"; fi
fi
N=$(node -v 2>/dev/null)
case "$N" in v26.*) echo "ok   node $N" ;; *) echo "FAIL node 26 needed for tools/codegen.ts, found ${N:-none}" ;; esac
if [ "$MODE" != unit ]; then
	for v in CLOUDFLARE_ACCOUNT_ID CLOUDFLARE_R2_KEY_ID CLOUDFLARE_R2_SECRET_ACCESS_KEY; do
		if [ -n "${!v:-}" ]; then echo "ok   env $v is set"; else echo "warn env $v is not set (uploads would wait)"; fi
	done
fi
NET_LOCK="${DERIVED_NET_LOCK:-/tmp/derived-net.lock}"
if [ -e "$NET_LOCK" ]; then echo "warn $NET_LOCK exists: another project is downloading"; else echo "ok   net lock is free"; fi
echo "info load average: $(cut -d' ' -f1-3 /proc/loadavg)"
if [ "$MODE" != unit ]; then
	echo "info docker stats:"
	docker stats --no-stream --format '       {{.Name}} cpu {{.CPUPerc}} mem {{.MemUsage}}' 2>/dev/null | head -12
fi
BIN=$ROOT/engine/build/derived
if [ -x "$BIN" ]; then
	echo "info engine binary present"
	echo "STATE bin=1"
	DERIVED_ROOT=$ROOT "$BIN" status 2>/dev/null | head -2 | sed 's/^/       /'
else
	echo "info engine binary not built yet"
	echo "STATE bin=0"
fi
if [ -n "$CORPUS" ] && [ -f "$CORPUS" ]; then echo "STATE corpus=1"; else echo "STATE corpus=0"; fi
REMOTE
# ssh joins its arguments into one command line, so an empty argument vanishes unless quoted
PRE=$(ssh "$HOST" "bash -s -- $(printf '%q ' "$ROOT" "$REMOTE_CORPUS" "$UNIT" "$UNIT_WASMTIME" "$UNIT_USER")" <<< "$REMOTE_SCRIPT" 2>&1)
rc=$?
echo "$PRE" | grep -v '^STATE '
FAILS=$(echo "$PRE" | grep -c '^FAIL ')
HAVE_BIN=$(echo "$PRE" | grep -c '^STATE bin=1')
HAVE_CORPUS=$(echo "$PRE" | grep -c '^STATE corpus=1')
MODE=$(echo "$PRE" | sed -n 's/^STATE mode=//p' | head -1)
UNIT_ACTIVE=$(echo "$PRE" | grep -c '^STATE active=1')
[ -n "$MODE" ] || MODE=plain
if [ $rc -ne 0 ] && [ -z "$PRE" ]; then
	echo "FAIL could not reach $HOST"
	FAILS=$((FAILS + 1))
fi
# #endregion

# #region plan
echo
echo "-- settings it would apply --"
echo "  cpu_slots      ${THREADS:-8 (default)}"
echo "  net_rate       ${NETRATE:-4M (default)}"
echo "  gpu            $GPU"
echo "  dyn_parallel   $([ $DYN = on ] && echo '2 (default)' || echo 0)"
echo "  reap_mode      $REAP$([ $REAP = dry ] && echo ' (default; deletes nothing)')"
[ -z "$LABEL" ] || echo "  new run        $LABEL"

echo
echo "-- corpus --"
if [ -z "$CORPUS" ]; then
	echo "  no --corpus given; nothing is added"
elif [ "$HAVE_BIN" = 1 ] && [ "$HAVE_CORPUS" = 1 ]; then
	echo "  derived corpus check $REMOTE_CORPUS"
	"$DERIVED" corpus check "$REMOTE_CORPUS" 2>&1 | tail -4 | sed 's/^/  /'
else
	echo "  derived corpus check $REMOTE_CORPUS"
	echo "  not run: $([ "$HAVE_BIN" = 1 ] || echo 'the engine is not built on paisley yet; ')$([ "$HAVE_CORPUS" = 1 ] || echo 'the corpus file is not on paisley yet (sync carries it)')"
fi

echo
echo "-- command it would start --"
SLOTS=${THREADS:-8}
BIN_CMD="nice -n 19 ionice -c3 $ROOT/engine/build/derived daemon"
SCOPE_ENV='XDG_RUNTIME_DIR=/run/user/$(id -u) DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$(id -u)/bus'
SCOPE_PROPS="-p MemoryMax=$((MEM_CAP_G + 1))G -p CPUQuota=$((SLOTS * 100))%"
case "$MODE" in
	unit)
		echo "  start path: unit mode ($UNIT.service exists on $HOST)"
		echo "  start it on $HOST: sudo systemctl start $UNIT"
		echo "  the unit sets User=$UNIT_USER, DERIVED_ROOT, DOCKER_HOST, MemoryMax and CPUQuota; --go does not start the daemon"
		echo "  output: journalctl -u $UNIT; pidfile: $ROOT/state/daemon.pid (locked by the daemon)"
		;;
	scope)
		echo "  start path: systemd-run --user scope (the user manager answers on $HOST)"
		echo "  cd $ROOT && $SCOPE_ENV DERIVED_ROOT=$ROOT setsid nohup systemd-run --user --scope $SCOPE_PROPS $BIN_CMD"
		echo "  MemoryMax is mem_cap ${MEM_CAP_G}G + 1G; CPUQuota is cpu_slots $SLOTS x 100%"
		echo "  output: $ROOT/logs/daemon.out; pidfile: $ROOT/state/daemon.pid (locked by the daemon)"
		;;
	*)
		echo "  start path: setsid (no unit and no user systemd manager on $HOST, so the kernel enforces no cap)"
		echo "  cd $ROOT && DERIVED_ROOT=$ROOT setsid nohup $BIN_CMD"
		echo "  output: $ROOT/logs/daemon.out; pidfile: $ROOT/state/daemon.pid (locked by the daemon)"
		;;
esac
echo
if [ $GO = 0 ]; then
	echo "dry run only. Preflight failures: $FAILS. Add --go to sync, build, selftest, add the corpus$([ "$MODE" = unit ] || echo ' and start the daemon')."
	exit 0
fi
# #endregion

# #region launch
if [ "$FAILS" -gt 0 ]; then
	echo "refusing to start: $FAILS preflight failure(s) above" >&2
	exit 1
fi
if [ "$UNIT_ACTIVE" -gt 0 ]; then
	echo "refusing: $UNIT.service is already active" >&2
	exit 1
fi
if [ "$HAVE_BIN" = 1 ] && "$DERIVED" status --json 2> /dev/null | grep -q '"alive": true'; then
	echo "refusing to start a second daemon: one is already running" >&2
	exit 1
fi
set -e
ssh "$HOST" "mkdir -p $(printf '%q' "$ROOT")"
echo "-- sync and build --"
"$DERIVED" sync
"$DERIVED" build 2>&1 | tail -3
echo "-- selftest --"
"$DERIVED" selftest
echo "-- settings --"
[ -z "$THREADS" ] || "$DERIVED" set "cpu_slots=$THREADS"
[ -z "$NETRATE" ] || "$DERIVED" set "net_rate=$NETRATE"
"$DERIVED" set "gpu=$GPU" "reap_mode=$REAP"
[ $DYN = on ] || "$DERIVED" set dyn_parallel=0
[ -z "$LABEL" ] || "$DERIVED" new-run --label "$LABEL"
[ -z "$REMOTE_CORPUS" ] || "$DERIVED" corpus add "$REMOTE_CORPUS"
echo "-- start --"
if [ "$MODE" = unit ]; then
	set +e
	echo "ready. Start it on $HOST:"
	echo "  sudo systemctl start $UNIT"
	echo "then 'derived status' shows the first heartbeat."
	exit 0
fi
Q=$(printf '%q' "$ROOT")
if [ "$MODE" = scope ]; then
	START="export XDG_RUNTIME_DIR=/run/user/\$(id -u) DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/\$(id -u)/bus; cd $Q && DERIVED_ROOT=$Q setsid nohup systemd-run --user --scope $SCOPE_PROPS nice -n 19 ionice -c3 $(printf '%q' "$ROOT/engine/build/derived") daemon > $(printf '%q' "$ROOT/logs/daemon.out") 2>&1 < /dev/null &"
else
	START="cd $Q && DERIVED_ROOT=$Q setsid nohup nice -n 19 ionice -c3 $(printf '%q' "$ROOT/engine/build/derived") daemon > $(printf '%q' "$ROOT/logs/daemon.out") 2>&1 < /dev/null &"
fi
ssh "$HOST" "source ~/.bashrc >/dev/null 2>&1; $START"
set +e
for i in $(seq 1 30); do
	sleep 1
	ST=$("$DERIVED" status --json 2> /dev/null)
	if echo "$ST" | grep -q '"alive": true' && echo "$ST" | grep -Eq '"heartbeat_age_s": ([0-9]|1[01])(\.|,|$)'; then
		echo "first heartbeat seen after $i s; daemon is up"
		"$DERIVED" status | head -4
		exit 0
	fi
done
echo "no heartbeat within 30 s; see $ROOT/logs/daemon.out and 'derived tail'" >&2
exit 1
# #endregion
