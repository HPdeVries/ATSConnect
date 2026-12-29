# Hardware and wiring

Pin numbers live in `main/board_config.h`. If this page and that file ever
disagree, the file is right.

**Work safely.** The panel enclosure contains mains voltage; if you are not
qualified to work in it, have your installer do this. Opening it causes a
tamper alarm, so put the system in service first.

## You need

- One of the boards below
- A 3.3 V RS232 transceiver with at least **two transmit channels** (MAX3232
  type). Never connect the panel to a GPIO directly: RS232 levels destroy it.
- A cable to the panel's DB9 computer port (ATS1801 interface)

## Panel side: four wires

| DB9 pin | Panel signal | Connect to |
|---|---|---|
| 5 | GND | Transceiver GND |
| 2 | Panel transmits | Transceiver RS232 **input** |
| 3 | Panel receives | Transceiver RS232 **output 1** |
| 8 | Panel CTS input | Transceiver RS232 **output 2** |

CTS is the wire people miss. The panel sends nothing at all until it sees CTS
asserted. The firmware drives it from a normal GPIO and holds it there. Do not
use UART hardware flow control.

## Board side

| Function | ESP32-C3 | Waveshare ESP32-S3-ETH | Transceiver, TTL side |
|---|---|---|---|
| Receive from panel | GPIO4 | GPIO16 | receiver output (`R1OUT`) |
| Send to panel | GPIO10 | GPIO17 | driver input 1 (`T1IN`) |
| CTS drive | GPIO1, **high** = asserted | GPIO21, **low** = asserted | driver input 2 (`T2IN`) |
| Reset button | GPIO9 (BOOT) | GPIO0 (BOOT) | not connected |

On the S3, the Ethernet chip uses GPIO9-14 on the board itself.

### Check these two on your own transceiver

**CTS polarity.** It depends on the module. The two rigs above needed opposite
levels. The panel's interface shows CTS with an LED: if it stays off with the
device running, flip `ATS_PANEL_UART_CTS_DRIVE_ASSERT_LEVEL` for your board in
`main/board_config.h` and rebuild.

**RX and TX labels.** Some modules label them from the panel's point of view.
If nothing comes in and CTS is right, swap the two TTL wires.

## One client at a time

- Never connect two RS232 devices to the same port. Two drivers fighting made
  a real panel stop accepting connections until it was power cycled.
- The panel serves one computer client. Disconnect other software and IP
  modules before testing.

## Adding a board

1. Add an option to `main/Kconfig.projbuild`, with `depends on IDF_TARGET_...`.
2. Add a matching block to `main/board_config.h`.
3. Check the flash size with `esptool flash-id`. If it differs from 4 MB (C3)
   or 16 MB (S3), adjust the partition table and the flash size in
   `sdkconfig.defaults*`. Do this before the first flash: updates cannot
   change the partition table.
