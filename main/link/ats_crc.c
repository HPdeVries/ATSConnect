#include "ats_crc.h"

/* Verbatim from the design notes -- verified against ten real
 * captured frames spanning login, both ACK types, node type, version,
 * event, event ACK and batch completion. Keep as-is. */
uint16_t ats_crc16_modbus(const uint8_t *data, size_t len)
{
    uint16_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (uint8_t bit = 0; bit < 8; bit++) {
            crc = (crc & 1) ? ((crc >> 1) ^ 0xA001) : (crc >> 1);
        }
    }
    return crc;
}
