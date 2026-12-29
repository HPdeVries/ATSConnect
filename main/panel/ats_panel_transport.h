#pragma once

/* The write-side of the panel link, as panel_session.c and panel_discovery.c
 * both need it. Split out of panel_session.h so panel_discovery.h can use
 * the same type without a circular include (panel_session embeds an
 * ats_panel_discovery_t and hands it this same struct). */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void *ctx;
    /* Must not block ("no blocking network call on the
     * panel task"). A real implementation hands off to a UART TX buffer;
     * the wire itself is what's slow, not this call. */
    void (*write)(void *ctx, const uint8_t *buf, size_t len);
} ats_panel_transport_t;

#ifdef __cplusplus
}
#endif
