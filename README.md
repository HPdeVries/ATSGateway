# ATS Gateway

ESP32-S3 firmware that joins the RS485 keypad bus of an Aritech / Interlogix /
UTC **ATS Classic** alarm panel as an extra keypad (RAS), and connects it to
MQTT and Home Assistant. The gateway has no screen and is set up in a browser.

- State of 16 areas, alarms and the panel's display text over MQTT, with Home
  Assistant discovery
- Optional arming and disarming per area or per profile (a set of areas). Off
  by default, and always with a code
- Optional keypad: send any key sequence from Home Assistant. Off by default
- Bus capture, for working out the protocol
- Local web interface. No cloud, no account, no automatic updates

> **Read this first.** This is a hobby project, not a certified alarm product.
> Do not rely on it as your only alarm signalling or your only way to disarm.
> A device that behaves badly on the keypad bus can disturb your real keypads.
> Connecting it may affect your insurance, certification or maintenance
> contract. Work on a panel you own or are allowed to work on. There is no
> warranty; see [LICENSE](LICENSE).

**The web interface, log messages and Home Assistant names are in Dutch.** The
documentation is in English and gives the Dutch labels where you need them.

## Gateway or ATS Connect?

[ATS Connect](https://github.com/HPdeVries/ATSConnect) is a sister project for
the same panels.

| | ATS Gateway | ATS Connect |
|---|---|---|
| Connects to | RS485 keypad bus | RS232 computer port |
| Acts as | A keypad | A computer |
| Sees | Areas, alarm, display text | Zones, areas, alarms, events |
| Needs in the panel | A free keypad (RAS) address | The computer port and its password |

Want individual zones? Use ATS Connect.

## What it runs on

A **Waveshare ESP32-S3-RS485-CAN** (16 MB flash, 8 MB PSRAM). The firmware is
written for the RS485 circuit of this board. Other boards need changes.

It was developed on a small number of ATS Classic panels with Dutch display
text. Other models and languages may behave differently. The newer **Advisor
Advanced** panels are not supported.

## Getting started

1. [Wire the board to the bus](docs/HARDWARE.md).
2. [Build, flash and set it up](docs/BUILDING.md). This includes creating your
   own signing key. The gateway starts in listen-only mode.
3. [Use it with MQTT and Home Assistant](docs/MQTT.md).

Later: [updating through the web page](docs/FIRMWARE_UPDATES.md).

There are no ready-made downloads, on purpose: an image is signed with the
builder's key, and you should hold the key for the device on your alarm.

## For developers

- [The keypad bus protocol](docs/PROTOCOL.md) and how to capture it
- [The HTTPS API](docs/API.md)
- [Contributing](CONTRIBUTING.md): code layout and tests

## Wireless touch panels

The code can also act as the master for wireless touch panels ("Panelen" in the
web interface). The firmware for those panels is **not** public, so you can
ignore that part. Nothing connects unless you approve a pairing.

## Security in short

- Keep the gateway on a trusted network. **MQTT is not encrypted**: with
  control on, alarm codes cross your network in readable form.
- Until you set a password, the setup network is open and the first person to
  connect becomes administrator. Set the password right after flashing.
- Anyone who can press the BOOT button can reset the password. Mount the board
  inside the locked alarm enclosure.
- WiFi and MQTT passwords are stored unencrypted in flash. Run
  `idf.py erase-flash` before giving a board away.
- "Losse toetsen" (the MQTT keypad) gives full control, installer menus
  included. Leave it off unless you need it.
- A bus capture contains every code typed on the bus. Never share one unchecked.

## License

GPL-3.0, see [LICENSE](LICENSE). Not affiliated with or endorsed by Aritech,
Interlogix, UTC, Carrier or KGS. Product names belong to their owners and are
used only to say what this works with. The protocol was worked out for
interoperability; no vendor software is included.
