#include "fault_vocab.h"

#include <stddef.h>

/* Every code here is cross-checked against
 * tools/ats_classic_drv_event_registry.txt directly (see fault_vocab.h's own
 * top comment for why this is a hand-checked table, not a derived one).
 *
 *   dgp-mains-fail/restore              0x0013 / 0x0014
 *   dgp-batt-low / dgp-batt-restore     0x0015 / 0x0016
 *   dgp-fuse-fail/restore               0x0017 / 0x0018
 *   dgp-tamper/restore                  0x001B / 0x001C
 *   dgp-batt-missing/restore            0x0066 / 0x0067
 *   ras-offline/online                  0x000D / 0x000E
 *   ras-tamper/restore                  0x002B / 0x002C
 *   hll-low-bat / hll-low-bat-restore   0x00B5 / 0x00B4
 *   hll-tamper / hll-tamper-restore     0x00B7 / 0x00B6
 *   hll-fuse-fail / restore             0x00B9 / 0x00B8
 *   hll-mains-fail / restore            0x00BB / 0x00BA
 *
 * (hll has no battery-missing pair in the registry -- not invented here.)
 */
typedef struct {
    uint16_t           code;
    ats_fault_family_t family;
    bool                is_restore;
} fault_vocab_entry_t;

static const fault_vocab_entry_t kFaultVocab[] = {
    { 0x0013, ATS_FAULT_FAMILY_DGP_MAINS, false },
    { 0x0014, ATS_FAULT_FAMILY_DGP_MAINS, true },
    { 0x00BB, ATS_FAULT_FAMILY_HLL_MAINS, false }, /* hll-mains-fail */
    { 0x00BA, ATS_FAULT_FAMILY_HLL_MAINS, true },

    { 0x0015, ATS_FAULT_FAMILY_DGP_BATTERY_LOW, false },
    { 0x0016, ATS_FAULT_FAMILY_DGP_BATTERY_LOW, true },
    { 0x00B5, ATS_FAULT_FAMILY_HLL_BATTERY_LOW, false }, /* hll-low-bat */
    { 0x00B4, ATS_FAULT_FAMILY_HLL_BATTERY_LOW, true },

    { 0x0066, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, false },
    { 0x0067, ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, true },

    { 0x0017, ATS_FAULT_FAMILY_DGP_FUSE, false },
    { 0x0018, ATS_FAULT_FAMILY_DGP_FUSE, true },
    { 0x00B9, ATS_FAULT_FAMILY_HLL_FUSE, false }, /* hll-fuse-fail */
    { 0x00B8, ATS_FAULT_FAMILY_HLL_FUSE, true },

    { 0x001B, ATS_FAULT_FAMILY_DGP_TAMPER, false }, /* dgp-tamper */
    { 0x001C, ATS_FAULT_FAMILY_DGP_TAMPER, true },
    { 0x00B7, ATS_FAULT_FAMILY_HLL_TAMPER, false }, /* hll-tamper */
    { 0x00B6, ATS_FAULT_FAMILY_HLL_TAMPER, true },
    { 0x002B, ATS_FAULT_FAMILY_RAS_TAMPER, false }, /* ras-tamper */
    { 0x002C, ATS_FAULT_FAMILY_RAS_TAMPER, true },

    { 0x000D, ATS_FAULT_FAMILY_RAS_OFFLINE, false }, /* ras-offline */
    { 0x000E, ATS_FAULT_FAMILY_RAS_OFFLINE, true },  /* ras-online */
};
#define FAULT_VOCAB_COUNT (sizeof(kFaultVocab) / sizeof(kFaultVocab[0]))

typedef struct {
    ats_fault_family_t family;
    const char         *name;
    const char         *device_class;
    bool                 inverted;
} fault_family_info_t;

static const fault_family_info_t kFaultFamilyInfo[ATS_FAULT_FAMILY_COUNT] = {
    [ATS_FAULT_FAMILY_DGP_MAINS]           = { ATS_FAULT_FAMILY_DGP_MAINS, "dgp_mains", "problem", false },
    [ATS_FAULT_FAMILY_DGP_BATTERY_LOW]     = { ATS_FAULT_FAMILY_DGP_BATTERY_LOW, "dgp_battery_low", "battery", false },
    [ATS_FAULT_FAMILY_DGP_BATTERY_MISSING] = { ATS_FAULT_FAMILY_DGP_BATTERY_MISSING, "dgp_battery_missing", "problem", false },
    [ATS_FAULT_FAMILY_DGP_FUSE]            = { ATS_FAULT_FAMILY_DGP_FUSE, "dgp_fuse", "problem", false },
    [ATS_FAULT_FAMILY_DGP_TAMPER]          = { ATS_FAULT_FAMILY_DGP_TAMPER, "dgp_tamper", "tamper", false },
    [ATS_FAULT_FAMILY_HLL_MAINS]           = { ATS_FAULT_FAMILY_HLL_MAINS, "hll_mains", "problem", false },
    [ATS_FAULT_FAMILY_HLL_BATTERY_LOW]     = { ATS_FAULT_FAMILY_HLL_BATTERY_LOW, "hll_battery_low", "battery", false },
    [ATS_FAULT_FAMILY_HLL_FUSE]            = { ATS_FAULT_FAMILY_HLL_FUSE, "hll_fuse", "problem", false },
    [ATS_FAULT_FAMILY_HLL_TAMPER]          = { ATS_FAULT_FAMILY_HLL_TAMPER, "hll_tamper", "tamper", false },
    [ATS_FAULT_FAMILY_RAS_TAMPER]          = { ATS_FAULT_FAMILY_RAS_TAMPER, "ras_tamper", "tamper", false },
    [ATS_FAULT_FAMILY_RAS_OFFLINE]         = { ATS_FAULT_FAMILY_RAS_OFFLINE, "ras_offline", "connectivity", true },
};

const char *ats_fault_family_name(ats_fault_family_t family)
{
    if ((unsigned)family >= ATS_FAULT_FAMILY_COUNT) {
        return "unknown";
    }
    return kFaultFamilyInfo[family].name;
}

const char *ats_fault_family_device_class(ats_fault_family_t family)
{
    if ((unsigned)family >= ATS_FAULT_FAMILY_COUNT) {
        return "problem";
    }
    return kFaultFamilyInfo[family].device_class;
}

bool ats_fault_family_is_inverted(ats_fault_family_t family)
{
    if ((unsigned)family >= ATS_FAULT_FAMILY_COUNT) {
        return false;
    }
    return kFaultFamilyInfo[family].inverted;
}

bool ats_fault_vocab_lookup(uint16_t code, ats_fault_family_t *family_out, bool *is_restore_out)
{
    for (size_t i = 0; i < FAULT_VOCAB_COUNT; i++) {
        if (kFaultVocab[i].code == code) {
            if (family_out) {
                *family_out = kFaultVocab[i].family;
            }
            if (is_restore_out) {
                *is_restore_out = kFaultVocab[i].is_restore;
            }
            return true;
        }
    }
    return false;
}
