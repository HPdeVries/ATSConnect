#include "mqtt_retained_cleanup.h"

#include <string.h>

void ats_cleanup_set_clear(ats_cleanup_set_t *set)
{
    memset(set, 0, sizeof(*set));
}

void ats_cleanup_set_mark_zone(ats_cleanup_set_t *set, uint16_t number)
{
    if (number == 0 || number > ATS_MODEL_MAX_ZONES) {
        return;
    }
    unsigned word = (unsigned)(number - 1) / 32;
    uint32_t bit = 1u << ((number - 1) % 32);
    set->zone_bits[word] |= bit;
}

void ats_cleanup_set_mark_area(ats_cleanup_set_t *set, uint8_t number)
{
    if (number == 0 || number > ATS_MODEL_MAX_AREAS) {
        return;
    }
    uint16_t bit = (uint16_t)(1u << (number - 1));
    set->area_bits |= bit;
}

void ats_cleanup_set_mark_output(ats_cleanup_set_t *set, uint8_t number)
{
    if (number == 0 || number > ATS_MODEL_MAX_OUTPUTS) {
        return;
    }
    uint32_t bit = 1u << (number - 1);
    set->output_bits |= bit;
}

bool ats_cleanup_diff(const ats_cleanup_set_t *old_set, const ats_cleanup_set_t *new_set,
                       unsigned current_zone_count, unsigned current_area_count,
                       ats_cleanup_stale_t *stale_out, const char **skip_reason_out)
{
    memset(stale_out, 0, sizeof(*stale_out));

    /* Outputs first, and unconditionally -- see this function's own header
     * comment on why they aren't subject to the zone/area guard below. */
    for (unsigned i = 0; i < ATS_MODEL_MAX_OUTPUTS; i++) {
        uint32_t bit = 1u << i;
        bool was_published = (old_set->output_bits & bit) != 0;
        bool still_present = (new_set->output_bits & bit) != 0;
        if (was_published && !still_present) {
            stale_out->output_numbers[stale_out->output_count++] = (uint8_t)(i + 1);
        }
    }

    /* The guard this whole module exists for -- see the header comment.
     * Checked against the model's OWN counts, not derived from new_set's
     * bit population, so a caller bug in building new_set can't defeat it. */
    if (current_zone_count == 0 || current_area_count == 0) {
        if (skip_reason_out) {
            *skip_reason_out =
                (current_zone_count == 0)
                    ? "zone_count is 0 -- indistinguishable from a too-fast reconnect's partial table read"
                    : "area_count is 0 -- same partial-read risk, even though zone_count is nonzero";
        }
        return false;
    }
    if (skip_reason_out) {
        *skip_reason_out = NULL;
    }

    for (unsigned i = 0; i < ATS_MODEL_MAX_ZONES; i++) {
        unsigned word = i / 32;
        uint32_t bit = 1u << (i % 32);
        bool was_published = (old_set->zone_bits[word] & bit) != 0;
        bool still_present = (new_set->zone_bits[word] & bit) != 0;
        if (was_published && !still_present) {
            stale_out->zone_numbers[stale_out->zone_count++] = (uint16_t)(i + 1);
        }
    }
    for (unsigned i = 0; i < ATS_MODEL_MAX_AREAS; i++) {
        uint16_t bit = (uint16_t)(1u << i);
        bool was_published = (old_set->area_bits & bit) != 0;
        bool still_present = (new_set->area_bits & bit) != 0;
        if (was_published && !still_present) {
            stale_out->area_numbers[stale_out->area_count++] = (uint8_t)(i + 1);
        }
    }
    return true;
}
