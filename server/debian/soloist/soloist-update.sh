#!/usr/bin/env bash
# Soloist builds expire 90 days after their build date (exit code 10), so fetch
# the latest build and restart the service when it changed.
set -eo pipefail

case "$(uname -m)" in
    aarch64) ARCH=arm64 ;;
    armv7l) ARCH=arm32 ;;
    x86_64) ARCH=x86_64 ;;
    *) echo "Unsupported architecture: $(uname -m)" >&2; exit 1 ;;
esac

BIN="$HOME/.local/bin/soloist"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

curl -sS --fail --location -o "$TMP/soloist.tar.gz" "https://soloist-builds.spotifycdn.com/soloist_release_${ARCH}.tar.gz"
tar -xzf "$TMP/soloist.tar.gz" -C "$TMP"

NEW="$("$TMP/soloist" --version)"
OLD="$("$BIN" --version 2>/dev/null || true)"
if [ "$NEW" = "$OLD" ]; then
    echo "Soloist up to date: $OLD"
    exit 0
fi

install -D -m 755 "$TMP/soloist" "$BIN"
echo "Soloist updated: ${OLD:-none} -> $NEW"
systemctl --user try-restart soloist.service
