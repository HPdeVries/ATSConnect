#include "web_state_classify.h"

#include <stdio.h>

const char *ats_web_classify_source(ats_web_source_t source, bool poll_interval_configured)
{
    switch (source) {
    case ATS_WEB_SOURCE_EVENT: return "event";
    case ATS_WEB_SOURCE_POLL:  return poll_interval_configured ? "poll" : "seed";
    case ATS_WEB_SOURCE_NONE:
    default:                   return "none";
    }
}

bool ats_web_is_stale(int64_t age_s, int64_t stale_after_s)
{
    return age_s < 0 || age_s > stale_after_s;
}

size_t ats_web_format_duration(int64_t seconds, char *out, size_t out_cap)
{
    if (out == NULL || out_cap == 0) {
        return 0;
    }
    if (seconds < 0) {
        seconds = 0;
    }
    int64_t days = seconds / 86400;
    int hours    = (int)((seconds % 86400) / 3600);
    int minutes  = (int)((seconds % 3600) / 60);
    int secs     = (int)(seconds % 60);

    int n;
    if (days > 0) {
        n = snprintf(out, out_cap, "%lldd %02d:%02d:%02d", (long long)days, hours, minutes, secs);
    } else {
        n = snprintf(out, out_cap, "%02d:%02d:%02d", hours, minutes, secs);
    }
    if (n < 0) {
        out[0] = '\0';
        return 0;
    }
    return ((size_t)n < out_cap) ? (size_t)n : out_cap - 1;
}
