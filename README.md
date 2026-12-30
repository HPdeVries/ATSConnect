# ATS Connect

ESP32 firmware that connects an Aritech / Interlogix / UTC **ATS Classic**
alarm panel to MQTT and Home Assistant over the panel's RS232 computer port.
You do not need an ATS1806 IP module.

- Zones, areas, alarms, tampers, faults and events over MQTT, with Home
  Assistant discovery
- Notifications straight to a web address of your choice
- Optional arm, disarm, zone bypass and output control. Off by default
- Service mode: passes the serial port through over TCP for the installer's
  own software
- Local web interface. No cloud, no account, no automatic updates

> **Read this first.** This is a hobby project, not a certified alarm product.
> Do not rely on it as your only alarm signalling or your only way to disarm.
> Connecting it may affect your insurance, certification or maintenance
> contract. Work on a panel you own or are allowed to work on. There is no
> warranty; see [LICENSE](LICENSE).

## What it runs on

| Board | Network |
|---|---|
| ESP32-C3 with 4 MB flash | WiFi |
| Waveshare ESP32-S3-ETH, 16 MB flash | Ethernet and WiFi |

Both need an external 3.3 V RS232 transceiver (MAX3232 type).

Tried on real ATS2001, ATS3001 and ATS4001 panels, firmware 0407 and 0409. Up
to 128 zones and 16 areas. Other ATS Classic models may work. The newer
**Advisor Advanced** panels use a different protocol and will not work.

## ATS Connect or ATS Gateway?

[ATS Gateway](https://github.com/HPdeVries/ATSGateway) is a sister project for
the same panels.

| | ATS Connect | ATS Gateway |
|---|---|---|
| Connects to | RS232 computer port | RS485 keypad bus |
| Acts as | A computer | A keypad |
| Sees | Zones, areas, alarms, events | Areas, alarm, display text |
| Needs in the panel | The computer port and its password | A free keypad (RAS) address |

Want the keypad's display text, or to send keys? Use ATS Gateway.

## Getting started

1. [Wire the board to the panel](docs/HARDWARE.md).
2. [Build the firmware, flash it over USB and set it up](docs/BUILDING.md).
   This includes creating your own signing key.
3. [Add your word list](docs/ZONE_NAMES.md) if zones show up as "Zone 5"
   instead of their name.
4. [Use it with MQTT and Home Assistant](docs/MQTT.md).

Later: [updating through the web page](docs/FIRMWARE_UPDATES.md).

There are no ready-made downloads, on purpose: an image is signed with the
builder's key, and you should hold the key for the device on your alarm.

## For developers

- [How the panel protocol works](docs/PROTOCOL.md), including what never to send
- [Contributing](CONTRIBUTING.md): code layout, tests, debugging

## Security in short

- Keep the device on a trusted network. The web page is plain HTTP with one
  password.
- Anyone who can publish to your MQTT broker can reach the control topics once
  control is on. Use TLS, separate broker accounts and PINs.
- WiFi, MQTT and panel passwords are stored unencrypted in flash. Someone
  holding the board can read them. Run `idf.py erase-flash` before giving a
  board away.

## License

GPL-3.0, see [LICENSE](LICENSE). Not affiliated with or endorsed by Aritech,
Interlogix, UTC, Carrier or KGS. Product names belong to their owners and are
used only to say what this works with. The protocol was worked out for
interoperability; no vendor software or word lists are included.
