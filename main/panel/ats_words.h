#pragma once

/* The panel's built-in word vocabulary.
 *
 * An ATS panel does not send zone and area names as text. It sends word
 * numbers, and the text belongs to the vendor's language pack, which this
 * project does not ship. The table is therefore EMPTY by default. Supply
 * your own with tools/gen_words.py -- see docs/ZONE_NAMES.md.
 *
 * Words the installer typed in themselves are read live from the panel and
 * need no table. */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Text (UTF-8) for a built-in word number, or NULL if not in the table. */
const char *ats_words_lookup(uint16_t index);

#ifdef __cplusplus
}
#endif
