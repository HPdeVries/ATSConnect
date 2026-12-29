#include "mqtt_topics.h"

#include <stdio.h>

void ats_mqtt_format_device_id(const uint8_t mac[6], char *out, size_t out_cap)
{
    snprintf(out, out_cap, "atsc-%02x%02x%02x", mac[3], mac[4], mac[5]);
}

size_t ats_mqtt_topic_join(const char *base, const char *device_id, const char *suffix,
                            char *out, size_t out_cap)
{
    int n = snprintf(out, out_cap, "%s/%s/%s", base, device_id, suffix);
    if (n < 0) {
        if (out_cap > 0) {
            out[0] = '\0';
        }
        return 0;
    }
    size_t written = (size_t)n;
    return (written < out_cap) ? written : out_cap - 1;
}

size_t ats_mqtt_topic_zone(const char *base, const char *device_id, uint16_t zone,
                            const char *leaf, char *out, size_t out_cap)
{
    char suffix[32];
    snprintf(suffix, sizeof(suffix), "zone/%u/%s", (unsigned)zone, leaf);
    return ats_mqtt_topic_join(base, device_id, suffix, out, out_cap);
}

size_t ats_mqtt_topic_zone_bypass(const char *base, const char *device_id, uint16_t zone,
                                   const char *leaf, char *out, size_t out_cap)
{
    char inner[16];
    snprintf(inner, sizeof(inner), "bypass/%s", leaf);
    return ats_mqtt_topic_zone(base, device_id, zone, inner, out, out_cap);
}

size_t ats_mqtt_topic_output(const char *base, const char *device_id, uint8_t output,
                              const char *leaf, char *out, size_t out_cap)
{
    char suffix[32];
    snprintf(suffix, sizeof(suffix), "output/%u/%s", (unsigned)output, leaf);
    return ats_mqtt_topic_join(base, device_id, suffix, out, out_cap);
}

size_t ats_mqtt_topic_area(const char *base, const char *device_id, uint8_t area,
                            const char *leaf, char *out, size_t out_cap)
{
    char suffix[32];
    snprintf(suffix, sizeof(suffix), "area/%u/%s", (unsigned)area, leaf);
    return ats_mqtt_topic_join(base, device_id, suffix, out, out_cap);
}

size_t ats_mqtt_topic_fault(const char *base, const char *device_id, const char *family, uint8_t subject,
                             const char *leaf, char *out, size_t out_cap)
{
    char suffix[48];
    snprintf(suffix, sizeof(suffix), "fault/%s/%u/%s", family, (unsigned)subject, leaf);
    return ats_mqtt_topic_join(base, device_id, suffix, out, out_cap);
}

size_t ats_mqtt_topic_ha_config(const char *discovery_prefix, const char *component,
                                 const char *device_id, const char *object_id,
                                 char *out, size_t out_cap)
{
    int n = snprintf(out, out_cap, "%s/%s/%s/%s/config", discovery_prefix, component, device_id, object_id);
    if (n < 0) {
        if (out_cap > 0) {
            out[0] = '\0';
        }
        return 0;
    }
    size_t written = (size_t)n;
    return (written < out_cap) ? written : out_cap - 1;
}
