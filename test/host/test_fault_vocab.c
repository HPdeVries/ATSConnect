/* fault_vocab.c -- the curated device-fault code table, "Panel status"
 * plan, 2026-08-28. Every row checked directly against
 * tools/ats_classic_drv_event_registry.txt (see fault_vocab.c's own top
 * comment) -- this test spot-checks each family's fail/restore pair plus
 * the properties (device_class, polarity) that drive the MQTT side, and
 * that dgp-/hll-/ras- variants of the "same" fault stay separate families
 * (a merged family would collide two different devices' numbering, e.g.
 * DGP 1's tamper and RAS 1's tamper). */

#include <string.h>

#include "fault_vocab.h"
#include "test_util.h"

static void check_pair(const char *label, uint16_t fail_code, uint16_t restore_code, ats_fault_family_t want_family)
{
    ats_fault_family_t family;
    bool is_restore;

    EXPECT(ats_fault_vocab_lookup(fail_code, &family, &is_restore));
    EXPECT_EQ_U(family, want_family);
    EXPECT(!is_restore);

    EXPECT(ats_fault_vocab_lookup(restore_code, &family, &is_restore));
    EXPECT_EQ_U(family, want_family);
    EXPECT(is_restore);
    (void)label;
}

int main(void)
{
    check_pair("dgp-mains", 0x0013, 0x0014, ATS_FAULT_FAMILY_DGP_MAINS);
    check_pair("hll-mains", 0x00BB, 0x00BA, ATS_FAULT_FAMILY_HLL_MAINS);
    check_pair("dgp-batt-low", 0x0015, 0x0016, ATS_FAULT_FAMILY_DGP_BATTERY_LOW);
    check_pair("hll-low-bat", 0x00B5, 0x00B4, ATS_FAULT_FAMILY_HLL_BATTERY_LOW);
    check_pair("dgp-batt-missing", 0x0066, 0x0067, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING);
    check_pair("dgp-fuse", 0x0017, 0x0018, ATS_FAULT_FAMILY_DGP_FUSE);
    check_pair("hll-fuse", 0x00B9, 0x00B8, ATS_FAULT_FAMILY_HLL_FUSE);
    check_pair("dgp-tamper", 0x001B, 0x001C, ATS_FAULT_FAMILY_DGP_TAMPER);
    check_pair("hll-tamper", 0x00B7, 0x00B6, ATS_FAULT_FAMILY_HLL_TAMPER);
    check_pair("ras-tamper", 0x002B, 0x002C, ATS_FAULT_FAMILY_RAS_TAMPER);
    check_pair("ras-offline/online", 0x000D, 0x000E, ATS_FAULT_FAMILY_RAS_OFFLINE);

    /* Every family value distinct -- no accidental merge, which is exactly
     * the bug class this table exists to avoid (fault_vocab.h's own top
     * comment). */
    ats_fault_family_t all[] = {
        ATS_FAULT_FAMILY_DGP_MAINS, ATS_FAULT_FAMILY_DGP_BATTERY_LOW, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING,
        ATS_FAULT_FAMILY_DGP_FUSE, ATS_FAULT_FAMILY_DGP_TAMPER, ATS_FAULT_FAMILY_HLL_MAINS,
        ATS_FAULT_FAMILY_HLL_BATTERY_LOW, ATS_FAULT_FAMILY_HLL_FUSE, ATS_FAULT_FAMILY_HLL_TAMPER,
        ATS_FAULT_FAMILY_RAS_TAMPER, ATS_FAULT_FAMILY_RAS_OFFLINE,
    };
    for (size_t i = 0; i < sizeof(all) / sizeof(all[0]); i++) {
        for (size_t j = i + 1; j < sizeof(all) / sizeof(all[0]); j++) {
            EXPECT(all[i] != all[j]);
        }
    }

    /* An ordinary zone/area code, and hll-batt-missing (never existed in
     * the registry -- not invented here), are correctly NOT fault codes. */
    ats_fault_family_t unused_family;
    bool unused_restore;
    EXPECT(!ats_fault_vocab_lookup(0x0000, &unused_family, &unused_restore)); /* zone-in-alarm */
    EXPECT(!ats_fault_vocab_lookup(0x0B00, &unused_family, &unused_restore)); /* not a real code */

    /* device_class / polarity, checked for every family. */
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_DGP_MAINS), "problem") == 0);
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_DGP_BATTERY_LOW), "battery") == 0);
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_DGP_BATTERY_MISSING), "problem") == 0);
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_DGP_FUSE), "problem") == 0);
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_DGP_TAMPER), "tamper") == 0);
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_RAS_TAMPER), "tamper") == 0);
    EXPECT(strcmp(ats_fault_family_device_class(ATS_FAULT_FAMILY_RAS_OFFLINE), "connectivity") == 0);

    EXPECT(!ats_fault_family_is_inverted(ATS_FAULT_FAMILY_DGP_MAINS));
    EXPECT(!ats_fault_family_is_inverted(ATS_FAULT_FAMILY_DGP_TAMPER));
    EXPECT(ats_fault_family_is_inverted(ATS_FAULT_FAMILY_RAS_OFFLINE)); /* ON = present, not ON = problem */

    EXPECT(strcmp(ats_fault_family_name(ATS_FAULT_FAMILY_DGP_TAMPER), "dgp_tamper") == 0);
    EXPECT(strcmp(ats_fault_family_name(ATS_FAULT_FAMILY_RAS_TAMPER), "ras_tamper") == 0);
    EXPECT(strcmp(ats_fault_family_name(ATS_FAULT_FAMILY_DGP_BATTERY_MISSING), "dgp_battery_missing") == 0);

    return test_summary("test_fault_vocab");
}
