#pragma once

/* The panel's packed DATE+TIME pair. One decoder
 * serves three call sites: the live event stream's payload header 
 * (used by panel_events.c), the `CMD 0x18` clock register (a later
 * step's panel_clock.c), and the stored event-log buffers if ever
 * read. All three are the identical 4-byte bit layout.
 *
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t year;   /* full year, epoch 1990 + 6-bit field */
    uint8_t  month;  /* 1-12 */
    uint8_t  day;    /* 1-31 */
    uint8_t  hour;   /* 0-23 */
    uint8_t  minute; /* 0-59 */
    uint8_t  second; /* 0-58, even values only -- 2-second resolution on the wire */
    bool     flag;   /* DATE bit 15, meaning unknown */
} ats_datetime_t;

/* `date_raw`/`time_raw` are the little-endian 16-bit fields exactly as they
 * appear on the wire (already byte-order-assembled by the caller). */
void ats_datetime_decode(uint16_t date_raw, uint16_t time_raw, ats_datetime_t *out);

/* Exact mathematical inverse of ats_datetime_decode() -- same bit positions,
 * same 1990 epoch, same 2-second TIME resolution (`second` is truncated via
 * integer division, never rounded: rounding 59s up
 * would carry into the next minute). Used by panel_clock.c to build the
 * `CMD 0x18` write payload. `in->flag` is written as
 * bit 15 verbatim -- panel_clock.c is responsible for setting it true
 * before calling this, per the design's "a client should therefore write 1,
 * not 0: there is no evidence for clearing a field nobody has explained." */
void ats_datetime_encode(const ats_datetime_t *in, uint16_t *date_raw, uint16_t *time_raw);

/* A monotonically-comparable value (proleptic Gregorian day count * 86400 +
 * time-of-day) for comparing two decoded timestamps FROM THE SAME CLOCK --
 * not a real Unix epoch and not meant to leave this process (the panel
 * tracks no timezone and its DATE bit-15 flag's meaning is unknown). This
 * is exactly what the backlog rule needs ("event
 * timestamp < t0 - 60s") and nothing more. */
int64_t ats_datetime_to_seconds(const ats_datetime_t *dt);

#ifdef __cplusplus
}
#endif
