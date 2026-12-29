#include "passthrough_logic.h"

#include <errno.h>

bool ats_passthrough_send_all(ats_passthrough_send_fn_t send_fn, void *ctx, const uint8_t *data, size_t len,
                               bool *timed_out_out, int *errno_out)
{
    if (timed_out_out) {
        *timed_out_out = false;
    }
    if (errno_out) {
        *errno_out = 0;
    }

    size_t sent = 0;
    while (sent < len) {
        int errno_val = 0;
        int n = send_fn(ctx, data + sent, len - sent, &errno_val);
        if (n > 0) {
            sent += (size_t)n; /* a short write is normal -- carry on from where it left off */
            continue;
        }
        if (errno_out) {
            *errno_out = errno_val;
        }
        if (timed_out_out && (errno_val == EAGAIN || errno_val == EWOULDBLOCK)) {
            *timed_out_out = true;
        }
        return false;
    }
    return true;
}

bool ats_passthrough_should_skip_rearm_window(bool is_boot, uint32_t bytes_client_sent_to_panel)
{
    if (is_boot) {
        return false;
    }
    return bytes_client_sent_to_panel == 0;
}

bool ats_passthrough_client_idle_expired(int64_t now_ms, int64_t last_activity_ms, int64_t idle_limit_ms)
{
    if (idle_limit_ms <= 0) {
        return false; /* check disabled */
    }
    int64_t elapsed = now_ms - last_activity_ms;
    if (elapsed < 0) {
        return false; /* fail safe: never drop a live session over a clock oddity */
    }
    return elapsed >= idle_limit_ms;
}
