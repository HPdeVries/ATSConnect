# ATS Connect — MQTT and Home Assistant reference

*Last updated 2026-12-29.*

ATS Connect reads an ATS Classic alarm panel over its RS232 port and publishes
everything it learns to your MQTT broker. If you use Home Assistant, it also
announces itself so all its sensors appear automatically — no YAML, no manual
entity setup.

ATS Connect is **read-only out of the box**: it watches the panel and reports.
It never arms, disarms or changes anything unless you deliberately enable
control (§3). The one exception is the panel's clock, which it can keep
correct for you — an alarm panel with a wrong clock timestamps its own log
wrongly, which matters on the day you need to read it.

---

## 1. Your device ID and topics

Every ATS Connect has a unique device ID derived from its network hardware
address, in the form **`atsc-` followed by six characters** — for example
`atsc-a1b2c3`. You can read yours in the device's web interface, or in the
broker's own connection log. It never changes.

All topics start with the base topic (default **`atsc`**, changeable in the web
interface) followed by the device ID:

```
atsc/atsc-a1b2c3/...
```

The examples below use `atsc-a1b2c3`; substitute your own.

### Reaching the web interface

The same six characters name the device on your network. Straight out of the
box it answers to **`ats-connect-`** followed by them:

```
http://ats-connect-a1b2c3.local/
```

The page you get at the end of first-time setup links straight to it. Two
things to know about that link:

- **Reconnect to your own WiFi first.** During setup you are on the device's
  own temporary network, and the link cannot work from there.
- **It relies on mDNS**, which most networks and browsers handle but not all.
  If the name does not resolve, look the device up by IP address in your
  router instead — the name is a convenience, not the only way in.

You can change the name in the web interface (Settings → Device → Network
name); a change takes effect at the next restart. The default is per-device
precisely so that two ATS Connects on one network do not fight over the same
name.

---

## 2. What ATS Connect publishes

**Retained** messages keep their last value on the broker, so a new subscriber
(or Home Assistant after a restart) immediately sees the current state.
**Not retained** messages are one-off announcements — they are only seen by
whoever is listening at that moment.

| Topic | Retained | Contents |
|---|---|---|
| `.../availability` | yes | `online` / `offline`. Set to `offline` automatically if the device loses power or network. |
| `.../panel/state` | yes | The link to the alarm panel: `connected`, `connecting` or `disconnected`. |
| `.../panel/info` | yes | JSON: panel firmware version, panel address, number of zones and areas found. |
| `.../panel/clock_skew` | yes | How far the panel's own clock is from real time, in seconds. |
| `.../zone/<n>/state` | yes | `open` or `closed` for zone *n*. |
| `.../zone/<n>/availability` | yes | `online` or `offline` &mdash; `offline` means the bridge's idea of this zone's open/closed state has gone stale and should not be believed. See §5. Does not affect the zone's alarm or bypass entities |
| `.../zone/<n>/alarm/state` | yes | `ON` or `OFF` — whether zone *n*'s alarm is currently latched. Separate from `open`/`closed` above — see §5. |
| `.../zone/<n>/attributes` | yes | JSON with everything else known about that zone (see §5). |
| `.../area/<n>/state` | yes | `disarmed`, `arming` (exit delay), `armed_away` or `triggered` (alarm outstanding) for area *n*. |
| `.../area/<n>/attributes` | yes | JSON with the area number, name and armed state. |
| `.../event` | no | **Every** event the panel reports, as JSON (see §4). |
| `.../alarm` | no | Only live alarm events — the same JSON, on its own topic for convenience. |
| `.../event/important` | no | The events worth a glance — alarms, arming, tamper, bypass (§4.6). Same JSON again. |
| `.../event/important/last` | yes | The most recent of those, kept on the broker so a dashboard still shows it after a restart. |
| `.../notify/failures` | yes | Count and last error from the built-in REST notification rules, if you use them. |
| `.../control/result` | yes | Only if you enable control (§3.1). The outcome of the last arm, disarm or bypass command — including a refused PIN — plus which of your named users' PIN it was (`"user"`, `null` if none matched). |
| `.../output/<n>/set` | — | Only if you enable output control (§3.3). Command topic — publish `ON`/`OFF` to SET/RESET output *n*. |
| `.../output/<n>/state` | yes | Only if you enable output control (§3.3). `ON`/`OFF` — the last SET/RESET command sent and acknowledged. |
| `.../panel/supply` | yes | JSON: the panel's own supply voltage/current reading and whether it is currently running on battery. Published after a diagnosis run (§3.2). |
| `.../fault/<family>/<subject>/state` | yes | `ON`/`OFF` — a fault on one expander or keypad (mains, battery, fuse, tamper). Appears once that device has been seen at least once. See §3.2. |

Zone and area numbers are the panel's own numbers, exactly as programmed at the
keypad. ATS Connect reads the names, types and area membership from the panel
itself at start-up — there is nothing to type in.

---

## 3. What appears in Home Assistant

With Home Assistant discovery enabled (the default), everything below turns up
automatically under a single device called **ATS Connect**.

| Entity | Type | States |
|---|---|---|
| One per zone, using the panel's own name | Binary sensor | Open / Closed |
| One per zone, named "*<zone name>* Alarm" | Binary sensor (safety) | ON / OFF — the zone's latched alarm; separate from the Open/Closed sensor above, see §5 |
| One per area, using the panel's own name | Binary sensor; an alarm panel with control enabled | On when `armed_away`, off when `disarmed`. With control enabled also arming and triggered |
| Panel link | Sensor | `connected` / `connecting` / `disconnected` |
| Panel firmware | Sensor | e.g. `3001.0407.10` |
| Panel clock skew | Sensor (diagnostic) | Seconds of drift |
| Important event | Event (diagnostic) | Fires on alarms, arming, tamper and bypass — this is what fills the Activity card (§4.6) |
| Last important event | Sensor (diagnostic) | The same thing as one readable line, for a dashboard card |
| Last control result | Sensor (diagnostic) | Only with control enabled (§3.1): `accepted`, `bad_pin`, `locked_out`, `not_permitted`, `failed` |
| One per listed output, named "Output *n*" | Switch | Only with output control enabled (§3.3). ON / OFF, reflecting the polled state where polling is configured |
| Panel supply voltage / current | Sensor (diagnostic) | The panel's own reading, in volts / milliamps — see §3.2 |
| One per expander or keypad fault found, named e.g. "Tamper (device 1)" | Binary sensor (diagnostic) | ON / OFF — see §3.2 |
| Run diagnosis | Button (diagnostic) | Re-reads the panel's supply, cable health and which expanders/keypads answer — see §3.2 |
| Sync panel clock | Button (config) | Writes Home Assistant's current time to the panel immediately, instead of waiting for the daily automatic sync |

Zone sensors are given a sensible icon and behaviour based on the zone type
programmed in the panel: entry/exit zones appear as **doors**, interior
detectors as **motion**, smoke detectors as **smoke**, and anything unrecognised
as a generic **opening**.

All entities go `unavailable` if ATS Connect loses power or network, and return
by themselves when it comes back. The same happens on a broker restart — nothing
needs reconfiguring.

### What is deliberately *not* an entity

- **There is no "pending" state for the entry delay.** The area topic
  carries disarmed, arming, armed and triggered. The panel does not announce the entry delay, so
  the bridge leaves it out rather than show a state that could stick.
- **Arm/disarm control is switched off.** ATS Connect ships read-only. Control
  can be enabled in the web interface; the areas then appear as Home Assistant
  alarm panels rather than sensors, and each zone gains a switch that bypasses
  it. Read §3.1 before you do. Enabling or disabling control needs a reboot,
  and the entities change type when you do — any dashboard card or automation
  referring to the old ones needs updating.
- **There is no separate tamper sensor.** It's available — see below — but
  as an attribute and an event rather than its own entity. The zone alarm
  *is* its own entity ("*<zone name>* Alarm", above) — see §5 for why it
  needed one.

### 3.1 Turning control on — and the PINs

Control is the one part of ATS Connect that can *change* your alarm system, so
it is off until you deliberately turn it on, and it is worth understanding what
you are turning on.

**The panel itself has no idea who is asking.** The ATS Classic protocol has no
per-action user code: a remote disarm carries no code, no user and no
identification of any kind. The panel accepts it because it arrived on the
wire. That is a property of the panel, not a shortcoming of ATS Connect, and
nothing can change it. With control on and nothing else configured, **anything
that can publish to your broker can disarm your alarm.**

#### The PINs — up to 5 named users, each with their own areas

To narrow that, you can set up to **5 named PIN codes** on the Control page —
one per household or business member who should be able to arm/disarm
remotely. Each has:

- a **name**, up to 10 characters, shown wherever ATS Connect reports who did
  what — `.../control/result`'s `"user"` field, and the `control_user` field
  on a refused command's event (§4.4);
- a **PIN**, 4 to 8 digits;
- an optional list of **areas** it may arm/disarm, e.g. "1,3" — leave it
  blank to allow every area. This only restricts arm/disarm; a PIN that works
  for zone bypass works for every zone regardless of area.

There is no separate arm code and disarm code — one PIN, one set of allowed
areas, for both directions. When at least one user is configured:

- Home Assistant shows a keypad when you disarm an area, and passes what you
  type to ATS Connect. **Home Assistant does not check it, and does not know
  which user typed it** — ATS Connect does both, on the device.
- By default a PIN is required to **disarm** only. Arming is the safe
  direction, and having to type a code on your way out of the house is how
  people stop using the system. There is a separate setting ("Require a PIN
  for arming too") if you want arming gated too — it applies to every user,
  not per-user.
- Anything publishing to the command topics directly must append a PIN:
  `armed_away:1234` instead of `armed_away`, `ON:1234` instead of `ON`.
  A command without a PIN is ignored — including one that would have worked
  before you configured any user.
- The web interface's own arm/disarm buttons ask for a PIN as well, so the
  web password on its own is not a way around it.
- **The zone bypass switches disappear.** Bypassing every zone leaves your
  areas reading *armed* while nothing is actually detecting — quieter than an
  honest disarm — and Home Assistant switches have no way to ask for a code.
  Rather than leave an ungated one-click route around the PIN, ATS Connect
  removes the switches. Bypass from the keypad is unaffected, and a script can
  still publish `ON:1234` directly.
- Two users can't be given the same PIN — the Control page rejects the save.
  If it could not tell them apart, "who did it" would stop meaning anything.

#### Five wrong PINs locks it for five minutes

After five wrong PINs in a row, ATS Connect refuses **all** PIN commands for
five minutes — including correct ones, from any of your configured users.
This is what stops someone simply trying all ten thousand four-digit
combinations. A PIN that is correct but used for the wrong area does **not**
count toward this — see `not_permitted` below.

It also means anyone who can publish to your broker can trigger that lockout
deliberately and block your remote disarm for five minutes. Your keypad is
completely unaffected and always works. **Never let ATS Connect be your only
way to disarm the system.**

#### A refused PIN is silent in Home Assistant — watch for it

Home Assistant has no way to show "wrong code" for a remotely validated PIN.
If you type the wrong one, the dialog closes and nothing happens, which looks
exactly like a broken panel connection. ATS Connect reports it two other ways:

- the **Last control result** sensor (and `.../control/result`) reads
  `bad_pin`, `locked_out`, `not_permitted` or `failed` instead of `accepted`,
  and its `"user"` field names whose PIN it was — `null` for `bad_pin`/
  `locked_out`, since no PIN matched at all;
- events named `control_pin_rejected`, `control_locked_out` and
  `control_area_not_permitted` appear on the normal event stream with
  `"class": "access"`, so you can notify on them like any other event. The
  third carries `"control_user"` — a PIN that matched, just not for that
  area.

Someone repeatedly guessing your disarm code is worth a push notification. Set
one up.

#### What the PINs do not do

Be clear-eyed about this. A PIN raises the bar; it is not a lock.

- **It travels over MQTT.** If your broker connection is not encrypted, anyone
  who can watch the network sees it the first time you use it. Anyone who can
  *subscribe* to your command topics sees it too — and can then replay it
  whenever they like. There is nothing in the message that expires.
- **Securing your broker is still the real protection.** Use TLS, and give
  ATS Connect's command topics their own restricted account rather than the
  one every other integration shares. The PIN is a second layer behind that,
  never a replacement for it.
- **Your panel's log will still show a remote disarm as an unknown user.** The
  PIN identifies nobody to the panel — only to ATS Connect, in
  `.../control/result` and the event stream (above).
- **The web interface password outranks the PIN.** Whoever can log in can
  change or remove it. Keep that password strong and separate — and see
  "If you forget the web password" below before you need it.
- **Automations need the PIN written into them in plain text** to disarm.
  That is unavoidable, and it is a good reason to keep automated disarming to
  a minimum.
- **It does not affect your keypad or your installer's software at all.** Both
  work exactly as before.

If you are not going to secure your broker, leave control switched off. That
is the honest recommendation, and it costs you nothing that matters: watching
and alerting — what ATS Connect is actually for — are entirely read-only.

#### When the panel refuses a command, it does not say why

If ATS Connect accepted your command and the panel then rejected it, **Last
control result** reads `failed` — and that is genuinely all the information
there is. The ATS Classic protocol answers a refused arm with a single
rejection byte carrying no reason code. It cannot tell you "a zone is still
open", "there is a fault", or "that zone is inhibited", because the panel
never sends it.

This surprises people arriving from newer Aritech panels — the Advisor
Advanced range reports a specific reason for every refused arm, so third-party
software for those panels can show you the offending zone. On an ATS Classic
that information only exists at the keypad.

What to do instead: **look at your zone entities.** A refused arm is almost
always a zone that is still open, and every zone that reports its state is
already published — see §5 on zone attributes, and note the honesty caveat
there about zones the panel has not been told to announce. If your zones are
not announcing themselves, §5's "have the panel announce the zone itself" is
the fix, and it is worth doing for exactly this reason.

The other four results are ATS Connect's own and *are* specific:
`bad_pin`, `locked_out` and `not_permitted` all mean the command never reached
the panel, and `accepted` means the panel acknowledged it.

#### Connecting to your broker

Under **Settings → MQTT**, the broker address is three separate fields:

- **Broker host** — an IP address (`192.168.1.5`), a hostname, or an mDNS
  name (`homeassistant.local`). Just the host: no `mqtt://`, no port. If you
  paste a full address in anyway, ATS Connect splits it for you rather than
  refusing it.
- **Broker port** — `1883` normally, `8883` for TLS. Leave it blank and the
  standard port for your choice of TLS is used.
- **Use TLS (mqtts)** — encrypts the connection to your broker.

These were a single "Broker URI" box before, which made you responsible for
getting a scheme and a colon right; getting it subtly wrong produced a device
that simply never connected, with nothing useful to read. **Existing devices
keep their broker across the update** — the old setting is converted
automatically the first time the new firmware starts.

Changes take effect at the next restart.

**About TLS.** The certificate is verified against the standard public
certificate authorities — the same ones your browser trusts. That means a
broker with a certificate from a public CA (including Let's Encrypt) works,
and **a broker using a self-signed certificate or your own private CA will
not connect**. There is deliberately no "ignore certificate errors" option: a
broker that can disarm your alarm is the last connection worth turning that
off for. If you run your own CA, the root has to be built into the firmware.

This is also the answer to the advice in §3.1 — "use TLS" is now something
the device can actually do, not just something to do on the broker side.

#### Changing the WiFi network

Under **Settings → WiFi** you can point the device at a different network
without touching anything else.

- **You know the new network:** type the name and password and save. Nothing
  changes until you restart the device — the page tells you so, and you press
  Reboot when you are ready, so a save does not cut your connection halfway
  through configuring something else.
- **Leave the password blank** to keep the current one. If you *change* the
  network name and leave the password blank, the new network is taken to be
  open. The old password is never carried over to a different network — it
  could not be the right one there anyway.
- **You don't know the new network yet:** use **Forget this network** on the
  same page. The device clears its WiFi and restarts as its own access point.
  Connect to it, open `http://192.168.4.1/`, sign in with the same web
  password, and set up the new network from there.

Everything except the WiFi credentials is kept in both cases — panel settings,
MQTT, notification rules and your web password. This is *not* a factory reset.

**If you get the network name wrong**, nothing is lost. When the device cannot
join, it reopens its own setup WiFi so you can correct it — after about a
minute if you had just changed the credentials, and after five minutes
otherwise. You never have to open the enclosure to recover from a typo.

**Units built with the optional wired-Ethernet board** have one more option
on this page: an **Enable WiFi** checkbox. Turning it off and restarting
switches the WiFi radio off entirely — no access point, no network scans,
nothing broadcast. Only turn this off once you have confirmed the Ethernet
cable actually works (check the Status page's Network list shows an
Ethernet address marked *(active)* first) — it is the only remaining way to reach the device once WiFi is off,
including the setup access point. This checkbox does not appear on units
without a wired-Ethernet option, since it would leave no way back in at all.

**The same units also get an Ethernet page** (next to WiFi in the settings
menu) with a DHCP/static IP choice. DHCP — automatic addressing — is the
default and the right choice for almost everyone. Switch to a static address
only if your network needs it; all of IP address, netmask and gateway are
required together, and the DNS server field may be left blank. This applies
at the next restart, and if the address is wrong the device becomes
unreachable over Ethernet until it's corrected (over WiFi, if that's still
enabled, or from the panel side) — switching back to DHCP does not erase
whatever static address you had typed in, so trying DHCP and switching back
doesn't lose your settings.

#### If you forget the web password

There is no password-reset link and no recovery email. The web interface has
exactly one account, and the password you set during first-time setup is it.

- **The only way back in is a factory reset**: hold the BOOT button on the
  device for 10 seconds while it is running. This erases *all* settings and
  returns the device to first-time setup. If the device sits inside the alarm
  panel enclosure, that means opening it, which causes a tamper alarm. Write
  the password down somewhere safe before you need this.

### 3.2 Panel diagnostics and device faults

Besides the zones and areas you programme, the panel itself, any expander
modules (door interface / DI expanders) and any wireless keypads report their
own health — mains power, battery, a blown fuse, tamper, and whether a keypad
is still answering at all. None of this needs anything configured: ATS
Connect asks for it automatically once, every time it (re)connects to the
panel, and again whenever you press **Run diagnosis**.

**Run diagnosis** re-reads:

- the panel's own supply voltage and current, and from that whether it is
  currently running on battery (mains lost) — the **Panel supply voltage** /
  **Panel supply current** sensors and `.../panel/supply`;
- the end-of-line cable resistance for every zone, added as an `eol_kohm`
  attribute on that zone (§5) once measured;
- which expander modules and keypads currently answer at all.

A fault binary sensor (mains / battery low / battery missing / fuse / tamper,
depending on what that device can report) appears **the first time that
device is seen**. It is named after what it reports and which device it is
on, e.g. "Tamper (device 1)" — device numbers are the panel's own internal
numbering for that expander bus, not the zone or area numbers you
programmed. A keypad going offline is reported the same way, except that
sensor reads ON while the keypad is answering (it is the one fault entity
where ON means "fine", to match how Home Assistant's own connectivity
sensors work).

**Battery missing is read directly on every diagnosis run**, so it shows the
real state from the very first run — including a fault that already existed
before ATS Connect was ever installed. **Mains, battery low, fuse and tamper
currently start OFF the first time that device is seen** (so a healthy
installation reads "OK" from the first diagnosis run rather than "unknown"),
and only become accurate once the panel actually reports a change while
connected — a pre-existing mains/fuse fault on a device ATS Connect has never
seen change is not yet visible this way. A fault of any of these five kinds
that starts while ATS Connect is connected is reported immediately, the
moment the panel announces it, without waiting for the next diagnosis run.

**Sync panel clock** does the same thing the daily automatic sync already
does (see the top of this document), just immediately instead of at its next
scheduled time — useful right after changing your panel's timezone/DST
setting, or to confirm the sync is working at all. Both buttons are always
available, including with control switched off (§3.1): neither changes any
security setting or grants access.

### 3.3 Output control

Separate from arm/disarm and zone bypass, and off by default: a second
checkbox in the web interface ("Enable output control over MQTT") exposes
outputs you list yourself to Home Assistant as switches, and lets you SET
(turn on) or RESET (turn off) any of them over MQTT. What an output is wired
to depends entirely on your installation — a siren, a strobe, a gate relay,
a light — ATS Connect has no idea and doesn't ask; it just knows the output
numbers you give it.

**You choose which outputs, not a fixed range.** Enter them as a
comma-separated list in the web interface, decimal or hex — e.g. `1,2,17,0x20`
(the last two both mean output 32). Blank means none. This same list decides
both what's switchable and what gets polled (below).

**Output status polling** reads each listed output's real state back from
the panel (like the existing zone/area polling), so a switch shown in Home
Assistant reflects the panel, not just "the last command we sent." Set the
poll interval in seconds (0 = read once when the connection is made, never
again — the same convention as zone/area polling); at least 10 seconds if
non-zero. Polling is independent of the checkbox above — it runs whenever
the output list is non-empty, whether or not output *control* is turned on,
same as zone/area polling doesn't depend on arm/disarm control being enabled.

This checkbox is **independent of the control PIN** (§3.1): turning it on
does not require and is not gated by any PIN, and turning the arm/disarm
control PIN on does not affect it either. Anything that can publish to this
device's MQTT command topics can switch an output once this is on — secure
your broker accordingly, the same warning as §3.1's arm/disarm checkbox.

| Topic | Retained | Contents |
|---|---|---|
| `.../output/<n>/set` | — | Command topic. Publish `ON` to SET output *n*, `OFF` to RESET it. |
| `.../output/<n>/state` | yes | `ON`/`OFF` — the output's actual polled state where polling is on, or the last SET/RESET command acknowledged where it's off. |

Turning output control on or off, or changing the output list or poll
interval, needs a reboot to take effect.

---

## 4. Alarms, tampers and other events

The richest source of information is the event stream. Every event the panel
reports is published as JSON on `.../event`:

```json
{
  "ts": "2026-08-14T21:04:16",
  "ts_source": "panel",
  "name": "zone_alarm",
  "class": "alarm",
  "area": null, "area_id": null, "area_name": null,
  "zone": 2, "zone_id": "zone_2", "zone_name": "Woonkamer",
  "user": null, "user_id": null, "user_name": null,
  "live": true
}
```

Timestamps come from the panel's own clock. Zone, area and user names are filled
in from what the panel reported at start-up, so you get "Woonkamer" rather than
"zone 2".

**Match on `name` and `class`.** Both are stable, documented values that will
not change under you — the list is in §4.4. New names may be *added* in a
firmware update; existing ones will not be renamed, because that would break
your automations silently.

### 4.1 The `live` flag — important

When ATS Connect connects to the panel, the panel first sends a burst of
**stored history** — events that may be hours or days old. These are published
too (they are genuinely useful), but they are marked **`"live": false`**.

**Any automation that reacts to events must check `live` is true.** Otherwise
every restart of the bridge will re-fire old alarms at you. The separate
`.../alarm` topic is already filtered to live events only, which is why it
exists.

### 4.2 Building an alarm automation

Trigger on `atsc/atsc-a1b2c3/alarm`. Everything on that topic is a live alarm;
no further filtering is needed. The payload tells you which zone and when.

### 4.3 Building a tamper automation

Tamper is reported as its own family of events rather than as an alarm. Trigger
on `atsc/atsc-a1b2c3/event`, match `"class": "tamper"` and `"live": true`, and
you catch all of them at once. If you want only one kind, match the specific
`name` instead — `expander_tamper`, `keypad_tamper`, `user_tamper` or
`zone_masked`.

Every fault has a matching restore event (`..._restore`), so an automation can
clear itself rather than latching until someone notices.

### 4.4 The event vocabulary

`class` is one of seven values. For most automations this is all you need —
match the class, ignore the individual names.

| `class` | Covers |
|---|---|
| `alarm` | Intrusion, panic, duress, emergency |
| `tamper` | Someone interfering with a detector, keypad, expander or user token |
| `arm` / `disarm` | The system being set and unset |
| `trouble` | Something is not working or not protecting: power, battery, wireless, bypassed zones |
| `access` | Codes, cards and doors |
| `system` | Housekeeping: restarts, programming mode, service connections, clock changes |

`name` is the specific event. The full published list:

**Alarm** — `zone_alarm`, `zone_alarm_restore`, `zone_arm_fault`,
`zone_arm_fault_restore`, `confirmed_alarm`, `confirmed_alarm_restore`,
`panic_alarm`, `panic_alarm_restore`, `duress`, `duress_restore`,
`emergency_alarm`, `alarm_cancelled`

`confirmed_alarm` means two separate detectors triggered — the panel's own
judgement that this is a real intrusion rather than one faulty sensor. If you
send yourself only one notification, send it on this.

**A rule on the Alarm class deliberately fires twice per incident**, and this
catches people out: once on the alarm, and once on the matching `..._restore`
when it clears. The restores are in the Alarm class on purpose — a rule that
tells you an alarm started and never tells you it ended is worse than one that
does both, and that was a genuine complaint about earlier firmware. So a
single break-in typically sends you `zone_alarm` and then
`zone_alarm_restore`; a second message is the all-clear, not a duplicate and
not a fault.

Disarming is a separate matter: acknowledging or disarming after an alarm
sends nothing on the Alarm class. It belongs to **Disarm**, so add a rule
there if you want to be told who switched the system off. (Firmware before
0.42.4 got this wrong and sent that disarm as an *alarm* — if you are seeing
an unexplained third message, update.)

The **Simulate alarm** button on the Status page (§5) also publishes into
this class — a deliberate, manual way to check your whole alarm chain (MQTT,
Home Assistant, notification rules) without tripping a real detector. It
fires a genuine `zone_alarm` event, for a real zone in the area you picked,
through exactly the same path a real intrusion would use. The only thing
that marks it as a test is `"ts_source": "device"` (like
`control_pin_rejected` below) instead of `"panel"` — the event name, class,
zone and every downstream effect (the zone's MQTT/HA state, notification
rules) are identical to the real thing. Use it sparingly and expect whatever
you have configured to fire.

**Arming** — `area_armed`, `area_disarmed`, `area_part_armed`,
`area_entry_delay`, `exit_fault`

`exit_fault` means someone set the system and a zone was still open when the
exit delay ran out. Worth notifying on: it usually means a door or window was
left ajar.

**Zones** — `zone_bypassed`, `zone_unbypassed`, `zone_fault`,
`zone_fault_restore`, `zone_masked`, `zone_masked_restore`

`zone_masked` is a detector reporting that something has been placed in front
of it. It is classed as tamper, not trouble.

**Tamper** — `expander_tamper`, `keypad_tamper`, `user_tamper`, each with a
`_restore`

**Detector health** — `detector_low_battery`, `detector_dirty`,
`detector_supervision_fail`, `rf_jamming`, each with a `_restore`

`detector_supervision_fail` means a wireless detector has stopped checking in —
a flat battery, or a removed device. `rf_jamming` can indicate deliberate
interference.

**System health** — `mains_fail`, `battery_low`, `fuse_fail`, `siren_fault`,
`power_supply_fault`, `expander_offline`, `keypad_offline`,
`phone_line_fault`, `comms_fail`, each with a `_restore` or `_online`
counterpart

**Access** — `code_entered`, `access_granted`, `access_denied`, `door_forced`,
`door_open_too_long`, and the two `_restore` forms

Also in this class, but reported by ATS Connect itself rather than by the
panel: `control_pin_rejected`, `control_locked_out` and
`control_area_not_permitted` (§3.1). They carry `"ts_source": "device"`
instead of `"panel"`, because the timestamp is the bridge's own clock — the
panel never saw these at all. `control_area_not_permitted` also carries
`"control_user"`, the name of the configured user whose PIN matched.

**System** — `panel_restart`, `program_mode_entered`, `program_mode_exited`,
`walk_test_started`, `walk_test_completed`, `panel_clock_changed`,
`service_connected`, `service_disconnected`

`program_mode_entered` outside a scheduled service visit is worth knowing
about — it means someone is reprogramming the panel at the keypad.

### 4.5 Events reported as `other`

ATS Classic panels can report several hundred distinct events, most of them
specific to hardware and features a typical installation does not have. Anything
outside the list above is published as `"name": "other"`, still with its
timestamp, area, zone and user, so nothing is hidden from you — it simply is not
given a stable name.

If an `other` event matters at your site, open an issue with what the
panel's own log calls it and it can be added. Names are only ever added, never renamed.

### 4.6 The important-events log

The full event stream is thorough rather than readable — most of what a panel
reports is routine housekeeping, and finding last night's alarm means scrolling
past all of it. So ATS Connect also publishes a filtered version, and it is
this one that Home Assistant turns into a history you can actually read.

**What it includes:** alarms, arming and disarming, tamper, and zones being
bypassed or unbypassed — each with the matching restore, so an alarm that
clears shows that it cleared. Faults, power and battery messages, service
connections and everything else stay on the full stream only.

In Home Assistant this appears as an **Important event** entity, which is what
fills the **Activity** panel on the device page: one line per event, naming the
zone or area and the user involved. There is also a **Last important event**
sensor holding the same thing as a single readable line, which is the one to
put on a dashboard card.

Two things worth knowing:

- **Stored history is never shown here.** When ATS Connect reconnects to the
  panel it receives a burst of old events (§4.1); none of them reach this log,
  so restarting the bridge never fills your history with last week's alarms.
- **How far back it goes is a Home Assistant setting, not ours.** The Activity
  card shows what Home Assistant's recorder has kept — **10 days by default**.
  If you want longer, raise `purge_keep_days` in your Home Assistant
  configuration. Your panel keeps its own much longer log at the keypad;
  ATS Connect does not currently read it.

---

## 5. Zone and area attributes

Each zone's attributes topic carries more than the open/closed state, and these
are visible as entity attributes in Home Assistant:

| Field | Meaning |
|---|---|
| `number`, `name` | As programmed in the panel |
| `areas` | Which areas the zone belongs to, e.g. `[1, 3]` |
| `always_active` | `true` for a 24-hour zone — one that responds whether or not the system is armed. Usually smoke, panic or tamper. This is the zone whose behaviour most often surprises people |
| `open` | Open / closed |
| `alarm` | Zone's alarm is currently latched — same value as the "*<zone name>* Alarm" entity/topic (§2, §3), included here too since attributes are a convenient single place to see everything about a zone at once |
| `tamper` | Zone tamper is active |
| `bypassed` | Zone has been bypassed/inhibited |
| `reports_changes` | `true` if the panel has been programmed to announce this zone's open/close changes — see below. `false` means its `open` state depends on polling |
| `eol_kohm` | The measured end-of-line cable resistance, in kΩ. Only present once a diagnosis run (§3.2) has measured it — absent, not zero, before that |

**Important: unless a zone is programmed for it, `open` and `tamper` need zone
polling, and polling is off by default.**

The panel announces alarms, bypasses and tampers as they happen, so `alarm`
and `bypassed` are always current. By default it does **not** announce a door
simply opening or closing — that has to be asked for. ATS Connect asks once at
start-up and then, by default, never again.

**`open` and `alarm` are not the same thing, and the difference matters.**
`open` is the physical state of the contact or detector right now. `alarm` is
whether the panel considers the zone's alarm active — and the two do not
change together. A smoke detector clearing, or a door swinging shut again,
does **not** by itself clear the panel's alarm: `alarm` — and the
"*<zone name>* Alarm" entity — stays ON until the alarm is actually cleared at
the keypad (or acknowledged in whatever software you use to manage the panel).
If you automate or notify on an alarm, use the Alarm entity, not the zone's own
Open/Closed sensor — the latter can look "back to normal" while the panel is
still very much alarming.

**On most zones the Open/Closed sensor will not move during an alarm at all.**
This surprises people, so it is worth being blunt about. Unless a zone has
"Druk ingang af als verstoord" set (see below) *or* you have zone polling
switched on, the panel never tells the bridge that the contact opened — it only
reports that the zone went **into alarm** and later that the alarm was
**restored**. Both of those still arrive, so alarms are reported correctly on a
completely default panel. But the zone's own Open/Closed sensor can sit at
Closed for the whole event.

So: a smoke detector on a default-configured zone, during a real fire alarm,
shows **Closed** on its Open/Closed sensor and **ON** on its Alarm entity.
That is the bridge reporting exactly what the panel told it. If you want the
Open/Closed sensor to be meaningful for that zone as well, either have your
installer set the per-zone option below, or switch on a zone poll interval.

So with the *Zone poll interval* left at 0, your zone entities show whatever
they read when the bridge started and **do not follow your doors**. If every
zone in Home Assistant shows the same timestamp and never changes, this is
why. Set a *Zone poll interval* on the Panel page — 30 seconds is a reasonable
value — and they start tracking.

**You don't need Home Assistant to check any of this.** The device's own
**Status** page (in the web interface's navigation menu) lists every zone and
area with its current state and exactly how that state was last confirmed —
live, polled a certain number of seconds ago, or only the one-time reading
from startup. A **Check zones and areas now** button on the same page asks
the panel immediately, without waiting for the poll interval above or
touching any setting.

**If the panel connection is unreliable, the Status page says so.** The
Connection block at the top gains a line reading *"Panel link errors since
boot: ..."* — but **only when there is something to report**. On a healthy
installation you will never see it, so if it does appear, it is worth reading.

- **framing** errors mean the serial line to the panel is marginal: check the
  wiring and the connectors first. A handful after a reboot is not interesting;
  a number that keeps climbing is.
- **break** means the line was held low, which also looks like a panel that has
  been powered down or a cable that has come loose.
- **CRC** errors mean messages arrived damaged. The bridge discards them and
  recovers by itself, so a few are harmless.
- **overflow**, **buffer-full** and **queue-drop** are the bridge's own limits
  rather than the wiring. If you see these, mention it in a support request.

The counts reset when the device restarts, so **note them down before
rebooting** if you are reporting a problem.

**A latched alarm survives a reconnect, and now a reboot as well.** If the
bridge's connection to the panel drops and comes back — a normal, occasional
thing — a zone that was in alarm when it dropped is still shown in alarm
afterwards, and the bridge also checks what happened while it was
disconnected: if the panel's own history shows the alarm was actually cleared
during that gap, the Alarm entity clears itself, no button needed.

Since v0.38.0 the bridge also **asks the panel directly** every time it
reconnects, as part of the status check it already does for every zone. The
panel is the authority on which alarms are still outstanding, so the Alarm
entity comes back correct after a restart, a firmware update or a power cut —
on whichever side. That also means a restart is **no longer a way to clear a
stuck Alarm entity**: if the panel still says the alarm is outstanding, the
bridge will faithfully show it again.

An alarm recovered this way does not re-send your notifications. The bridge
distinguishes "this alarm is still going on" from "a new alarm just happened",
and only the second one alerts — otherwise every restart during an incident
would page you again.

If you ever see a zone's Alarm entity stuck ON when the panel itself shows
nothing wrong, a **Clear latched alarms** button on the Status page fixes it. Read what it says before using
it: it only clears the *bridge's own record* of which zones it believes are
in alarm — it never sends anything to the panel, and it is not the same as
clearing the alarm at the keypad.

Each area also has a small **Simulate alarm** button. It asks you to confirm
before doing anything — the dialog spells out that this publishes a real
alarm event on MQTT/Home Assistant and can fire your configured
notifications — and then does exactly that: a genuine `zone_alarm` event
(§4.4) for a real zone in that area, indistinguishable from the real thing
except for `"ts_source": "device"` in the payload. It never sends anything to
the panel itself; only the reporting side is exercised. An area with no
zones assigned to it has nothing to simulate and the button reports that
rather than doing nothing silently. Use it after setting up a notification
rule to check the whole chain works, end to end, without waiting for a real
intrusion.

A zone that is neither programmed to report itself nor being polled will show
as **unavailable** rather than open or closed. That is deliberate: the bridge
genuinely does not know, and would rather say so than show you a closed door it
has not checked since Tuesday.

### The better option: have the panel announce the zone itself

Your installer can enable a per-zone setting — on a Dutch keypad it reads
**"Druk ingang af als verstoord"** — which makes the panel announce that zone's
open and close as they happen. For any zone with it set:

- The entity follows the door **within about two seconds**, live.
- **No polling is needed for that zone**, so it costs the keypads nothing.
- `reports_changes` shows `true` in the zone's attributes, so you can see at a
  glance which of your zones are live and which are not.

You can mix freely — flag the zones you care about, leave the rest. Polling, if
you enable it, applies only to the zones that are not flagged.

**Two things worth knowing before flagging everything.**

**Door and window contacts are the easy case.** They change a few times a day
and cost essentially nothing.

**Motion detectors are not.** A PIR changes state constantly while anyone is
home, and every change is a message the panel sends and the bridge must
acknowledge over a slow serial link. A single busy motion detector can generate
messages faster than the link carries them. It also very likely consumes space
in the panel's own **250-entry event log**, which is where your real history —
arming, disarming, alarms — is kept. A busy PIR could push a week of that
history out in an afternoon.

Recommendation: **flag your doors and windows freely; be deliberate about
motion detectors**, and leave them polled unless you have a specific reason.

This is a panel programming change, so it is your installer's to make — it is
not a setting in the ATS Connect web interface, and the bridge never changes it
for you. It reads what your panel is programmed with and adapts. If your
installer flags a zone later, reboot the bridge (or wait for it to reconnect)
and it will pick the change up on its own.

**Why it is not simply on by default:** asking the panel for status competes
with the panel's own keypads. With polling running, keypads can feel sluggish
at exactly the wrong moment — walking in during the entry delay, or disarming
while the siren is going. ATS Connect pauses polling by itself while an alarm
or entry delay is in progress for this reason, but the safest setting for a
system whose keypads must always feel instant is still 0.

So there are three ways a zone's `open` state can behave, and you can use all
three in one system: **programmed to report itself** (live, free, needs your
installer), **polled** (live, costs keypad responsiveness), or **neither**
(shown as unavailable). Alarms, arming, tamper and bypass are reported
immediately in every case — none of this affects them.

Area attributes contain the area `number`, `name` and `armed` state.

### When a zone becomes unavailable

If a zone does not report its own changes and is not polled either, its last
known state gets old. After fifteen minutes, or three poll intervals if that is
longer, the zone shows as **unavailable** instead of pretending to be current.
It returns as soon as the bridge hears about it again. Turn on zone polling, or
have the panel announce the zone, to prevent this. Zones that report their own
changes never expire, and alarms are reported either way.

---

## 6. Notifications without Home Assistant

ATS Connect can also call a web address of your choice directly when something
happens — useful if you do not run Home Assistant, or want a notification that
does not depend on it. Rules are created in the device's web interface under
**Notifications**: pick which kinds of event should trigger it, give it a URL,
and optionally a message template. Delivery failures are counted and shown on
that same page, and published to `.../notify/failures`.

The message template accepts the same values described above —
`{{event_name}}`, `{{event_class}}`, `{{zone_name}}`, `{{area_name}}`,
`{{user_name}}`, `{{ts}}` and a few more, all listed on the page itself.

**Expect two messages per alarm, not one.** A rule on the Alarm class fires on
the alarm and again on the matching restore when it clears — see §4.3. Putting
`{{event_name}}` in your template is the easiest way to tell them apart at a
glance: the second one ends in `_restore`. If you would rather be told only
that something started, the practical answer today is a rule on
`confirmed_alarm` (§4.3), which the panel raises only when two detectors agree.

Rules select events by *class*, not by individual event. That is deliberate —
choosing from three hundred vendor event codes is not a reasonable thing to
ask — but it does mean "alarms but not their all-clears" is not expressible.
Open an issue if that matters to you; the engine can already do it and only the form
is missing.

---

## 7. The live log

**Live log**, in the web interface's own navigation menu, shows what the device is doing
as it happens: panel connection and disconnection, discovery results, events as
they arrive, clock synchronisation, MQTT and WiFi state, and any notification
that failed to send. It keeps the last hundred lines or so.

This is the first place to look when something is not behaving, and the fastest
thing to attach (cleaned of private details) to an issue — there is a **Download** button that saves
the whole buffer as a text file.

The log is behind the same password as the rest of the web interface, and
deliberately so: it names your zones, areas and users, and it records when the
system is armed and disarmed. Treat it as you would the panel's own log.

---

## 7.1 Updating the firmware

**Firmware** in the navigation menu shows the running version and lets you
upload an image you built yourself. The device does not look for updates.
See [FIRMWARE_UPDATES.md](FIRMWARE_UPDATES.md).

---

## 8. Service mode (Titan) — when it will not connect

Service mode turns ATS Connect into a plain serial pipe so Titan can talk to
the panel directly, over the network. While it is on, everything else is off:
no MQTT, no Home Assistant, no notifications. The device says so loudly on
its own web page.

**If Titan cannot connect, do this before you restart anything:**

1. Open the ATS Connect's address in a browser — the same address Titan (or
   your virtual COM port) is pointed at.
2. You will get the service page. Take a **screenshot of the whole page**: the
   status line at the top, and the **Diagnostics** block at the bottom.
3. Note the time it went wrong, and what Titan itself said.
4. *Then* try again, or restart.

Keep the screenshot. **The counters start from zero every time service mode
starts, so restarting first erases exactly the evidence you need.**

### What the numbers mean

Often you can solve it yourself from the same block:

| What you see | What it means |
|---|---|
| The page is counting down, and says the port is closed | Normal. After service mode starts, and after each Titan session ends, the port stays shut for 90 seconds so the panel can let go of the previous session. Wait for it — or use **Open port now** if you are sure nothing else is talking to the panel. |
| **Connections accepted** stays at 0 | Titan never reaches the device at all. Check the virtual COM port settings, the address, and that you are on the same network. |
| **Connections accepted** goes up, but Titan drops out during a session | Look at the disconnect counts on the next line. *Receive error* points at the network path between your laptop and the device — WiFi range, roaming between access points. *Send error* or *send timeout* means the device could not get panel data back to your laptop fast enough. |
| **idle** disconnects going up | The device gave up on a connection that had gone quiet. Usually a laptop that slept, or a network that dropped without closing the connection properly. |
| Titan is refused while nobody is using it | Only one Titan may be connected at a time. If a previous session was cut off rather than closed, the device now notices within about a minute and frees the port by itself — wait that long before restarting it. |

**One Titan at a time, and nothing else on the panel port.** The panel's
computer port serves a single client. If your own Home Assistant, another
service tool, or a second Titan is attached, both sides can end up talking to
nothing.
