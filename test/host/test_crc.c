/* CRC-16/MODBUS vectors, every one taken from a real captured frame in
 * the design notes (basic/RS232 framing, panel address 1). Each
 * expected value is the frame's own trailing CRC_LO/CRC_HI, reassembled
 * little-endian. */

#include "ats_crc.h"
#include "test_util.h"

static void check(const char *name, const uint8_t *data, size_t len, uint16_t expect)
{
    uint16_t got = ats_crc16_modbus(data, len);
    if (got != expect) {
        fprintf(stderr, "FAIL %s: crc=0x%04x expected=0x%04x\n", name, got, expect);
        g_fail_count++;
    }
}

int main(void)
{
    uint8_t login[]        = { 0x60, 0x00, 0x01, 0x06, 0x01, 0x10, 0x32, 0x54, 0x76, 0x98 };
    uint8_t login_ack[]    = { 0x41, 0x00 };
    uint8_t node_req[]     = { 0x60, 0x00, 0x7A, 0x00 };
    uint8_t node_resp[]    = { 0x40, 0x00, 0x7A, 0x05, 0x20, 0x00, 0x00, 0x00, 0x40 };
    uint8_t ver_req[]      = { 0x60, 0x00, 0x23, 0x00 };
    uint8_t ver_resp[]     = { 0x40, 0x00, 0x24, 0x0D, 0x20, 0x33, 0x30, 0x30, 0x31,
                                0x2E, 0x30, 0x34, 0x30, 0x37, 0x2E, 0x31, 0x30 };
    uint8_t keepalive[]    = { 0x64, 0x00 };
    uint8_t event[]        = { 0x40, 0x00, 0x0F, 0x0C, 0x0C, 0xC9, 0xBD, 0x6D,
                                0x0B, 0x02, 0x00, 0x02, 0x00, 0x00, 0x00, 0x00 };
    uint8_t event_ack[]    = { 0x73, 0x00 };
    uint8_t batch_complete[] = { 0x45, 0x00 };

    check("login", login, sizeof(login), 0xC57C);
    check("login_ack", login_ack, sizeof(login_ack), 0xE031);
    check("node_req", node_req, sizeof(node_req), 0x443D);
    check("node_resp", node_resp, sizeof(node_resp), 0x9660);
    check("ver_req", ver_req, sizeof(ver_req), 0x1407);
    check("ver_resp", ver_resp, sizeof(ver_resp), 0x2678);
    check("keepalive", keepalive, sizeof(keepalive), 0x702B);
    check("event", event, sizeof(event), 0x802E);
    check("event_ack", event_ack, sizeof(event_ack), 0x8024);
    check("batch_complete", batch_complete, sizeof(batch_complete), 0x2033);

    return test_summary("test_crc");
}
