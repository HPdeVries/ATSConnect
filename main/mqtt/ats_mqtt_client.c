#include "ats_mqtt_client.h"

#include <string.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "mqtt_client.h" /* ESP-IDF's esp-mqtt, the "espressif/mqtt" managed component */

#include "mqtt_topics.h"
#include "mqtt_uri.h"

static const char *TAG = "ats_mqtt";

static esp_mqtt_client_handle_t s_client;
static char                     s_base_topic[64];
static char                     s_device_id[ATS_MQTT_DEVICE_ID_LEN];
static char                     s_availability_topic[96];
static volatile bool            s_connected;
/* Recorded purely so MQTT_EVENT_ERROR can explain itself: esp-mqtt does not
 * hand the error event back the config the client was started with. */
static bool                     s_tls;
static uint16_t                 s_port;
static ats_mqtt_connected_cb_t  s_connected_cb;
static void                    *s_connected_cb_ctx;
static ats_mqtt_message_cb_t    s_message_cb;
static void                    *s_message_cb_ctx;

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;
    esp_mqtt_event_handle_t event = event_data;

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        s_connected = true;
        ESP_LOGI(TAG, "connected");
        /* "online": retained, published on connect,
         * the LWT ("offline") is what fires if we vanish uncleanly. */
        esp_mqtt_client_publish(s_client, s_availability_topic, "online", 0, 1, 1);
        if (s_connected_cb) {
            s_connected_cb(s_connected_cb_ctx);
        }
        break;
    case MQTT_EVENT_DATA:
        if (s_message_cb) {
            /* Every message this product ever subscribes to (control
             * commands) is a few bytes -- reject
             * anything esp-mqtt had to fragment across multiple
             * MQTT_EVENT_DATA callbacks rather than trying to reassemble
             * it, which no current subscriber needs. */
            if (event->current_data_offset == 0 && event->data_len == event->total_data_len) {
                s_message_cb(s_message_cb_ctx, event->topic, (size_t)event->topic_len,
                             event->data, (size_t)event->data_len);
            } else {
                ESP_LOGW(TAG, "dropping fragmented MQTT message (%d/%d bytes) -- no subscriber expects one this large",
                         event->current_data_offset + event->data_len, event->total_data_len);
            }
        }
        break;
    case MQTT_EVENT_DISCONNECTED:
        s_connected = false;
        ESP_LOGW(TAG, "disconnected -- esp-mqtt will reconnect with its own backoff");
        break;
    case MQTT_EVENT_ERROR:
        /* "(type 1)" on its own is useless in the field -- it only says
         * "transport", which the surrounding esp-tls lines already said.
         * Every member below is documented in the managed component's own
         * mqtt_client.h (esp_mqtt_error_codes_t), read rather than guessed,
         * and which ones are meaningful depends on error_type -- the header
         * spells that out too. Same reasoning as that change's link counters: the
         * point is that the NEXT failure is readable off a shipped image
         * without anyone attaching a debugger. */
        if (event->error_handle == NULL) {
            ESP_LOGW(TAG, "MQTT error, no detail available");
        } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_TCP_TRANSPORT) {
            ESP_LOGW(TAG, "MQTT transport error: %s (tls_stack=-0x%04x cert_flags=0x%08x sock_errno=%d)",
                     esp_err_to_name(event->error_handle->esp_tls_last_esp_err),
                     -event->error_handle->esp_tls_stack_err,
                     (unsigned)event->error_handle->esp_tls_cert_verify_flags,
                     event->error_handle->esp_transport_sock_errno);
            /* The one mistake this feature makes easy, called out by name:
             * ticking TLS while leaving the plaintext port. The broker's
             * plaintext listener resets a TLS ClientHello, which surfaces as
             * ECONNRESET (104) with no TLS error at all -- indistinguishable
             * from a broker that is simply down, unless something says so. */
            if (s_tls && s_port == ATS_MQTT_PORT_DEFAULT) {
                ESP_LOGW(TAG, "  TLS is on but the port is still %d (the plaintext default) -- "
                              "a TLS broker is usually on %d",
                         ATS_MQTT_PORT_DEFAULT, ATS_MQTT_PORT_DEFAULT_TLS);
            }
            if (event->error_handle->esp_tls_cert_verify_flags != 0) {
                ESP_LOGW(TAG, "  the broker's certificate was rejected -- ATS Connect verifies against "
                              "public CAs only, so a self-signed or private-CA broker cannot connect");
            }
        } else if (event->error_handle->error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED) {
            /* The broker answered and said no -- a completely different
             * problem from the transport failing, and worth never conflating:
             * code 4 is bad credentials, 5 is not authorised. */
            ESP_LOGW(TAG, "MQTT broker refused the connection (return code %d)",
                     (int)event->error_handle->connect_return_code);
        } else {
            ESP_LOGW(TAG, "MQTT error (type %d)", (int)event->error_handle->error_type);
        }
        break;
    default:
        break;
    }
}

void ats_mqtt_client_set_connected_cb(ats_mqtt_connected_cb_t cb, void *ctx)
{
    s_connected_cb = cb;
    s_connected_cb_ctx = ctx;
}

void ats_mqtt_client_set_message_cb(ats_mqtt_message_cb_t cb, void *ctx)
{
    s_message_cb = cb;
    s_message_cb_ctx = ctx;
}

bool ats_mqtt_is_connected(void)
{
    return s_connected;
}

void ats_mqtt_subscribe(const char *topic)
{
    if (!s_connected) {
        ESP_LOGW(TAG, "subscribe(%s) while disconnected -- ignored, caller should resubscribe on (re)connect", topic);
        return;
    }
    esp_mqtt_client_subscribe(s_client, topic, 1);
}

void ats_mqtt_client_start(const ats_mqtt_client_config_t *cfg)
{
    s_tls = cfg->tls;
    s_port = cfg->port;
    strncpy(s_base_topic, cfg->base_topic, sizeof(s_base_topic) - 1);
    strncpy(s_device_id, cfg->device_id, sizeof(s_device_id) - 1);
    ats_mqtt_topic_join(s_base_topic, s_device_id, "availability", s_availability_topic,
                         sizeof(s_availability_topic));

    esp_mqtt_client_config_t mqtt_cfg;
    memset(&mqtt_cfg, 0, sizeof(mqtt_cfg));
    mqtt_cfg.broker.address.uri = cfg->uri;
    if (cfg->tls) {
        /* Without this, an mqtts:// URI connects and then fails the
         * handshake with no CA to verify against -- which is precisely what
         * this firmware did before 2026-09-13: CONFIG_MQTT_TRANSPORT_SSL was
         * on (so the transport existed and the URI was accepted) while
         * nothing here ever configured verification. The same bundle already
         * backs notify's webhooks and both OTA paths, including
         * CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY, which that change
         * had to turn on for a cross-signed root.
         *
         * There is deliberately NO "skip verification" option: a broker
         * holding arm/disarm authority is exactly the connection not to
         * offer that for. A private CA therefore needs its root in the
         * bundle at build time. */
        mqtt_cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
    }
    mqtt_cfg.credentials.client_id = s_device_id;
    if (cfg->username && cfg->username[0] != '\0') {
        mqtt_cfg.credentials.username = cfg->username;
    }
    if (cfg->password && cfg->password[0] != '\0') {
        mqtt_cfg.credentials.authentication.password = cfg->password;
    }
    /* LWT: "offline", retained, QoS 1. */
    mqtt_cfg.session.last_will.topic = s_availability_topic;
    mqtt_cfg.session.last_will.msg = "offline";
    mqtt_cfg.session.last_will.msg_len = 0; /* 0 = use strlen(msg) */
    mqtt_cfg.session.last_will.qos = 1;
    mqtt_cfg.session.last_will.retain = true;
    /* a hard cap so a slow broker, a full-state burst
     * or an event storm can't grow esp-mqtt's outbox without bound on a
     * device with no PSRAM. `outbox`, not `session.outbox` -- checked
     * against this checkout's managed_components/espressif__mqtt/include/
     * mqtt_client.h (the project's own "read the header, don't guess" rule):
     * outbox_config_t is a top-level field of esp_mqtt_client_config_t, not
     * nested under session_t. */
    mqtt_cfg.outbox.limit = 8192;

    s_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(s_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_client);

    ESP_LOGI(TAG, "starting, broker=%s (TLS %s) client_id=%s", cfg->uri,
             cfg->tls ? "on" : "off", s_device_id);
}

void ats_mqtt_publish_raw(const char *topic, const char *payload, bool retain, int qos)
{
    if (!s_connected) {
        return; /* queue nothing while disconnected */
    }
    esp_mqtt_client_publish(s_client, topic, payload, 0, qos, retain ? 1 : 0);
}

void ats_mqtt_publish(const char *suffix, const char *payload, bool retain, int qos)
{
    char topic[128];
    ats_mqtt_topic_join(s_base_topic, s_device_id, suffix, topic, sizeof(topic));
    ats_mqtt_publish_raw(topic, payload, retain, qos);
}
