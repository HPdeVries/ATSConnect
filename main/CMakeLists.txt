# esp_eth/esp_driver_spi are in-tree ESP-IDF components (unlike mqtt/mdns/
# which are registry-managed) -- required
# unconditionally, same as esp_wifi, since net/ats_eth.c is an empty
# translation unit on a board without ATS_BOARD_HAS_ETHERNET and the linker's
# --gc-sections strips the unused esp_eth core from that build.
#
# `w5500` (the W5500 MAC/PHY driver itself) is different: it is a
# *registry-managed* component (main/idf_component.yml, espressif/w5500),
# fetched only for boards whose manifest dependency actually names it, and it
# does not exist as a component at all on a build that never fetched it --
# referencing it in PRIV_REQUIRES unconditionally would break the C3 build.
# CONFIG_ATS_BOARD_S3_PRODUCTION is available here as a CMake variable
# because Kconfig has already run by the time component CMakeLists.txt files
# are processed (standard ESP-IDF build ordering) -- this is the first
# board-conditional in this file; every other board difference lives entirely
# in board_config.h's #if, per that header's own stated rule.
set(ats_priv_requires
    esp_driver_gpio esp_driver_uart esp_driver_spi nvs_flash esp_timer
    esp_wifi esp_netif esp_event esp_eth mqtt mdns
    esp_http_server esp_hw_support lwip
    esp_http_client mbedtls
    app_update esp_app_format
)
if(CONFIG_ATS_BOARD_S3_PRODUCTION)
    list(APPEND ats_priv_requires w5500)
endif()

idf_component_register(
    SRC_DIRS "." "link" "panel" "model" "net" "mqtt" "web" "notify" "ota" "control" "service"
    INCLUDE_DIRS "." "link" "panel" "model" "net" "mqtt" "web" "notify" "ota" "control" "service"
    PRIV_REQUIRES ${ats_priv_requires}
)
