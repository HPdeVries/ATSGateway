#!/usr/bin/env bash
# Creates keys/signing_key.pem, the key that signs your firmware images.
# Run once, from an ESP-IDF shell, then back the file up somewhere safe: a
# device only accepts web uploads signed with the key of the firmware it is
# already running. See docs/FIRMWARE_UPDATES.md.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KEY="$ROOT/keys/signing_key.pem"

if [ -e "$KEY" ]; then
    echo "$KEY already exists; not overwriting it." >&2
    echo "With a new key, devices running the old one need a USB flash." >&2
    exit 1
fi
command -v espsecure >/dev/null || { echo "espsecure not found: source ESP-IDF's export.sh first." >&2; exit 1; }

umask 077
mkdir -p "$ROOT/keys"
espsecure generate-signing-key --version 2 --scheme rsa3072 "$KEY"
echo "Created $KEY. Back it up now; never commit or share it."
