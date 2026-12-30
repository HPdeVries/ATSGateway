# Build, flash and set up

## 1. Install ESP-IDF

Version **6.1**. This project was last built with ESP-IDF commit
`ffb63db38b9d59929b6d2600af0f6a11deea13ac`. Follow
[Espressif's guide](https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/get-started/),
then in every new terminal:

```bash
. ~/esp/esp-idf/export.sh
```

## 2. Create your signing key, once

```bash
tools/gen_signing_key.sh
```

This writes `keys/signing_key.pem`. **Make a backup now.** The gateway only
accepts web updates signed with the same key. Never share or commit it. More in
[FIRMWARE_UPDATES.md](FIRMWARE_UPDATES.md).

## 3. Build and flash over USB

Disconnect the 7-36 V supply first, then connect USB-C.

```bash
idf.py set-target esp32s3
idf.py build
idf.py erase-flash flash monitor
```

`erase-flash` gives a clean start and **erases all settings**, so only use it
the first time. Leave the monitor with `Ctrl+]`. If the board is not found,
hold BOOT, press RESET, release BOOT, and add `-p <port>`.

## 4. First setup

1. With your phone, join the open WiFi network **`ATS-Gateway-XXXX`**. A setup
   page opens. If not, go to `http://192.168.4.1` (http, not https).
2. Set an administrator password of at least 10 characters. Do this right
   away: until then anyone nearby can.
3. Enter your WiFi details. After 60 seconds of stable WiFi the setup network
   disappears.
4. Open `https://<address>` or `https://ats-<mac>.local`. Accept the
   certificate warning; the gateway makes its own certificate. User name:
   `admin`.

RS485 stays off until the setup network has stopped.

## 5. Listen first

A new gateway only listens (**monitormodus**). It cannot transmit, so it is
safe next to working keypads.

1. Under **Instellingen**, set **RAS-adres** to the address of a keypad that
   works now. Save, and restart if asked.
2. **Status** should show the same text as that keypad, and the right areas.

Nothing there? Check that A and B are not swapped, and the `0V` wire.

## 6. Let it answer

Only needed if you want the panel to see the gateway as a keypad, for example
to arm and disarm.

1. In the panel, program a **free** RAS address, or remove the keypad whose
   address you take over.
2. Set that address in the gateway and switch off **Alleen meeluisteren
   (monitormodus)**. Save and restart.

> **Two devices must never answer on the same address.** They disturb the whole
> bus. Taking over an address? Put the panel in installer mode first, or it may
> report a missing keypad or tamper.

The panel decides what this keypad may do, just like any other. Give it only
the areas it needs.

## Settings

| Label | Meaning |
|---|---|
| RAS-adres (1-16) | Keypad address to follow, and to answer as |
| Alleen meeluisteren (monitormodus) | Listen only |
| Wifi-netwerk, Wifi-wachtwoord | WiFi |
| Hostnaam | Network name; empty = `ats-<mac>` |
| MQTT inschakelen, -server, -poort, -gebruiker, -wachtwoord | MQTT broker |
| Topic-prefix, Discovery-prefix | See [MQTT.md](MQTT.md) |
| Apparaatnaam | Device name in Home Assistant |
| Bediening via MQTT toestaan | Allow arming and disarming |
| Losse toetsen via MQTT toestaan | Allow any key, menus included |
| ENTER sturen na elk gebiedsnummer | Send ENTER after each area number. On by default; switch off if your panel acts on the number alone |
| Alleen benoemde gebieden publiceren | Publish only areas you gave a name |
| Gebieden | Names for areas 1-16 |
| Profielen | Up to 8 sets of areas to arm together |

Other pages: **Status**, **Panelen** (wireless panels) and **Beheer**
(administration: password, bus capture, firmware, restart).

## Forgot the password

Hold **BOOT** for 5 seconds while the gateway is running, not during a reset.
The setup network comes back for 15 minutes and lets you set a new password.
Your other settings stay.
