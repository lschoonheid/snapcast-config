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

# Each Pi has its own soundcard: conf/snapclient.<hostname>.conf, else the generic conf/snapclient.conf
HOST="$(hostname)"
CONF="$SCRIPT_DIR/conf/snapclient.$HOST.conf"
[ -f "$CONF" ] || CONF="$SCRIPT_DIR/conf/snapclient.conf"
echo "Using conf/$(basename "$CONF") for host $HOST"

# Refuse a config whose soundcard doesn't exist on this Pi: snapclient would only crash-loop.
# "music_out" is the loopback tvhub defines in /etc/asound.conf, so install tvhub first on that Pi.
card="$(sed -n 's/^SNAPCLIENT_OPTS=.*--soundcard[ =]\([^ "]*\).*/\1/p' "$CONF")"
if [ -n "$card" ] && [ "$card" != default ] && ! [[ $card =~ ^[0-9]+$ ]]; then
    if ! snapclient --list 2>/dev/null |
        awk -v c="$card" '/^[0-9]+: / { sub(/^[0-9]+: /, ""); if ($0 == c) f = 1 } END { exit !f }' &&
        ! grep -qsF "pcm.$card" /etc/asound.conf ~/.asoundrc; then
        echo "ERROR: conf/$(basename "$CONF") uses soundcard '$card', which this Pi doesn't have." >&2
        echo "       Left /etc/default/snapclient unchanged. Available (snapclient --list):" >&2
        snapclient --list 2>/dev/null | grep -E '^[0-9]+: ' | sed 's/^/         /' >&2
        echo "       Set one of these in conf/snapclient.$HOST.conf (for music_out: install tvhub first)." >&2
        exit 1
    fi
fi

if [ -f /etc/default/snapclient ] && ! cmp -s "$CONF" /etc/default/snapclient; then
    sudo cp -p /etc/default/snapclient /etc/default/snapclient.bak
    echo "Saved the previous /etc/default/snapclient as /etc/default/snapclient.bak"
fi
sudo install -m 644 "$CONF" /etc/default/snapclient
echo "Copied conf/$(basename "$CONF") to /etc/default/snapclient"

sudo systemctl reset-failed snapclient 2>/dev/null || true
sudo systemctl enable snapclient >/dev/null 2>&1 || true
sudo systemctl restart snapclient
