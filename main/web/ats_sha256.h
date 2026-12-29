#pragma once

/* Self-contained SHA-256 (FIPS 180-4), single-shot. Hand-rolled rather than
 * pulled from mbedtls deliberately -- this ESP-IDF checkout's mbedtls has
 * moved SHA-256 behind PSA crypto with no stable public sha256.h any more,
 * and a ~100-line hand-rolled implementation stays host-testable (no
 * ESP-IDF stub needed), matching mqtt/json_build.c's own precedent for the
 * same reason. Used for web UI password hashing only -- not a
 * general-purpose crypto library, don't reach for it elsewhere.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void ats_sha256(const uint8_t *data, size_t len, uint8_t out[32]);

/* Same digest, rendered as 64 lowercase hex chars + NUL. */
void ats_sha256_hex(const uint8_t *data, size_t len, char out_hex[65]);

#ifdef __cplusplus
}
#endif
