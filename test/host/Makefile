# Plain-gcc host tests for the portable link/ modules (no ESP-IDF
# dependency) -- run with `make` or `make test`.

CC      ?= cc
CFLAGS  ?= -std=c11 -Wall -Wextra -Werror -g
LINK_DIR := ../../main/link
PANEL_DIR := ../../main/panel
MODEL_DIR := ../../main/model
MQTT_DIR := ../../main/mqtt
WEB_DIR := ../../main/web
NOTIFY_DIR := ../../main/notify
NET_DIR := ../../main/net
OTA_DIR := ../../main/ota
CONTROL_DIR := ../../main/control
SERVICE_DIR := ../../main/service
# -I../../main is for app_config.h, which is host-safe by construction (it
# pulls in only stdbool/stdint plus two of our own headers) and now carries
# ATS_ZONE_STALE_AFTER_S, which mqtt_publish.c needs. One target already added
# it locally; sharing it here stops the next module hitting the same wall.
INCLUDES := -I$(LINK_DIR) -I$(PANEL_DIR) -I$(MODEL_DIR) -I$(MQTT_DIR) -I$(WEB_DIR) -I$(NOTIFY_DIR) -I$(NET_DIR) -I$(OTA_DIR) -I$(CONTROL_DIR) -I$(SERVICE_DIR) -I../../main -I. -DATS_WORDS_FILE=\"test_words.inc\"

LINK_SRCS := $(LINK_DIR)/ats_crc.c $(LINK_DIR)/ats_frame.c $(LINK_DIR)/ats_framer.c
DATETIME_SRCS := $(PANEL_DIR)/ats_datetime.c
FAULT_VOCAB_SRCS := $(MQTT_DIR)/fault_vocab.c
EVENTS_SRCS := $(PANEL_DIR)/panel_events.c $(DATETIME_SRCS) $(FAULT_VOCAB_SRCS)
POLL_SRCS := $(PANEL_DIR)/panel_poll.c
CLOCK_SRCS := $(PANEL_DIR)/panel_clock.c $(DATETIME_SRCS)
CONTROL_SRCS := $(PANEL_DIR)/panel_control.c
DIAG_SRCS := $(PANEL_DIR)/panel_diag.c
PANEL_SRCS := $(PANEL_DIR)/panel_cmd.c $(PANEL_DIR)/panel_session.c \
              $(PANEL_DIR)/panel_discovery.c $(PANEL_DIR)/ats_words.c \
              $(EVENTS_SRCS) $(POLL_SRCS) $(PANEL_DIR)/panel_clock.c $(CONTROL_SRCS) \
              $(DIAG_SRCS)
ADDR_SCAN_SRCS := $(PANEL_DIR)/panel_addr_scan.c
MODEL_SRCS := $(MODEL_DIR)/panel_model.c $(MODEL_DIR)/alarm_latch.c
JSON_SRCS := $(MQTT_DIR)/json_build.c
MQTT_TOPICS_SRCS := $(MQTT_DIR)/mqtt_topics.c
EVENT_VOCAB_SRCS := $(MQTT_DIR)/event_vocab.c
MQTT_PUBLISH_SRCS := $(MQTT_DIR)/mqtt_publish.c $(JSON_SRCS) $(EVENT_VOCAB_SRCS) $(FAULT_VOCAB_SRCS)
MQTT_DISCOVERY_SRCS := $(MQTT_DIR)/mqtt_discovery.c $(JSON_SRCS) $(MQTT_TOPICS_SRCS) $(EVENT_VOCAB_SRCS) $(FAULT_VOCAB_SRCS)
MQTT_CONTROL_SRCS := $(MQTT_DIR)/mqtt_control.c

BINS := test_crc test_frame test_framer test_mock_panel test_panel_model \
        test_panel_discovery test_ats_datetime test_panel_events test_panel_poll \
        test_panel_clock test_panel_control test_panel_addr_scan \
        test_json_build test_mqtt_topics test_mqtt_publish test_mqtt_discovery test_mqtt_control \
        test_ats_sha256 test_ats_hostname test_notify_rules test_notify_template test_panel_session \
        test_ats_ota_image test_log_buffer test_event_vocab test_control_auth \
        test_web_state test_web_sections test_mqtt_publisher test_passthrough_logic \
        test_mqtt_retained_cleanup test_alarm_latch test_fault_vocab test_panel_diag \
        test_mqtt_uri

.PHONY: test clean

test: $(BINS)
	@status=0; \
	for b in $(BINS); do \
		./$$b || status=1; \
	done; \
	exit $$status

test_crc: test_crc.c $(LINK_DIR)/ats_crc.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_frame: test_frame.c $(LINK_DIR)/ats_crc.c $(LINK_DIR)/ats_frame.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_framer: test_framer.c $(LINK_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mock_panel: test_mock_panel.c mock_panel.c $(LINK_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_model: test_panel_model.c $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_discovery: test_panel_discovery.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c \
                       $(PANEL_DIR)/panel_discovery.c $(PANEL_DIR)/ats_words.c $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_ats_datetime: test_ats_datetime.c $(DATETIME_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_events: test_panel_events.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c \
                    $(EVENTS_SRCS) $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_poll: test_panel_poll.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c \
                 $(POLL_SRCS) $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_clock: test_panel_clock.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c $(CLOCK_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_control: test_panel_control.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c $(CONTROL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_session: test_panel_session.c mock_panel.c $(LINK_SRCS) $(PANEL_SRCS) $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_addr_scan: test_panel_addr_scan.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c $(ADDR_SCAN_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_json_build: test_json_build.c $(JSON_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mqtt_topics: test_mqtt_topics.c $(MQTT_TOPICS_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mqtt_publish: test_mqtt_publish.c $(MQTT_PUBLISH_SRCS) $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mqtt_discovery: test_mqtt_discovery.c $(MQTT_DISCOVERY_SRCS) $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mqtt_control: test_mqtt_control.c $(MQTT_CONTROL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_ats_sha256: test_ats_sha256.c $(WEB_DIR)/ats_sha256.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_ats_hostname: test_ats_hostname.c $(NET_DIR)/ats_hostname.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_notify_rules: test_notify_rules.c $(NOTIFY_DIR)/notify_rules.c $(EVENT_VOCAB_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_notify_template: test_notify_template.c $(NOTIFY_DIR)/notify_template.c $(JSON_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_ats_ota_image: test_ats_ota_image.c $(OTA_DIR)/ats_ota_image.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_log_buffer: test_log_buffer.c $(WEB_DIR)/log_buffer.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_event_vocab: test_event_vocab.c $(EVENT_VOCAB_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_control_auth: test_control_auth.c $(CONTROL_DIR)/control_auth.c $(WEB_DIR)/ats_sha256.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_web_state: test_web_state.c $(WEB_DIR)/web_state_classify.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_web_sections: test_web_sections.c $(WEB_DIR)/web_settings.c $(CONTROL_DIR)/control_auth.c \
                    $(WEB_DIR)/ats_sha256.c $(NET_DIR)/ats_hostname.c $(MQTT_DIR)/mqtt_uri.c
	$(CC) $(CFLAGS) $(INCLUDES) -I../../main -o $@ $^

test_mqtt_publisher: test_mqtt_publisher.c $(MQTT_DIR)/mqtt_publisher.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mqtt_uri: test_mqtt_uri.c $(MQTT_DIR)/mqtt_uri.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_passthrough_logic: test_passthrough_logic.c $(SERVICE_DIR)/passthrough_logic.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_mqtt_retained_cleanup: test_mqtt_retained_cleanup.c $(MQTT_DIR)/mqtt_retained_cleanup.c
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_alarm_latch: test_alarm_latch.c $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_fault_vocab: test_fault_vocab.c $(FAULT_VOCAB_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

test_panel_diag: test_panel_diag.c $(LINK_SRCS) $(PANEL_DIR)/panel_cmd.c $(DIAG_SRCS) $(MODEL_SRCS)
	$(CC) $(CFLAGS) $(INCLUDES) -o $@ $^

clean:
	rm -f $(BINS)
