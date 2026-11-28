#!/bin/sh
# on paisley-park: hydrate.sh <package> <commit> <npm|yarn>; pinned shallow clone, symlink check, then the
# install in a networked container that mounts only the package directory (lifecycle scripts run there)
set -eu
pkgname=$1 sha=$2 tool=$3
root=$DERIVED_ROOT
here=$(cd "$(dirname "$0")" && pwd)
dir=$(echo "$pkgname" | sed 's|/|__|')
pkg=$root/adapters-data/nowaset/pkgs/$dir
status=$root/adapters-data/nowaset/status
mkdir -p "$pkg" "$status"
case "$(realpath -m "$pkg")" in "$root/adapters-data/nowaset/pkgs/"*) ;; *)
	echo "bad path"
	exit 2
	;;
esac
cd "$pkg"
if [ ! -d .git ]; then
	git init -q .
	git remote add origin "https://github.com/$pkgname.git"
	git fetch -q --depth 1 origin "$sha"
	git checkout -q FETCH_HEAD
fi
node "$here/links.ts" "$pkg" || {
	echo "symlink escapes the package"
	exit 4
}
if [ "$tool" = yarn ]; then
	inst="npx -y yarn@1.22.22 install"
else
	if [ -f package-lock.json ]; then inst="npm ci --no-audit --no-fund"; else inst="npm install --no-audit --no-fund"; fi
fi
lock=${DERIVED_NET_LOCK:-/tmp/derived-net.lock}
n=0
until mkdir "$lock" 2> /dev/null; do
	n=$((n + 1))
	[ "$n" -gt 60 ] && {
		echo "net lock held for 30 min"
		exit 5
	}
	sleep 30
done
rc=0
# /work is an exec tmpfs (as in sandbox.sh); /tmp is noexec, so npx-fetched yarn cannot run from it.
# npm debug logs go into the package directory so a failed install keeps its log.
docker run --rm -u "$(id -u):$(id -g)" --memory 4g --cpus 2 --pids-limit 512 \
	-e HOME=/work -e CI=1 -e npm_config_update_notifier=false \
	-e npm_config_cache=/work/npm-cache -e npm_config_logs_dir=/pkg/.npm-logs \
	--tmpfs /work:size=2g,exec \
	-v "$root/runtimes:/opt/folio:ro" \
	-v /usr/lib/x86_64-linux-gnu/libatomic.so.1:/usr/lib/x86_64-linux-gnu/libatomic.so.1:ro \
	-v "$pkg:/pkg" -w /pkg \
	-e PATH=/opt/folio/node/bin:/usr/bin:/bin \
	ubuntu:24.04 sh -c "$inst" > "$status/$dir.install.log" 2>&1 || rc=$?
rmdir "$lock"
node "$here/links.ts" "$pkg" || {
	echo "install created a symlink that escapes"
	exit 4
}
printf '{"package": "%s", "commit": "%s", "install": "%s", "install_exit": %s, "install_log": "%s"}\n' \
	"$pkgname" "$sha" "$inst" "$rc" "$status/$dir.install.log" > "$status/$dir.json"
if [ "$rc" -ne 0 ]; then tail -n 5 "$status/$dir.install.log"; fi
echo "hydrate $pkgname install exit $rc"
exit "$rc"
