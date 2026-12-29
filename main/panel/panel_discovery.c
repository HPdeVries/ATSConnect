#include "panel_discovery.h"

#include <stdio.h>
#include <string.h>

#include "ats_words.h"

/* Per-request timeout/retry -- matches panel_cmd's own generous
 * ATS_CMD_TIMEOUT_MS ("5000ms, generous against the
 * ~300ms worst-case transmission"), even for a maximal ~122-byte page. */
#define ATS_DISC_REQ_TIMEOUT_MS   5000
#define ATS_DISC_REQ_MAX_ATTEMPTS 3

/* Whole-phase retry after a table reads back completely empty:
 * "retry up to 3 times with a 20s gap before accepting an empty
 * table." Comfortably below the 45s no-send limit: the next
 * thing after this gap is always a send, so it never risks the panel's own
 * silence timeout. */
#define ATS_DISC_EMPTY_RETRY_MS     20000
#define ATS_DISC_PHASE_MAX_ATTEMPTS 3

/* Same reasoning as panel_session.c's ATS_STEP_SETTLE_MS: on real hardware
 * a request sent in the same instant as the previous one's reply drew no
 * answer at all (bring-up 2026-08-13). Apply the same pacing here between
 * every discovery request. */
#define ATS_DISC_SETTLE_MS 200

static void copy_bounded(char *out, size_t out_cap, const char *in, size_t in_len)
{
    if (out_cap == 0) {
        return;
    }
    size_t n = (in_len < out_cap - 1) ? in_len : out_cap - 1;
    memcpy(out, in, n);
    out[n] = '\0';
}

/* Latin-1 -> UTF-8: zone/area word text and user
 * names are Latin-1 on the wire. Stops at the first embedded NUL (fields
 * are NUL-padded, not NUL-free). */
static void latin1_to_utf8(const uint8_t *in, size_t in_len, char *out, size_t out_cap)
{
    size_t o = 0;
    for (size_t i = 0; i < in_len && in[i] != 0 && o + 1 < out_cap; i++) {
        uint8_t c = in[i];
        if (c < 0x80) {
            out[o++] = (char)c;
        } else if (o + 2 < out_cap) {
            out[o++] = (char)(0xC0 | (c >> 6));
            out[o++] = (char)(0x80 | (c & 0x3F));
        } else {
            break;
        }
    }
    out[o] = '\0';
}

static uint8_t table_for_phase(ats_discovery_phase_t phase)
{
    switch (phase) {
    case ATS_DISC_WORDS:     return 0x38;
    case ATS_DISC_ZONES:     return 0x30;
    case ATS_DISC_AREAS:     return 0x31;
    case ATS_DISC_USERS:     return 0x17;
    case ATS_DISC_USERS_IUM: return 0x1D;
    case ATS_DISC_COMP_OPTS: return 0x1E;
    case ATS_DISC_PRINT_OPTS:return 0x40;
    default:                 return 0x00;
    }
}

/* Mode A (LEN=1, `[TABLE]`): the single-record option tables, same request
 * shape panel_events.c already uses for the clock register read
 * (`25 01 18`). Both are one fixed record, so there is no paging, no
 * range and no end-of-table ACK to wait for -- the first answer is the
 * whole thing. Driver names: `computer-connection:request` = `25 01 1e`,
 * `printer:request` = `25 01 40` (tools/ats_classic_drv_cmd_mapping.txt). */
static bool phase_uses_mode_a(ats_discovery_phase_t phase)
{
    return phase == ATS_DISC_COMP_OPTS || phase == ATS_DISC_PRINT_OPTS;
}

/* Mode B (LEN=5, `[TABLE][START_LO][START_HI][0x00][0x01]`): zones and
 * users, confirmed exact shape over RS232.
 * Mode C (LEN=3, `[TABLE][START][END]`, an inclusive record range):
 * areas and words. */
static bool phase_uses_mode_b(ats_discovery_phase_t phase)
{
    return phase == ATS_DISC_ZONES || phase == ATS_DISC_USERS || phase == ATS_DISC_USERS_IUM;
}

static void send_request(ats_panel_discovery_t *d, int64_t now_ms)
{
    uint8_t table = table_for_phase(d->phase);
    uint8_t payload[5];
    uint8_t plen;

    if (phase_uses_mode_a(d->phase)) {
        payload[0] = table;
        plen = 1;
    } else if (phase_uses_mode_b(d->phase)) {
        payload[0] = table;
        payload[1] = (uint8_t)(d->start & 0xFF);
        payload[2] = (uint8_t)((d->start >> 8) & 0xFF);
        payload[3] = 0x00;
        payload[4] = 0x01;
        plen = 5;
    } else {
        payload[0] = table;
        payload[1] = (uint8_t)(d->start & 0xFF);
        payload[2] = 0xFF; /* END: "everything from START on" */
        plen = 3;
    }

    uint8_t buf[ATS_MAX_FRAME_LEN];
    /* SEQ pinned to 0 -- confirmed 2026-08-13 the real panel requires this
     * on every RS232 request, same as panel_session.c's next_seq(). */
    size_t n = ats_frame_build_long(d->cmd_type, 0, 0x25, payload, plen, buf, sizeof(buf));
    if (d->transport.write) {
        d->transport.write(d->transport.ctx, buf, n);
    }
    ats_panel_cmd_claim(d->cmd, 0, now_ms, ATS_DISC_REQ_TIMEOUT_MS);
}

static void defer_send(ats_panel_discovery_t *d, int64_t now_ms)
{
    d->pending_send = true;
    d->pending_until_ms = now_ms + ATS_DISC_SETTLE_MS;
}

static void start_phase(ats_panel_discovery_t *d, ats_discovery_phase_t phase, int64_t now_ms)
{
    d->phase = phase;
    d->start = 1;
    d->phase_records = 0;
    d->phase_attempt = 0;
    d->req_attempt = 0;
    d->waiting_retry = false;
    defer_send(d, now_ms);
}

static void advance_phase(ats_panel_discovery_t *d, int64_t now_ms)
{
    switch (d->phase) {
    case ATS_DISC_WORDS: start_phase(d, ATS_DISC_ZONES, now_ms); break;
    case ATS_DISC_ZONES: start_phase(d, ATS_DISC_AREAS, now_ms); break;
    case ATS_DISC_AREAS: start_phase(d, ATS_DISC_USERS, now_ms); break;
    case ATS_DISC_USERS:
    case ATS_DISC_USERS_IUM: start_phase(d, ATS_DISC_COMP_OPTS, now_ms); break;
    case ATS_DISC_COMP_OPTS: start_phase(d, ATS_DISC_PRINT_OPTS, now_ms); break;
    case ATS_DISC_PRINT_OPTS:
    default:
        d->phase = ATS_DISC_DONE;
        d->done = true;
        break;
    }
}

/* Zero records collected this attempt: "treat a
 * zero-count result as retryable, never as nothing programmed." Applies
 * uniformly to all four tables, including custom words (TABLE=0x38), even
 * though an installation with no renamed words is a common, legitimate
 * zero -- the wire can't tell that apart from the "queried too soon"
 * symptom, and the spec is explicit this rule is not scoped to any one
 * table. Costs up to 2*20s of extra boot time on a panel with no custom
 * words; worth revisiting if that turns out to matter in the field. */
/* Stores a mode-A option record verbatim. No decode: see the header's note
 * on comp_opts -- the vendor driver gives the field NAMES but not one
 * confirmed offset, and this project's own rule is that a decode gets
 * validated against ground truth before it is asserted. A keypad toggle of
 * menu 29.6/29.7 with a reboot either side is what turns these bytes into
 * a decode. */
static void store_option_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    uint8_t *dst;
    uint8_t *dst_len;
    size_t cap;

    if (d->phase == ATS_DISC_COMP_OPTS) {
        dst = d->comp_opts;
        dst_len = &d->comp_opts_len;
        cap = sizeof(d->comp_opts);
    } else {
        dst = d->print_opts;
        dst_len = &d->print_opts_len;
        cap = sizeof(d->print_opts);
    }

    size_t n = (reclen < cap) ? reclen : cap;
    memcpy(dst, rec, n);
    *dst_len = (uint8_t)n;
}

static void end_phase_attempt(ats_panel_discovery_t *d, int64_t now_ms)
{
    if (phase_uses_mode_a(d->phase)) {
        /* Deliberately exempt from the retry ladder above. These two are a
         * diagnostic read, not part of the model: a NAK means the panel
         * doesn't have the table, and paying 3 attempts x 20s for each of
         * them would put 80s on every boot to learn something optional.
         * Absent is reported as absent (*_len stays 0) and discovery moves
         * on. */
        advance_phase(d, now_ms);
        return;
    }
    if (d->phase_records > 0) {
        advance_phase(d, now_ms);
        return;
    }
    d->phase_attempt++;
    if (d->phase_attempt >= ATS_DISC_PHASE_MAX_ATTEMPTS) {
        /* Accepted as genuinely empty after 3 attempts. */
        advance_phase(d, now_ms);
        return;
    }
    d->start = 1;
    d->req_attempt = 0;
    d->waiting_retry = true;
    d->retry_until_ms = now_ms + ATS_DISC_EMPTY_RETRY_MS;
}

/* Definitive "no such table" (short frame TYPE 0x47) on the very first
 * request of the 0x17 phase: a panel with the
 * user-memory expansion refuses 0x17 outright, for every request shape.
 * Skip straight to the 0x1D fallback rather than burning the 20s
 * empty-retry budget on a table that will never answer differently
 * (matches an earlier Python client's read_users()). A NAK on a LATER
 * page (after some users were already collected), or on 0x1D itself, is
 * just treated as end-of-data for whatever was already collected. */
static void handle_table_nak(ats_panel_discovery_t *d, int64_t now_ms)
{
    if (d->phase == ATS_DISC_USERS && d->phase_records == 0) {
        start_phase(d, ATS_DISC_USERS_IUM, now_ms);
        return;
    }
    end_phase_attempt(d, now_ms);
}

static bool lookup_word(const ats_panel_discovery_t *d, uint16_t index, char *out, size_t out_cap)
{
    if (index >= ATS_DISC_CUSTOM_WORD_BASE) {
        for (unsigned i = 0; i < d->custom_word_count; i++) {
            if (d->custom_words[i].index == index) {
                copy_bounded(out, out_cap, d->custom_words[i].text, strlen(d->custom_words[i].text));
                return true;
            }
        }
        return false;
    }
    const char *text = ats_words_lookup(index);
    if (text == NULL) {
        return false;
    }
    copy_bounded(out, out_cap, text, strlen(text));
    return true;
}

/* Remembers the word numbers behind a name that could not be rendered, so
 * main.c can log them and the operator can build a word list from the log. */
static void note_missing_words(ats_panel_discovery_t *d, bool is_area, uint16_t number,
                               const uint16_t *idxs, unsigned n)
{
    if (d->missing_count >= ATS_DISC_MAX_MISSING) {
        return;
    }
    ats_disc_missing_t *m = &d->missing[d->missing_count++];
    m->is_area = is_area;
    m->number = number;
    m->word_count = (uint8_t)n;
    memcpy(m->words, idxs, n * sizeof(idxs[0]));
}

/* Joins up to 4 words with spaces. If any word is unknown the whole name
 * falls back to "Zone 3" / "Area 2": a half name ("Door" for both the front
 * and the back door) would be worse than an honest number. */
static void render_name(ats_panel_discovery_t *d, bool is_area, uint16_t number,
                         const uint16_t *idxs, unsigned n,
                         char *out, size_t out_cap)
{
    size_t pos = 0;
    out[0] = '\0';
    for (unsigned i = 0; i < n; i++) {
        char word[ATS_MODEL_NAME_LEN];
        if (!lookup_word(d, idxs[i], word, sizeof(word))) {
            note_missing_words(d, is_area, number, idxs, n);
            snprintf(out, out_cap, "%s %u", is_area ? "Area" : "Zone", (unsigned)number);
            return;
        }
        size_t wlen = strlen(word);

        if (pos > 0) {
            if (pos + 1 >= out_cap) {
                break;
            }
            out[pos++] = ' ';
            out[pos] = '\0';
        }
        size_t space = (out_cap > pos + 1) ? (out_cap - 1 - pos) : 0;
        size_t take = (wlen < space) ? wlen : space;
        memcpy(out + pos, word, take);
        pos += take;
        out[pos] = '\0';
        if (take < wlen) {
            break; /* truncated: no room for more words */
        }
    }
}

/* TABLE=0x38 record: 17 bytes, [SLOT][16 bytes Latin-1
 * text, NUL-padded]. Returns the slot number for paging. */
static uint16_t apply_word_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    if (reclen < 2) {
        return 0;
    }
    uint8_t slot = rec[0];
    if (d->custom_word_count < ATS_DISC_MAX_CUSTOM_WORDS) {
        ats_disc_word_t *w = &d->custom_words[d->custom_word_count++];
        w->index = (uint16_t)(ATS_DISC_CUSTOM_WORD_BASE + slot);
        latin1_to_utf8(rec + 1, (size_t)reclen - 1, w->text, sizeof(w->text));
    }
    return slot;
}

/* TABLE=0x30 record: 24+ bytes. Offsets 0-1 zone
 * number (LE16), 2 type, 3-4 area membership mask (LE16), 5 bit 7
 * `print-unseals` (live 0x96/0x97 change-of-state events), 6/8/10/12
 * name word-index low bytes, 14 the shared high-bits byte (2 bits/slot).
 * Returns the zone number for paging. */
static uint16_t apply_zone_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    if (reclen < 5) {
        return 0;
    }
    uint16_t zone = (uint16_t)(rec[0] | ((uint16_t)rec[1] << 8));
    uint8_t type = rec[2];
    uint16_t area_mask = (uint16_t)(rec[3] | ((uint16_t)rec[4] << 8));
    bool reports_changes = (reclen > 5) && ((rec[5] & 0x80) != 0);
    uint8_t high = (reclen > 14) ? rec[14] : 0;

    static const uint8_t offs[4] = { 6, 8, 10, 12 };
    uint16_t idxs[4];
    unsigned n = 0;
    for (unsigned slot = 0; slot < 4; slot++) {
        if (offs[slot] >= reclen || rec[offs[slot]] == 0) {
            continue;
        }
        idxs[n++] = (uint16_t)((((high >> (2 * slot)) & 0x03) << 8) | rec[offs[slot]]);
    }

    char name[ATS_MODEL_NAME_LEN];
    if (n > 0) {
        render_name(d, false, zone, idxs, n, name, sizeof(name));
    } else {
        name[0] = '\0';
    }
    ats_model_put_zone_config(d->model, zone, name, type, area_mask, reports_changes);
    return zone;
}

/* TABLE=0x31 record: RECLEN varies by panel (30 on
 * the 3001, 43 on the 4001) -- always taken from the response, never
 * hardcoded. Offset 0 area number, 1 name-pointer low byte (0 =
 * unprogrammed slot), 2 its high 2 bits. Returns the area number for
 * paging. */
static uint16_t apply_area_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    if (reclen < 3) {
        return 0;
    }
    uint8_t area = rec[0];
    uint8_t lo = rec[1];
    if (lo == 0) {
        return area; /* unprogrammed slot */
    }
    uint16_t idx = (uint16_t)(((rec[2] & 0x03) << 8) | lo);
    char name[ATS_MODEL_NAME_LEN];
    render_name(d, true, area, &idx, 1, name, sizeof(name));
    ats_model_put_area_config(d->model, area, name);
    return area;
}

/* TABLE=0x17 record: a `TextNullterminated` name field
 * (a 0x04 tag byte, then Latin-1 text, then NUL) at a position that varies
 * per record, so it's found by scanning rather than a fixed offset.
 * Records with no name field are unprogrammed slots. Returns the user id
 * for paging. */
static uint16_t apply_user_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    if (reclen < 2) {
        return 0;
    }
    uint16_t uid = (uint16_t)(rec[0] | ((uint16_t)rec[1] << 8));
    for (uint8_t i = 2; i < reclen; i++) {
        if (rec[i] == 0x04) {
            char name[ATS_MODEL_NAME_LEN];
            latin1_to_utf8(rec + i + 1, (size_t)reclen - i - 1, name, sizeof(name));
            if (name[0] != '\0') {
                ats_model_put_user(d->model, uid, name);
            }
            break;
        }
    }
    return uid;
}

/* TABLE=0x1D record ("ium-user", the user-memory-expansion table):
 * name is a fixed 16-byte Latin-1 field at record
 * offset 19, NUL-padded and hard-truncated by the panel itself. Returns
 * the user id for paging. */
static uint16_t apply_ium_user_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    if (reclen < 2) {
        return 0;
    }
    uint16_t uid = (uint16_t)(rec[0] | ((uint16_t)rec[1] << 8));
    if (reclen > 19) {
        size_t avail = (size_t)reclen - 19;
        size_t take = (avail < 16) ? avail : 16;
        char name[ATS_MODEL_NAME_LEN];
        latin1_to_utf8(rec + 19, take, name, sizeof(name));
        if (name[0] != '\0') {
            ats_model_put_user(d->model, uid, name);
        }
    }
    return uid;
}

static uint16_t apply_record(ats_panel_discovery_t *d, const uint8_t *rec, uint8_t reclen)
{
    switch (d->phase) {
    case ATS_DISC_WORDS:     return apply_word_record(d, rec, reclen);
    case ATS_DISC_ZONES:     return apply_zone_record(d, rec, reclen);
    case ATS_DISC_AREAS:     return apply_area_record(d, rec, reclen);
    case ATS_DISC_USERS:     return apply_user_record(d, rec, reclen);
    case ATS_DISC_USERS_IUM: return apply_ium_user_record(d, rec, reclen);
    default:                 return 0;
    }
}

void ats_panel_discovery_init(ats_panel_discovery_t *d, uint8_t cmd_type,
                               const ats_panel_transport_t *transport,
                               ats_panel_cmd_t *cmd, ats_panel_model_t *model)
{
    memset(d, 0, sizeof(*d));
    d->cmd_type = cmd_type;
    d->transport = *transport;
    d->cmd = cmd;
    d->model = model;
    d->phase = ATS_DISC_WORDS;
}

void ats_panel_discovery_start(ats_panel_discovery_t *d, int64_t now_ms)
{
    start_phase(d, ATS_DISC_WORDS, now_ms);
}

void ats_panel_discovery_on_frame(ats_panel_discovery_t *d, const ats_frame_t *frame, int64_t now_ms)
{
    if (d->done) {
        return;
    }
    if (!ats_panel_cmd_matches(d->cmd, frame->seq)) {
        return; /* nothing outstanding, or not the reply we're waiting for */
    }

    uint8_t table = table_for_phase(d->phase);

    if (!frame->is_long) {
        if (frame->type == ATS_TYPE_TABLE_NOT_FOUND) {
            ats_panel_cmd_release(d->cmd);
            d->req_attempt = 0;
            handle_table_nak(d, now_ms);
            return;
        }
        if (frame->type == ATS_TYPE_ACK) {
            /* Empty page/range: "an empty range
             * gets a bare ACK and no data frame at all." Confirmed live
             * 2026-08-13 to apply uniformly to all four tables, not just
             * the ranged (Mode C) ones the spec text was written about --
             * Mode B zone/user reads past the last record get the same
             * bare ACK. Without this, every phase's tail burned 3x5s of
             * real timeouts (~15s) before the retry logic gave up on its
             * own, needlessly: the panel already told us it's done. */
            ats_panel_cmd_release(d->cmd);
            d->req_attempt = 0;
            end_phase_attempt(d, now_ms);
        }
        /* Any other short frame here isn't a table-read response --
         * ignore and let the timeout govern. */
        return;
    }

    /* Two response shapes: `array:response` (CMD
     * 0x7D, multi-record: [TABLE][RECLEN][record]xN) when several records
     * match, or CMD == TABLE (payload is exactly one whole record, no
     * RECLEN prefix) when exactly one does. Anything else -- including an
     * unsolicited CMD 0x0F event, which backlog handling in a later step
     * will ACK -- isn't this request's answer; ignore without releasing
     * the slot so the real response still gets its full timeout window.
 * */
    const uint8_t *records;
    uint8_t reclen;
    unsigned count;

    if (frame->cmd == 0x7D) {
        if (frame->len < 2 || frame->payload[0] != table || frame->payload[1] == 0) {
            return;
        }
        reclen = frame->payload[1];
        records = &frame->payload[2];
        count = (unsigned)(frame->len - 2) / reclen;
    } else if (frame->cmd == table) {
        if (frame->len == 0) {
            return;
        }
        reclen = frame->len;
        records = frame->payload;
        count = 1;
    } else {
        return;
    }

    ats_panel_cmd_release(d->cmd);
    d->req_attempt = 0;

    if (phase_uses_mode_a(d->phase)) {
        store_option_record(d, records, reclen);
        advance_phase(d, now_ms);
        return;
    }

    if (count == 0) {
        end_phase_attempt(d, now_ms);
        return;
    }

    uint16_t last_index = 0;
    for (unsigned i = 0; i < count; i++) {
        last_index = apply_record(d, records + (size_t)i * reclen, reclen);
    }
    d->phase_records += count;

    if (last_index < d->start) {
        /* Guard against a page that doesn't advance -- would loop forever
         * (mirrors an earlier Python client's read_area_names/read_users). */
        end_phase_attempt(d, now_ms);
        return;
    }
    d->start = (uint16_t)(last_index + 1);
    defer_send(d, now_ms);
}

void ats_panel_discovery_tick(ats_panel_discovery_t *d, int64_t now_ms)
{
    if (d->done) {
        return;
    }

    if (d->pending_send) {
        if (now_ms >= d->pending_until_ms) {
            d->pending_send = false;
            send_request(d, now_ms);
        }
        return;
    }

    if (d->waiting_retry) {
        if (now_ms >= d->retry_until_ms) {
            d->waiting_retry = false;
            defer_send(d, now_ms);
        }
        return;
    }

    if (ats_panel_cmd_check_timeout(d->cmd, now_ms)) {
        d->req_attempt++;
        /* One shot for the mode-A option reads, same reasoning as
         * end_phase_attempt()'s exemption: silence there costs 5s, not 15s,
         * and never delays the model. */
        unsigned max_attempts = phase_uses_mode_a(d->phase) ? 1 : ATS_DISC_REQ_MAX_ATTEMPTS;
        if (d->req_attempt >= max_attempts) {
            d->req_attempt = 0;
            /* Genuine silence (not the normal end-of-table bare-ACK signal,
             * which on_frame() already handles directly) after retrying --
             * treat the same as a definitively empty page: this is what
             * actually being queried too soon after a previous session
             * looks like, a real failure case, not the normal
             * end-of-table path (that's the ACK in on_frame(), confirmed
             * live 2026-08-13 -- see its own comment). */
            end_phase_attempt(d, now_ms);
        } else {
            defer_send(d, now_ms);
        }
    }
}
