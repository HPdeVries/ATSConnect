/* Host tests for main/mqtt/mqtt_uri.c -- the Broker Host / Broker Port split
 * (2026-09-13). The migration half matters most: every already-deployed unit
 * has a free-text mqtt_uri in NVS, and parse() is the only thing standing
 * between that and a device that silently comes up with no broker. */
#include "mqtt_uri.h"

#include <string.h>

#include "test_util.h"

static void expect_parse(const char *in, const char *want_host, uint16_t want_port, bool want_tls)
{
    char host[64] = "SENTINEL";
    uint16_t port = 0;
    bool tls = false;
    bool ok = ats_mqtt_uri_parse(in, host, sizeof(host), &port, &tls);
    EXPECT(ok);
    EXPECT(strcmp(host, want_host) == 0);
    EXPECT(port == want_port);
    EXPECT(tls == want_tls);
    if (!ok || strcmp(host, want_host) != 0 || port != want_port || tls != want_tls) {
        fprintf(stderr, "   in=\"%s\" -> ok=%d host=\"%s\" port=%u tls=%d\n", in, (int)ok, host,
                (unsigned)port, (int)tls);
    }
}

int main(void)
{
    char uri[ATS_MQTT_URI_MAX];

    /* --- build --- */
    EXPECT(ats_mqtt_uri_build("192.168.1.5", 1883, false, uri, sizeof(uri)) &&
          strcmp(uri, "mqtt://192.168.1.5:1883") == 0);
    EXPECT(ats_mqtt_uri_build("broker.example.com", 8883, true, uri, sizeof(uri)) &&
          strcmp(uri, "mqtts://broker.example.com:8883") == 0);
    EXPECT(ats_mqtt_uri_build("homeassistant.local", 1883, false, uri, sizeof(uri)) &&
          strcmp(uri, "mqtt://homeassistant.local:1883") == 0);

    /* Empty host or zero port is "no broker configured", not an error to
     * report -- and must never leave a half-built URI behind. */
    EXPECT(!ats_mqtt_uri_build("", 1883, false, uri, sizeof(uri)) && uri[0] == '\0');
    EXPECT(!ats_mqtt_uri_build("h", 0, false, uri, sizeof(uri)) && uri[0] == '\0');
    EXPECT(!ats_mqtt_uri_build(NULL, 1883, false, uri, sizeof(uri)) && uri[0] == '\0');

    char tiny[8];
    EXPECT(!ats_mqtt_uri_build("broker.example.com", 1883, false, tiny, sizeof(tiny)) && tiny[0] == '\0');

    /* --- parse: the legacy mqtt_uri values a deployed unit could hold --- */
    expect_parse("mqtt://192.168.1.5:1883", "192.168.1.5", 1883, false);
    expect_parse("mqtts://broker.example.com:8883", "broker.example.com", 8883, true);
    expect_parse("mqtt://homeassistant.local", "homeassistant.local", 1883, false);
    expect_parse("mqtts://secure.example.com", "secure.example.com", 8883, true);

    /* --- parse: what a user might paste into a plain Host box --- */
    expect_parse("192.168.1.5", "192.168.1.5", 1883, false);
    expect_parse("192.168.1.5:1884", "192.168.1.5", 1884, false);
    expect_parse("  mqtt://192.168.1.5:1883  ", "192.168.1.5", 1883, false);

    /* Websocket schemes: TLS is recovered from the trailing 's', the
     * transport is deliberately not preserved (see mqtt_uri.h). */
    expect_parse("ws://h:9001", "h", 9001, false);
    expect_parse("wss://h:9001", "h", 9001, true);

    /* --- parse: things that must not silently mangle the host --- */
    expect_parse("host:notaport", "host:notaport", 1883, false);
    expect_parse("host:", "host:", 1883, false);
    expect_parse("host:99999", "host:99999", 1883, false);
    expect_parse("host:0", "host:0", 1883, false);

    EXPECT(!ats_mqtt_uri_parse("", NULL, 0, NULL, NULL));
    EXPECT(!ats_mqtt_uri_parse("mqtt://", NULL, 0, NULL, NULL));
    EXPECT(!ats_mqtt_uri_parse(NULL, NULL, 0, NULL, NULL));

    /* A host longer than the buffer truncates rather than overflowing. */
    char small[8];
    uint16_t p = 0;
    EXPECT(ats_mqtt_uri_parse("averylonghostname:1883", small, sizeof(small), &p, NULL) &&
          strcmp(small, "averylo") == 0 && p == 1883);

    /* --- round trip: build(parse(x)) == normalised x --- */
    char h[64];
    uint16_t rp;
    bool rt;
    EXPECT(ats_mqtt_uri_parse("mqtts://broker.example.com:8883", h, sizeof(h), &rp, &rt) &&
          ats_mqtt_uri_build(h, rp, rt, uri, sizeof(uri)) &&
          strcmp(uri, "mqtts://broker.example.com:8883") == 0);

    return test_summary("test_mqtt_uri");
}
