#!/usr/bin/env bash
# One-time setup on the measurement host for running the derived engine as its own unprivileged
# user with rootless Docker and kernel-enforced limits. Run as the login user (it uses sudo). Read it
# first. Touches: a new system user, /etc (subuid, apparmor, systemd, the environment file), ACLs on
# the engine root's parent and on the engine root. Nothing is deleted.
# needs DERIVED_ROOT (the engine root), DERIVED_UNIT_USER (the service user to create) and
# DERIVED_STATE_DIR (its home, which holds the wasmtime and node copies)
set -euo pipefail
: "${DERIVED_ROOT:?set DERIVED_ROOT to the engine root}"
: "${DERIVED_UNIT_USER:?set DERIVED_UNIT_USER to the service user to create}"
: "${DERIVED_STATE_DIR:?set DERIVED_STATE_DIR to the home of the service user}"
: "${DERIVED_ENV_FILE:?set DERIVED_ENV_FILE to the environment file the unit reads}"
ROOT=$DERIVED_ROOT
U_NAME=$DERIVED_UNIT_USER
HERE=$(cd "$(dirname "$0")" && pwd)

# #region 1. packages and the user
sudo apt-get install -y uidmap slirp4netns
sudo useradd --system --create-home --home-dir "$DERIVED_STATE_DIR" --shell /usr/sbin/nologin "$U_NAME"
sudo usermod --add-subuids 165536-231071 --add-subgids 165536-231071 "$U_NAME"
U=$(id -u "$U_NAME")
# #endregion

# #region 2. filesystem boundaries (ACLs, kernel-enforced for the user and its containers)
sudo setfacl -m "u:$U_NAME:--x" "$(dirname "$ROOT")"
sudo setfacl -m "u:$U_NAME:rwx,d:u:$U_NAME:rwx,d:u:$(id -un):rwx,d:m::rwx" "$ROOT"
getfacl -p "$ROOT" | grep -E "^# file|$U_NAME"
# #endregion

# #region 3. rootless docker for the service user
# ubuntu 24.04 restricts unprivileged user namespaces; rootlesskit needs its own apparmor profile
sudo tee /etc/apparmor.d/usr.bin.rootlesskit > /dev/null << 'EOT'
abi <abi/4.0>,
include <tunables/global>

/usr/bin/rootlesskit flags=(unconfined) {
  userns,

  include if exists <local/usr.bin.rootlesskit>
}
EOT
sudo systemctl restart apparmor.service
# let user managers delegate cpu and io so `docker run --cpus 1` is enforced in rootless mode
sudo mkdir -p /etc/systemd/system/user@.service.d
sudo tee /etc/systemd/system/user@.service.d/delegate.conf > /dev/null << 'EOT'
[Service]
Delegate=cpu cpuset io memory pids
EOT
sudo systemctl daemon-reload
sudo loginctl enable-linger "$U_NAME"
sleep 2
DENV=(env XDG_RUNTIME_DIR=/run/user/$U DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/$U/bus)
sudo -u "$U_NAME" -H "${DENV[@]}" dockerd-rootless-setuptool.sh install
sudo -u "$U_NAME" -H "${DENV[@]}" systemctl --user enable --now docker
sudo -u "$U_NAME" -H "${DENV[@]}" DOCKER_HOST=unix:///run/user/$U/docker.sock docker pull ubuntu:24.04
sudo -u "$U_NAME" -H "${DENV[@]}" DOCKER_HOST=unix:///run/user/$U/docker.sock \
	docker run --rm --network none --cpus 1 ubuntu:24.04 true && echo "ok   rootless docker runs"
# cap everything the service user's manager runs (rootless dockerd and the dyn containers)
sudo systemctl set-property "user-$U.slice" CPUQuota=300% MemoryMax=4G
# #endregion

# #region 4. wasmtime and the R2 environment file
sudo install -D -o "$U_NAME" -g "$U_NAME" -m 755 "$HOME/.wasmtime/bin/wasmtime" \
	"$DERIVED_STATE_DIR/.wasmtime/bin/wasmtime"
sudo -u "$U_NAME" "$DERIVED_STATE_DIR/.wasmtime/bin/wasmtime" --version
sudo install -d -m 750 -o root -g "$U_NAME" "$(dirname "$DERIVED_ENV_FILE")"
echo "now run: DERIVED_UNIT_USER=$U_NAME DERIVED_ENV_FILE=... $HERE/paisley-r2-env.sh"
echo "  (the three R2 values come from your own shell; never paste them anywhere else)"
# #endregion

# #region 5. the service unit (installed, not enabled or started)
sed -e "s|@DERIVED_ROOT@|$ROOT|g" -e "s|@DERIVED_UID@|$U|g" -e "s|@DERIVED_USER@|$U_NAME|g" \
	-e "s|@DERIVED_STATE_DIR@|$DERIVED_STATE_DIR|g" -e "s|@DERIVED_ENV_FILE@|$DERIVED_ENV_FILE|g" \
	"$HERE/derived-engine.service" \
	| sudo tee /etc/systemd/system/derived-engine.service > /dev/null
sudo systemctl daemon-reload
systemctl cat derived-engine.service > /dev/null && echo "ok   unit installed (not started)"
# #endregion

# #region 6. node for the codegen stage (same as paisley-node.sh)
export DERIVED_UNIT_USER="$U_NAME" DERIVED_STATE_DIR="$DERIVED_STATE_DIR"
"$HERE/paisley-node.sh"
# #endregion
