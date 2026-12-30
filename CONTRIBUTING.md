# Contributing

Bug reports from other panel models are especially welcome. Include the panel
model and firmware version, the display language, and the log from
`idf.py monitor`.

**Check what you share.** Logs contain area names and display text. Bus captures
contain alarm codes. Never post a capture, an NVS image or anything from `keys/`
without checking it.

## Code layout

| Folder | Contents |
|---|---|
| `main/` | Gateway: setup network, web interface, API, firmware upload, capture |
| `main/www/` | The web pages |
| `components/ats_core/` | Bus, protocol, keypad emulation, MQTT, wireless link |
| `bootloader_components/` | Turns the RS485 transmitter off as early as possible |
| `test/host/` | Tests without hardware |

`ats_core` is shared with a touch panel whose firmware is not public. That is
why it contains some screen settings and names like "ATS Touch".

## Tests

The protocol, state and access logic builds with a normal C compiler:

```bash
make -j4 -C test/host test
make -C test/host fuzz      # random input for the wireless frame parser
```

Please add a test for changes there, and check that `idf.py build` still works.
After changing `sdkconfig.defaults`, delete `sdkconfig` first; otherwise nothing
changes.

## Rules for bus code

- Transmit only in answer to a valid request for our own address.
- In listen-only mode the transmitter stays disconnected.
- The bus must keep working without WiFi or MQTT.
- The panel decides. Never report a state it has not confirmed.
- Never log, store or publish codes.
- Describe what you measured and on which panel. Mark guesses as guesses.
- Do not add code, text or files from vendor software, or code whose license
  does not fit GPL-3.0.

Contributions are accepted under GPL-3.0.
