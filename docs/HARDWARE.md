# Hardware

Board: **Waveshare ESP32-S3-RS485-CAN**.

## Wiring

Switch the alarm panel's power off before you connect anything.

| Board | ATS bus |
|---|---|
| RS485 `A` | `D+` |
| RS485 `B` | `D-` |
| `GND` | `0V` |

- Keep the branch from the bus short.
- **Leave the board's 120 Ω terminator (H2) off** when you add the gateway to
  a bus that already works. Only the two ends of the bus are terminated.
- On a bench without a bus, switch the terminator on. An open bus input makes
  noise that can disturb the setup WiFi.

## Power

Use the 7-36 V terminals **or** USB-C, **never both at once**. To read the log
while the board runs from the panel, use a USB isolator or a USB cable without
the 5 V wire.

When you power it from the panel:

- check that the panel's supply has current to spare;
- expect the gateway to go down with the panel. With a weak battery that can be
  within seconds of a mains failure, before anything is reported.

A grounded PC on USB plus the bus `0V` can create a ground loop. A laptop on
battery avoids that.

## Pins

| Function | GPIO |
|---|---|
| RS485 transmit | 17 |
| RS485 receive | 18 |
| RS485 enable, high = transmit | 21 |
| BOOT button | 0 |
| USB (console and flashing) | 19, 20 |

### The transmitter is on until the firmware runs

A pull-up on the board switches the RS485 transmitter **on** while GPIO21 is
not driven. The bootloader therefore pulls the pin low as its very first
action, see `bootloader_components/gw_boot_rs485`. A very short moment after
each reset remains in which no firmware runs yet. So do not restart the gateway
needlessly while the bus is in use.

Using another board? Then change the pins in `sdkconfig.defaults` **and** the
bootloader hook.
