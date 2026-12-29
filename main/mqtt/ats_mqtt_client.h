#pragma once

/* esp-mqtt wrapper -- connection lifecycle, LWT, and the one publish
 * primitive every other mqtt/ module funnels through.
 *
 *Named `ats_mqtt_client` rather than `mqtt_client` deliberately: ESP-IDF's
 * own MQTT component public header is literally `mqtt_client.h`, and this
 * file lives on the same include path -- same reason link/ has
 * `ats_frame.h`/`ats_crc.h`/`ats_uart.h` instead of bare names.
 *
 * ESP-IDF only (esp-mqtt has no host stub) -- takes pre-built topic/
 * payload strings from the host-testable modules (mqtt_topics.c,
 * mqtt_publish.c, mqtt_discovery.c), so only the actual network I/O lives
 * here.
 */

#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *uri;        /* built by ats_mqtt_uri_build(), e.g. "mqtt://host:1883" */
    bool        tls;        /* attach the cert bundle -- must match the uri's scheme */
    uint16_t    port;        /* same port as the uri; kept for error reporting only */
    const char *username;   /* may be "" */
    const char *password;   /* may be "" */
    const char *base_topic; /* config's mqtt_base, e.g. "atsc" */
    const char *device_id;  /* e.g. "atsc-a4c1f8" -- also used as the MQTT client ID */
} ats_mqtt_client_config_t;

typedef void (*ats_mqtt_connected_cb_t)(void *ctx);

/* Fired for every message on a subscribed topic. `topic`/`payload` are NOT
 * NUL-terminated (esp-mqtt hands over raw buffers, possibly a fragment of a
 * larger message) -- callers must use the given lengths, never strlen().
 * the design notes (control): the only subscriber today is main.c's
 * control-command dispatch, gated on CONFIG_ATS_ENABLE_CONTROL &&
 * control_enabled -- ats_mqtt_subscribe() is simply
 * never called at all when either gate is off. */
typedef void (*ats_mqtt_message_cb_t)(void *ctx, const char *topic, size_t topic_len,
                                       const char *payload, size_t payload_len);

/* Starts the client (does not block). LWT is wired up per the design notes
 *  before connecting: "<base>/<device_id>/availability" = "offline",
 * retained, QoS 1. "online" is published (also retained) once actually
 * connected, from the same place the connected-callback fires. */
void ats_mqtt_client_start(const ats_mqtt_client_config_t *cfg);

bool ats_mqtt_is_connected(void);

/* Fired every time the client (re)connects -- including after a broker
 * drop and esp-mqtt's own automatic reconnect, not just the first time.
 * Callers (mqtt_discovery, the model-state republish) should treat every
 * call as "publish everything retained again", which is cheap (a handful
 * of small retained messages) and is what makes a broker restart
 * self-heal without a device reboot. Call before ats_mqtt_client_start(). */
void ats_mqtt_client_set_connected_cb(ats_mqtt_connected_cb_t cb, void *ctx);

/* Fired from esp-mqtt's own event task for every message on any subscribed
 * topic -- NOT the panel task, NOT the caller's own task. A callback that
 * needs to act on the panel session (e.g. control command dispatch) must
 * hand the message off through its own thread-safe queue rather than
 * touching panel state directly here; see panel_session.h's own note on
 * ats_panel_session_control_arm() and friends. Call before
 * ats_mqtt_client_start(). */
void ats_mqtt_client_set_message_cb(ats_mqtt_message_cb_t cb, void *ctx);

/* Subscribes to `topic` (may contain MQTT wildcards, `+`/`#`) at QoS 1.
 * A no-op (logs a warning) if not currently connected -- callers should
 * (re)subscribe from the connected callback, same as the
 * republish-everything-on-reconnect pattern the rest of this module
 * follows, so a broker restart or reconnect doesn't lose the
 * subscription. Does nothing useful without a message callback registered
 * first (nothing will ever be delivered) -- the caller's own bug to
 * avoid, not something worth a runtime check here. */
void ats_mqtt_subscribe(const char *topic);

/* Publishes `payload` (NUL-terminated) to "<base_topic>/<device_id>/<suffix>".
 * `qos` is the caller's to decide -- this module has no
 * opinion of its own on retained state vs. a one-shot message, same
 * "caller says what it is" discipline mqtt_discovery.c's own
 * control_enabled plumbing follows. mqtt_publisher.h's
 * ATS_MQTT_QOS_INTENT/ATS_MQTT_QOS_MESSAGE are what every real caller
 * passes. Silently drops the publish if not currently connected: esp-mqtt
 * has no outbound queue by default, matching the design's "queue
 * nothing while disconnected except the retained state, which is
 * republished on reconnect" -- the republish-on-reconnect is the connected
 * callback's job, not a store-and-forward queue here. */
void ats_mqtt_publish(const char *suffix, const char *payload, bool retain, int qos);

/* Same as ats_mqtt_publish(), but to an already-fully-qualified topic that
 * doesn't share this product's own "<base_topic>/<device_id>/..." shape --
 * HA discovery's "<discovery_prefix>/<component>/<device_id>/<object_id>/config"
 * (mqtt_topics.h's ats_mqtt_topic_ha_config()) is the one caller. */
void ats_mqtt_publish_raw(const char *topic, const char *payload, bool retain, int qos);

#ifdef __cplusplus
}
#endif
