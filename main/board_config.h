#pragma once

/* All pin numbers live in this header, behind the build-time board choice
 * (`idf.py menuconfig` -> ATS Connect -> Target board). Wiring diagrams and
 * how to add a board: docs/HARDWARE.md. */

#include "sdkconfig.h"

#if CONFIG_ATS_BOARD_C3_PROTOTYPE

#define ATS_BOARD_NAME "ESP32-C3"

#define ATS_PANEL_UART_NUM          UART_NUM_1
#define ATS_PANEL_UART_RX_PIN       4   /* <- transceiver R1OUT */
#define ATS_PANEL_UART_TX_PIN       10  /* -> transceiver T1IN  */
/* -> transceiver T2IN, reaching the panel's CTS input on DB9 pin 8. The
 * panel transmits nothing unless it sees this line asserted. */
#define ATS_PANEL_UART_CTS_DRIVE_PIN 1
/* The GPIO level that presents an ASSERTED CTS to the panel. This depends on
 * the inverting stages between this pin and the DB9, so it differs per
 * board: measure it, never copy it from another board. */
#define ATS_PANEL_UART_CTS_DRIVE_ASSERT_LEVEL 1
#define ATS_PANEL_UART_RTS_PIN      0   /* reserved, not wired */

#define ATS_BOOT_BUTTON_PIN         9   /* active-low; hold 10 s for factory reset */

#elif CONFIG_ATS_BOARD_S3_PRODUCTION

/* Waveshare ESP32-S3-ETH (onboard W5500 over SPI) plus an external
 * TTL<>RS232 stage. */
#define ATS_BOARD_NAME "ESP32-S3 Ethernet"

/* Set for any board with an Ethernet interface; code gates on this, never on
 * the CONFIG_ATS_BOARD_* symbol. */
#define ATS_BOARD_HAS_ETHERNET 1

/* W5500, fixed by the board (waveshare.com/wiki/ESP32-S3-ETH). */
#define ATS_ETH_SPI_HOST      SPI2_HOST
#define ATS_ETH_SPI_MISO_PIN  12
#define ATS_ETH_SPI_MOSI_PIN  11
#define ATS_ETH_SPI_SCLK_PIN  13
#define ATS_ETH_SPI_CS_PIN    14
#define ATS_ETH_SPI_RST_PIN   9
#define ATS_ETH_SPI_INT_PIN   10

/* Free header pins on this board. GPIO43/44 (UART0) are left alone as a
 * recovery console. Some RS232 modules label RX/TX from the far end's point
 * of view: wire by function, then confirm with a working session. */
#define ATS_PANEL_UART_NUM          UART_NUM_1
#define ATS_PANEL_UART_RX_PIN       16  /* <- transceiver ROUT */
#define ATS_PANEL_UART_TX_PIN       17  /* -> transceiver TIN  */
#define ATS_PANEL_UART_CTS_DRIVE_PIN 21 /* -> DB9 pin 8, see the C3 block */
#define ATS_PANEL_UART_CTS_DRIVE_ASSERT_LEVEL 0 /* measured: opposite of the C3 rig */
#define ATS_PANEL_UART_RTS_PIN      18  /* reserved, not wired */

#define ATS_BOOT_BUTTON_PIN         0   /* active-low; hold 10 s for factory reset */

#else
#error "No board selected -- run `idf.py menuconfig` -> ATS Connect -> Target board"
#endif

#define ATS_PANEL_UART_BAUD 4800
