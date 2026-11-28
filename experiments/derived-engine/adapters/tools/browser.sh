#!/bin/sh
# runs one browser adapter in the browser image with no network (sandbox.sh is the
# node-image twin). usage: browser.sh <adapter-id> <s|m|l> <out-dir> [chromium|firefox]
set -eu
id=$1 size=$2 out=$3 br=${4:-chromium}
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
case "$br" in chromium | firefox) ;; *)
	echo "browser must be chromium or firefox" >&2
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
exec timeout 1800 docker run --rm --network none --read-only --tmpfs /tmp:size=1g --memory 4g --cpus 2 \
	--pids-limit 256 --shm-size=1g -u "$(id -u):$(id -g)" -e HOME=/tmp \
	-e PLAYWRIGHT_BROWSERS_PATH=/ms-playwright -e FOLIO_SIZE="$size" -e FOLIO_OUT=/out \
	-e PATH=/opt/folio/node/bin:/usr/bin:/bin \
	-v "$root/adapters:/a:ro" -v "$root/adapters-data:/d:ro" -v "$(realpath "$out"):/out" \
	-v "$rt:/opt/folio:ro" \
	-v /usr/lib/x86_64-linux-gnu/libatomic.so.1:/usr/lib/x86_64-linux-gnu/libatomic.so.1:ro \
	spool-v1-browser:1 "/a/$id/run" --size "$size" --out /out --browser "$br"
