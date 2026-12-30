# The keypad bus protocol

What `components/ats_core/ats_protocol.c`, `ats_state.c` and
`ats_ras_emulator.c` do. It comes from watching a real bus. Not everything is
understood; guesses are marked.

## Before you transmit

- Only answer a valid request for your own address. Never start talking.
- Never answer on an address another keypad uses.
- Experiment on a test panel, not on one that protects something.

## Line and frames

RS485, half duplex, 4800 baud. 8N1 works; it is not documented anywhere. All
values below are hexadecimal.

```
frame:  5E GROUP SUB LEN PAYLOAD... XOR
short:  5E GROUP 00 XOR                     (poll and follow-up)
```

- The XOR of everything after `5E`, checksum included, is `FF`.
- The low half of GROUP is the address minus one: address 1 is `x0`, address 16
  is `xF`.
- The panel puts an `FF` after a `5E` inside a frame. Whether it always does is
  not proven, so the code accepts both.

| GROUP | From the panel |
|---|---|
| `1x` | Output: text, lights, beeps |
| `5x` | Startup |
| `9x` | Poll |
| `Dx` | Follow-up after a reply |

## What a keypad answers

| Request | Answer |
|---|---|
| First poll after power-up | `42 <address> 01 <xor>` |
| Startup | `53 <address> 01 <xor>` |
| Poll, nothing to say | `00` |
| Poll, key pressed | `07 01 <key> <xor>` |
| Follow-up | `00` |
| Text, beep, short control | `10 10` |
| Lights | `00` |

Here `<address>` counts from 1. Example of an empty poll for address 1:
`5E 90 00 6F`, answered by `00`.

## Keys

Digits are ASCII (`30`-`39`).

| Key | Code | Key | Code |
|---|---|---|---|
| MENU / * | `3A` | LEFT | `44` |
| ENTER / # | `3B` | RIGHT | `45` |
| CLEAR | `3D` | F1 | `46` |
| ON, DOWN | `3E` | F2 | `47` |
| OFF, UP | `3F` | OPEN | `48` |

ON and DOWN really share a code, and so do OFF and UP.

## Text (`1x 01`)

ASCII, with control codes mixed in:

| Code | Effect |
|---|---|
| `08` | Backspace |
| `0A` | Next line |
| `0B`, `0C` | Clear |
| `0D` | Start of line |
| `1B nn` | Unknown; skipped with its parameter |
| `16` | Two short beeps: accepted |
| `19`, `1A` | Beep on, beep off |
| `12 04 13`, `12 06 13` | Code rejected |

A single `13` after an area number means that the area was refused.

## Lights (`1x 11`)

Seven bytes. The second holds four general lights of two bits: mains, fault,
alarm and probably access, from the lowest bits up. The first and third are not
understood. The last four hold 16 areas of two bits, four areas per byte,
area 1 in the lowest bits:

| Value | Meaning |
|---|---|
| 0 | Disarmed |
| 1 | Armed |
| 2 | Changing; exact meaning unknown |
| 3 | Flashing; alarm if the general alarm light is on too |

Example: `05 00 00 00` means areas 1 and 2 are armed.

## Capture the bus yourself

**Beheer → Busopname** records all traffic in a 2 MB ring buffer. Then:

```bash
python3 tools/ats_capture_dump.py ats_bus_capture.bin         # text
python3 tools/ats_capture_dump.py ats_bus_capture.bin --csv   # spreadsheet
```

**The recording contains every code typed on any keypad.** Treat it like a
password, and do not press real codes while recording something to share.
