#!/usr/bin/env bash
# Writes corpus/lists/github-<repo>.txt for the github-releases kind. Runs on the Mac (needs gh and jq).
# Output lines are "download-url<TAB>size<TAB>sha256" (the resolver reads the first two). Assets with
# the same sha256 are kept once, newest release first, so daily re-uploads of one binary count once.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
input="${1:?usage: resolve-github.sh <repos.tsv>}"
while IFS=$'\t' read -r repo re; do
	[ -z "${repo:-}" ] && continue
	case "$repo" in '#'*) continue ;; esac
	name="${repo#*/}"
	out="$here/lists/github-$name.txt"
	gh api --paginate "repos/$repo/releases?per_page=100" \
		| jq -r --arg re "$re" '.[] | .assets[] | select(.name | test($re)) | "\(.browser_download_url)\t\(.size)\t\(.digest // "" | ltrimstr("sha256:"))"' \
		| awk -F'\t' '$3 == "" || !seen[$3]++' > "$out.tmp"
	mv "$out.tmp" "$out"
	echo "$repo: $(wc -l < "$out" | tr -d ' ') assets -> $out"
done < "$input"
