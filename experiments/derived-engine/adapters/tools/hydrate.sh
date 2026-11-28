#!/bin/sh
# hydrate.sh <adapter-id> <status-file>: clones an adapter's package at its pinned commit, then runs
# its install in a networked container (network only there). One attempt, a timeout per step,
# idempotent: a package with the .hydrated marker for its commit and a node_modules dir returns ok
# without network. Writes one JSON status line to status-file and to stdout. Exit 0 on ok, else 1.
set -u
id=$1 status=$2
root=$DERIVED_ROOT
adp=$root/adapters
t0=$(date +%s)
case "$id" in '' | *[!A-Za-z0-9._-]*)
	echo "bad adapter id" >&2
	exit 2
	;;
esac
wl=$adp/$id/workload.json
[ -f "$wl" ] || {
	echo "no workload.json for $id" >&2
	exit 2
}
set -- $(node -e 'const w=JSON.parse(require("fs").readFileSync(process.argv[1],"utf8"));console.log([w.family,w.identity.commit.trim(),w.dir.replace("/d/",process.argv[2]+"/")].join(" "))' "$wl" "$root/adapters-data")
name=$1 commit=$2 pkg=$3
slug=${pkg##*/}
st=$root/adapters-data/nowaset/status
log=$st/$slug.hydrate.log
mkdir -p "$st" "$pkg"
case "$(realpath -m "$pkg")" in "$root/adapters-data/"*/pkgs/*) ;; *)
	echo "bad package path" >&2
	exit 2
	;;
esac

# one JSON line: id, ok, step, error tail (from the step log), seconds, bytes
finish() { # ok step
	bytes=$(du -sb "$pkg" 2> /dev/null | cut -f1)
	node -e 'const fs=require("fs");const a=process.argv;let err="";try{err=fs.readFileSync(a[5],"utf8").slice(-400)}catch{}console.log(JSON.stringify({id:a[1],ok:a[2]==="1",step:a[3],error:a[2]==="1"?"":err,seconds:parseInt(a[4]),bytes:parseInt(a[6]||"0")}))' \
		"$id" "$1" "$2" "$(($(date +%s) - t0))" "$log" "$bytes" > "$status"
	cat "$status"
	[ "$1" = 1 ] && exit 0
	exit 1
}

if [ -f "$pkg/.hydrated" ] && [ -d "$pkg/node_modules" ] && grep -qx "$commit" "$pkg/.hydrated"; then
	: > "$log"
	finish 1 reused
fi

# the net lock covers the clone and the install, as in tools/nowaset/hydrate.sh
lock=${DERIVED_NET_LOCK:-/tmp/derived-net.lock}
n=0
until mkdir "$lock" 2> /dev/null; do
	n=$((n + 1))
	[ "$n" -gt 60 ] && {
		echo "net lock held for 30 min" > "$log"
		finish 0 lock
	}
	sleep 30
done
trap 'rmdir "$lock" 2>/dev/null' EXIT
: > "$log"

# the daemon user reads trees another user cloned; git refuses those without safe.directory
g() { git -c safe.directory="$pkg" "$@"; }
if [ -d "$pkg/.git" ] && head=$(g -C "$pkg" rev-parse -q --verify HEAD 2> /dev/null); then
	[ "$head" = "$commit" ] || {
		echo "HEAD $head is not the pinned commit $commit" >> "$log"
		finish 0 clone
	}
else
	# no checkout yet, or one an earlier attempt left empty: fetch the pinned commit again
	cd "$pkg" && { [ -d .git ] || g init -q . >> "$log" 2>&1; } \
		&& { g remote get-url origin > /dev/null 2>&1 || g remote add origin "https://github.com/$name.git" >> "$log" 2>&1; } \
		&& timeout 600 git -c safe.directory="$pkg" fetch -q --depth 1 origin "$commit" >> "$log" 2>&1 \
		&& g checkout -q FETCH_HEAD >> "$log" 2>&1 || finish 0 clone
fi
node "$adp/tools/nowaset/links.ts" "$pkg" >> "$log" 2>&1 || finish 0 links

# a package whose scripts build its module with wasm-pack needs a Rust toolchain; the build output
# depends on the toolchain, so the pinned module sha cannot be reproduced offline. step reject = by design.
if grep -q wasm-pack "$pkg/package.json" 2> /dev/null; then
	echo "rejected: package.json runs wasm-pack, which needs a Rust toolchain the hydrate container does not have" >> "$log"
	finish 0 reject
fi

if [ -f "$pkg/yarn.lock" ]; then
	inst="npx -y yarn@1.22.22 install"
# npm ci refuses a lock written without the other platforms' optional packages; npm install keeps the locked versions
elif [ -f "$pkg/package-lock.json" ]; then
	inst="npm ci --no-audit --no-fund || npm install --no-audit --no-fund"
else inst="npm install --no-audit --no-fund"; fi
cname=hydrate-$slug-$$
# rootless docker maps container root to the calling user; any other uid lands on a subuid that
# cannot write the package tree
case "${DOCKER_HOST:-}" in *"/run/user/"*) cuser=0:0 ;; *) cuser="$(id -u):$(id -g)" ;; esac
# host git and its helpers are the same Ubuntu release as the image; install scripts such as husky and
# yarn prepare call git. safe.directory covers a tree another user cloned.
hy() { # extra docker args
	timeout -s KILL 1500 docker run --name "$cname" --rm -u "$cuser" --memory 4g --cpus 2 --pids-limit 512 \
		-e HOME=/work -e CI=1 -e npm_config_update_notifier=false \
		-e npm_config_cache=/work/npm-cache -e npm_config_logs_dir=/pkg/.npm-logs \
		-e GIT_CONFIG_COUNT=1 -e GIT_CONFIG_KEY_0=safe.directory -e GIT_CONFIG_VALUE_0=/pkg \
		--tmpfs /work:size=2g,exec \
		-v "$root/runtimes:/opt/folio:ro" \
		-v /usr/lib/x86_64-linux-gnu/libatomic.so.1:/usr/lib/x86_64-linux-gnu/libatomic.so.1:ro \
		-v /usr/bin/git:/usr/bin/git:ro -v /usr/lib/git-core:/usr/lib/git-core:ro \
		-v "$pkg:/pkg" -w /pkg \
		-e PATH=/opt/folio/node/bin:/usr/bin:/bin \
		"$@" ubuntu:24.04 sh -c "$inst" >> "$log" 2>&1 || {
		docker kill "$cname" > /dev/null 2>&1
		return 1
	}
}
if ! hy; then
	# the container has no compilers, so a native addon (better-sqlite3 on a Node it has no prebuild for)
	# cannot build; the tests may not need it, so install again without lifecycle scripts
	echo "install failed; retrying with lifecycle scripts off" >> "$log"
	hy -e npm_config_ignore_scripts=true -e YARN_ENABLE_SCRIPTS=0 || finish 0 install
	scripts_off=1
fi
[ -d "$pkg/node_modules" ] || {
	echo "no node_modules after install" >> "$log"
	finish 0 install
}
echo "$commit" > "$pkg/.hydrated"
[ -z "${scripts_off:-}" ] || echo "scripts off" >> "$pkg/.hydrated"
node "$adp/tools/nowaset/links.ts" "$pkg" >> "$log" 2>&1 || finish 0 links
finish 1 done
