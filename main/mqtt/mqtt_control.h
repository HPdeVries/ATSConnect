#pragma once

/* Parses the inbound MQTT command topics the design notes defines --
 * `<base>/<id>/area/<n>/set`, `<base>/<id>/zone/<n>/bypass/set`, and
 * `<base>/<id>/output/<n>/set` -- into a small typed
 * result. the design notes (control).
 *
 * Deliberately independent of panel/panel_control.h (and therefore of
 * CONFIG_ATS_ENABLE_CONTROL): parsing an MQTT topic string has nothing to
 * do with panel framing or the build-time control gate, and keeping this
 * module decoupled means it stays host-testable and buildable regardless
 * of that flag. main.c is the one place that turns a parsed message into
 * an actual ats_panel_session_control_*() call, and only does so when both
 * of the design's gates (build-time AND control_enabled) pass -- this
 * module never sees that decision at all, it purely translates bytes.
 *
 * Portable C, no ESP-IDF dependency, host-testable (test/host/test_mqtt_control.c).
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ATS_MQTT_CONTROL_NONE = 0,
    ATS_MQTT_CONTROL_AREA_SET,
    ATS_MQTT_CONTROL_ZONE_BYPASS,
    /* `<base>/<id>/output/<n>/set`, payload "ON"/"OFF".
     * Parsed the same shape as ZONE_BYPASS (`value` true=ON=SET,
     * false=OFF=RESET), but main.c never passes this kind to
     * control_auth.h's verify step -- output control is independent of the
     * PIN/control-user gate (app_config.h's control_output_enabled). */
    ATS_MQTT_CONTROL_OUTPUT_SET,
} ats_mqtt_control_kind_t;

/* Generous cap on the optional `:<code>` suffix -- real PINs are
 * <=8 digits (control_auth.h's ATS_CONTROL_PIN_MAX_LEN) and the literal
 * "None" is 4 chars; this module stays deliberately independent of
 * control_auth.h (its own header comment, below), so the bound here is a
 * generous constant rather than that header's own constant. Anything
 * longer is malformed and rejected outright, never truncated -- silently
 * shortening an over-length string into a coincidentally-valid short one
 * would be a real bug in a PIN parser. */
#define ATS_MQTT_CONTROL_CODE_MAX 16

typedef struct {
    ats_mqtt_control_kind_t kind;
    uint16_t                 number; /* area (AREA_SET), zone (ZONE_BYPASS) or output (OUTPUT_SET) number, parsed from the topic */
    bool                     value;  /* AREA_SET: true=arm ("armed_away"), false=disarm ("disarmed")
                                       * ZONE_BYPASS: true=bypass ("ON"), false=unbypass ("OFF")
                                       * OUTPUT_SET: true=SET ("ON"), false=RESET ("OFF") */
    bool                     has_code;                            /* true if the payload had a ':' at all */
    char                     code[ATS_MQTT_CONTROL_CODE_MAX + 1]; /* text after ':', NUL-terminated; "" if !has_code */
} ats_mqtt_control_msg_t;

/* Parses one MQTT message. `topic`/`payload` need not be NUL-terminated
 * (matches ats_mqtt_message_cb_t's own contract) -- lengths are used
 * throughout, never strlen(). Returns false (out untouched) if `topic`
 * doesn't match either known command shape, doesn't start with
 * "<mqtt_base>/<device_id>/", the payload's action part isn't one of the
 * exact documented values for that shape ("armed_away |
 * disarmed", "ON | OFF"), or the payload contains more than one ':' -- the
 * action vocabulary has no colon and a PIN is digits-only, so a
 * second colon is malformed input, not a code containing one. Callers must
 * log and drop an unrecognized message, never guess at intent for a
 * command that can arm or disarm an alarm.
 *
 * `:<code>` is parsed but NOT validated or acted on here -- whether a code
 * is required, and whether it's correct, is a policy decision this module
 * deliberately has no opinion on (see this header's own top comment); the
 * caller (main.c) passes `code`/`has_code` on to control_auth.h's
 * ats_control_auth_verify(). A bare payload with no ':' at all still
 * parses successfully (has_code=false) even when a PIN is configured --
 * REQUIRING one is control_auth's job, not this parser's. */
bool ats_mqtt_control_parse(const char *mqtt_base, const char *device_id,
                             const char *topic, size_t topic_len,
                             const char *payload, size_t payload_len,
                             ats_mqtt_control_msg_t *out);

#ifdef __cplusplus
}
#endif
