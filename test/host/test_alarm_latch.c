/* Host tests for alarm_latch.c -- the persisted "zones believed
 * latched-in-alarm" set, the alarm-latch design. An array of zone
 * numbers, not a bitmap, specifically so a real installation's zone 200
 * (ATS4001 rig) can never silently fail to latch --
 * that would be an under-report, the one failure direction this design
 * must not have.
 */

#include "alarm_latch.h"

#include <string.h>

#include "test_util.h"

static void test_put_contains_clear(void)
{
    ats_alarm_latch_t l;
    ats_alarm_latch_clear(&l);
    EXPECT_EQ_U(l.count, 0);
    EXPECT(!ats_alarm_latch_contains(&l, 5));

    EXPECT(ats_alarm_latch_put(&l, 5, true));
    EXPECT_EQ_U(l.count, 1);
    EXPECT(ats_alarm_latch_contains(&l, 5));
    EXPECT(!ats_alarm_latch_contains(&l, 6));

    EXPECT(ats_alarm_latch_put(&l, 5, false));
    EXPECT_EQ_U(l.count, 0);
    EXPECT(!ats_alarm_latch_contains(&l, 5));

    /* Zone 0 is not a representable panel zone number. */
    EXPECT(!ats_alarm_latch_put(&l, 0, true));
    EXPECT_EQ_U(l.count, 0);

    ats_alarm_latch_put(&l, 3, true);
    ats_alarm_latch_clear(&l);
    EXPECT_EQ_U(l.count, 0);
    EXPECT(!ats_alarm_latch_contains(&l, 3));
}

static void test_put_is_idempotent(void)
{
    ats_alarm_latch_t l;
    ats_alarm_latch_clear(&l);

    EXPECT(ats_alarm_latch_put(&l, 7, true));  /* newly set -- changed */
    EXPECT(!ats_alarm_latch_put(&l, 7, true)); /* already set -- no change */
    EXPECT_EQ_U(l.count, 1);

    EXPECT(ats_alarm_latch_put(&l, 7, false));  /* newly cleared -- changed */
    EXPECT(!ats_alarm_latch_put(&l, 7, false)); /* already clear -- no change */
    EXPECT_EQ_U(l.count, 0);
}

static void test_ascending_order_maintained(void)
{
    ats_alarm_latch_t l;
    ats_alarm_latch_clear(&l);

    /* Deliberately out of order, and crossing what would be a 32-bit word
     * boundary if this were a bitmap -- irrelevant here, but exercised
     * anyway since a real backlog/discovery order has no reason to be
     * sorted either. */
    ats_alarm_latch_put(&l, 33, true);
    ats_alarm_latch_put(&l, 1, true);
    ats_alarm_latch_put(&l, 128, true);
    ats_alarm_latch_put(&l, 32, true);
    ats_alarm_latch_put(&l, 5, true);

    EXPECT_EQ_U(l.count, 5);
    EXPECT_EQ_U(l.numbers[0], 1);
    EXPECT_EQ_U(l.numbers[1], 5);
    EXPECT_EQ_U(l.numbers[2], 32);
    EXPECT_EQ_U(l.numbers[3], 33);
    EXPECT_EQ_U(l.numbers[4], 128);

    /* Removing from the middle keeps the rest sorted and contiguous. */
    ats_alarm_latch_put(&l, 32, false);
    EXPECT_EQ_U(l.count, 4);
    EXPECT_EQ_U(l.numbers[0], 1);
    EXPECT_EQ_U(l.numbers[1], 5);
    EXPECT_EQ_U(l.numbers[2], 33);
    EXPECT_EQ_U(l.numbers[3], 128);
}

static void test_equal(void)
{
    ats_alarm_latch_t a, b;
    ats_alarm_latch_clear(&a);
    ats_alarm_latch_clear(&b);
    EXPECT(ats_alarm_latch_equal(&a, &b)); /* both empty */

    ats_alarm_latch_put(&a, 5, true);
    EXPECT(!ats_alarm_latch_equal(&a, &b));

    ats_alarm_latch_put(&b, 5, true);
    EXPECT(ats_alarm_latch_equal(&a, &b));

    /* Same members, built in a different order -- still equal, since put()
     * always normalises to ascending order. */
    ats_alarm_latch_t c, d;
    ats_alarm_latch_clear(&c);
    ats_alarm_latch_clear(&d);
    ats_alarm_latch_put(&c, 1, true);
    ats_alarm_latch_put(&c, 200, true);
    ats_alarm_latch_put(&d, 200, true);
    ats_alarm_latch_put(&d, 1, true);
    EXPECT(ats_alarm_latch_equal(&c, &d));

    /* Different count -- not equal even if the shorter is a prefix. */
    ats_alarm_latch_put(&c, 50, true);
    EXPECT(!ats_alarm_latch_equal(&c, &d));
}

static void test_from_model(void)
{
    ats_panel_model_t m;
    memset(&m, 0, sizeof(m));

    /* Latched, unlatched, and a high-numbered zone (200 -- above
     * ATS_MODEL_MAX_ZONES's 128, exactly the case a bitmap could not
     * represent). Deliberately not built via
     * ats_model_put_zone_config()/ats_model_set_zone_alarm() -- this
     * exercises from_model() against raw struct content, independent of
     * whether those mutators themselves are correct (their own behaviour is
     * test_panel_model.c's job). */
    m.zones[0].number = 5;
    m.zones[0].alarm = true;
    m.zones[1].number = 6;
    m.zones[1].alarm = false;
    m.zones[2].number = 200;
    m.zones[2].alarm = true;
    m.zone_count = 3;

    ats_alarm_latch_t l;
    ats_alarm_latch_from_model(&l, &m);
    EXPECT_EQ_U(l.count, 2);
    EXPECT(ats_alarm_latch_contains(&l, 5));
    EXPECT(!ats_alarm_latch_contains(&l, 6));
    EXPECT(ats_alarm_latch_contains(&l, 200));
    EXPECT_EQ_U(l.numbers[0], 5);
    EXPECT_EQ_U(l.numbers[1], 200);

    /* No zones at all -- from_model() clears `out` regardless of whatever
     * was in it before, matching load_published_set()'s own "missing blob
     * is not an error, out starts empty" convention elsewhere in this
     * codebase. */
    ats_panel_model_t empty;
    memset(&empty, 0, sizeof(empty));
    ats_alarm_latch_from_model(&l, &empty);
    EXPECT_EQ_U(l.count, 0);
}

static void test_serialize_roundtrip(void)
{
    ats_alarm_latch_t l, decoded;
    ats_alarm_latch_clear(&l);
    ats_alarm_latch_put(&l, 1, true);
    ats_alarm_latch_put(&l, 5, true);
    ats_alarm_latch_put(&l, 200, true);

    uint8_t buf[16];
    size_t n = ats_alarm_latch_serialize(&l, buf, sizeof(buf));
    EXPECT_EQ_U(n, 3 + 3 * 2); /* header + 3 zone numbers */
    EXPECT_EQ_U(buf[0], ATS_ALARM_LATCH_VERSION);

    EXPECT(ats_alarm_latch_deserialize(&decoded, buf, n));
    EXPECT(ats_alarm_latch_equal(&l, &decoded));

    /* The empty set round-trips too -- Stage 4's "nothing latched" starting
     * state must serialize to something deserialize() accepts back, not
     * just be a valid in-memory value. */
    ats_alarm_latch_t empty, decoded_empty;
    ats_alarm_latch_clear(&empty);
    uint8_t empty_buf[8];
    size_t empty_n = ats_alarm_latch_serialize(&empty, empty_buf, sizeof(empty_buf));
    EXPECT_EQ_U(empty_n, 3);
    EXPECT(ats_alarm_latch_deserialize(&decoded_empty, empty_buf, empty_n));
    EXPECT_EQ_U(decoded_empty.count, 0);

    /* Buffer too small to hold the content -- writes nothing, returns 0. */
    uint8_t tiny[4];
    EXPECT_EQ_U(ats_alarm_latch_serialize(&l, tiny, sizeof(tiny)), 0);
}

static void test_deserialize_rejects_malformed(void)
{
    ats_alarm_latch_t out;
    ats_alarm_latch_clear(&out);

    /* Wrong version byte. */
    uint8_t wrong_version[3] = { ATS_ALARM_LATCH_VERSION + 1, 0, 0 };
    ats_alarm_latch_put(&out, 9, true); /* poison it first -- must come back cleared */
    EXPECT(!ats_alarm_latch_deserialize(&out, wrong_version, sizeof(wrong_version)));
    EXPECT_EQ_U(out.count, 0);

    /* Truncated -- header claims 2 zones, only 1 is actually present. */
    uint8_t truncated[] = { ATS_ALARM_LATCH_VERSION, 2, 0, 0x05, 0x00 };
    ats_alarm_latch_put(&out, 9, true);
    EXPECT(!ats_alarm_latch_deserialize(&out, truncated, sizeof(truncated)));
    EXPECT_EQ_U(out.count, 0);

    /* count larger than ATS_ALARM_LATCH_MAX can ever legitimately hold --
     * a corrupt or foreign blob, must not be trusted even if the buffer
     * happens to be long enough. */
    uint8_t huge_count[3] = { ATS_ALARM_LATCH_VERSION,
                               (uint8_t)((ATS_ALARM_LATCH_MAX + 1) & 0xFF),
                               (uint8_t)((ATS_ALARM_LATCH_MAX + 1) >> 8) };
    ats_alarm_latch_put(&out, 9, true);
    EXPECT(!ats_alarm_latch_deserialize(&out, huge_count, sizeof(huge_count)));
    EXPECT_EQ_U(out.count, 0);

    /* Too short even for the header. */
    uint8_t short_buf[2] = { ATS_ALARM_LATCH_VERSION, 0 };
    ats_alarm_latch_put(&out, 9, true);
    EXPECT(!ats_alarm_latch_deserialize(&out, short_buf, sizeof(short_buf)));
    EXPECT_EQ_U(out.count, 0);
}

int main(void)
{
    test_put_contains_clear();
    test_put_is_idempotent();
    test_ascending_order_maintained();
    test_equal();
    test_from_model();
    test_serialize_roundtrip();
    test_deserialize_rejects_malformed();

    return test_summary("test_alarm_latch");
}
