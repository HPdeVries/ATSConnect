#include "ats_uart.h"

#include "ats_framer.h"
#include "board_config.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/task.h"
#include "sdkconfig.h"

static const char *TAG = "ats_uart";

/* RX queue depth: generous against a burst of backlog events on connect
 *  -- the `panel` task is expected to drain this
 * quickly since it does no blocking I/O of its own. */
#define ATS_UART_RX_QUEUE_LEN 16
#define ATS_UART_EVT_QUEUE_LEN 20
#define ATS_UART_RX_BUF_SIZE 512
#define ATS_UART_TX_BUF_SIZE 256

static ats_framer_t   s_framer;
static uint8_t        s_resp_type;
static QueueHandle_t  s_uart_evt_queue;
static QueueHandle_t  s_rx_queue;

/* Raw mode (Titan passthrough, ats_uart_start_raw()) bypasses s_framer
 * entirely -- ats_rx_task's UART_DATA case branches on s_raw_mode below. */
static bool            s_raw_mode;
static ats_uart_raw_cb_t s_raw_cb;
static void            *s_raw_ctx;

/* Counts only, never a payload byte, so unconditional. See
 * ats_uart.h for why each field is here. */
static ats_uart_link_stats_t s_link;

/* Saturating increment: at UINT32_MAX the reading is already "constantly",
 * and wrapping to 0 would turn that into "never" at the worst moment. */
static void bump(uint32_t *counter)
{
    if (*counter != UINT32_MAX) {
        (*counter)++;
    }
}

/* Log throttle: a bad line at 4800 baud can raise hundreds of framing errors
 * a second, and a WARN per event would evict everything else from the log
 * (the 96-slot web ring, holds about a second of that). Logging
 * only at 1, 10, 100, 1000 ... keeps the magnitude visible -- which is the
 * actual diagnostic signal -- at a cost that cannot grow. */
static bool is_power_of_ten(uint32_t n)
{
    while (n >= 10 && n % 10 == 0) {
        n /= 10;
    }
    return n == 1;
}

static void note_link_error(uint32_t *counter, const char *what)
{
    bump(counter);
    if (is_power_of_ten(*counter)) {
        ESP_LOGW(TAG, "panel link: %s (count now %u)", what, (unsigned)*counter);
    }
}

void ats_uart_get_link_stats(ats_uart_link_stats_t *out)
{
    if (out) {
        *out = s_link;
    }
}

static void on_frame(void *ctx, const ats_frame_t *frame, const uint8_t *raw, size_t raw_len)
{
    (void)ctx;
#if CONFIG_ATS_DEV_DIAGNOSTICS
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, raw, raw_len, ESP_LOG_DEBUG); /* RX, both directions logged at DEBUG */
#else
    (void)raw;
    (void)raw_len;
#endif

    ats_uart_rx_item_t item = { .frame = *frame };
    if (xQueueSend(s_rx_queue, &item, 0) != pdTRUE) {
        bump(&s_link.rx_queue_drops);
        ESP_LOGW(TAG, "RX frame queue full, dropping a frame"); /* type/cmd bytes dropped from this line too */
    }
}

static void on_crc_error(void *ctx, const uint8_t *raw, size_t candidate_len, size_t buffered_len)
{
    (void)ctx;
    /* a production build never discloses a protocol
     * byte, including here -- the byte COUNTS below are still useful
     * operational signal (a customer/installer support conversation can
     * work with "how often", the project's own real debugging history did
     * not actually need the hex dump until it needed the *content* of one
     * specific reproducible failure, which is exactly the kind of session
     * CONFIG_ATS_DEV_DIAGNOSTICS is for). */
    bump(&s_link.crc_errors);
    ESP_LOGW(TAG, "CRC error, %u byte candidate", (unsigned)candidate_len);
#if CONFIG_ATS_DEV_DIAGNOSTICS
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, raw, candidate_len, ESP_LOG_WARN);
    /* Lookahead past the failed candidate -- 2026-08-14, chasing a
     * reproducible real-hardware CRC failure on a CMD 0x0F event whose
     * payload contained a raw 0x5E byte (the design notes says that's
     * supposed to be harmless, and it always has been before). This shows
     * whether a valid frame boundary is hiding just past what the framer's
     * own LEN-based guess decided, which would point at a LEN
     * miscalculation rather than genuine wire corruption. */
    if (buffered_len > candidate_len) {
        size_t extra = buffered_len - candidate_len;
        ESP_LOGW(TAG, "  (%u more byte(s) already buffered past the candidate):", (unsigned)extra);
        ESP_LOG_BUFFER_HEX_LEVEL(TAG, raw + candidate_len, extra, ESP_LOG_WARN);
    }
#else
    (void)raw;
    (void)buffered_len;
#endif
}

static void ats_rx_task(void *arg)
{
    (void)arg;
    uart_event_t event;
    uint8_t chunk[ATS_UART_RX_BUF_SIZE];

    for (;;) {
        if (!xQueueReceive(s_uart_evt_queue, &event, portMAX_DELAY)) {
            continue;
        }
        switch (event.type) {
        case UART_DATA: {
            int n = uart_read_bytes(ATS_PANEL_UART_NUM, chunk, event.size, pdMS_TO_TICKS(20));
            if (n > 0) {
                if (s_raw_mode) {
                    s_raw_cb(chunk, (size_t)n, s_raw_ctx);
                } else {
                    ats_framer_feed(&s_framer, chunk, (size_t)n);
                }
            }
            break;
        }
        case UART_FIFO_OVF:
        case UART_BUFFER_FULL:
            bump(event.type == UART_FIFO_OVF ? &s_link.fifo_overflows : &s_link.buffer_full);
            ESP_LOGW(TAG, "UART overflow (event %d), flushing%s", event.type,
                     s_raw_mode ? "" : " and resetting the framer");
            uart_flush_input(ATS_PANEL_UART_NUM);
            xQueueReset(s_uart_evt_queue);
            if (!s_raw_mode) {
                /* The framer's own crc_errors resets here; s_link.crc_errors
                 * deliberately does not -- a line bad enough to overflow is
                 * exactly the one whose earlier CRC failures matter. */
                ats_framer_init(&s_framer, s_resp_type, NULL, on_frame, on_crc_error);
            }
            break;
        /* Line-level errors. Previously these fell through `default:`
         * silently, so a noisy or mis-wired link was indistinguishable from a
         * quiet one in any log (2026-08-20; see ats_uart.h). The driver has
         * already discarded the offending byte by the time we see the event,
         * so there is nothing to recover -- counting is the whole job, and
         * the framer needs no reset: it is a CRC-validating scanner and a
         * junk byte simply fails to start a frame. */
        case UART_FRAME_ERR:
            note_link_error(&s_link.frame_errors, "RX framing error (stop bit) -- check baud, wiring and noise");
            break;
        case UART_PARITY_ERR:
            note_link_error(&s_link.parity_errors, "RX parity error -- unexpected, the link is 8N1");
            break;
        case UART_BREAK:
            note_link_error(&s_link.breaks, "RX break -- line held low, or transmitter unpowered/disconnected");
            break;
        default:
            break;
        }
    }
}

/* Shared by ats_uart_start() and ats_uart_start_raw() -- the hardware side
 * (driver install, line config, CTS drive, `ats_rx` task) is identical
 * either way; only what happens to a received chunk differs, decided by
 * s_raw_mode in ats_rx_task's UART_DATA case above. */
static void ats_uart_install(void)
{
    uart_config_t cfg = {
        .baud_rate = ATS_PANEL_UART_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        /* Disabled in software -- proven reliable on the PoC through
         * multi-frame event bursts.
 * Wiring still carries CTS/RTS; the CTS drive line below is
         * asserted unconditionally rather than via the UART peripheral's
         * own flow control. */
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    ESP_ERROR_CHECK(uart_driver_install(ATS_PANEL_UART_NUM, ATS_UART_RX_BUF_SIZE, ATS_UART_TX_BUF_SIZE,
                                         ATS_UART_EVT_QUEUE_LEN, &s_uart_evt_queue, 0));
    ESP_ERROR_CHECK(uart_param_config(ATS_PANEL_UART_NUM, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(ATS_PANEL_UART_NUM, ATS_PANEL_UART_TX_PIN, ATS_PANEL_UART_RX_PIN,
                                  UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    /* Hold the panel's CTS input asserted: "the
     * ATS1801 will not transmit at all unless its CTS input is high ...
     * a dead CTS is indistinguishable from a dead panel." Which GPIO level
     * actually produces that depends on how many inverting stages sit
     * between this pin and the panel's DB9 -- board_config.h's
     * ATS_PANEL_UART_CTS_DRIVE_ASSERT_LEVEL is per-board for exactly this
     * reason (confirmed to differ between the C3 rig's direct transceiver
     * and the S3 bench rig's breakout module, 2026-09-12). Never hardcode
     * the level here again. */
    gpio_config_t cts_cfg = {
        .pin_bit_mask = 1ULL << ATS_PANEL_UART_CTS_DRIVE_PIN,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&cts_cfg));
    ESP_ERROR_CHECK(gpio_set_level(ATS_PANEL_UART_CTS_DRIVE_PIN, ATS_PANEL_UART_CTS_DRIVE_ASSERT_LEVEL));

    /* log the exact resource and restart rather than
     * run with a task that never got created -- the UART peripheral is
     * already configured above by this point, so continuing would leave a
     * driver with nothing ever reading its event queue. */
    if (xTaskCreate(ats_rx_task, "ats_rx", 4096, NULL, 12, NULL) != pdPASS) {
        ESP_LOGE(TAG, "out of memory creating task 'ats_rx' -- restarting");
        esp_restart();
    }
}

void ats_uart_start(uint8_t resp_type)
{
    s_resp_type = resp_type;
    ats_framer_init(&s_framer, s_resp_type, NULL, on_frame, on_crc_error);
    s_rx_queue = xQueueCreate(ATS_UART_RX_QUEUE_LEN, sizeof(ats_uart_rx_item_t));
    if (!s_rx_queue) {
        ESP_LOGE(TAG, "out of memory creating s_rx_queue -- restarting");
        esp_restart();
    }
    s_raw_mode = false;
    ats_uart_install();
}

void ats_uart_set_resp_type(uint8_t resp_type)
{
    s_resp_type = resp_type;
    ats_framer_init(&s_framer, s_resp_type, NULL, on_frame, on_crc_error);
}

void ats_uart_start_raw(ats_uart_raw_cb_t cb, void *ctx)
{
    s_raw_mode = true;
    s_raw_cb = cb;
    s_raw_ctx = ctx;
    ats_uart_install();
}

QueueHandle_t ats_uart_get_rx_queue(void)
{
    return s_rx_queue;
}

void ats_uart_write(void *ctx, const uint8_t *buf, size_t len)
{
    (void)ctx;
#if CONFIG_ATS_DEV_DIAGNOSTICS
    ESP_LOG_BUFFER_HEX_LEVEL(TAG, buf, len, ESP_LOG_DEBUG); /* TX, both directions logged at DEBUG */
#endif
    uart_write_bytes(ATS_PANEL_UART_NUM, (const char *)buf, len);
}
