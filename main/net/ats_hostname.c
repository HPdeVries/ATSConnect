#include "ats_hostname.h"

#include <stdio.h>
#include <string.h>

size_t ats_hostname_sanitize(const char *in, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return 0;
    }
    out[0] = '\0';
    if (in == NULL) {
        return 0;
    }

    size_t n = 0;
    for (const char *p = in; *p != '\0' && n + 1 < out_cap; p++) {
        char c = *p;
        if (c >= 'A' && c <= 'Z') {
            c = (char)(c - 'A' + 'a');
        }
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) {
            /* Separators (and anything else, including non-ASCII bytes)
             * become a single hyphen -- never leading, never doubled. */
            if (n == 0 || out[n - 1] == '-') {
                continue;
            }
            c = '-';
        }
        out[n++] = c;
    }

    /* A trailing hyphen is invalid, and truncation can create one. */
    while (n > 0 && out[n - 1] == '-') {
        n--;
    }
    out[n] = '\0';
    return n;
}

size_t ats_hostname_default(const char *device_id, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return 0;
    }

    const char *tail = NULL;
    if (device_id != NULL) {
        tail = strchr(device_id, '-');
        if (tail != NULL) {
            tail++; /* past the hyphen */
        }
    }

    char raw[ATS_HOSTNAME_MAX * 2];
    if (tail == NULL || tail[0] == '\0') {
        snprintf(raw, sizeof(raw), "%s", ATS_HOSTNAME_DEFAULT);
    } else {
        snprintf(raw, sizeof(raw), "%s-%s", ATS_HOSTNAME_DEFAULT, tail);
    }

    /* Never trust the id blindly: sanitize() is what guarantees the result is
     * a legal DNS label, which is the whole contract of this header. */
    return ats_hostname_sanitize(raw, out, out_cap);
}
