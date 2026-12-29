/* Host-test stand-in for ESP-IDF's generated sdkconfig.h -- exists only so
 * portable modules that need to know about a build-time Kconfig flag (right
 * now just CONFIG_ATS_ENABLE_CONTROL, see main/panel/panel_control.h) can
 * `#include "sdkconfig.h"` unconditionally, exactly as they would in the
 * real ESP-IDF build, without needing a separate host-only code path.
 *
 * Host tests always build WITH control compiled in, regardless of what any
 * particular product firmware ships with -- the build-time gate is a
 * product-shipping concern ("a genuinely control-free binary"),
 * not a testing one; the point of testing is to exercise the real logic.
 */
#pragma once

#define CONFIG_ATS_ENABLE_CONTROL 1

/* board_config.h needs exactly one of these defined or it #errors -- added
 * 2026-09-12 when web_settings.c started including it (for
 * ATS_BOARD_HAS_ETHERNET, gating the new wifi_enabled checkbox). Picked the
 * S3 board, not the C3, for the same "exercise the fuller behaviour" reason
 * CONFIG_ATS_ENABLE_CONTROL above is always on for host tests: it is the one
 * of the two board branches that turns on more portable code (the
 * wifi_enabled path in apply_wifi()), and pin numbers themselves are
 * irrelevant here since no host-tested file touches a GPIO. */
#define CONFIG_ATS_BOARD_S3_PRODUCTION 1
