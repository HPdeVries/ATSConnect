#include "json_build.h"

#include <stdarg.h>
#include <stdio.h>

size_t ats_json_escape(const char *in, char *out, size_t out_cap)
{
    if (out_cap == 0) {
        return 0;
    }
    if (in == NULL) {
        out[0] = '\0';
        return 0;
    }

    size_t o = 0;
    for (size_t i = 0; in[i] != '\0'; i++) {
        unsigned char c = (unsigned char)in[i];
        char seq[8];
        size_t seq_len;

        if (c == '"') {
            seq[0] = '\\'; seq[1] = '"'; seq_len = 2;
        } else if (c == '\\') {
            seq[0] = '\\'; seq[1] = '\\'; seq_len = 2;
        } else if (c < 0x20) {
            snprintf(seq, sizeof(seq), "\\u%04x", c);
            seq_len = 6;
        } else {
            seq[0] = (char)c; seq_len = 1;
        }

        if (o + seq_len >= out_cap) {
            break; /* wouldn't fit (including the NUL) -- stop before a partial escape */
        }
        for (size_t k = 0; k < seq_len; k++) {
            out[o++] = seq[k];
        }
    }
    out[o] = '\0';
    return o;
}

void ats_json_buf_init(ats_json_buf_t *jb, char *buf, size_t cap)
{
    jb->buf = buf;
    jb->cap = cap;
    jb->pos = 0;
    jb->overflow = (cap == 0);
    if (cap > 0) {
        buf[0] = '\0';
    }
}

void ats_json_appendf(ats_json_buf_t *jb, const char *fmt, ...)
{
    if (jb->overflow) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(jb->buf + jb->pos, jb->cap - jb->pos, fmt, ap);
    va_end(ap);
    if (n < 0 || (size_t)n >= jb->cap - jb->pos) {
        jb->overflow = true;
        return;
    }
    jb->pos += (size_t)n;
}

size_t ats_json_buf_finish(ats_json_buf_t *jb)
{
    if (jb->overflow) {
        if (jb->cap > 0) {
            jb->buf[0] = '\0';
        }
        return 0;
    }
    return jb->pos;
}
