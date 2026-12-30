# MQTT and Home Assistant

Switch MQTT on under **Instellingen**. With Home Assistant's MQTT integration
on the same broker, the entities appear by themselves.

The connection is plain MQTT, **without TLS**. Use a trusted network and a
broker account that can only reach these topics.

## Topics

All topics start with `<prefix>/<device-id>`. The prefix is `ats-touch` unless
you change it; the device id is `ats_` plus the MAC address. Renaming the device
does not change topics or entity ids.

| Topic | Retained | Content |
|---|---|---|
| `availability` | yes | `online` or `offline` |
| `info` | yes | id, name, firmware, ip, hostname |
| `alarm` | yes | `{"alarm":true,"areas":[1,3],"message":"..."}` |
| `event/alarm` | no | `{"event_id":42,"event":"alarm","areas":[1,3]}` |
| `display/state` | yes | Both display lines: `line 1 \| line 2` |
| `display/attributes` | yes | `{"line1":"...","line2":"..."}` |
| `area/<1-16>/state` | yes | `disarmed`, `armed_away` or `triggered` |
| `area/<1-16>/attributes` | yes | `configured_name` |
| `area/<1-16>/result` | yes | Result of the last command |
| `profile/<1-8>/state` | yes | `armed_away` if the areas match the profile exactly |
| `profile/<1-8>/result` | yes | Result of the last command |
| `wireless/panels` | yes | Paired wireless panels |

`event` is `alarm`, `alarm_update` or `restore`.

While an area changes state, the last certain state stays. There is no separate
"arming" or "pending". The states come from the area lights the panel sends to
its keypads; if the gateway hears nothing from the panel, they can be out of
date. **Status** in the web interface shows whether data is coming in.

## Control

Off by default. It needs all of these:

- **Alleen meeluisteren** off and an address of its own on the bus;
- **Bediening via MQTT toestaan** on;
- a valid alarm code with every command. The code is not stored or logged.

| Topic | Payload |
|---|---|
| `area/<n>/command` | `{"action":"ARM_AWAY","code":"1234"}` |
| `profile/<n>/command` | Same. `DISARM` switches off all named areas |
| `keypad/command` | Keys, see below |

Home Assistant fills this in for you and asks for the code. Never publish
commands as retained; those are ignored. Profiles can only be controlled with
**Alleen benoemde gebieden publiceren** on.

The gateway types the code, ON or OFF, and the area number, like a person
would. It reports success only when the panel's own area light confirms it. An
alarm during a profile stops further arming, but never disarming.

### Results

| Dutch text | Meaning |
|---|---|
| Gereed / Bezig | Ready / busy |
| Geslaagd | Done, confirmed by the panel |
| Foute code | Wrong code |
| Geweigerd | Refused by the panel |
| Timeout | No confirmation in time |
| Bediening uit | Control is switched off |
| Ongeldig commando | Invalid command |
| Keypad bezet | Someone else is using the keypad |
| Gebiedsstatus onbekend | Area state not known yet |
| Inschakelen geblokkeerd door alarm | Arming blocked by an alarm |
| Gestopt | Stopped |

### Keypad

Needs **Losse toetsen via MQTT toestaan** as well. **This gives full control,
installer menus included.** Anyone who can publish to the broker or use your
Home Assistant can then type on your alarm.

Send for example `1234 ENTER` or `MENU,DOWN`. Keys: `0`-`9`, `ON`, `OFF`,
`OPEN`, `CLEAR`, `MENU`, `ENTER`, `UP`, `DOWN`, `LEFT`, `RIGHT`, `F1`, `F2`. A
row of digits is one key per digit; at most 24 keys. `keypad/result` answers
`ok`, `busy` or `invalid`. `ok` means sent, not that the panel accepted it.
