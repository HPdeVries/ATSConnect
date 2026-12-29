#include "ats_eth.h"

#ifdef ATS_BOARD_HAS_ETHERNET

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_eth.h"
#include "esp_eth_mac_w5500.h"
#include "esp_eth_phy_w5500.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"

static const char *TAG = "eth";

static esp_eth_handle_t s_eth_handle;
static esp_netif_t     *s_eth_netif;
static volatile bool    s_up; /* ETH netif has a real IP */

static ats_eth_up_cb_t   s_up_cb;
static ats_eth_down_cb_t s_down_cb;
static void              *s_cb_ctx;

/* Static IPv4 config, applied on ETHERNET_EVENT_CONNECTED (real PHY link),
 * never before -- see event_handler()'s own comment on why. Stored here,
 * not applied directly from ats_eth_start(), because that runs long before
 * any link exists. */
static bool s_use_dhcp = true;
static char s_static_ip[16];
static char s_static_netmask[16];
static char s_static_gateway[16];
static char s_static_dns[16];

static void apply_static_ip(void)
{
    esp_err_t err = esp_netif_dhcpc_stop(s_eth_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcpc_stop failed: %s", esp_err_to_name(err));
    }

    esp_netif_ip_info_t ip_info = {0};
    bool parsed = (esp_netif_str_to_ip4(s_static_ip, &ip_info.ip) == ESP_OK) &&
                  (esp_netif_str_to_ip4(s_static_netmask, &ip_info.netmask) == ESP_OK) &&
                  (esp_netif_str_to_ip4(s_static_gateway, &ip_info.gw) == ESP_OK);
    if (!parsed) {
        /* web_settings.c already validated these as dotted IPv4 before they
         * ever reached NVS -- reaching this means stored config was
         * corrupted or hand-edited. Leaving DHCP running (never stopped
         * above in this branch) is safer than applying a zeroed
         * 0.0.0.0/0.0.0.0/0.0.0.0. */
        ESP_LOGE(TAG, "static IP config invalid ('%s'/'%s'/'%s') -- leaving DHCP running",
                 s_static_ip, s_static_netmask, s_static_gateway);
        return;
    }
    if ((err = esp_netif_set_ip_info(s_eth_netif, &ip_info)) != ESP_OK) {
        ESP_LOGW(TAG, "set_ip_info failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "static IP %s/%s gw %s", s_static_ip, s_static_netmask, s_static_gateway);
    if (s_static_dns[0] != '\0') {
        esp_netif_dns_info_t dns_info = {0};
        dns_info.ip.type = ESP_IPADDR_TYPE_V4;
        if (esp_netif_str_to_ip4(s_static_dns, &dns_info.ip.u_addr.ip4) == ESP_OK) {
            ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(s_eth_netif, ESP_NETIF_DNS_MAIN, &dns_info));
        } else {
            ESP_LOGW(TAG, "static DNS '%s' invalid -- left unset", s_static_dns);
        }
    }
}

/* Route priority: esp-netif arbitrates its own "default netif" (the one DNS
 * and the default route use) purely by comparing route_prio across every
 * netif that currently has an IP -- ESP_NETIF_INHERENT_DEFAULT_WIFI_STA()'s
 * own default is 100 (esp_netif_defaults.h), higher than
 * ESP_NETIF_INHERENT_DEFAULT_ETH()'s stock 50. Left at the stock values,
 * WiFi would silently win over Ethernet whenever both are up -- the opposite
 * of the design's "Ethernet over WiFi when both are up". This one
 * number is the entire mechanism; net_manager.c does not call
 * esp_netif_set_default_netif() itself. */
#define ATS_ETH_ROUTE_PRIO 150

static void event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)data;

    if (base == ETH_EVENT && id == ETHERNET_EVENT_CONNECTED) {
        /* The real PHY link-up signal -- confirmed by reading the PHY's own
         * link status, unlike ETHERNET_EVENT_START (the driver's own
         * software state machine starting, which fires regardless of
         * whether a cable is even plugged in). Static IP is applied HERE,
         * never earlier: esp_netif_set_ip_info() fires IP_EVENT_ETH_GOT_IP
         * itself whenever the underlying lwIP netif is administratively
         * "up" (netif_is_up(), set by esp_netif_new() itself, regardless of
         * any real link) -- applying it from ats_eth_start(), before
         * esp_eth_start() has even run, made this module report "got IP"
         * unconditionally at boot, true or not. Found live 2026-09-13: the
         * status page showed a configured static IP that was not actually
         * pingable, because nothing here had ever confirmed a real link. */
        if (!s_use_dhcp) {
            apply_static_ip();
        }
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        bool was_up = s_up;
        s_up = false;
        ESP_LOGW(TAG, "link down");
        if (was_up && s_down_cb) {
            s_down_cb(s_cb_ctx);
        }
    } else if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        s_up = true;
        ESP_LOGI(TAG, "eth up, got IP");
        if (s_up_cb) {
            s_up_cb(s_cb_ctx);
        }
    }
}

void ats_eth_set_callbacks(ats_eth_up_cb_t up_cb, ats_eth_down_cb_t down_cb, void *ctx)
{
    s_up_cb = up_cb;
    s_down_cb = down_cb;
    s_cb_ctx = ctx;
}

bool ats_eth_is_up(void)
{
    return s_up;
}

bool ats_eth_get_addrs(char *ip, size_t ip_len, char *gw, size_t gw_len)
{
    if (ip != NULL) {
        ip[0] = '\0';
    }
    if (gw != NULL) {
        gw[0] = '\0';
    }
    /* "Present" is s_eth_netif existing, not s_up: a board with Ethernet
     * hardware that has no cable in it still has an interface worth naming
     * on the status page -- that is the whole point of showing both. */
    if (s_eth_netif == NULL) {
        return false;
    }
    esp_netif_ip_info_t info;
    if (s_up && esp_netif_get_ip_info(s_eth_netif, &info) == ESP_OK) {
        if (ip != NULL) {
            snprintf(ip, ip_len, IPSTR, IP2STR(&info.ip));
        }
        if (gw != NULL) {
            snprintf(gw, gw_len, IPSTR, IP2STR(&info.gw));
        }
    }
    return true;
}

void ats_eth_start(const char *hostname, bool use_dhcp, const char *ip,
                    const char *netmask, const char *gateway, const char *dns)
{
    /* espressif/w5500's wiznet_mac_common.c calls gpio_isr_handler_add() for
     * the INT pin (its own per-pin handler, not a raw ISR) -- that API
     * requires the shared GPIO ISR service to already be running, and
     * nothing else in this firmware installs it (confirmed by grep: no
     * other gpio_isr_handler_add()/gpio_install_isr_service() call exists
     * anywhere in main/). Without this, esp_eth_mac_new_w5500() below still
     * "succeeds" but logs `gpio: gpio_isr_handler_add(...): GPIO isr service
     * is not installed` and the interrupt is silently never wired -- found
     * live 2026-09-12 on the Waveshare board's first boot. ESP_ERR_INVALID_STATE
     * (already installed by something else) is fine; anything else is not. */
    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(isr_err);
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(ETH_EVENT, ESP_EVENT_ANY_ID, &event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, &event_handler, NULL, NULL));

    spi_bus_config_t buscfg = {
        .miso_io_num = ATS_ETH_SPI_MISO_PIN,
        .mosi_io_num = ATS_ETH_SPI_MOSI_PIN,
        .sclk_io_num = ATS_ETH_SPI_SCLK_PIN,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(ATS_ETH_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    /* Field shape and clock (20 MHz -- comfortably inside the W5500's 33 MHz
     * ceiling, matched to the value the espressif/ethernet_init component
     * itself uses by default for this exact chip) confirmed against
     * espressif/w5500 v2.0.0's own README and the ethernet_init component's
     * source (both in the Component Registry / espressif/esp-eth-drivers,
     * cross-checked against this ESP-IDF v6.1-dev checkout's own headers --
     * esp_eth_mac_new_w5500()/esp_eth_phy_new_w5500() were removed from core
     * esp_eth in this IDF generation and now come only from that managed
     * component; see main/idf_component.yml). */
    spi_device_interface_config_t spi_devcfg = {
        .mode = 0,
        .clock_speed_hz = 20 * 1000 * 1000,
        .queue_size = 20,
        .spics_io_num = ATS_ETH_SPI_CS_PIN,
    };

    eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    /* 2048 is the IDF default and the espressif/w5500 README explicitly warns
     * it can overflow ("To avoid stack overflow, you could choose a larger
     * value"); this task runs the whole SPI receive path. */
    mac_config.rx_task_stack_size = 4096;
    eth_w5500_config_t w5500_config = ETH_W5500_DEFAULT_CONFIG(ATS_ETH_SPI_HOST, &spi_devcfg);
    w5500_config.base.int_gpio_num = ATS_ETH_SPI_INT_PIN;
    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_config, &mac_config);

    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.reset_gpio_num = ATS_ETH_SPI_RST_PIN;
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_config);

    esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(mac, phy);
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &s_eth_handle));

    /* The MAC address MUST be set here, by us. The W5500 has NO factory-burned
     * MAC -- the espressif/w5500 README's "W5500 has a factory burned MAC"
     * line refers to modules that carry a separate EEPROM, which this driver
     * never reads. Checked against the sources, not assumed:
     * wiznet_mac_common.c's emac_wiznet_init() only resets the chip, verifies
     * its ID and calls setup_default() (buffer sizes + socket interrupts) --
     * it never touches SHAR; esp_eth_driver_install() (esp_eth.c) never calls
     * mac->set_addr() either; and emac->addr is calloc()'d. Only the
     * *internal* EMAC driver reads esp_read_mac(ESP_MAC_ETH) for itself
     * (esp_eth_mac_esp.c), which is why an internal-EMAC board works with no
     * app-side call and a SPI one does not.
     *
     * Left unset, the consequences are exactly the symptom this fixed
     * (2026-09-13, first Ethernet bring-up on the Waveshare board): SHAR
     * stays 00:00:00:00:00:00, esp_eth_post_attach() reads that back and
     * hands it to lwIP as the netif hwaddr, so every frame leaves with an
     * all-zero source MAC (dropped by any switch, and a DHCP DISCOVER with an
     * all-zero chaddr is never answered) while the W5500's own MACRAW filter
     * accepts nothing unicast. The link comes up, the driver reports no
     * error, and the device is simply not on the network. The giveaway in the
     * boot log is `esp_eth.netif.glue: 00:00:00:00:00:00`.
     *
     * ESP_MAC_ETH is the per-device address ESP-IDF reserves for exactly this
     * purpose -- universal (base MAC + 3) where the target has four universal
     * addresses, a derived locally-administered one otherwise, and unique
     * either way, so two bridges on one LAN never collide. Set before
     * esp_netif_attach() below, because the glue's post_attach reads the MAC
     * back out of the driver at that moment. */
    uint8_t eth_mac[6];
    ESP_ERROR_CHECK(esp_read_mac(eth_mac, ESP_MAC_ETH));
    ESP_ERROR_CHECK(esp_eth_ioctl(s_eth_handle, ETH_CMD_S_MAC_ADDR, eth_mac));
    ESP_LOGI(TAG, "MAC %02x:%02x:%02x:%02x:%02x:%02x", eth_mac[0], eth_mac[1],
             eth_mac[2], eth_mac[3], eth_mac[4], eth_mac[5]);

    esp_netif_inherent_config_t inherent_cfg = ESP_NETIF_INHERENT_DEFAULT_ETH();
    inherent_cfg.route_prio = ATS_ETH_ROUTE_PRIO;
    esp_netif_config_t netif_cfg = {
        .base = &inherent_cfg,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };
    s_eth_netif = esp_netif_new(&netif_cfg);
    if (hostname && hostname[0] != '\0') {
        esp_err_t err = esp_netif_set_hostname(s_eth_netif, hostname);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "hostname '%s' rejected: %s", hostname, esp_err_to_name(err));
        }
    }
    /* Recorded for event_handler() to apply on ETHERNET_EVENT_CONNECTED --
     * NOT applied here. The netif is administratively "up" (lwIP's
     * netif_is_up()) the instant esp_netif_new() returns, regardless of any
     * real link, and esp_netif_set_ip_info() fires IP_EVENT_ETH_GOT_IP
     * whenever that's true -- calling it this early made this module claim
     * a real IP unconditionally at boot, whether or not a cable was ever
     * plugged in. See event_handler()'s own comment; this is the fix for a
     * real bug found live 2026-09-13. */
    s_use_dhcp = use_dhcp;
    strlcpy(s_static_ip, ip ? ip : "", sizeof(s_static_ip));
    strlcpy(s_static_netmask, netmask ? netmask : "", sizeof(s_static_netmask));
    strlcpy(s_static_gateway, gateway ? gateway : "", sizeof(s_static_gateway));
    strlcpy(s_static_dns, dns ? dns : "", sizeof(s_static_dns));

    ESP_ERROR_CHECK(esp_netif_attach(s_eth_netif, esp_eth_new_netif_glue(s_eth_handle)));

    ESP_ERROR_CHECK(esp_eth_start(s_eth_handle));
    ESP_LOGI(TAG, "W5500 driver started");
}

#endif /* ATS_BOARD_HAS_ETHERNET */
