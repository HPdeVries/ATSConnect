#pragma once

/* CRC-16/MODBUS. Pure C, no ESP-IDF dependency so it can
 * be built and tested on the host (test/host/). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint16_t ats_crc16_modbus(const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
