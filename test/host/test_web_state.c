/* Host test for web/web_state_classify.c: "the
 * freshness/source classification are ordinary portable logic and get a
 * test/host/test_web_state.c." The row-copy provider and the HTTP handlers
 * themselves depend on esp_http_server.h / FreeRTOS and have no host stub
 * (same "host tests are thin by nature" note the design notes carries) -- this
 * covers the one part of the design notes that is genuinely portable. */

#include "web_state_classify.h"

#include <string.h>

#include "test_util.h"

int main(void)
{
    EXPECT(strcmp(ats_web_classify_source(ATS_WEB_SOURCE_EVENT, false), "event") == 0);
    EXPECT(strcmp(ats_web_classify_source(ATS_WEB_SOURCE_EVENT, true), "event") == 0);
    EXPECT(strcmp(ats_web_classify_source(ATS_WEB_SOURCE_POLL, true), "poll") == 0);
    EXPECT(strcmp(ats_web_classify_source(ATS_WEB_SOURCE_POLL, false), "seed") == 0);
    EXPECT(strcmp(ats_web_classify_source(ATS_WEB_SOURCE_NONE, true), "none") == 0);
    EXPECT(strcmp(ats_web_classify_source(ATS_WEB_SOURCE_NONE, false), "none") == 0);

    EXPECT(ats_web_is_stale(-1, 900) == true);   /* never substantiated */
    EXPECT(ats_web_is_stale(0, 900) == false);
    EXPECT(ats_web_is_stale(900, 900) == false); /* exactly the horizon is not yet stale */
    EXPECT(ats_web_is_stale(901, 900) == true);
    EXPECT(ats_web_is_stale(100000, 900) == true);

    /* ---- ats_web_format_duration(): "<d>d hh:mm:ss" ---- */
    char d[32];

    ats_web_format_duration(0, d, sizeof(d));
    EXPECT(strcmp(d, "00:00:00") == 0);
    ats_web_format_duration(59, d, sizeof(d));
    EXPECT(strcmp(d, "00:00:59") == 0);
    ats_web_format_duration(60, d, sizeof(d));
    EXPECT(strcmp(d, "00:01:00") == 0);
    ats_web_format_duration(3600, d, sizeof(d));
    EXPECT(strcmp(d, "01:00:00") == 0);

    /* The day boundary in both directions: one second under 24 h must not
     * grow a "0d " prefix, one second over must gain "1d ". */
    ats_web_format_duration(86399, d, sizeof(d));
    EXPECT(strcmp(d, "23:59:59") == 0);
    ats_web_format_duration(86400, d, sizeof(d));
    EXPECT(strcmp(d, "1d 00:00:00") == 0);
    ats_web_format_duration(86401, d, sizeof(d));
    EXPECT(strcmp(d, "1d 00:00:01") == 0);

    /* A realistic soak figure, and one where days is not a single digit. */
    ats_web_format_duration(3 * 86400 + 4 * 3600 + 5 * 60 + 6, d, sizeof(d));
    EXPECT(strcmp(d, "3d 04:05:06") == 0);
    ats_web_format_duration(100 * 86400, d, sizeof(d));
    EXPECT(strcmp(d, "100d 00:00:00") == 0);

    /* Negative clamps to zero: in_state_s is clock arithmetic and can dip
     * below zero around a time sync, and "-1d 23:59:59" is never useful. */
    ats_web_format_duration(-1, d, sizeof(d));
    EXPECT(strcmp(d, "00:00:00") == 0);
    ats_web_format_duration(-100000, d, sizeof(d));
    EXPECT(strcmp(d, "00:00:00") == 0);

    EXPECT(ats_web_format_duration(60, NULL, 0) == 0);

    return test_summary("test_web_state");
}
