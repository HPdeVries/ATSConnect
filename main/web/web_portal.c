#include "web_portal.h"

#include <errno.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

static const char *TAG = "portal";

/* esp_netif's own unconfigured default SoftAP IP -- also the number the design's
 *  own the design notes flow diagram names, so not re-derived from
 * net_manager at runtime. */
#define ATS_PORTAL_AP_IP "192.168.4.1"

static volatile bool     s_dns_running;
static int                s_dns_sock = -1;
static SemaphoreHandle_t s_dns_stopped;

/* Rewrites `buf` (an incoming DNS query, `req_len` bytes) into a response
 * pointing every question at our own IP, in place. Returns the response
 * length, or -1 if the query doesn't fit the common single-question shape
 * every captive-portal probe actually sends. */
static int build_dns_response(uint8_t *buf, int req_len, int buf_cap)
{
    if (req_len < 12) {
        return -1;
    }
    uint16_t qdcount = ((uint16_t)buf[4] << 8) | buf[5];
    if (qdcount != 1) {
        return -1;
    }

    int pos = 12;
    while (pos < req_len) {
        uint8_t label_len = buf[pos];
        if (label_len == 0) {
            pos += 1;
            break;
        }
        if (label_len & 0xC0) {
            return -1; /* a compressed name in a question is not expected */
        }
        pos += 1 + label_len;
        if (pos >= req_len) {
            return -1;
        }
    }
    pos += 4; /* QTYPE + QCLASS */
    if (pos > req_len || pos + 16 > buf_cap) {
        return -1;
    }
    int question_end = pos;

    buf[2] = 0x81; /* QR=1, Opcode=0, AA=1, TC=0, RD=1 */
    buf[3] = 0x80; /* RA=1, RCODE=0 */
    buf[6] = 0x00; buf[7] = 0x01; /* ANCOUNT = 1 */
    buf[8] = 0x00; buf[9] = 0x00; /* NSCOUNT */
    buf[10] = 0x00; buf[11] = 0x00; /* ARCOUNT */

    uint8_t *a = buf + question_end;
    a[0] = 0xC0; a[1] = 0x0C;                     /* NAME: pointer to the question at offset 12 */
    a[2] = 0x00; a[3] = 0x01;                     /* TYPE A */
    a[4] = 0x00; a[5] = 0x01;                     /* CLASS IN */
    a[6] = 0x00; a[7] = 0x00; a[8] = 0x00; a[9] = 0x3C; /* TTL 60s */
    a[10] = 0x00; a[11] = 0x04;                   /* RDLENGTH 4 */
    a[12] = 192; a[13] = 168; a[14] = 4; a[15] = 1; /* RDATA: 192.168.4.1 */

    return question_end + 16;
}

static void dns_task(void *arg)
{
    (void)arg;
    uint8_t buf[512];

    while (s_dns_running) {
        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        int len = recvfrom(s_dns_sock, buf, sizeof(buf), 0, (struct sockaddr *)&from, &fromlen);
        if (len > 0) {
            int resp_len = build_dns_response(buf, len, sizeof(buf));
            if (resp_len > 0) {
                sendto(s_dns_sock, buf, resp_len, 0, (struct sockaddr *)&from, fromlen);
            }
        }
        /* len <= 0 is either the 1s SO_RCVTIMEO (used only so this loop
         * re-checks s_dns_running promptly for ats_web_portal_stop()) or a
         * real error -- either way just loop back to the running check. */
    }

    close(s_dns_sock);
    s_dns_sock = -1;
    xSemaphoreGive(s_dns_stopped);
    vTaskDelete(NULL);
}

void ats_web_portal_start(void)
{
    if (s_dns_running) {
        return;
    }

    s_dns_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s_dns_sock < 0) {
        ESP_LOGE(TAG, "dns socket() failed: errno %d", errno);
        return;
    }

    struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
    setsockopt(s_dns_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(53);
    addr.sin_addr.s_addr = inet_addr(ATS_PORTAL_AP_IP);
    if (bind(s_dns_sock, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        ESP_LOGE(TAG, "dns bind() on %s:53 failed: errno %d", ATS_PORTAL_AP_IP, errno);
        close(s_dns_sock);
        s_dns_sock = -1;
        return;
    }

    if (!s_dns_stopped) {
        s_dns_stopped = xSemaphoreCreateBinary();
    }
    s_dns_running = true;
    xTaskCreate(dns_task, "dns_portal", 3072, NULL, 4, NULL);
    ESP_LOGI(TAG, "captive portal DNS hijack up on %s:53", ATS_PORTAL_AP_IP);
}

void ats_web_portal_stop(void)
{
    if (!s_dns_running) {
        return;
    }
    s_dns_running = false;
    xSemaphoreTake(s_dns_stopped, pdMS_TO_TICKS(2000));
}

static esp_err_t redirect_to_root(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

void ats_web_portal_register(httpd_handle_t server)
{
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, redirect_to_root);
}
