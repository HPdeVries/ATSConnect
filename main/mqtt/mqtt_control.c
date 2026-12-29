#include "mqtt_control.h"

#include <stdio.h>
#include <string.h>

static bool consume_literal(const char **p, size_t *remain, const char *lit)
{
    size_t lit_len = strlen(lit);
    if (*remain < lit_len || memcmp(*p, lit, lit_len) != 0) {
        return false;
    }
    *p += lit_len;
    *remain -= lit_len;
    return true;
}

static bool payload_eq(const char *payload, size_t payload_len, const char *lit)
{
    size_t lit_len = strlen(lit);
    return payload_len == lit_len && memcmp(payload, lit, lit_len) == 0;
}

/* Splits `payload` at the first ':' into an action part and an optional
 * code part. No ':' at all -- the whole payload is the action,
 * has_code=false, matching every pre-PIN publisher unchanged. A second ':'
 * or a code part longer than the buffer is malformed, not a code
 * containing one -- returns false. */
static bool split_action_code(const char *payload, size_t payload_len,
                               const char **action, size_t *action_len,
                               bool *has_code, char *code_out, size_t code_out_cap)
{
    const char *colon = memchr(payload, ':', payload_len);
    if (!colon) {
        *action = payload;
        *action_len = payload_len;
        *has_code = false;
        code_out[0] = '\0';
        return true;
    }

    *action = payload;
    *action_len = (size_t)(colon - payload);

    const char *rest = colon + 1;
    size_t rest_len = payload_len - *action_len - 1;
    if (memchr(rest, ':', rest_len) != NULL) {
        return false; /* a second ':' -- malformed, not a code containing one */
    }
    if (rest_len >= code_out_cap) {
        return false; /* over-length -- reject outright, never truncate a security-relevant string */
    }
    memcpy(code_out, rest, rest_len);
    code_out[rest_len] = '\0';
    *has_code = true;
    return true;
}

/* Parses a run of decimal digits at the front of *p, requiring at least
 * one and rejecting anything that overflows uint16_t (no panel number
 * comes anywhere close to 65535, so this is a malformed-topic signal, not
 * a real limit worth being lenient about). */
static bool parse_uint16(const char **p, size_t *remain, uint16_t *out)
{
    size_t i = 0;
    unsigned long value = 0;
    while (i < *remain && (*p)[i] >= '0' && (*p)[i] <= '9') {
        value = value * 10 + (unsigned long)((*p)[i] - '0');
        if (value > 0xFFFFUL) {
            return false;
        }
        i++;
    }
    if (i == 0) {
        return false;
    }
    *out = (uint16_t)value;
    *p += i;
    *remain -= i;
    return true;
}

bool ats_mqtt_control_parse(const char *mqtt_base, const char *device_id,
                             const char *topic, size_t topic_len,
                             const char *payload, size_t payload_len,
                             ats_mqtt_control_msg_t *out)
{
    char prefix[96];
    int n = snprintf(prefix, sizeof(prefix), "%s/%s/", mqtt_base, device_id);
    if (n <= 0 || (size_t)n >= sizeof(prefix)) {
        return false;
    }
    size_t prefix_len = (size_t)n;
    if (topic_len < prefix_len || memcmp(topic, prefix, prefix_len) != 0) {
        return false;
    }

    const char *p = topic + prefix_len;
    size_t remain = topic_len - prefix_len;

    const char *action;
    size_t action_len;
    bool has_code;
    char code[ATS_MQTT_CONTROL_CODE_MAX + 1];
    if (!split_action_code(payload, payload_len, &action, &action_len, &has_code, code, sizeof(code))) {
        return false;
    }

    if (consume_literal(&p, &remain, "area/")) {
        uint16_t area;
        if (!parse_uint16(&p, &remain, &area)) {
            return false;
        }
        if (!consume_literal(&p, &remain, "/set") || remain != 0) {
            return false;
        }
        bool value;
        if (payload_eq(action, action_len, "armed_away")) {
            value = true;
        } else if (payload_eq(action, action_len, "disarmed")) {
            value = false;
        } else {
            return false;
        }
        out->kind = ATS_MQTT_CONTROL_AREA_SET;
        out->number = area;
        out->value = value;
        out->has_code = has_code;
        strlcpy(out->code, code, sizeof(out->code));
        return true;
    }

    if (consume_literal(&p, &remain, "zone/")) {
        uint16_t zone;
        if (!parse_uint16(&p, &remain, &zone)) {
            return false;
        }
        if (!consume_literal(&p, &remain, "/bypass/set") || remain != 0) {
            return false;
        }
        bool value;
        if (payload_eq(action, action_len, "ON")) {
            value = true;
        } else if (payload_eq(action, action_len, "OFF")) {
            value = false;
        } else {
            return false;
        }
        out->kind = ATS_MQTT_CONTROL_ZONE_BYPASS;
        out->number = zone;
        out->value = value;
        out->has_code = has_code;
        strlcpy(out->code, code, sizeof(out->code));
        return true;
    }

    if (consume_literal(&p, &remain, "output/")) {
        uint16_t output;
        if (!parse_uint16(&p, &remain, &output)) {
            return false;
        }
        if (!consume_literal(&p, &remain, "/set") || remain != 0) {
            return false;
        }
        bool value;
        if (payload_eq(action, action_len, "ON")) {
            value = true;
        } else if (payload_eq(action, action_len, "OFF")) {
            value = false;
        } else {
            return false;
        }
        out->kind = ATS_MQTT_CONTROL_OUTPUT_SET;
        out->number = output;
        out->value = value;
        out->has_code = has_code;
        strlcpy(out->code, code, sizeof(out->code));
        return true;
    }

    return false;
}
