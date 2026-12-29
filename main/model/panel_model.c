#include "panel_model.h"

#include <string.h>

void ats_model_init(ats_panel_model_t *m)
{
    memset(m, 0, sizeof(*m));
}

static void copy_name(char *out, const char *name)
{
    if (name == NULL) {
        out[0] = '\0';
        return;
    }
    size_t n = strlen(name);
    if (n > ATS_MODEL_NAME_LEN - 1) {
        n = ATS_MODEL_NAME_LEN - 1;
    }
    memcpy(out, name, n);
    out[n] = '\0';
}

ats_model_zone_t *ats_model_find_zone(ats_panel_model_t *m, uint16_t number)
{
    for (unsigned i = 0; i < m->zone_count; i++) {
        if (m->zones[i].number == number) {
            return &m->zones[i];
        }
    }
    return NULL;
}

ats_model_area_t *ats_model_find_area(ats_panel_model_t *m, uint8_t number)
{
    for (unsigned i = 0; i < m->area_count; i++) {
        if (m->areas[i].number == number) {
            return &m->areas[i];
        }
    }
    return NULL;
}

ats_model_user_t *ats_model_find_user(ats_panel_model_t *m, uint16_t id)
{
    for (unsigned i = 0; i < m->user_count; i++) {
        if (m->users[i].id == id) {
            return &m->users[i];
        }
    }
    return NULL;
}

bool ats_model_put_zone_config(ats_panel_model_t *m, uint16_t number, const char *name,
                                uint8_t type, uint16_t area_mask, bool reports_changes)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        if (m->zone_count >= ATS_MODEL_MAX_ZONES) {
            return false;
        }
        z = &m->zones[m->zone_count++];
        memset(z, 0, sizeof(*z));
        z->number = number;
    }
    copy_name(z->name, name);
    z->type = type;
    z->area_mask = area_mask;
    z->reports_changes = reports_changes;
    return true;
}

bool ats_model_put_area_config(ats_panel_model_t *m, uint8_t number, const char *name)
{
    ats_model_area_t *a = ats_model_find_area(m, number);
    if (a == NULL) {
        if (m->area_count >= ATS_MODEL_MAX_AREAS) {
            return false;
        }
        a = &m->areas[m->area_count++];
        memset(a, 0, sizeof(*a));
        a->number = number;
        /* Enabled until ats_model_apply_area_enable() says otherwise. The
         * memset above would leave it false, and a discovery that finished
         * before anything applied the masks would then publish nothing at
         * all -- an area silently missing is a worse failure than an unused
         * one showing up. */
        a->enabled = true;
    }
    copy_name(a->name, name);
    return true;
}

bool ats_model_put_user(ats_panel_model_t *m, uint16_t id, const char *name)
{
    ats_model_user_t *u = ats_model_find_user(m, id);
    if (u == NULL) {
        if (m->user_count >= ATS_MODEL_MAX_USERS) {
            return false;
        }
        u = &m->users[m->user_count++];
        memset(u, 0, sizeof(*u));
        u->id = id;
    }
    copy_name(u->name, name);
    return true;
}

ats_model_output_t *ats_model_find_output(ats_panel_model_t *m, uint8_t number)
{
    for (unsigned i = 0; i < m->output_count; i++) {
        if (m->outputs[i].number == number) {
            return &m->outputs[i];
        }
    }
    return NULL;
}

bool ats_model_put_output_config(ats_panel_model_t *m, uint8_t number)
{
    ats_model_output_t *o = ats_model_find_output(m, number);
    if (o != NULL) {
        return true; /* already configured -- nothing else to update, outputs have no other config field */
    }
    if (m->output_count >= ATS_MODEL_MAX_OUTPUTS) {
        return false;
    }
    o = &m->outputs[m->output_count++];
    memset(o, 0, sizeof(*o));
    o->number = number;
    return true;
}

/* exactly two of the four documented status byte values
 * mean "Active" (0x01 non-inverted, 0x02 inverted) and two mean "Normal"
 * (0x00, 0x03) -- classifying membership in the Active pair works without
 * knowing which type a given output is configured as. An unrecognized byte
 * leaves `active` unchanged rather than guessing (this project's own
 * never-guess-a-decode discipline), but still updates last_seen_ms/status --
 * something real was read, even if this decode can't yet say what it means. */
static bool output_status_is_active(uint8_t status_byte, bool *out)
{
    if (status_byte == 0x01 || status_byte == 0x02) {
        *out = true;
        return true;
    }
    if (status_byte == 0x00 || status_byte == 0x03) {
        *out = false;
        return true;
    }
    return false;
}

bool ats_model_apply_output_status(ats_panel_model_t *m, uint8_t number, uint8_t status_byte, int64_t now_ms)
{
    ats_model_output_t *o = ats_model_find_output(m, number);
    if (o == NULL) {
        return false;
    }
    o->status = status_byte;
    bool active;
    if (output_status_is_active(status_byte, &active) && active != o->active) {
        o->active = active;
        o->last_change_ms = now_ms;
    }
    o->last_seen_ms = now_ms;
    o->source = ATS_MODEL_SOURCE_POLL;
    return true;
}

/* True if any zone belonging to `area_number` is currently in alarm. */
static bool any_zone_in_area_alarmed(const ats_panel_model_t *m, uint8_t area_number)
{
    if (area_number < 1 || area_number > 16) {
        return false;
    }
    uint16_t bit = (uint16_t)(1u << (area_number - 1));
    for (unsigned i = 0; i < m->zone_count; i++) {
        if (m->zones[i].alarm && (m->zones[i].area_mask & bit) != 0) {
            return true;
        }
    }
    return false;
}

/* Pushes a zone's alarm state up to every area it belongs to.
 *
 * Without this an area could only become `alarm` through a POLL of its status
 * byte -- and `poll_area_s` is 0 by default, so on an ordinary install nothing
 * polls during an alarm and the area never reported `triggered` at all. Caught
 * on the ATS2001 2026-08-27: the zone's own alarm entity went unsafe while the
 * area sat at `armed_away` throughout.
 *
 * Raising is unconditional; clearing is a recompute, because a common-area
 * zone belongs to several areas and an area can hold several zones -- one
 * zone restoring does not end the area's alarm if another is still in it. The
 * poll stays authoritative either way: its bit 0 writes the field directly. */
static void propagate_zone_alarm_to_areas(ats_panel_model_t *m, const ats_model_zone_t *z, int64_t now_ms)
{
    for (unsigned i = 0; i < m->area_count; i++) {
        ats_model_area_t *a = &m->areas[i];
        if (a->number < 1 || a->number > 16) {
            continue;
        }
        if ((z->area_mask & (uint16_t)(1u << (a->number - 1))) == 0) {
            continue;
        }
        bool want = z->alarm ? true : any_zone_in_area_alarmed(m, a->number);
        if (a->alarm != want) {
            a->alarm = want;
            a->last_change_ms = now_ms;
        }
    }
}

bool ats_model_set_zone_alarm(ats_panel_model_t *m, uint16_t number, bool alarm, int64_t now_ms)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    z->alarm = alarm;
    z->alarm_since_ms = alarm ? now_ms : 0;
    z->last_change_ms = now_ms;
    z->last_seen_ms = now_ms;
    z->source = ATS_MODEL_SOURCE_EVENT;
    propagate_zone_alarm_to_areas(m, z, now_ms);
    return true;
}

bool ats_model_seed_zone_alarm(ats_panel_model_t *m, uint16_t number, bool alarm, int64_t since_ms)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    z->alarm = alarm;
    z->alarm_since_ms = alarm ? since_ms : 0;
    /* A latch restored across enter_discovery()'s wipe has to reach the area
     * too, or the zone entity comes back unsafe while its area reads armed. */
    propagate_zone_alarm_to_areas(m, z, z->last_change_ms);
    return true;
}

bool ats_model_set_zone_open(ats_panel_model_t *m, uint16_t number, bool open, int64_t now_ms)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    if (z->open != open) {
        z->open = open;
        z->last_change_ms = now_ms;
    }
    z->last_seen_ms = now_ms;
    z->source = ATS_MODEL_SOURCE_EVENT;
    return true;
}

bool ats_model_set_zone_tamper(ats_panel_model_t *m, uint16_t number, bool tamper, int64_t now_ms)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    if (z->tamper != tamper) {
        z->tamper = tamper;
        z->last_change_ms = now_ms;
    }
    z->last_seen_ms = now_ms;
    z->source = ATS_MODEL_SOURCE_EVENT;
    return true;
}

bool ats_model_set_zone_bypassed(ats_panel_model_t *m, uint16_t number, bool bypassed, int64_t now_ms)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    if (z->bypassed != bypassed) {
        z->bypassed = bypassed;
        z->last_change_ms = now_ms;
    }
    z->last_seen_ms = now_ms;
    z->source = ATS_MODEL_SOURCE_EVENT;
    return true;
}

bool ats_model_set_area_armed(ats_panel_model_t *m, uint8_t number, bool armed, int64_t now_ms)
{
    ats_model_area_t *a = ats_model_find_area(m, number);
    if (a == NULL) {
        return false;
    }
    a->armed = armed;
    /* `0x0B area-armed` fires at the START of the exit
     * period (Confirmed), so an arm event means "arming",
     * not "armed". Setting it here is what puts the area into the unsettled
     * state the follow poll then resolves -- the panel announces no end to an
     * exit delay, so without this nothing would ever ask. On an area with no
     * exit delay programmed this shows a brief `arming` until the first follow
     * poll (due immediately) clears it, which is the lesser of the two
     * available errors; the alternative publishes `armed_away` first and
     * flips to `arming` after. Disarming ends any exit period by definition. */
    a->exit_time = armed;
    if (!armed) {
        /* Disarming ends an entry delay by definition. Without this the
         * poll-written entry_time would stick until the next area poll,
         * which on a default install is the next reconnect. */
        a->entry_time = false;
    }
    a->last_change_ms = now_ms;
    a->last_seen_ms = now_ms;
    a->source = ATS_MODEL_SOURCE_EVENT;
    return true;
}

bool ats_model_set_area_alarm(ats_panel_model_t *m, uint8_t number, bool alarm, int64_t now_ms)
{
    ats_model_area_t *a = ats_model_find_area(m, number);
    if (a == NULL) {
        return false;
    }
    /* Same rule as everywhere else: an area is in alarm if the panel says so
     * OR any of its own zones is. So a cancel event clears the panel-level
     * component and recomputes -- it cannot pull the area below its zones.
     *
     * This matters because event delivery order is not guaranteed (the design notes
     *  record a ~24 s inversion on this panel). If 0x50 arrives before
     * the 0x02 that restores the zone, a hard clear would leave the area
     * saying clear while the zone still says in alarm, and nothing would
     * reconcile them until the next zone event. */
    bool want = alarm ? true : any_zone_in_area_alarmed(m, number);
    if (a->alarm != want) {
        a->alarm = want;
        a->last_change_ms = now_ms;
    }
    a->last_seen_ms = now_ms;
    a->source = ATS_MODEL_SOURCE_EVENT;
    return true;
}

bool ats_model_apply_zone_status(ats_panel_model_t *m, uint16_t number, uint8_t status_byte, int64_t now_ms)
{
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    bool old_open = z->open;
    bool old_tamper = z->tamper;
    bool old_bypassed = z->bypassed;
    bool old_alarm = z->alarm;
    z->status = status_byte;
    /* the design's decode table, matched by exact value -- NOT
     * `status_byte & 0x04`. the design notes: 0x67 == 0x63 | 0x04 makes
     * bit 2 *look* like a bypass flag, but an open bypassed zone has never
     * been captured, so the bit-level reading is inference, not a confirmed
     * fact -- only the exact value 0x67 is. Matching the bit would guess at
     * an unconfirmed 0x47 case; matching the value fails honestly instead
     * (reports bypassed=false, a wrong reading that shows up in testing
     * rather than a wrong assumption baked into the decode). */
    /* The latched-alarm column (0x42/0x62/0x63),
     * confirmed generically on the ATS2001 2026-08-25 across a type-0x05
     * 24-hour zone and a type-0x0D door, after the type-0x43 fire zone.
     * High nibble = current contact, low nibble = condition class.
     *
     * 0x63 is the ONLY value permitted to clear .alarm. 0x62 means the
     * contact is back to normal while the alarm is STILL LATCHED in panel
     * memory; reading it as "restored" silently drops a live fire or
     * hold-up alarm during a routine resynchronisation, which is the one
     * failure direction this decode must not have.
     *
     * 0x43 (open, class normal) deliberately does NOT clear the latch
     * either, even though the grid says a latched open zone reads 0x42.
     * That inference is sound but untested, and the asymmetry costs only
     * a stale ON until the next poll returns 0x63 -- whereas guessing
     * wrong in the other direction costs a dropped alarm. */
    switch (status_byte) {
    case 0x63: z->open = false; z->tamper = false; z->bypassed = false; z->alarm = false; break; /* normal/closed, alarm clear */
    case 0x43: z->open = true;  z->tamper = false; z->bypassed = false; break; /* open, alarm untouched */
    case 0x42: z->open = true;  z->tamper = false; z->bypassed = false; z->alarm = true; break; /* open AND latched in alarm */
    case 0x62: z->open = false; z->tamper = false; z->bypassed = false; z->alarm = true; break; /* contact restored, STILL latched */
    case 0x67: z->bypassed = true; z->open = false; z->tamper = false; break; /* bypassed (closed) */
    case 0x21: z->tamper = true; break; /* tamper active; open/bypassed state unstated -- leave as-is */
    default: break; /* 0x23 not-programmed, or an unconfirmed byte -- raw status recorded above only */
    }
    if (z->alarm != old_alarm) {
        /* A poll that RAISES the latch never witnessed the transition --
         * the panel latched it at some earlier, unknown moment, possibly
         * before this session existed. 0 is alarm_since_ms's own documented
         * "seeded, not witnessed" value (D7), and is also what it means
         * once .alarm is false, so both directions land on 0. Only moved on
         * a transition, so a 0x42/0x62 poll that merely reconfirms an alarm
         * this session DID witness leaves the real timestamp intact. */
        z->alarm_since_ms = 0;
    }
    if (z->open != old_open || z->tamper != old_tamper || z->bypassed != old_bypassed ||
        z->alarm != old_alarm) {
        z->last_change_ms = now_ms;
    }
    z->last_seen_ms = now_ms;
    z->source = ATS_MODEL_SOURCE_POLL;
    return true;
}

bool ats_model_apply_area_status(ats_panel_model_t *m, uint8_t number, uint8_t status_byte, int64_t now_ms)
{
    ats_model_area_t *a = ats_model_find_area(m, number);
    if (a == NULL) {
        return false;
    }
    bool old_armed = a->armed;
    bool old_exit = a->exit_time;
    bool old_entry = a->entry_time;
    bool old_alarm = a->alarm;
    a->status = status_byte;
    a->armed = (status_byte & 0x80) != 0;
    /* Bit 3 = `exit-time`, Confirmed on the ATS2001
     * 2026-08-27 by the pair 0x88 (exit delay running) / 0x80 (expired)
     * inside one arming cycle, every other input held constant.
     *
     * Bit 4 = `entry-time`, Confirmed 2026-08-27 by elimination against the
     * vendor's own field list: an entry delay read exactly three bits
     * (7, 4, 1), and since `entry-time` and `console-warning` are separate
     * fields, bit 4 cannot be the latter without the former failing to set
     * during the one condition it names.
     *
     * Bit 0 = an alarm condition outstanding in this area. Held back until
     * 2026-08-27 because every earlier sample came from a DISARMED area, so
     * `alarms` and `local-alarms` were unseparated and deriving HA's
     * `triggered` from it risked under-reporting a burglary in an armed one.
     * That is now measured and did not happen: an armed-area intrusion read
     * `0x83`, bit 0 set. Which of the two vendor names the bit carries is
     * still unknown and no longer matters -- the behaviour the product needs
     * is confirmed in both armed and disarmed areas, and for tampers as well
     * as zone alarms.
     *
     * Bits 1/2 (`active-zones`, `inhibited-zones`) are Confirmed too but the
     * model has no field for them; they stay in the raw `status` byte. */
    a->exit_time = (status_byte & 0x08) != 0;
    a->entry_time = (status_byte & 0x10) != 0;
    /* OR, not assignment. Bit 0 is the panel's own view and is authoritative
     * for raising, but it must never CLEAR an area whose own zones are still
     * latched in our model -- that would leave the area entity saying "clear"
     * while its zone entities say "in alarm", and nothing would reconcile them
     * until the next zone event. The under-report is the direction that
     * matters, same as everywhere else in this decode.
     *
     * Safe against the opposite error (a stale zone latch holding an area
     * alarmed forever) because the zone sweep runs to completion before the
     * area sweep starts, so by the time this executes every zone's latch in
     * this model has just been re-read from the panel. */
    a->alarm = ((status_byte & 0x01) != 0) || any_zone_in_area_alarmed(m, a->number);
    if (a->armed != old_armed || a->exit_time != old_exit ||
        a->entry_time != old_entry || a->alarm != old_alarm) {
        a->last_change_ms = now_ms;
    }
    a->last_seen_ms = now_ms;
    a->source = ATS_MODEL_SOURCE_POLL;
    return true;
}

uint16_t ats_model_area_zone_mask(const ats_panel_model_t *m)
{
    uint16_t mask = 0;
    for (unsigned i = 0; i < m->zone_count; i++) {
        mask |= m->zones[i].area_mask;
    }
    return mask;
}

void ats_model_apply_area_enable(ats_panel_model_t *m, uint16_t force_on, uint16_t force_off)
{
    uint16_t derived = ats_model_area_zone_mask(m);
    uint16_t effective = (uint16_t)((derived | force_on) & (uint16_t)~force_off);
    for (unsigned i = 0; i < m->area_count; i++) {
        uint8_t n = m->areas[i].number;
        /* Area numbers outside 1..16 have no bit to consult. Keep them
         * enabled rather than guessing -- the failure direction that hides a
         * real area is worse than the one that shows an unused one. */
        m->areas[i].enabled = (n >= 1 && n <= 16)
                                   ? ((effective & (uint16_t)(1u << (n - 1))) != 0)
                                   : true;
    }
}

bool ats_model_area_is_settled(const ats_model_area_t *a)
{
    return !(a->armed && a->exit_time);
}

bool ats_model_zone_number_range(const ats_panel_model_t *m, uint16_t *lowest, uint16_t *highest)
{
    if (m->zone_count == 0) {
        return false;
    }
    uint16_t lo = m->zones[0].number;
    uint16_t hi = m->zones[0].number;
    for (unsigned i = 1; i < m->zone_count; i++) {
        if (m->zones[i].number < lo) {
            lo = m->zones[i].number;
        }
        if (m->zones[i].number > hi) {
            hi = m->zones[i].number;
        }
    }
    *lowest = lo;
    *highest = hi;
    return true;
}

bool ats_model_set_zone_eol(ats_panel_model_t *m, uint16_t number, float eol_kohm, int64_t now_ms)
{
    (void)now_ms;
    ats_model_zone_t *z = ats_model_find_zone(m, number);
    if (z == NULL) {
        return false;
    }
    z->eol_known = true;
    z->eol_kohm = eol_kohm;
    return true;
}

void ats_model_set_supply(ats_panel_model_t *m, int32_t supply_mv, int32_t supply_ma)
{
    m->supply_known = true;
    m->supply_mv = supply_mv;
    m->supply_ma = supply_ma;
}

ats_model_fault_t *ats_model_find_fault(ats_panel_model_t *m, ats_fault_family_t family, uint8_t subject)
{
    for (unsigned i = 0; i < m->fault_count; i++) {
        if (m->faults[i].family == family && m->faults[i].subject == subject) {
            return &m->faults[i];
        }
    }
    return NULL;
}

bool ats_model_set_fault(ats_panel_model_t *m, ats_fault_family_t family, uint8_t subject,
                          bool active, int64_t now_ms)
{
    ats_model_fault_t *f = ats_model_find_fault(m, family, subject);
    if (f == NULL) {
        if (m->fault_count >= ATS_MODEL_MAX_FAULTS) {
            return false;
        }
        f = &m->faults[m->fault_count++];
        memset(f, 0, sizeof(*f));
        f->family = family;
        f->subject = subject;
    }
    if (f->active != active) {
        f->since_ms = now_ms;
    }
    f->active = active;
    return true;
}
