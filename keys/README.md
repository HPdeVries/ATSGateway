# Signing key

`signing_key.pem` belongs here. Create it with `tools/gen_signing_key.sh`.
Git ignores `*.pem` in this folder: never commit or share the key, and keep a
backup. What it does and what happens if you lose it:
[docs/FIRMWARE_UPDATES.md](../docs/FIRMWARE_UPDATES.md).
