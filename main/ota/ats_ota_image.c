#include "ats_ota_image.h"

bool ats_ota_looks_like_esp_image(const uint8_t *buf, size_t len)
{
    return len >= 1 && buf[0] == ATS_OTA_IMAGE_MAGIC;
}

bool ats_ota_looks_like_encrypted_image(const uint8_t *buf, size_t len)
{
    return len >= 4 &&
           buf[0] == ATS_OTA_ENC_IMAGE_MAGIC_0 &&
           buf[1] == ATS_OTA_ENC_IMAGE_MAGIC_1 &&
           buf[2] == ATS_OTA_ENC_IMAGE_MAGIC_2 &&
           buf[3] == ATS_OTA_ENC_IMAGE_MAGIC_3;
}
