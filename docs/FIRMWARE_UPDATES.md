# Updating and signing

The gateway never looks for updates itself. You build an image and upload it.

## Update through the web page

1. Raise the number in `version.txt`.
2. Run `idf.py build`.
3. Open **Beheer → Firmware** and upload **`build/ats_gateway.bin`**.

The gateway checks the signature, restarts and runs the new version. If that
version does not start properly, it goes back to the previous one. A rejected
upload changes nothing, and your settings stay.

## How signing works

`idf.py build` signs the image with `keys/signing_key.pem`. The gateway
compares the signature with the key **of the firmware it is running now**. So:

| Situation | What to do |
|---|---|
| Same key | Upload through the web page |
| Different key, or key lost | Flash once over USB with the new key |
| First flash of a board | USB; it accepts any key |
| Building on another computer | Copy your key there first, safely |

For a USB flash that keeps your settings, use `idf.py flash` without
`erase-flash`.

Check an image yourself:

```bash
espsecure verify-signature --version 2 --keyfile keys/signing_key.pem build/ats_gateway.bin
```

### What signing does not do

This is **not** Secure Boot. It stops a wrong or foreign image from being
uploaded over the network. It does not stop someone with the board in hand:
they can flash anything over USB and read the stored passwords.

ESP-IDF also offers Secure Boot and flash encryption. They burn fuses in the
chip and cannot be undone; a mistake or lost key can make the board unusable.
This project does not enable them and has not been tested with them.

## Upload refused

| Cause | Fix |
|---|---|
| Built with another key | Use the original key, or flash over USB |
| Wrong file | Use `build/ats_gateway.bin`, not the `-unsigned` file or the bootloader |
| Changed partition table | Flash over USB; an upload only replaces the app |
