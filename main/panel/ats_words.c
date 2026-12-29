#include "ats_words.h"

#include <stddef.h>

typedef struct {
    uint16_t    index;
    const char *text;
} word_entry_t;

/* ats_words_local.inc is written by tools/gen_words.py and gitignored. Host
 * tests point ATS_WORDS_FILE at their own small table instead. */
static const word_entry_t kWords[] = {
#if defined(ATS_WORDS_FILE)
#include ATS_WORDS_FILE
#elif __has_include("ats_words_local.inc")
#include "ats_words_local.inc"
#endif
    { 0, NULL }, /* terminator; word number 0 means "no word" */
};

const char *ats_words_lookup(uint16_t index)
{
    for (const word_entry_t *w = kWords; w->text != NULL; w++) {
        if (w->index == index) {
            return w->text;
        }
    }
    return NULL;
}
