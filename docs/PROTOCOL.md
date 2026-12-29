# The panel protocol

A short guide to what the code in `main/link` and `main/panel` does. It comes
from observing real ATS2001, ATS3001 and ATS4001 panels. The code and its tests
hold the details.

## Never do this

- **Never send `CMD 0x01` with the one-byte payload `04`** (hang up). It looks
  like a clean way to close a session. On a real ATS3001 the panel then refused
  every login until it was power cycled.
- Never send a second request before the first is answered. The session dies.
- Do not try unknown commands on a panel that protects something. Some write.

## Line and frames

RS232, 4800 baud, 8N1, CTS asserted. All values are hexadecimal.

```
short:  5E TYPE SEQ CRC_LO CRC_HI
long:   5E TYPE SEQ CMD LEN PAYLOAD... CRC_LO CRC_HI
```

- CRC-16/MODBUS (start `FFFF`, polynomial `A001`) over everything after the
  first `5E`, before escaping.
- Escaping: every `5E` after the first byte is followed by an extra `FF`. This
  applies to every field, including the CRC.
- After a CRC error, move on **one byte** and search again. `5E` also occurs in
  data.
- `SEQ` must be `00` in requests over RS232.

| TYPE | Meaning |
|---|---|
| `20` + address × `40` | Request to the panel (address 0-3) |
| address × `40` | Reply from the panel |
| `41` | Acknowledged. While reading a table: no more data |
| `43` | Command rejected |
| `45` | No more stored events |
| `47` | Table does not exist |
| `64` | Keepalive |
| `73` | Our acknowledgement of an event |

The IP module uses the same frames with two extra bytes (`80 00`) after TYPE.
This firmware only speaks the serial form.

## A session

Panel address 1, factory password:

```
> 5E 5E 5E 5E 5E                           wake up
> 5E 60 00 01 06 01 10 32 54 76 98 7C C5   log in
< 5E 41 00 31 E0                           accepted
> register 91 = 81 00 FE                   switch on live events
> 5E 60 00 7A 00 3D 44                     node type
> 5E 60 00 23 00 07 14                     firmware version
```

The password is ten digits, two per byte, with the digits of each pair swapped.

- Wait about 200 ms between steps.
- Send something at least every 10 seconds. After 45-60 seconds of silence the
  session ends.
- Wait about 20 seconds before logging in again. Sooner gives empty or partial
  tables, so never read "0 zones" as "nothing programmed".
- A wrong password or address gets **no reply at all**.

## Commands used

| CMD | Payload | Purpose |
|---|---|---|
| `09` → `0A` | first and last zone, 2 bytes each, low byte first | Zone status. Ask for at most 64 at once |
| `60` → `61` | first and last area | Area status |
| `66` → `67` | first and last output, 2 bytes each | Output status |
| `25` | table number, and a record or range | Read a table: `30` zones, `31` areas, `38` own words |
| `0F` | from the panel | Live event. Acknowledge every one with `73`, or the panel stops |
| `02` | `09 area` / `05 area` | **Writes:** arm / disarm one area |
| `02` | `03 zone` / `04 zone` | **Writes:** bypass / restore a zone (2 bytes) |

### Zone status

| Byte | Meaning |
|---|---|
| `63` | Closed |
| `43` | Open |
| `42` | Open, in alarm |
| `62` | Closed, alarm still latched |
| `21` | Tamper |
| `67` | Bypassed |
| `23` | Not programmed |

Open/closed and alarm are separate: a zone can close while its alarm stays on
until someone resets it.

### Area status bits

| Bit | Meaning |
|---|---|
| 7 | Armed (already set during the exit delay) |
| 4 | Entry delay |
| 3 | Exit delay |
| 2 | Contains a bypassed zone |
| 1 | Contains an open zone |
| 0 | Alarm outstanding |

## Events

After login the panel first replays stored events, then sends `45`. Never treat
that replay as news.

By default the panel does **not** report zones opening and closing. That is a
setting per zone; see [MQTT.md](MQTT.md), section 5. Alarms are always reported.

Disarming during an alarm is a different event (`4D`) from a normal disarm
(`0C`). Handle both.
