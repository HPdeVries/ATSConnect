#!/usr/bin/env python3
"""
Minimal Titan-passthrough smoke test .

Connects to the ESP32's passthrough TCP bridge (default :10001, a raw byte
pipe to the panel's RS232 link -- see main/service/passthrough.c) and does
just enough of the protocol handshake to prove the pipe actually carries the
panel's own traffic: wake-up, login, node-type, a version query, and a
CMD 0x25 table read of the zone list (numbers + names). Read-only throughout
 -- but login still authenticates against the
live panel with a real password, same as Titan would, so treat it with the
same care as any other login attempt.

Framing is a direct port of link/ats_frame.c.

Usage:
    python3 tools/test_passthrough.py <device-ip-or-host>
    python3 tools/test_passthrough.py atsc-a1b2c3.local --port 10001
    python3 tools/test_passthrough.py 192.168.1.50 --addr 1 --password 0123456789
"""

import argparse
import socket
import sys
import time
from pathlib import Path

SYNC = 0x5E
ESCAPE = 0xFF
ACK_TYPE = 0x41  # fixed regardless of panel address
TABLE_NOT_FOUND_TYPE = 0x47  # "this table/request does not exist on this panel"

TABLE_WORDS = 0x38  # custom/renamed word records
TABLE_ZONES = 0x30  # zone records
CUSTOM_WORD_BASE = 899  # word index >= this is per-installation, not the built-in vocabulary (panel_discovery.h)

STEP_SETTLE_S = 0.25  # mirrors ATS_STEP_SETTLE_MS/ATS_DISC_SETTLE_MS -- pacing, not strictly required
FRAME_TIMEOUT_S = 3.0



def crc16_modbus(data: bytes) -> int:
    crc = 0xFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ 0xA001 if crc & 1 else crc >> 1
    return crc & 0xFFFF


def stuff(body: bytes) -> bytes:
    """Leading sync byte + body, with a literal 0xFF after every 0x5E in
    body (applies to every field, not just SEQ)."""
    out = bytearray([SYNC])
    for b in body:
        out.append(b)
        if b == SYNC:
            out.append(ESCAPE)
    return bytes(out)


def build_short(type_byte: int, seq: int) -> bytes:
    body = bytes([type_byte, seq])
    crc = crc16_modbus(body)
    return stuff(body + bytes([crc & 0xFF, (crc >> 8) & 0xFF]))


def build_long(type_byte: int, seq: int, cmd: int, payload: bytes) -> bytes:
    body = bytes([type_byte, seq, cmd, len(payload)]) + payload
    crc = crc16_modbus(body)
    return stuff(body + bytes([crc & 0xFF, (crc >> 8) & 0xFF]))


def encode_password(digits10: str) -> bytes:
    """Nibble-swapped BCD: digit pair (d0, d1) packs
    as (d1 << 4) | d0, five bytes for ten digits."""
    if len(digits10) != 10 or not digits10.isdigit():
        raise ValueError("password must be exactly 10 digits")
    out = bytearray(5)
    for i in range(5):
        d0 = int(digits10[2 * i])
        d1 = int(digits10[2 * i + 1])
        out[i] = (d1 << 4) | d0
    return bytes(out)


def type_cmd(addr: int) -> int:
    return ((addr & 0x03) << 6) | 0x20  # client -> panel


def type_resp(addr: int) -> int:
    return (addr & 0x03) << 6  # panel -> client


def load_builtin_words(path) -> dict:
    """<index>\t<text> pairs, see docs/ZONE_NAMES.md. The panel does not send
    its built-in vocabulary; without a list those words show as <wNNN>."""
    words = {}
    if path is None:
        return words
    try:
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.rstrip("\n")
                if not line or line.startswith("#"):
                    continue
                idx_s, _, text = line.partition("\t")
                words[int(idx_s)] = text
    except OSError as e:
        print(f"warning: couldn't load {path} ({e}) -- built-in word names will show as <wNNN>", file=sys.stderr)
    return words


def latin1_field(raw: bytes) -> str:
    """NUL-padded Latin-1 text field."""
    end = raw.find(b"\x00")
    if end >= 0:
        raw = raw[:end]
    return raw.decode("latin-1")


def apply_word_record(rec: bytes, custom_words: dict) -> int:
    """TABLE 0x38 record: 17 bytes, [SLOT][16 bytes
    Latin-1 text, NUL-padded]. Returns the slot number for paging."""
    if len(rec) < 2:
        return 0
    slot = rec[0]
    text = latin1_field(rec[1:])
    if text:
        custom_words[CUSTOM_WORD_BASE + slot] = text
    return slot


def apply_zone_record(rec: bytes, builtin_words: dict, custom_words: dict, zones_out: list) -> int:
    """TABLE 0x30 record: offsets 0-1 zone number
    (LE16), 6/8/10/12 name word-index low bytes (up to 4 slots), 14 the
    shared high-bits byte (2 bits/slot, for indices > 255). Direct port of
    panel_discovery.c's apply_zone_record(). Returns the zone number for
    paging."""
    if len(rec) < 5:
        return 0
    zone = rec[0] | (rec[1] << 8)
    high = rec[14] if len(rec) > 14 else 0

    idxs = []
    for slot, off in enumerate((6, 8, 10, 12)):
        if off >= len(rec) or rec[off] == 0:
            continue
        idxs.append((((high >> (2 * slot)) & 0x03) << 8) | rec[off])

    def word(idx):
        table = custom_words if idx >= CUSTOM_WORD_BASE else builtin_words
        return table.get(idx, f"<w{idx}>")

    name = " ".join(word(idx) for idx in idxs)
    zones_out.append((zone, name))
    return zone


def read_table(link: "Link", cmd_type: int, table: int, mode: str, apply_record) -> int:
    """Pages through a CMD 0x25 table read,
    calling apply_record(record_bytes) -> pagination index (the record's
    own number/slot) for every record. mode 'b': 2-byte start (zones,
    users). mode 'c': 1-byte start + 0xFF end, "everything from START on"
    (areas, words). Direct port of panel_discovery.c's send_request()/
    ats_panel_discovery_on_frame(); stops on the first empty-page ACK,
    same as the firmware, rather than retrying an empty table 3x
     -- fine for a one-shot diagnostic read."""
    start = 1
    total = 0
    while True:
        if mode == "b":
            payload = bytes([table, start & 0xFF, (start >> 8) & 0xFF, 0x00, 0x01])
        else:
            payload = bytes([table, start & 0xFF, 0xFF])
        link.send(build_long(cmd_type, 0, 0x25, payload))

        frame = link.read_frame()
        if frame is None:
            print(f"  (timeout reading table 0x{table:02X} from record {start})", file=sys.stderr)
            break
        if not frame["is_long"]:
            if frame["type"] == TABLE_NOT_FOUND_TYPE:
                print(f"  table 0x{table:02X} doesn't exist on this panel", file=sys.stderr)
            break  # ACK (0x41): empty page, end of table

        if frame["cmd"] == 0x7D:  # array:response, multiple records
            p = frame["payload"]
            if len(p) < 2 or p[0] != table or p[1] == 0:
                break
            reclen = p[1]
            records, count = p[2:], (len(p) - 2) // reclen
        elif frame["cmd"] == table:  # exactly one record, no RECLEN prefix
            if not frame["payload"]:
                break
            reclen, records, count = frame["len"], frame["payload"], 1
        else:
            break

        last_index = 0
        for i in range(count):
            last_index = apply_record(records[i * reclen : (i + 1) * reclen])
        total += count
        if last_index < start:
            break  # a page that doesn't advance would loop forever
        start = last_index + 1
        time.sleep(STEP_SETTLE_S)
    return total


def describe_frame(frame: dict) -> str:
    if frame is None:
        return "(nothing -- timed out with no reply at all)"
    if not frame["is_long"]:
        return f"short frame type=0x{frame['type']:02X} seq={frame['seq']}"
    return (f"long frame type=0x{frame['type']:02X} seq={frame['seq']} "
            f"cmd=0x{frame['cmd']:02X} len={frame['len']} payload={frame['payload'].hex()}")


class Link:
    """Reads frames off the passthrough socket -- a direct port of
    link/ats_frame.c's candidate-length/unstuff/CRC-verify/one-byte-resync
    logic, simplified for a single test session
    instead of a streaming ring buffer."""

    def __init__(self, sock: socket.socket, resp_type: int, verbose: bool = False):
        self.sock = sock
        self.resp_type = resp_type
        self.buf = bytearray()
        self.verbose = verbose

    def _fill(self, timeout: float) -> bool:
        if timeout <= 0:
            return False
        self.sock.settimeout(timeout)
        try:
            chunk = self.sock.recv(4096)
        except socket.timeout:
            return False
        if not chunk:
            raise ConnectionError("passthrough connection closed by the device")
        if self.verbose:
            print(f"  << {chunk.hex()}")
        self.buf += chunk
        return True

    def _unstuff(self, want: int, deadline: float):
        """Returns `want` unescaped bytes starting after the leading sync
        byte, waiting for more data (up to `deadline`) as needed. Returns
        None on timeout."""
        while True:
            out = []
            i = 1
            ok = True
            while len(out) < want:
                if i >= len(self.buf):
                    ok = False
                    break
                b = self.buf[i]
                i += 1
                out.append(b)
                if b == SYNC and len(out) < want:
                    if i >= len(self.buf):
                        ok = False
                        break
                    if self.buf[i] == ESCAPE:
                        i += 1
            if ok:
                return out, i
            if not self._fill(deadline - time.time()):
                return None

    def read_frame(self, timeout: float = FRAME_TIMEOUT_S):
        deadline = time.time() + timeout
        while True:
            while self.buf and self.buf[0] != SYNC:
                del self.buf[0]
            if not self.buf:
                if not self._fill(deadline - time.time()):
                    if self.verbose and self.buf:
                        print(f"  (timed out; {len(self.buf)} unresolved byte(s) buffered: {bytes(self.buf).hex()})")
                    return None
                continue  # newly-arrived bytes may not start on a sync byte -- re-check before parsing

            hdr = self._unstuff(4, deadline)
            if hdr is None:
                return None
            vals, used = hdr
            is_long = vals[0] == self.resp_type

            if is_long:
                length = vals[3]
                full = self._unstuff(4 + length + 2, deadline)
            else:
                full = (vals, used)
            if full is None:
                return None
            vals, used = full

            body = bytes(vals[:-2])
            crc_recv = vals[-2] | (vals[-1] << 8)
            if crc16_modbus(body) != crc_recv:
                if self.verbose:
                    print(f"  (CRC mismatch on candidate {bytes(vals).hex()} -- dropping one byte and resyncing)")
                del self.buf[0]  # bad CRC -- resync one byte at a time
                continue

            del self.buf[:used]
            frame = {"type": vals[0], "seq": vals[1], "is_long": is_long}
            if is_long:
                frame["cmd"] = vals[2]
                frame["len"] = vals[3]
                frame["payload"] = bytes(vals[4 : 4 + vals[3]])
            if self.verbose:
                print(f"  -> parsed {describe_frame(frame)}")
            return frame

    def send(self, raw: bytes):
        if self.verbose:
            print(f"  >> {raw.hex()}")
        self.sock.sendall(raw)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("host", help="ATS Connect device IP or hostname (e.g. atsc-a1b2c3.local)")
    ap.add_argument("--port", type=int, default=10001, help="passthrough TCP port (default 10001)")
    ap.add_argument("--addr", type=int, default=1, help="panel address, 0-3 (default 1)")
    ap.add_argument("--password", default="0123456789", help="panel security password, 10 digits (default factory)")
    ap.add_argument("--words", help="word list: <index><TAB><text> per line (docs/ZONE_NAMES.md)")
    ap.add_argument("-v", "--verbose", action="store_true", help="hex-dump every byte sent/received and every parsed frame")
    args = ap.parse_args()

    try:
        password_bcd = encode_password(args.password)
    except ValueError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1

    cmd_type = type_cmd(args.addr)
    resp_type = type_resp(args.addr)

    print(f"connecting to {args.host}:{args.port} ...")
    try:
        sock = socket.create_connection((args.host, args.port), timeout=5.0)
    except OSError as e:
        print(f"connect failed: {e}", file=sys.stderr)
        print("if passthrough was just turned on, the device holds the port closed "
              "for ~90s after boot before it starts listening (spec the design notes)", file=sys.stderr)
        return 1

    link = Link(sock, resp_type, verbose=args.verbose)
    try:
        print("wake-up burst")
        link.send(bytes([SYNC]) * 5)
        time.sleep(STEP_SETTLE_S)

        print(f"login (addr={args.addr})")
        link.send(build_long(cmd_type, 0, 0x01, bytes([args.addr]) + password_bcd))
        frame = link.read_frame()
        if frame is None or frame["is_long"] or frame["type"] != ACK_TYPE:
            print(f"no login ACK -- got {describe_frame(frame)}", file=sys.stderr)
            print("wrong password/address and the panel not answering look identical on the "
                  "wire -- rerun with -v to see the raw bytes", file=sys.stderr)
            return 1
        print("  login ACK")
        time.sleep(STEP_SETTLE_S)

        print("node-type request")
        link.send(build_long(cmd_type, 0, 0x7A, b""))
        # The short 0x41 ACK before the long 0x7A response is OPTIONAL --
        # panel_session.c's own NODE_TYPE handling treats "got the ACK" and
        # "got the response" as independent conditions, not a required
        # order, and a real ATS3001 was observed skipping the ACK entirely
        # and replying with the response directly. Tolerate zero or one
        # ACK frames before the response that actually matters.
        deadline = time.time() + FRAME_TIMEOUT_S
        frame = None
        while time.time() < deadline:
            frame = link.read_frame(timeout=deadline - time.time())
            if frame is None:
                break
            if frame["is_long"] and frame["cmd"] == 0x7A:
                break
            if not frame["is_long"] and frame["type"] == ACK_TYPE:
                continue  # optional ACK -- keep waiting for the response
            break  # anything else is unexpected -- stop and report it
        if frame is None or not frame["is_long"] or frame["cmd"] != 0x7A:
            print(f"no node-type response -- got {describe_frame(frame)}", file=sys.stderr)
            return 1
        print("  node-type ok")
        time.sleep(STEP_SETTLE_S)

        print("version request")
        link.send(build_long(cmd_type, 0, 0x23, b""))
        frame = link.read_frame()
        if frame is None or not frame["is_long"] or frame["cmd"] != 0x24:
            print(f"no version response -- got {describe_frame(frame)}", file=sys.stderr)
            return 1

        # payload[0] is a leading space in every observed capture
        # ; panel_session.c skips it the same way.
        version = frame["payload"][1:].decode("ascii", errors="replace")
        print(f"panel firmware version: {version}")
        time.sleep(STEP_SETTLE_S)

        # Words first, same order as panel_discovery.c: a zone can reference
        # either a built-in word (from --words) or a per-installation rename (only ever known by
        # reading TABLE 0x38 live).
        print("reading custom words (TABLE 0x38)")
        custom_words = {}
        n_words = read_table(link, cmd_type, TABLE_WORDS, "c",
                              lambda rec: apply_word_record(rec, custom_words))
        print(f"  {n_words} custom word(s)")
        time.sleep(STEP_SETTLE_S)

        print("reading zones (TABLE 0x30)")
        builtin_words = load_builtin_words(args.words)
        zones = []
        read_table(link, cmd_type, TABLE_ZONES, "b",
                   lambda rec: apply_zone_record(rec, builtin_words, custom_words, zones))

        print(f"\n{len(zones)} zone(s):")
        for number, name in zones:
            print(f"  {number:3d}  {name}")
        return 0
    except ConnectionError as e:
        print(f"error: {e}", file=sys.stderr)
        return 1
    finally:
        sock.close()


if __name__ == "__main__":
    sys.exit(main())
