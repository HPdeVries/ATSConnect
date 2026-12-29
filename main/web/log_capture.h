#pragma once

/* The esp_log_set_vprintf() hook feeding log_buffer.c for the live log
 * viewer. ESP-IDF only -- no
 * host stub, same boundary as ats_mqtt_client.c/net_manager.c.
 *
 * Read log_buffer.h's own header comment and the design notes before
 * touching this file: the hook runs on whatever task emitted the line
 * (panel_task included) and must do nothing but format into a stack buffer
 * and copy into the ring -- no allocation, no network call, no blocking of
 * any kind. This is not a hypothetical: the temporary MQTT log mirror
 * (2026-08-14, removed, the project notes) called a blocking esp_mqtt_client_
 * publish() from inside exactly this hook and froze panel_task mid-session.
 */

#ifdef __cplusplus
extern "C" {
#endif

/* Installs the hook. Call once, early in app_main() -- before this, log
 * lines simply go to the console as always and never reach the ring. */
void ats_log_capture_install(void);

#ifdef __cplusplus
}
#endif
