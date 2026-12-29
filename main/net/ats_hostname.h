#pragma once

/* Turns arbitrary user input into a valid DNS label, for the one name this
 * device answers to on the network: the DHCP hostname it tells the router
 * (option 12, which is what makes a router's own local DNS publish it) and
 * the mDNS name it advertises itself, i.e. "<hostname>.local".
 *
 * Deliberately NOT derived from cfg->dev_name: that one is the
 * human-readable label Home Assistant shows ("ATS Connect", spaces and all)
 * and users will reasonably put anything in it, while this must survive
 * being a hostname. Separate field, separate rules.
 *
 * Pure string logic, no ESP-IDF -- host-tested in
 * test/host/test_ats_hostname.c.
 */

#include <stddef.h>

/* Storage size including the NUL. A DNS label may be 63 characters; 32 is
 * far more than a product name needs and keeps ats_config_t small. */
#define ATS_HOSTNAME_MAX 32

/* Prefix of the name a factory-fresh device answers to. The full default is
 * per-device -- ATS_HOSTNAME_DEFAULT "-" plus the device-id suffix, e.g.
 * "ats-connect-241c40" -> ats-connect-241c40.local -- because a bare
 * "ats-connect" makes two bridges on one network collide: the router dedups
 * the DHCP name into "ats-connect-2" behind the customer's back, and mDNS
 * hands ".local" to whichever booted first. See ats_hostname_default(). */
#define ATS_HOSTNAME_DEFAULT "ats-connect"

#ifdef __cplusplus
extern "C" {
#endif

/* Writes a lowercase [a-z0-9-] label into `out` and returns its length.
 * Anything else becomes a hyphen, runs of hyphens collapse to one, and
 * leading/trailing hyphens are dropped -- so "ATS Connect!" comes out as
 * "ats-connect". Truncates to `out_cap` (still NUL-terminated, still with
 * no trailing hyphen). Returns 0 and writes "" if nothing usable is left,
 * which the caller should treat as "keep the current/default name" rather
 * than as a legal empty hostname. */
size_t ats_hostname_sanitize(const char *in, char *out, size_t out_cap);

/* Writes this device's factory-default network name into `out` and returns
 * its length: ATS_HOSTNAME_DEFAULT, a hyphen, and the identifying tail of
 * `device_id`. `device_id` is the MQTT device id ("atsc-241c40"); the
 * part before and including the first hyphen is dropped, so the result is
 * "ats-connect-241c40". A NULL, empty or hyphen-less `device_id` yields the
 * bare ATS_HOSTNAME_DEFAULT -- correct rather than clever, since a name that
 * collides is still better than no name at all. Output is always a valid
 * DNS label (it goes through ats_hostname_sanitize()). */
size_t ats_hostname_default(const char *device_id, char *out, size_t out_cap);

#ifdef __cplusplus
}
#endif
