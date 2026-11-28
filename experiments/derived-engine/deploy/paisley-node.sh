#!/usr/bin/env bash
# gives the derived service user the same Node build the codegen measurements use (v26.10.0 from
# nvm) and points the unit at it; run on the host as the login user (uses sudo)
# needs DERIVED_UNIT_USER, DERIVED_STATE_DIR and DERIVED_ROOT
set -euo pipefail
: "${DERIVED_UNIT_USER:?set DERIVED_UNIT_USER to the service user}"
: "${DERIVED_STATE_DIR:?set DERIVED_STATE_DIR to the state directory of the service user}"
source ~/.nvm/nvm.sh > /dev/null 2>&1
NODE=$(nvm which 26.10.0)
"$NODE" --version
sudo install -D -o "$DERIVED_UNIT_USER" -g "$DERIVED_UNIT_USER" -m 755 "$NODE" "$DERIVED_STATE_DIR/bin/node"
sudo -u "$DERIVED_UNIT_USER" "$DERIVED_STATE_DIR/bin/node" --version
sudo mkdir -p /etc/systemd/system/derived-engine.service.d
sed "s|@DERIVED_STATE_DIR@|$DERIVED_STATE_DIR|g" "$(dirname "$0")/derived-engine.service.d/node.conf" \
	| sudo tee /etc/systemd/system/derived-engine.service.d/node.conf > /dev/null
sudo systemctl daemon-reload
systemctl show derived-engine -p Environment
