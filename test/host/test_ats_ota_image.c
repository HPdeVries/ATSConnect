/* ats_ota_image.c's one portable check -- everything
 * else in the OTA feature is ESP-IDF-only (esp_ota_ops, esp_https_ota). */

#include <string.h>

#include "ats_ota_image.h"
#include "test_util.h"

static void test_valid_magic_byte(void)
{
    uint8_t buf[16];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0xE9;
    EXPECT(ats_ota_looks_like_esp_image(buf, sizeof(buf)));
}

static void test_valid_magic_byte_single_byte_chunk(void)
{
    /* Must work off just the first byte -- that's all the caller has
     * available at the moment it checks (the first httpd_req_recv() chunk
     * could in principle be as small as 1 byte). */
    uint8_t buf[1] = { 0xE9 };
    EXPECT(ats_ota_looks_like_esp_image(buf, 1));
}

static void test_wrong_magic_byte_rejected(void)
{
    uint8_t buf[16];
    memset(buf, 0, sizeof(buf));
    buf[0] = 0x00;
    EXPECT(!ats_ota_looks_like_esp_image(buf, sizeof(buf)));

    /* A PNG, PDF, or plain-text file -- the realistic "wrong file uploaded"
     * cases this check exists to catch fast. */
    uint8_t png[4] = { 0x89, 0x50, 0x4E, 0x47 };
    EXPECT(!ats_ota_looks_like_esp_image(png, sizeof(png)));
}

static void test_empty_buffer_rejected(void)
{
    uint8_t buf[1] = { 0xE9 };
    EXPECT(!ats_ota_looks_like_esp_image(buf, 0)); /* len==0 is "not enough data", not "yes" */
}


/* ---- pre-encrypted images ---- */

/* The first four bytes of a real artifact produced by
 * tools/encrypt_release.sh, checked against the file rather than copied from
 * the component header: 0x0788b6cf stored little-endian. */
static const uint8_t ENC_MAGIC[4] = { 0xCF, 0xB6, 0x88, 0x07 };

static void test_encrypted_magic_accepted(void)
{
    uint8_t buf[64];
    memset(buf, 0xAA, sizeof(buf));
    memcpy(buf, ENC_MAGIC, sizeof(ENC_MAGIC));
    EXPECT(ats_ota_looks_like_encrypted_image(buf, sizeof(buf)));
    EXPECT(ats_ota_looks_like_encrypted_image(buf, 4)); /* exactly enough */
}

static void test_encrypted_magic_needs_all_four_bytes(void)
{
    uint8_t buf[4];
    memcpy(buf, ENC_MAGIC, sizeof(buf));
    /* Three bytes is "not enough data yet", not "yes" -- same rule as the
     * plain check, and the reason both take a length at all: the caller has
     * only whatever the first recv() delivered. */
    EXPECT(!ats_ota_looks_like_encrypted_image(buf, 3));
    EXPECT(!ats_ota_looks_like_encrypted_image(buf, 0));

    /* One byte right, the rest wrong: this is what a one-byte comparison
     * would have accepted, and why all four are checked. */
    uint8_t near_miss[4] = { 0xCF, 0x00, 0x00, 0x00 };
    EXPECT(!ats_ota_looks_like_encrypted_image(near_miss, sizeof(near_miss)));
}

static void test_the_two_kinds_are_distinguishable(void)
{
    /* The whole point of having both checks: a plaintext image and an
     * encrypted one must be told apart, so the web UI can say which of the
     * two things is wrong instead of calling a correct encrypted file
     * "not a firmware image". */
    uint8_t plain[4] = { 0xE9, 0x00, 0x00, 0x00 };
    EXPECT(ats_ota_looks_like_esp_image(plain, sizeof(plain)));
    EXPECT(!ats_ota_looks_like_encrypted_image(plain, sizeof(plain)));

    uint8_t enc[4];
    memcpy(enc, ENC_MAGIC, sizeof(enc));
    EXPECT(!ats_ota_looks_like_esp_image(enc, sizeof(enc)));
    EXPECT(ats_ota_looks_like_encrypted_image(enc, sizeof(enc)));
}

int main(void)
{
    test_valid_magic_byte();
    test_valid_magic_byte_single_byte_chunk();
    test_wrong_magic_byte_rejected();
    test_empty_buffer_rejected();
    test_encrypted_magic_accepted();
    test_encrypted_magic_needs_all_four_bytes();
    test_the_two_kinds_are_distinguishable();
    return test_summary("test_ats_ota_image");
}
