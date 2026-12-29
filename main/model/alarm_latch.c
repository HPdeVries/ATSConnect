#include "alarm_latch.h"

#include <string.h>

#define ATS_ALARM_LATCH_HEADER_LEN 3 /* version:u8 + count:u16 LE */

void ats_alarm_latch_clear(ats_alarm_latch_t *l)
{
    memset(l, 0, sizeof(*l));
}

bool ats_alarm_latch_contains(const ats_alarm_latch_t *l, uint16_t zone)
{
    for (unsigned i = 0; i < l->count; i++) {
        if (l->numbers[i] == zone) {
            return true;
        }
    }
    return false;
}

bool ats_alarm_latch_put(ats_alarm_latch_t *l, uint16_t zone, bool latched)
{
    if (zone == 0) {
        return false; /* not a representable panel zone number */
    }

    /* numbers[] is kept sorted ascending -- not because ordering is
     * semantically required anywhere, but so from_model()'s output and any
     * future iteration (e.g. the seed loop in panel_session.c) are
     * predictable and so ats_alarm_latch_equal() can be a plain memcmp. */
    unsigned i = 0;
    while (i < l->count && l->numbers[i] < zone) {
        i++;
    }
    bool present = (i < l->count && l->numbers[i] == zone);

    if (latched) {
        if (present) {
            return false; /* already set -- no change */
        }
        if (l->count >= ATS_ALARM_LATCH_MAX) {
            return false; /* full -- see header: cannot happen from _from_model() */
        }
        memmove(&l->numbers[i + 1], &l->numbers[i], (size_t)(l->count - i) * sizeof(l->numbers[0]));
        l->numbers[i] = zone;
        l->count++;
        return true;
    }

    if (!present) {
        return false; /* wasn't set -- no change */
    }
    memmove(&l->numbers[i], &l->numbers[i + 1], (size_t)(l->count - i - 1) * sizeof(l->numbers[0]));
    l->count--;
    return true;
}

bool ats_alarm_latch_equal(const ats_alarm_latch_t *a, const ats_alarm_latch_t *b)
{
    if (a->count != b->count) {
        return false;
    }
    return memcmp(a->numbers, b->numbers, (size_t)a->count * sizeof(a->numbers[0])) == 0;
}

void ats_alarm_latch_from_model(ats_alarm_latch_t *out, const ats_panel_model_t *m)
{
    ats_alarm_latch_clear(out);
    for (unsigned i = 0; i < m->zone_count; i++) {
        if (m->zones[i].alarm) {
            /* zones[] is in discovery/table-read order, not necessarily
             * ascending by number -- put() is what keeps numbers[] sorted
             * regardless of input order. */
            ats_alarm_latch_put(out, m->zones[i].number, true);
        }
    }
}

size_t ats_alarm_latch_serialize(const ats_alarm_latch_t *l, uint8_t *out, size_t cap)
{
    size_t needed = ATS_ALARM_LATCH_HEADER_LEN + (size_t)l->count * 2;
    if (cap < needed) {
        return 0;
    }
    out[0] = ATS_ALARM_LATCH_VERSION;
    out[1] = (uint8_t)(l->count & 0xFF);
    out[2] = (uint8_t)(l->count >> 8);
    for (unsigned i = 0; i < l->count; i++) {
        size_t o = ATS_ALARM_LATCH_HEADER_LEN + (size_t)i * 2;
        out[o]     = (uint8_t)(l->numbers[i] & 0xFF);
        out[o + 1] = (uint8_t)(l->numbers[i] >> 8);
    }
    return needed;
}

bool ats_alarm_latch_deserialize(ats_alarm_latch_t *out, const uint8_t *in, size_t len)
{
    ats_alarm_latch_clear(out);
    if (len < ATS_ALARM_LATCH_HEADER_LEN || in[0] != ATS_ALARM_LATCH_VERSION) {
        return false;
    }
    uint16_t count = (uint16_t)(in[1] | ((uint16_t)in[2] << 8));
    if (count > ATS_ALARM_LATCH_MAX) {
        return false; /* corrupt/foreign -- cannot trust it, treat as empty */
    }
    size_t needed = ATS_ALARM_LATCH_HEADER_LEN + (size_t)count * 2;
    if (len < needed) {
        return false; /* truncated */
    }
    out->count = count;
    for (unsigned i = 0; i < count; i++) {
        size_t o = ATS_ALARM_LATCH_HEADER_LEN + (size_t)i * 2;
        out->numbers[i] = (uint16_t)(in[o] | ((uint16_t)in[o + 1] << 8));
    }
    return true;
}
