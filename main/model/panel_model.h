#pragma once

/* Single in-memory panel model. Populated by discovery
 * (panel_discovery.c) and, in later steps, kept live by
 * panel_events/polling.
 *
 * No locking yet, deliberately: only the panel task touches this until a
 * second task (mqtt/web) is added in a later step, at which point this
 * needs the mutex the spec calls for. Adding it now would be dead code.
 *
 * Portable C, no ESP-IDF dependency, host-testable.
 */

#include <stdbool.h>
#include <stdint.h>

#include "fault_vocab.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Capacity: "well above the observed 25 zones / 16 area
 * slots, and cheap." */
#define ATS_MODEL_MAX_ZONES 128
#define ATS_MODEL_MAX_AREAS 16
#define ATS_MODEL_MAX_USERS 64
#define ATS_MODEL_NAME_LEN  33

/* Outputs ("uitgangen") -- config-driven, not panel-
 * discovered (no confirmed decode of `0x3B output:record`'s `inactive`
 * flag exists, so there is no way to enumerate them from the panel itself
 * -- app_config.h's output_list is operator-entered). 32 is generous: real
 * captures have shown output 32 in use (analysis of a Titan trace,
 * 2026-09-02), and the protocol's own OUT field is a single byte so 255 is
 * the hard ceiling regardless. app_config.h reuses this same constant for
 * its own output_list array, so the two can never disagree about the cap. */
#define ATS_MODEL_MAX_OUTPUTS 32

/* Device faults (mains/battery/fuse/tamper/offline on a DGP/HLL expander,
 * the panel itself, or a RAS keypad) -- "Panel status" plan, 2026-08-28.
 * Worst case the DGP presence sweep finds all ATS_DIAG_MAX_DEVICES=16 slots
 * present, each ensuring 5 dgp_* families (80), plus 16 RAS keypads each
 * ensuring ras_tamper (16); the hll_* families and ras_offline are
 * event-only (no presence sweep) and realistically rare. 128 is comfortably
 * above that worst case and still cheap (sizeof(ats_model_fault_t) * 128 is
 * a few KB). */
#define ATS_MODEL_MAX_FAULTS 128

/* What last substantiated a zone/area's runtime fields -- the design's
 *  `source` (event/poll/seed/none). NONE means discovery has never
 * been followed by even the startup poll seed (should not persist past
 * READY). POLL covers both the once-at-READY seed and any later re-poll
 * (scheduled or manual "Poll now") -- the web layer, not the model,
 * distinguishes "boot seed" from "polled Ns ago" by combining this with
 * whether periodic polling is configured, since the model has no
 * reason to know about poll intervals. */
typedef enum {
    ATS_MODEL_SOURCE_NONE = 0,
    ATS_MODEL_SOURCE_POLL,
    ATS_MODEL_SOURCE_EVENT,
} ats_model_source_t;

typedef struct {
    uint16_t number;
    char     name[ATS_MODEL_NAME_LEN]; /* rendered from the word table */
    uint8_t  type;                     /* enum */
    uint16_t area_mask;                /* bit n = area n+1; 0 = 24-hour zone */
    bool     reports_changes;          /* zone record offset 5 bit 7, `print-unseals`:
 * true if this zone
                                         * emits live 0x96/0x97 open/close events. */

    /* Runtime fields -- not touched by discovery (config only), populated
     * by panel_events/polling in a later step. */
    uint8_t  status;
    bool     open, alarm, tamper, bypassed;
    int64_t  last_change_ms; /* last actual state TRANSITION -- unchanged by a poll/event that reconfirms the same value */
    int64_t  last_seen_ms;   /* last time this zone's state was SUBSTANTIATED at all, changed or not -- the design's Freshness age */
    ats_model_source_t source;
    /* Publisher bookkeeping, not panel state: what the design's staleness horizon
     * last published for this zone. Lives here so the periodic sweep can
     * detect the transition without a parallel table keyed on zone number --
     * which would inherit the 128-zone ceiling the alarm latch was
     * deliberately built to avoid (the ATS4001 rig numbers a zone 200). */
    bool     published_stale;

    int64_t  alarm_since_ms; /* when .alarm became true, same clock as last_change_ms; 0 = SEEDED --
                              * a rediscovery snapshot, an NVS restore, or a backlog event -- meaning
                              * this session never witnessed the transition itself. Meaningless while.
 * alarm is false. the alarm-latch design. */

    /* End-of-line resistance, kOhm -- panel_diag.c's on-demand/boot
     * diagnostic read (CMD 0x25 TABLE=0x72). Cable
     * health, not a live panel field: no last_change_ms/source of its own,
     * just "known or not" -- a diagnosis run overwrites it unconditionally
     * when known, same as the supply reading below. */
    bool     eol_known;
    float    eol_kohm;
} ats_model_zone_t;

typedef struct {
    uint8_t  number;
    char     name[ATS_MODEL_NAME_LEN];

    /* Whether this area is in use at all. False areas
     * are polled by nothing, published to nothing, and fall out of the
     * retained-topic set so that change's cleanup removes their entities. Set by
     * ats_model_apply_area_enable() after every discovery; true until then,
     * so an area is never silently invisible just because nobody has called
     * it yet. */
    bool     enabled;

    /* Runtime fields, same caveat as ats_model_zone_t. */
    uint8_t  status; /* raw; bit 7 = armed */
    bool     armed, alarm, exit_time, entry_time;
    int64_t  last_change_ms; /* same "transition only" meaning as the zone field above */
    int64_t  last_seen_ms;
    ats_model_source_t source;
} ats_model_area_t;

typedef struct {
    uint16_t id;
    char     name[ATS_MODEL_NAME_LEN];
} ats_model_user_t;

/* One output ("uitgang") -- config-driven (this header's
 * own top comment), no name/type of any kind, just a number. `active`
 * classifies the raw poll/ACK status byte into a type-agnostic bool: the design's
 * table has exactly two "Active" encodings (0x01 non-inverted, 0x02
 * inverted) and two "Normal" ones (0x00, 0x03) -- ats_model_apply_output_status()
 * below tests membership in that pair, so the caller never needs to know
 * (or guess) whether a given output is configured inverted. */
typedef struct {
    uint8_t  number;
    uint8_t  status;    /* raw byte -- 0x00-0x03 documented, others unrecognized */
    bool     active;
    int64_t  last_change_ms;
    int64_t  last_seen_ms;
    ats_model_source_t source; /* always POLL -- ats_model_apply_output_status()'s own doc comment */
} ats_model_output_t;

/* One device fault (family, subject) pair -- fault_vocab.h's curated table
 * is what turns a live event into a call to ats_model_set_fault() below.
 * `announced` tracks whether MQTT discovery has been published for this
 * pair yet (mqtt_publisher.c's job, not this module's) -- created once,
 * never retracted: DGP/expander reconfiguration is rare and out of scope
 * for this plan (documented scope cut, "Panel status" plan). */
typedef struct {
    ats_fault_family_t family;
    uint8_t              subject; /* DATA4 -- device number */
    bool                 active;
    int64_t              since_ms;
    bool                 announced;
} ats_model_fault_t;

typedef struct {
    ats_model_zone_t zones[ATS_MODEL_MAX_ZONES];
    unsigned          zone_count;

    ats_model_area_t  areas[ATS_MODEL_MAX_AREAS];
    unsigned           area_count;

    ats_model_user_t  users[ATS_MODEL_MAX_USERS];
    unsigned           user_count;

    ats_model_fault_t faults[ATS_MODEL_MAX_FAULTS];
    unsigned           fault_count;

    ats_model_output_t outputs[ATS_MODEL_MAX_OUTPUTS];
    unsigned             output_count;

    /* Panel supply reading, panel_diag.c's on-demand/boot diagnostic read
     * (CMD 0x25 TABLE=0x72). current_ma reads exactly 0
     * with mains disconnected while the panel keeps running, so
     * `supply_ma == 0` is the "on battery" signal -- confirmed on the 4001,
     * carried from an earlier Python client's own finding. */
    bool     supply_known;
    int32_t  supply_mv;
    int32_t  supply_ma;
} ats_panel_model_t;

void ats_model_init(ats_panel_model_t *m);

/* Adds a new zone, or updates an existing one's config fields (name, type,
 * area_mask, reports_changes) in place. Runtime fields (open/alarm/tamper/
 * bypassed/status/last_change_ms) are left untouched either way -- discovery
 * only knows config, never live state. Returns false (no change made) if
 * `number` is new and the model is already at ATS_MODEL_MAX_ZONES. */
bool ats_model_put_zone_config(ats_panel_model_t *m, uint16_t number, const char *name,
                                uint8_t type, uint16_t area_mask, bool reports_changes);

/* Same contract as above, for areas. */
bool ats_model_put_area_config(ats_panel_model_t *m, uint8_t number, const char *name);

/* Users have no other config fields to preserve -- add or overwrite the name. */
bool ats_model_put_user(ats_panel_model_t *m, uint16_t id, const char *name);

/* Adds an output, config-driven (this header's own top comment on
 * ats_model_output_t) -- a no-op if `number` already exists. Returns false
 * if new and the model is already at ATS_MODEL_MAX_OUTPUTS. */
bool ats_model_put_output_config(ats_panel_model_t *m, uint8_t number);

ats_model_zone_t *ats_model_find_zone(ats_panel_model_t *m, uint16_t number);
ats_model_area_t *ats_model_find_area(ats_panel_model_t *m, uint8_t number);
ats_model_user_t *ats_model_find_user(ats_panel_model_t *m, uint16_t id);
ats_model_output_t *ats_model_find_output(ats_panel_model_t *m, uint8_t number);

/* Runtime updates, driven by live events (panel_events.c)
 * -- never by backlog/history (replaying old events
 * into current state is the one bug this design must not have). Both are
 * no-ops (return false) if `number` wasn't seen at discovery -- there's no
 * config to attach live state to, and events never fabricate a zone/area
 * that wasn't already known. */
bool ats_model_set_zone_alarm(ats_panel_model_t *m, uint16_t number, bool alarm, int64_t now_ms);
bool ats_model_set_area_armed(ats_panel_model_t *m, uint8_t number, bool armed, int64_t now_ms);

/* Clears (or sets) an area's outstanding-alarm flag from a live event.
 *
 * This exists because `alarm` and `entry_time` are written by the POLL, and
 * on a default install (`poll_area_s = 0`) the only poll after the startup
 * sweep is the next reconnect. Without an event-driven way out, one alarm
 * would leave an area published as `triggered` for hours. `0x50`
 * burglar-cancel (a generic alarm-cancel despite the name)
 * and `0x4D` disarmed-after/during-alarm are the two the panel
 * actually emits when an alarm ends, and both carry DATA4 = area.
 *
 * `alarm = false` is a RECOMPUTE, not a forced clear: the one rule everywhere
 * is that an area is in alarm if the panel says so OR any of its own zones is,
 * so a cancel cannot pull an area below its zones. Event delivery order is not
 * guaranteed (a ~24 s inversion is on record), and a hard clear arriving before
 * the zone's own restore would leave the two contradicting each other with
 * nothing to reconcile them. */
bool ats_model_set_area_alarm(ats_panel_model_t *m, uint8_t number, bool alarm, int64_t now_ms);

/* Sets .alarm WITHOUT claiming this session witnessed the transition: leaves
 * source, last_seen_ms and last_change_ms untouched (only alarm_since_ms
 * moves, to `since_ms` -- pass 0 for "unknown/seeded", matching
 * alarm_since_ms's own documented meaning). For the rediscovery/NVS seed
 * and for backlog reconciliation (the alarm-latch design). Routing a
 * seed through ats_model_set_zone_alarm() instead would make /status
 * report "source: event, 0s ago" for an alarm this session never saw --
 * the design's honesty rule is the whole point. Same
 * no-op-if-unknown-zone contract as every other model mutator. */
bool ats_model_seed_zone_alarm(ats_panel_model_t *m, uint16_t number, bool alarm, int64_t since_ms);

/* Applies a live 0x96/0x97 zone change-of-state event
 *  to zone `number`'s `open` field. Same no-op-if-unknown contract as
 * ats_model_set_zone_alarm(), but --
 * `last_change_ms` only moves when `open` actually changes, not on every
 * call, since a zone can receive the same state twice (e.g. a duplicate
 * 0x96 from panel-side pacing). Caller (panel_events.c) must never invoke
 * this for a backlog event; the existing is_live gate already ensures that. */
bool ats_model_set_zone_open(ats_panel_model_t *m, uint16_t number, bool open, int64_t now_ms);

/* Applies a live 0x06/0x07 zone-bypassed/zone-uninhibited event
 *  to zone `number`'s `bypassed` field. Same contract as
 * ats_model_set_zone_open(): no-op on an unknown zone, `last_change_ms`
 * only moves on a real transition. This is what actually closes the loop a
 * bypass action starts -- CMD 0x02 action 0x03/0x04 (panel_control.c) has
 * no direct completion signal of its own; like arm/disarm, the panel's own
 * live event afterward is the confirmation, for both an MQTT-triggered
 * bypass and one done at the keypad. */
bool ats_model_set_zone_bypassed(ats_panel_model_t *m, uint16_t number, bool bypassed, int64_t now_ms);

/* Applies a live 0x01/0x03 zone-in-fault / zone-fault-restored event to zone
 * `number`'s `tamper` field. Same contract as ats_model_set_zone_open().
 *
 * This is the live tamper path the project notes carried as an open question from
 * 2026-08-15 to 2026-08-27 ("whether a zone-contact-tamper live event code
 * exists at all"). Measured on the ATS2001: sabotaging zone 1 emitted `0x0001`
 * and a poll held during the fault read `0x21`, the same byte the design notes already
 * decodes as tamper.
 *
 * The vendor calls it "fault", not "tamper", and it may well cover conditions
 * beyond a tamper (an open circuit as well as a short). Wiring it to `tamper`
 * anyway is safe because the poll is authoritative and self-correcting: `0x63`
 * clears the flag, so a fault that turns out not to be a tamper is corrected
 * by the next status read rather than latching a wrong value forever. */
bool ats_model_set_zone_tamper(ats_panel_model_t *m, uint16_t number, bool tamper, int64_t now_ms);

/* Applies one zone-status byte from a CMD 0x09/0x0A poll
 *  to zone `number` -- open/tamper/bypassed AND the latched `alarm`
 * for the confirmed byte values, always the raw `status` byte regardless.
 * `last_change_ms` only moves if one of those four actually changed, not on
 * every poll. No-op if `number` isn't a known zone (a
 * queried range covers many unprogrammed slots too).
 *
 * This is the latch's RECOVERY path (the alarm-latch design, selected
 * over the rejected NVS Stage 4): the panel is authoritative, so the
 * ordinary startup/reconnect seed poll re-establishes `.alarm` after
 * enter_discovery()'s model wipe, the same way it already re-establishes
 * open/tamper/bypassed. Only 0x63 may CLEAR the latch -- see the decode
 * comment in the .c for why 0x62 and 0x43 deliberately may not.
 *
 * A poll that raises `.alarm` sets `alarm_since_ms = 0` (seeded, not
 * witnessed) because the panel latched at an unknown earlier moment; a poll
 * that merely reconfirms an alarm the event path already witnessed leaves
 * the real timestamp alone. Unlike the event path this never feeds the
 * notification engine: a latch discovered by polling
 * is existing state, not a fresh alarm, and must not raise an alert. */
bool ats_model_apply_zone_status(ats_panel_model_t *m, uint16_t number, uint8_t status_byte, int64_t now_ms);

/* Applies one area-status byte from a CMD 0x60/0x61 poll
 *  to area `number` -- bit 7 is `armed`, confirmed; the rest of the
 * byte is stored raw but not otherwise interpreted. Same last_change_ms
 * and no-op-if-unknown rules as ats_model_apply_zone_status. */
bool ats_model_apply_area_status(ats_panel_model_t *m, uint8_t number, uint8_t status_byte, int64_t now_ms);

/* Applies one output-status byte from a CMD 0x66/0x67 poll,
 * OR a synthesized 0x01/0x00 for an optimistic update after a
 * SET/RESET control ACK (main.c's on_control_result -- there is no separate
 * "set active" entry point, this is deliberately the one path both use, so
 * they can never classify the same byte differently). Returns false if
 * `number` is not a known output (put_output_config wasn't called for it) --
 * same no-op-if-unknown contract as the zone/area functions above. See
 * ats_model_output_t's own doc comment for the active/normal classification. */
bool ats_model_apply_output_status(ats_panel_model_t *m, uint8_t number, uint8_t status_byte, int64_t now_ms);

/* Bit (n-1) set for every area that has at least one zone assigned to it --
 * the design's "in use" derivation. A panel reset to defaults fills
 * all sixteen area NAMES, so names cannot distinguish a configured area from
 * an untouched slot; zone membership can, because an area with no zones
 * cannot alarm. Reads zones[].area_mask, so it is only meaningful once
 * discovery has populated the zone table. */
uint16_t ats_model_area_zone_mask(const ats_panel_model_t *m);

/* Sets `enabled` on every area from the derivation above, then applies the
 * operator's overrides: enabled = (derived | force_on) & ~force_off.
 *
 * Two masks rather than one stored answer, deliberately. A single stored
 * "these areas are in use" mask goes stale the moment the panel is
 * reprogrammed -- move a zone into area 5 and the bridge would keep ignoring
 * it. Storing only the DEVIATIONS means an area the operator never touched
 * keeps tracking the panel, while one they did keeps their decision. The web
 * UI shows one checkbox per area seeded from the effective value, and turns a
 * change into whichever override direction it represents. */
void ats_model_apply_area_enable(ats_panel_model_t *m, uint16_t force_on, uint16_t force_off);

/* true when this area is in a resting state that the
 * panel will announce its way out of, false while it is in a transient one
 * that only a poll can see end. Today the only unsettled state is the exit
 * delay (`armed && exit_time`), because `0x0B area-armed` marks its start and
 * nothing at all marks its end.
 *
 * Entry delay and alarm are deliberately NOT unsettled even though they are
 * transient: the design's constraint is that polling during entry delay and while
 * disarming with the siren sounding makes the panel's own keypads sluggish,
 * and both are event-terminated anyway, so there is nothing to win there and
 * responsiveness to lose. If a future bit (4-6 are still unmapped) turns out
 * to mark another transient state, this is the one place to add it. */
bool ats_model_area_is_settled(const ats_model_area_t *a);

/* The [lowest, highest] zone NUMBER currently known (not a count or an
 * index range) -- what panel_poll.c needs to build a CMD 0x09 range
 * request covering every discovered zone. Returns
 * false if there are no zones yet. */
bool ats_model_zone_number_range(const ats_panel_model_t *m, uint16_t *lowest, uint16_t *highest);

/* panel_diag.c's own writes -- not touched by discovery/events/poll,
 * unconditional overwrite when a diagnosis run supplies a fresh reading
 * (no "only if changed" gate: these are point-in-time diagnostic readings,
 * not state with a transition to notice). */
bool ats_model_set_zone_eol(ats_panel_model_t *m, uint16_t number, float eol_kohm, int64_t now_ms);
void ats_model_set_supply(ats_panel_model_t *m, int32_t supply_mv, int32_t supply_ma);

/* Finds an existing (family, subject) fault entry, or NULL. */
ats_model_fault_t *ats_model_find_fault(ats_panel_model_t *m, ats_fault_family_t family, uint8_t subject);

/* Creates the (family, subject) entry if it doesn't exist yet (`announced`
 * starts false; the caller -- mqtt_publisher.c -- is what flips it once
 * discovery is published) and sets `active`/`since_ms`. `since_ms` only
 * moves on a true transition (false->true), matching every other runtime
 * field's "last actual change" convention. Returns false (no-op) only if
 * the table is full (ATS_MODEL_MAX_FAULTS) and this is a genuinely new
 * pair -- silently dropped rather than crashing, same failure shape as
 * ats_model_put_zone_config() hitting ATS_MODEL_MAX_ZONES. */
bool ats_model_set_fault(ats_panel_model_t *m, ats_fault_family_t family, uint8_t subject,
                          bool active, int64_t now_ms);

#ifdef __cplusplus
}
#endif
