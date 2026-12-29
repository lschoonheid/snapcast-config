#!/usr/bin/env bash
set -euo pipefail

if [[ $EUID -eq 0 ]]; then
    echo "Run this as your normal user (e.g. pi), not with sudo. The script uses sudo itself where needed." >&2
    exit 1
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD_DIR="$(mktemp -d)"
trap 'rm -rf "$BUILD_DIR"' EXIT

# Pinned versions, so a reinstall gives the same build. Check what runs now with
# `snapserver -v`, `shairport-sync -V` and `nqptp -V`.
SNAP_VERSION="0.35.0"
SNAP_DEB="snapserver_${SNAP_VERSION}-1_arm64_trixie_with-pipewire.deb"
SNAP_DEB_SHA256="ed92a14388efafd0bba5e3077d59d351a86ef62acb6dbd458f45e9c559ed5a1f"
NQPTP_VERSION="1.2.9"          # git tag
SHAIRPORT_VERSION="5.9"        # git tag

# Optional, from the environment (bootstrap.sh in the tvhub repo passes these):
#   SOLOIST_API_KEY  written to ~/.config/soloist/env when set
#   LATENCY_MODE     snapserver profile; default: the current one, else low_latency

BUILD_DEPS=(curl build-essential git autoconf automake libtool
    libpopt-dev libconfig-dev libasound2-dev avahi-daemon libavahi-client-dev libssl-dev libsoxr-dev
    libplist-dev libsodium-dev uuid-dev libgcrypt-dev xxd libplist-utils
    libavutil-dev libavcodec-dev libavformat-dev libexpat1-dev)

deps_installed=false
install_build_deps() {
    $deps_installed && return
    sudo apt-get install -y "${BUILD_DEPS[@]}"
    sudo apt-get install -y --no-install-recommends systemd-dev   # Trixie and onward
    deps_installed=true
}

sudo apt-get update

# --- snapserver ---
if command -v snapserver &>/dev/null; then
    echo "snapserver is already installed, skipping."
else
    install_build_deps
    curl -fL -o "$BUILD_DIR/$SNAP_DEB" \
        "https://github.com/snapcast/snapcast/releases/download/v${SNAP_VERSION}/${SNAP_DEB}"
    echo "$SNAP_DEB_SHA256  $BUILD_DIR/$SNAP_DEB" | sha256sum -c -
    sudo apt install -y "$BUILD_DIR/$SNAP_DEB"
fi

# --- nqptp ---
if command -v nqptp &>/dev/null; then
    echo "nqptp is already installed, skipping."
else
    install_build_deps
    git clone --depth 1 --branch "$NQPTP_VERSION" https://github.com/mikebrady/nqptp.git "$BUILD_DIR/nqptp"
    (
        cd "$BUILD_DIR/nqptp"
        autoreconf -fi
        ./configure --with-systemd-startup
        make
        sudo make install
    )
    sudo systemctl enable --now nqptp
fi

# --- shairport-sync ---
if command -v shairport-sync &>/dev/null; then
    echo "Shairport Sync is already installed, skipping."
else
    install_build_deps
    git clone --depth 1 --branch "$SHAIRPORT_VERSION" https://github.com/mikebrady/shairport-sync.git "$BUILD_DIR/shairport-sync"
    (
        cd "$BUILD_DIR/shairport-sync"
        autoreconf -fi
        ./configure --sysconfdir=/etc --with-alsa --with-soxr --with-avahi --with-ssl=openssl \
            --with-systemd-startup --with-airplay-2 --with-pipe --with-metadata --with-expat --with-stdout
        make
        sudo make install
    )
fi

# --- config ---
# Keep the profile chosen with switch_buffer.sh (or the web UI) when re-running
LATENCY_MODE="${LATENCY_MODE:-$(cat "$SCRIPT_DIR/latency_mode" 2>/dev/null || echo low_latency)}"
if [ ! -f "$SCRIPT_DIR/conf/snapserver_${LATENCY_MODE}.conf" ]; then
    echo "Unknown LATENCY_MODE '$LATENCY_MODE' (see conf/snapserver_*.conf)" >&2
    exit 1
fi
sudo install -m 644 "$SCRIPT_DIR/conf/snapserver_${LATENCY_MODE}.conf" /etc/snapserver.conf
echo "Copied snapserver_${LATENCY_MODE}.conf to /etc/snapserver.conf"

sudo install -m 644 "$SCRIPT_DIR/conf/shairport-sync.conf" /etc/shairport-sync.conf
echo "Copied shairport-sync.conf to /etc/shairport-sync.conf"

# State file: must be writable by the user the web UI (pm2) runs as
echo "$LATENCY_MODE" > "$SCRIPT_DIR/latency_mode"

chmod +x "$SCRIPT_DIR/switch_buffer.sh"

# --- runtime deps for switch_source.sh ---
command -v jq &>/dev/null || sudo apt-get install -y jq
command -v nc &>/dev/null || sudo apt-get install -y netcat-openbsd
chmod +x "$SCRIPT_DIR/switch_source.sh"

# --- soloist (Spotify Connect, lossless) ---
# User-level: Soloist plays into this user's PipeWire, whose pipe sink feeds snapserver.
# Every step checks its own result, so a partial install is completed on re-run and
# PipeWire/Soloist are only restarted when something they depend on changed.

# Raspberry Pi OS Lite has no PipeWire; on Desktop this changes nothing
sudo apt-get install -y pipewire wireplumber pipewire-pulse

# Installs src to dest when missing or different; succeeds only if it installed
install_if_changed() {
    if [ -f "$2" ] && cmp -s "$1" "$2"; then
        return 1
    fi
    install -D -m "$3" "$1" "$2"
    echo "Installed $2"
}

pipewire_changed=false
for conf in 10-clock-48000.conf 20-snapcast-soloist-sink.conf; do
    if install_if_changed "$SCRIPT_DIR/soloist/$conf" ~/.config/pipewire/pipewire.conf.d/$conf 644; then
        pipewire_changed=true
    fi
done

soloist_changed=false
# Resampler quality for PipeWire clients (Soloist: 44.1 -> 48 kHz); read when a client starts
if install_if_changed "$SCRIPT_DIR/soloist/10-resample-quality.conf" ~/.config/pipewire/client.conf.d/10-resample-quality.conf 644; then
    soloist_changed=true
fi

units_changed=false
for unit in soloist.service soloist-update.service soloist-update.timer; do
    if install_if_changed "$SCRIPT_DIR/soloist/$unit" ~/.config/systemd/user/$unit 644; then
        units_changed=true
    fi
done
if $units_changed; then
    systemctl --user daemon-reload
    soloist_changed=true
fi

install_if_changed "$SCRIPT_DIR/soloist/soloist-update.sh" ~/.local/bin/soloist-update.sh 755 || true

SOLOIST_ENV=~/.config/soloist/env
if [ ! -f "$SOLOIST_ENV" ]; then
    mkdir -p ~/.config/soloist
    (umask 077 && echo "SOLOIST_API_KEY=" > "$SOLOIST_ENV")
    echo "Created $SOLOIST_ENV"
fi
if [ -n "${SOLOIST_API_KEY:-}" ] && ! grep -qxF "SOLOIST_API_KEY=$SOLOIST_API_KEY" "$SOLOIST_ENV"; then
    (umask 077 && printf 'SOLOIST_API_KEY=%s\n' "$SOLOIST_API_KEY" > "$SOLOIST_ENV")
    echo "Wrote SOLOIST_API_KEY to $SOLOIST_ENV"
    soloist_changed=true
fi
if ! grep -q '^SOLOIST_API_KEY=.' "$SOLOIST_ENV"; then
    echo "SOLOIST_API_KEY is empty in $SOLOIST_ENV: Soloist stays off until you fill it in"
fi

# Later updates come from soloist-update.timer
if [ -x ~/.local/bin/soloist ]; then
    echo "Soloist binary is already installed, skipping download."
else
    install_build_deps
    ~/.local/bin/soloist-update.sh
    soloist_changed=true
fi

# Keep user services running without a login session
if [ "$(loginctl show-user "$USER" -p Linger --value 2>/dev/null)" != "yes" ]; then
    sudo loginctl enable-linger "$USER"
fi

if $pipewire_changed; then
    systemctl --user restart pipewire pipewire-pulse wireplumber
    soloist_changed=true   # its PipeWire connection went away
fi

systemctl --user is-enabled --quiet soloist-update.timer || systemctl --user enable --now soloist-update.timer
if ! systemctl --user is-enabled --quiet soloist.service; then
    systemctl --user enable soloist.service
    soloist_changed=true
fi

# Stays inactive until SOLOIST_API_KEY is set in ~/.config/soloist/env
if $soloist_changed; then
    systemctl --user restart soloist.service
fi

# --- services ---
sudo systemctl restart nqptp
sudo systemctl disable --now shairport-sync   # snapserver launches its own instance
sudo systemctl restart snapserver