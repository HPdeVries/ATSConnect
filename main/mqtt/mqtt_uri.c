#include "mqtt_uri.h"

#include <stdio.h>
#include <string.h>

bool ats_mqtt_uri_build(const char *host, uint16_t port, bool tls, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    if (host == NULL || host[0] == '\0' || port == 0) {
        return false;
    }
    int n = snprintf(out, out_len, "%s://%s:%u", tls ? "mqtts" : "mqtt", host, (unsigned)port);
    if (n < 0 || (size_t)n >= out_len) {
        /* Truncated -- hand back "" rather than a half URI that would send
         * esp-mqtt at the wrong host. ATS_MQTT_URI_MAX is sized so this
         * cannot happen for a host that fits ATS_CFG_STR_MAX. */
        out[0] = '\0';
        return false;
    }
    return true;
}

bool ats_mqtt_uri_parse(const char *in, char *host, size_t host_len, uint16_t *port, bool *tls)
{
    if (in == NULL) {
        return false;
    }
    while (*in == ' ' || *in == '\t') {
        in++;
    }
    /* Trim the tail BEFORE anything else looks at it. Doing it later cost a
     * host-test failure: trailing spaces made the port scan see a non-digit,
     * so "mqtt://h:1883  " fell back to "no port" and the whole "h:1883"
     * became the host. */
    size_t len = strlen(in);
    while (len > 0 && (in[len - 1] == ' ' || in[len - 1] == '\t')) {
        len--;
    }
    if (len == 0) {
        return false;
    }

    bool found_tls = false;
    const char *sep = NULL;
    for (size_t i = 0; i + 3 <= len; i++) {
        if (in[i] == ':' && in[i + 1] == '/' && in[i + 2] == '/') {
            sep = in + i;
            break;
        }
    }
    if (sep != NULL) {
        /* Compare the scheme, don't sniff its last letter. "ws" ends in 's'
         * and is plaintext -- a host test caught exactly that, where the
         * original `sep[-1] == 's'` shortcut read ws:// as TLS. Only these
         * four schemes exist in esp-mqtt; anything else is treated as
         * plaintext and stripped, which is the safe direction (a wrong
         * scheme fails to connect loudly, rather than the host being
         * mangled silently). */
        size_t scheme_len = (size_t)(sep - in);
        found_tls = (scheme_len == 5 && strncmp(in, "mqtts", 5) == 0) ||
                    (scheme_len == 3 && strncmp(in, "wss", 3) == 0);
        len -= scheme_len + 3;
        in = sep + 3;
    }
    if (len == 0) {
        return false;
    }

    /* Port is whatever follows the LAST colon, and only when it is entirely
     * digits -- so a stray colon in a hostname leaves the whole thing as the
     * host rather than silently truncating it. */
    const char *colon = NULL;
    for (size_t i = len; i > 0; i--) {
        if (in[i - 1] == ':') {
            colon = in + (i - 1);
            break;
        }
    }
    unsigned long parsed_port = 0;
    bool have_port = false;
    if (colon != NULL) {
        size_t digits = len - (size_t)(colon - in) - 1;
        unsigned long v = 0;
        size_t i = 0;
        for (; i < digits; i++) {
            char c = colon[1 + i];
            if (c < '0' || c > '9') {
                break;
            }
            v = v * 10 + (unsigned long)(c - '0');
            if (v > 65535) {
                break;
            }
        }
        if (digits > 0 && i == digits && v > 0 && v <= 65535) {
            parsed_port = v;
            have_port = true;
        }
    }

    size_t host_span = have_port ? (size_t)(colon - in) : len;
    if (host_span == 0) {
        return false;
    }

    if (host != NULL && host_len > 0) {
        size_t n = host_span < host_len - 1 ? host_span : host_len - 1;
        memcpy(host, in, n);
        host[n] = '\0';
    }
    if (port != NULL) {
        *port = have_port ? (uint16_t)parsed_port
                          : (found_tls ? ATS_MQTT_PORT_DEFAULT_TLS : ATS_MQTT_PORT_DEFAULT);
    }
    if (tls != NULL) {
        *tls = found_tls;
    }
    return true;
}
