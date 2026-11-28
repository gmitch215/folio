#!/usr/bin/env bash
# downloads the four pinned sources the Makefile builds (sqlite amalgamation, zstd, cJSON, libyaml),
# checks each archive against its sha256, and unpacks them to the paths the Makefile uses
set -euo pipefail

here=$(cd "$(dirname "$0")" && pwd)
dl="$here/dl"
mkdir -p "$dl"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

sha256() {
	if command -v sha256sum > /dev/null 2>&1; then
		sha256sum "$1" | cut -d' ' -f1
	else
		shasum -a 256 "$1" | cut -d' ' -f1
	fi
}

# fetch URL FILE SHA256
fetch() {
	[ -f "$dl/$2" ] || curl -fL --retry 3 -o "$dl/$2" "$1"
	local got
	got=$(sha256 "$dl/$2")
	if [ "$got" != "$3" ]; then
		echo "vendor: $2 has sha256 $got, want $3" >&2
		exit 1
	fi
}

fetch https://www.sqlite.org/2024/sqlite-amalgamation-3470200.zip sqlite-amalgamation-3470200.zip \
	aa73d8748095808471deaa8e6f34aa700e37f2f787f4425744f53fdd15a89c40
fetch https://github.com/facebook/zstd/releases/download/v1.5.6/zstd-1.5.6.tar.gz zstd.tar.gz \
	8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1
fetch https://github.com/DaveGamble/cJSON/archive/refs/tags/v1.7.18.tar.gz cjson.tar.gz \
	3aa806844a03442c00769b83e99970be70fbef03735ff898f4811dd03b9f5ee5
fetch https://pyyaml.org/download/libyaml/yaml-0.2.5.tar.gz yaml.tar.gz \
	c642ae9b75fee120b2d96c712538bd2cf283228d2337df2cf2988e3c02678ef4

mkdir -p "$here/sqlite" "$here/cjson" "$here/yaml" "$here/zstd"

unzip -q "$dl/sqlite-amalgamation-3470200.zip" -d "$tmp"
s="$tmp/sqlite-amalgamation-3470200"
cp "$s/sqlite3.c" "$s/sqlite3.h" "$s/sqlite3ext.h" "$here/sqlite/"

tar -xzf "$dl/zstd.tar.gz" -C "$tmp"
rm -rf "$here/zstd/lib"
cp -R "$tmp/zstd-1.5.6/lib" "$here/zstd/lib"

tar -xzf "$dl/cjson.tar.gz" -C "$tmp"
cp "$tmp/cJSON-1.7.18/cJSON.c" "$tmp/cJSON-1.7.18/cJSON.h" "$here/cjson/"

tar -xzf "$dl/yaml.tar.gz" -C "$tmp"
y="$tmp/yaml-0.2.5"
cp "$y"/src/*.c "$y/src/yaml_private.h" "$y/include/yaml.h" "$here/yaml/"

echo "vendor: sqlite 3470200, zstd 1.5.6, cJSON 1.7.18, libyaml 0.2.5 unpacked under $here"
