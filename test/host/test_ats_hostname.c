/* Host tests for ats_hostname.c -- the DHCP/mDNS name sanitizer. */

#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ats_hostname.h"

static void check(const char *label, const char *in, const char *expect)
{
    char out[ATS_HOSTNAME_MAX];
    size_t n = ats_hostname_sanitize(in, out, sizeof(out));
    if (strcmp(out, expect) != 0 || n != strlen(expect)) {
        printf("FAIL %s: got \"%s\" (len %zu) want \"%s\"\n", label, out, n, expect);
        assert(0);
    }
    printf("ok %s\n", label);
}

int main(void)
{
    /* Already-valid labels pass through untouched. */
    check("default", "ats-connect", "ats-connect");
    check("alnum", "atsc1", "atsc1");

    /* The realistic case: someone types a friendly name into the field. */
    check("friendly", "ATS Connect", "ats-connect");
    check("three words", "Alarm Panel Bridge", "alarm-panel-bridge");

    /* Separators collapse to one hyphen; leading/trailing ones are dropped. */
    check("padded", "  ATS   Connect  ", "ats-connect");
    check("punctuation", "--ats__connect--", "ats-connect");
    check("dotted", "ats.connect", "ats-connect");

    /* Nothing usable -> empty, which the caller treats as "keep the current
     * name" (web_api.c refuses the field), never as a legal hostname. */
    check("empty", "", "");
    check("hyphens only", "---", "");
    check("spaces only", "   ", "");
    char scratch[8];
    assert(ats_hostname_sanitize(NULL, scratch, sizeof(scratch)) == 0);
    assert(scratch[0] == '\0');

    /* Truncation must still leave a valid label -- in particular it must
     * not end on a hyphen. */
    char out[8]; /* 7 chars + NUL */
    size_t n = ats_hostname_sanitize("abcdefghijklmnop", out, sizeof(out));
    assert(n == 7 && strcmp(out, "abcdefg") == 0);
    n = ats_hostname_sanitize("abcdef ghij", out, sizeof(out));
    assert(n == 6 && strcmp(out, "abcdef") == 0);
    printf("ok truncation\n");

    /* Case folding, and non-ASCII bytes treated like any other separator. */
    check("mixed case", "MiXeD123", "mixed123");
    check("non-ascii", "Woonkamer\xc3\xa9", "woonkamer");

    /* ---- ats_hostname_default(): the per-device factory name ---- */
    char host[ATS_HOSTNAME_MAX];

    /* The normal case: the MQTT device id's tail becomes the suffix, so a
     * second bridge on the same network gets a different .local name. */
    size_t hn = ats_hostname_default("atsc-241c40", host, sizeof(host));
    assert(hn == strlen("ats-connect-241c40") && strcmp(host, "ats-connect-241c40") == 0);

    /* Two devices must not collide -- the whole point of the change. */
    char other[ATS_HOSTNAME_MAX];
    ats_hostname_default("atsc-9f0b12", other, sizeof(other));
    assert(strcmp(host, other) != 0);

    /* Degenerate ids fall back to the bare prefix rather than to something
     * malformed: a colliding name still beats no name. */
    ats_hostname_default(NULL, host, sizeof(host));
    assert(strcmp(host, ATS_HOSTNAME_DEFAULT) == 0);
    ats_hostname_default("", host, sizeof(host));
    assert(strcmp(host, ATS_HOSTNAME_DEFAULT) == 0);
    ats_hostname_default("nohyphen", host, sizeof(host));
    assert(strcmp(host, ATS_HOSTNAME_DEFAULT) == 0);
    ats_hostname_default("atsc-", host, sizeof(host));
    assert(strcmp(host, ATS_HOSTNAME_DEFAULT) == 0);

    /* Only the FIRST hyphen splits, so an id with more of them keeps the
     * rest as part of the suffix rather than losing it. */
    ats_hostname_default("atsc-24-1c40", host, sizeof(host));
    assert(strcmp(host, "ats-connect-24-1c40") == 0);

    /* The result is always a legal DNS label, whatever the id contained. */
    ats_hostname_default("atsc-AB_CD!", host, sizeof(host));
    assert(strcmp(host, "ats-connect-ab-cd") == 0);

    /* Truncation still cannot leave a trailing hyphen. */
    char tiny[13]; /* exactly "ats-connect-" plus NUL: the suffix is cut off */
    size_t tn = ats_hostname_default("atsc-241c40", tiny, sizeof(tiny));
    assert(tn == strlen("ats-connect") && strcmp(tiny, "ats-connect") == 0);

    assert(ats_hostname_default("atsc-241c40", NULL, 0) == 0);
    printf("ok per-device default\n");

    printf("all tests passed\n");
    return 0;
}
