#pragma once

/* Broker address <-> esp-mqtt URI, split out as portable string logic so it
 * is host-testable (test/host/test_mqtt_uri.c) -- the same reason
 * web_state_classify.c and passthrough_logic.c exist. Nothing here touches
 * esp-mqtt, NVS or the network.
 *
 * The config stores the broker as three fields (host, port, TLS) rather than
 * one URI string, since 2026-09-13: a single "Broker URI" box made the user
 * responsible for a scheme and a colon-separated port, which is exactly the
 * kind of free-text field that fails silently at boot with nothing but
 * esp-mqtt's own "Client was not initialized" to go on. esp-mqtt still wants
 * a URI, so ats_mqtt_uri_build() reassembles one at connect time. */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* "mqtts://" + 63-char host + ":65535" + NUL, rounded up. */
#define ATS_MQTT_URI_MAX 80

#define ATS_MQTT_PORT_DEFAULT      1883
#define ATS_MQTT_PORT_DEFAULT_TLS  8883

/* Assembles "mqtt://<host>:<port>" (or "mqtts://" when `tls`). Returns false
 * and writes "" when `host` is empty or `port` is 0 -- the caller treats that
 * as "no broker configured", the same state an empty URI used to mean. A
 * host is emitted verbatim, so an IPv4 literal, a hostname and an mDNS
 * `foo.local` all work; IPv6 literals are NOT supported (they would need
 * bracketing, and nothing in this product has ever used one). */
bool ats_mqtt_uri_build(const char *host, uint16_t port, bool tls, char *out, size_t out_len);

/* Splits a broker address into its parts. Accepts what a user is likely to
 * paste as well as what this firmware used to store:
 *   "mqtt://h:1883"  "mqtts://h"  "h:1883"  "h"
 * An absent port becomes 1883, or 8883 when the scheme says TLS. An absent
 * scheme is treated as plaintext.
 *
 * `tls` is taken from the scheme ending in 's', so "wss://" also reads as
 * TLS -- but the websocket transport itself is NOT preserved, because the
 * host/port/TLS form cannot express a websocket path. That is a deliberate
 * accepted loss: esp-mqtt is built with websocket support, but no deployment
 * of this product has ever used it, and the config UI has never offered it.
 *
 * Returns false (and leaves the outputs untouched) only when no host can be
 * recovered at all. Every output pointer is optional. */
bool ats_mqtt_uri_parse(const char *in, char *host, size_t host_len, uint16_t *port, bool *tls);

#ifdef __cplusplus
}
#endif
