#!/usr/bin/env bash
# copies the three R2 variables from this shell's environment into the service's environment file
# without printing them; prints only each name and whether it is set
# needs DERIVED_UNIT_USER and DERIVED_ENV_FILE (the file the unit reads)
# ~/.bashrc is sourced before strict mode: under `set -eu` it ended this script silently (exit 127)
source ~/.bashrc > /dev/null 2>&1
set -euo pipefail
: "${DERIVED_UNIT_USER:?set DERIVED_UNIT_USER to the service user}"
: "${DERIVED_ENV_FILE:?set DERIVED_ENV_FILE to the environment file the unit reads}"
for v in CLOUDFLARE_ACCOUNT_ID CLOUDFLARE_R2_KEY_ID CLOUDFLARE_R2_SECRET_ACCESS_KEY; do
	if [ -z "${!v:-}" ]; then
		echo "$v is not set in this shell; nothing written" >&2
		exit 1
	fi
done
printf 'CLOUDFLARE_ACCOUNT_ID=%s\nCLOUDFLARE_R2_KEY_ID=%s\nCLOUDFLARE_R2_SECRET_ACCESS_KEY=%s\n' \
	"$CLOUDFLARE_ACCOUNT_ID" "$CLOUDFLARE_R2_KEY_ID" "$CLOUDFLARE_R2_SECRET_ACCESS_KEY" \
	| sudo tee "$DERIVED_ENV_FILE" > /dev/null
sudo chown "root:$DERIVED_UNIT_USER" "$DERIVED_ENV_FILE"
sudo chmod 640 "$DERIVED_ENV_FILE"
sudo awk -F= '{ print $1, (length($2) > 0 ? "set" : "EMPTY") }' "$DERIVED_ENV_FILE"
