#include "panel_cmd.h"

#include <string.h>

void ats_panel_cmd_init(ats_panel_cmd_t *q)
{
    memset(q, 0, sizeof(*q));
}

bool ats_panel_cmd_claim(ats_panel_cmd_t *q, uint8_t seq, int64_t now_ms, int64_t timeout_ms)
{
    if (q->busy) {
        return false;
    }
    q->busy = true;
    q->seq = seq;
    q->sent_at_ms = now_ms;
    q->timeout_ms = timeout_ms;
    return true;
}

void ats_panel_cmd_release(ats_panel_cmd_t *q)
{
    q->busy = false;
}

void ats_panel_cmd_extend(ats_panel_cmd_t *q, int64_t now_ms)
{
    if (q->busy) {
        q->sent_at_ms = now_ms;
    }
}

bool ats_panel_cmd_matches(const ats_panel_cmd_t *q, uint8_t seq)
{
    return q->busy && q->seq == seq;
}

bool ats_panel_cmd_check_timeout(ats_panel_cmd_t *q, int64_t now_ms)
{
    if (!q->busy) {
        return false;
    }
    if (now_ms - q->sent_at_ms < q->timeout_ms) {
        return false;
    }
    q->busy = false;
    return true;
}
