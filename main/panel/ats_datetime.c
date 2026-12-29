#include "ats_datetime.h"

void ats_datetime_decode(uint16_t date_raw, uint16_t time_raw, ats_datetime_t *out)
{
    out->flag   = (bool)((date_raw >> 15) & 0x01);
    out->year   = (uint16_t)(((date_raw >> 9) & 0x3F) + 1990);
    out->month  = (uint8_t)((date_raw >> 5) & 0x0F);
    out->day    = (uint8_t)(date_raw & 0x1F);
    out->hour   = (uint8_t)((time_raw >> 11) & 0x1F);
    out->minute = (uint8_t)((time_raw >> 5) & 0x3F);
    out->second = (uint8_t)((time_raw & 0x1F) * 2);
}

void ats_datetime_encode(const ats_datetime_t *in, uint16_t *date_raw, uint16_t *time_raw)
{
    uint16_t year_field = (uint16_t)((in->year - 1990) & 0x3F);
    *date_raw = (uint16_t)(((in->flag ? 1u : 0u) << 15) | (year_field << 9) |
                            ((in->month & 0x0F) << 5) | (in->day & 0x1F));

    uint8_t sec_field = (uint8_t)((in->second / 2) & 0x1F);
    *time_raw = (uint16_t)(((in->hour & 0x1F) << 11) | ((in->minute & 0x3F) << 5) | sec_field);
}

/* Days since 1970-03-01, civil calendar -> proleptic Gregorian day count.
 * Howard Hinnant's well-known correct formulation (chrono "days_from_civil"),
 * valid for any year including 0/negative -- not that this protocol's
 * 1990-2053 range needs that range, but the algorithm costs nothing extra
 * and is easier to get right in its general form than a special-cased one. */
static int64_t days_from_civil(int64_t y, unsigned m, unsigned d)
{
    y -= (m <= 2);
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);              /* 0..399 */
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; /* 0..365 */
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;   /* 0..146096 */
    return era * 146097 + (int64_t)doe - 719468;
}

int64_t ats_datetime_to_seconds(const ats_datetime_t *dt)
{
    int64_t days = days_from_civil(dt->year, dt->month, dt->day);
    return days * 86400 + dt->hour * 3600 + dt->minute * 60 + dt->second;
}
