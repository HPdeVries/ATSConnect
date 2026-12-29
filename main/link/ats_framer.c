#include "ats_framer.h"

#include <string.h>

void ats_framer_init(ats_framer_t *f, uint8_t resp_type, void *ctx,
                      ats_framer_on_frame_t on_frame,
                      ats_framer_on_crc_error_t on_crc_error)
{
    memset(f, 0, sizeof(*f));
    f->resp_type = resp_type;
    f->ctx = ctx;
    f->on_frame = on_frame;
    f->on_crc_error = on_crc_error;
}

static void consume(ats_framer_t *f, size_t n)
{
    memmove(f->buf, f->buf + n, f->len - n);
    f->len -= n;
}

void ats_framer_feed(ats_framer_t *f, const uint8_t *data, size_t len)
{
    /* Append, capped -- a stalled resync (buffer pinned at ATS_FRAMER_BUF_CAP
     * with no valid frame in sight) is handled below by dropping a byte, so
     * this cap is only hit by a burst larger than the whole buffer at once. */
    size_t space = ATS_FRAMER_BUF_CAP - f->len;
    size_t take = (len < space) ? len : space;
    if (take > 0) {
        memcpy(f->buf + f->len, data, take);
        f->len += take;
    }
    if (take < len) {
        f->bytes_dropped += (unsigned)(len - take);
    }

    for (;;) {
        if (f->len == 0) {
            return;
        }
        if (f->buf[0] != ATS_SYNC_BYTE) {
            consume(f, 1);
            f->bytes_dropped++;
            continue;
        }

        size_t need = 0;
        ats_frame_len_result_t r = ats_frame_candidate_len(f->buf, f->len, f->resp_type, &need);

        if (r == ATS_FRAME_BAD_SYNC) {
            /* Can't happen given the buf[0] check above, but stay
             * defensive rather than looping forever. */
            consume(f, 1);
            f->bytes_dropped++;
            continue;
        }

        if (r == ATS_FRAME_NEED_MORE || f->len < need) {
            if (f->len >= ATS_FRAMER_BUF_CAP) {
                /* A corrupt LEN claiming more than the cap can ever hold --
                 * drop a byte and rescan rather than stalling forever.
 * */
                consume(f, 1);
                f->bytes_dropped++;
                continue;
            }
            return; /* wait for more bytes */
        }

        ats_frame_t frame;
        if (ats_frame_parse(f->buf, need, f->resp_type, &frame)) {
            f->frames_ok++;
            if (f->on_frame) {
                f->on_frame(f->ctx, &frame, f->buf, need);
            }
            consume(f, need);
        } else {
            f->crc_errors++;
            if (f->on_crc_error) {
                f->on_crc_error(f->ctx, f->buf, need, f->len);
            }
            /* Advance exactly one byte, never discard the whole candidate.
             * Counts as a dropped byte too, same as a non-sync byte -- both
             * are line noise from the diagnostics page's point of view. */
            consume(f, 1);
            f->bytes_dropped++;
        }
    }
}
