#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "ats_sha256.h"

static void check(const char *label, const char *data, const char *expected_hex)
{
    char hex[65];
    ats_sha256_hex((const uint8_t *)data, strlen(data), hex);
    if (strcmp(hex, expected_hex) != 0) {
        printf("FAIL %s: got %s want %s\n", label, hex, expected_hex);
        assert(0);
    }
    printf("ok %s\n", label);
}

int main(void)
{
    check("empty", "", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    check("abc", "abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    check("quick fox", "The quick brown fox jumps over the lazy dog",
          "d7a8fbb307d7809469ca9abcb0082e4f8d5651e46d3cdb762d02d0bf37c9e592");

    /* 56-byte NIST test message -- crosses the single-block padding
     * boundary, unlike the shorter cases above. */
    check("56 chars", "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");

    printf("all tests passed\n");
    return 0;
}
