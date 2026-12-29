#!/usr/bin/env bash
# Installs snapclient and its config on Raspberry Pi OS / Debian Trixie (arm64).
# Run as your normal user; the script uses sudo where needed. Safe to run again.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

SNAP_VERSION="0.35.0"
SNAP_DEB="snapclient_${SNAP_VERSION}-1_arm64_trixie_with-pipewire.deb"
SNAP_DEB_SHA256="6ed5573c59cbf457a04bc8b4b972e42e66219f14ba586f6f357de48730f7bc1e"

if command -v snapclient &>/dev/null; then
    echo "Snapclient is already installed, skipping."
else
    sudo apt-get update
    sudo apt-get install -y curl
    TMP="$(mktemp -d)"
    trap 'rm -rf "$TMP"' EXIT
    curl -fL -o "$TMP/$SNAP_DEB" \
        "https://github.com/snapcast/snapcast/releases/download/v${SNAP_VERSION}/${SNAP_DEB}"
    echo "$SNAP_DEB_SHA256  $TMP/$SNAP_DEB" | sha256sum -c -
    sudo apt install -y "$TMP/$SNAP_DEB"
fi

sudo install -m 644 "$SCRIPT_DIR/conf/snapclient.conf" /etc/default/snapclient
echo "Copied conf/snapclient.conf to /etc/default/snapclient"

# The config plays into "music_out", the ALSA loopback device that tvhub sets up
# (github.com/lschoonheid/tvhub). Without it snapclient can't open its soundcard.
if grep -q -- "--soundcard music_out" "$SCRIPT_DIR/conf/snapclient.conf" &&
    ! grep -qs "pcm.music_out" /etc/asound.conf; then
    echo "WARNING: pcm.music_out is not in /etc/asound.conf. Install tvhub first, or set"
    echo "         --soundcard in conf/snapclient.conf to a real soundcard (snapclient --list)."
fi

sudo systemctl enable snapclient >/dev/null 2>&1 || true
sudo systemctl restart snapclient
