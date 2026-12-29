#!/usr/bin/env bash
#
# wifiConfig.sh — flash bench configuration (WiFi, panel, MQTT) into the
# device's NVS partition.
#
#     ./tools/wifiConfig.sh /dev/cu.usbmodem1101
#
# An alternative to the setup page, for test benches. It replaces ALL stored
# settings, including the web password, with what is in the CSV.
#
# Edit tools/dev_nvs.csv first (created from dev_nvs.csv.example on first run).
#
# Notes:
#   - `idf.py flash` does NOT erase NVS, so this survives reflashes.
#     `idf.py erase-flash` wipes it and you re-run this script.
#   - The NVS offset is read from the built partition table when one exists.
#   - esptool resets the chip into its bootloader, so the app does not need
#     to be stopped first.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(dirname "$SCRIPT_DIR")"
CSV="$SCRIPT_DIR/dev_nvs.csv"
TEMPLATE="$SCRIPT_DIR/dev_nvs.csv.example"
OUT_BIN="$PROJECT_DIR/build/dev_nvs.bin"

# Used only when the project has not been built yet; matches partitions*.csv.
DEFAULT_NVS_OFFSET="0x11000"
DEFAULT_NVS_SIZE="0xA000"

die() { printf '\nERROR: %s\n' "$*" >&2; exit 1; }
info() { printf '  %s\n' "$*"; }

# gen_esp32part.py prints sizes as "24K"/"1M"; the NVS generator wants a
# plain number. Normalise to hex.
to_bytes() {
    case "$1" in
        *K|*k) printf '0x%x' $(( ${1%[Kk]} * 1024 )) ;;
        *M|*m) printf '0x%x' $(( ${1%[Mm]} * 1024 * 1024 )) ;;
        *)     printf '0x%x' $(( $1 )) ;;
    esac
}

# ---------------------------------------------------------------- arguments

if [ $# -ne 1 ] || [ "$1" = "-h" ] || [ "$1" = "--help" ]; then
    cat >&2 <<EOF
usage: $(basename "$0") <serial-port>

  e.g. $(basename "$0") /dev/cu.usbmodem1101

Writes tools/dev_nvs.csv into the device's NVS partition.
List candidate ports with:  ls /dev/cu.usbmodem*
EOF
    exit 1
fi

PORT="$1"

# --------------------------------------------------------------- config CSV
#
# Checked before the port, so the CSV can be prepared with nothing plugged in.

if [ ! -f "$CSV" ]; then
    cp "$TEMPLATE" "$CSV"
    die "created $CSV from the template.
       Fill in the CHANGEME_ values, then run this again.
       (dev_nvs.csv is gitignored — it holds real credentials.)"
fi

if grep -q 'CHANGEME_' "$CSV"; then
    printf '\nERROR: %s still has placeholder values:\n\n' "$CSV" >&2
    grep -n 'CHANGEME_' "$CSV" >&2
    printf '\n       Fill these in before flashing.\n' >&2
    exit 1
fi

[ -e "$PORT" ] || die "no such port: $PORT
       Available: $(ls /dev/cu.usbmodem* 2>/dev/null | tr '\n' ' ' || echo '(none)')"

# ------------------------------------------------------------- IDF toolchain

if ! command -v idf.py >/dev/null 2>&1; then
    IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
    [ -f "$IDF_PATH/export.sh" ] || die "ESP-IDF not found.
       Looked for \$IDF_PATH/export.sh at: $IDF_PATH
       Set IDF_PATH, or run '. ~/esp/esp-idf/export.sh' first."
    info "sourcing $IDF_PATH/export.sh"
    # shellcheck disable=SC1091
    . "$IDF_PATH/export.sh" >/dev/null 2>&1 || die "export.sh failed — run it by hand to see why."
fi

IDF_PATH="${IDF_PATH:?IDF_PATH unset even after export.sh}"
NVS_GEN="$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py"
PART_GEN="$IDF_PATH/components/partition_table/gen_esp32part.py"
[ -f "$NVS_GEN" ] || die "missing $NVS_GEN — is \$IDF_PATH really an ESP-IDF checkout?"

# 'esptool' is the current name; 'esptool.py' still works but warns on every
# line in esptool v5+. Prefer the bare command.
if command -v esptool >/dev/null 2>&1;       then ESPTOOL=(esptool)
elif command -v esptool.py >/dev/null 2>&1;  then ESPTOOL=(esptool.py)
elif python3 -m esptool version >/dev/null 2>&1; then ESPTOOL=(python3 -m esptool)
else die "esptool not found. Run '. \$IDF_PATH/export.sh' and try again."
fi

# esptool v5 renamed write_flash -> write-flash and warns on the old spelling;
# v4 only knows the underscore. Pick once, so a failed flash is never retried
# with the other spelling and written twice.
if "${ESPTOOL[@]}" --help 2>&1 | grep -q 'write-flash'; then
    WRITE_CMD="write-flash"
else
    WRITE_CMD="write_flash"
fi

# ------------------------------------------------- locate the NVS partition

NVS_OFFSET="$DEFAULT_NVS_OFFSET"
NVS_SIZE="$DEFAULT_NVS_SIZE"
PART_BIN="$PROJECT_DIR/build/partition_table/partition-table.bin"

if [ -f "$PART_BIN" ] && [ -f "$PART_GEN" ]; then
    # gen_esp32part.py bin->csv gives: name,type,subtype,offset,size,flags
    if line="$(python3 "$PART_GEN" "$PART_BIN" 2>/dev/null \
               | awk -F',' '/^nvs,/ {print $4","$5; exit}')" && [ -n "$line" ]; then
        NVS_OFFSET="$(to_bytes "${line%%,*}")"
        NVS_SIZE="$(to_bytes "${line##*,}")"
        info "partition table: nvs at $NVS_OFFSET, size $NVS_SIZE"
    else
        info "could not parse the built partition table — using defaults"
    fi
else
    info "no build/ partition table yet — using the default nvs offset"
fi

# ------------------------------------------------------------ generate/flash

mkdir -p "$(dirname "$OUT_BIN")"
rm -f "$OUT_BIN"

echo
info "generating NVS image from $(basename "$CSV")"

# nvs_partition_gen filters '#' comments but NOT blank lines, and it takes the
# first line it does see as the column header — so a single blank line above
# the header turns every row into a KeyError. Strip blanks first; that makes
# the CSV survive ordinary editing.
CLEAN_CSV="$PROJECT_DIR/build/dev_nvs.clean.csv"
grep -v '^[[:space:]]*$' "$CSV" > "$CLEAN_CSV"
grep -q '^key,type,encoding,value' "$CLEAN_CSV" \
    || die "$CSV has no 'key,type,encoding,value' header line.
       Compare it against tools/dev_nvs.csv.example."

python3 "$NVS_GEN" generate "$CLEAN_CSV" "$OUT_BIN" "$NVS_SIZE" >/dev/null
rm -f "$CLEAN_CSV"
[ -f "$OUT_BIN" ] || die "nvs_partition_gen produced no output"

echo
info "flashing $OUT_BIN to $PORT at $NVS_OFFSET"
echo
"${ESPTOOL[@]}" --port "$PORT" "$WRITE_CMD" "$NVS_OFFSET" "$OUT_BIN"

cat <<EOF

Done. The device now has its WiFi, panel and MQTT config in NVS.

  Watch it come up:   idf.py -p $PORT monitor
  Re-run this after:  idf.py erase-flash   (a plain 'idf.py flash' keeps NVS)
EOF
