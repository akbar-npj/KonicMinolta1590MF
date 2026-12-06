#!/usr/bin/env bash
# ==============================================================================
# End-to-end round-trip test for the printer filter.
#
# 1. Generate a synthetic 1-bit CUPS raster (make_raster).
# 2. Run the real CUPS filter on it.
# 3. Decode the resulting Brother 1030 stream with the independent upstream
#    brdecode tool.
# 4. Compare the decoded bitmap with the original.
#
# This verifies the encoder, block framing and PJL wrapping on the host
# architecture without needing the physical printer.
# ==============================================================================
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"
CXX="${CXX:-g++}"
CFLAGS="-std=c++11 -O2 -I$ROOT_DIR/printer/src"

LIB_CUPS="-lcups"
if [ -f /usr/lib64/libcups.so.2 ]; then
    LIB_CUPS="/usr/lib64/libcups.so.2"
fi

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

if [ ! -x "$ROOT_DIR/printer/rastertokm1590mf" ]; then
    echo "  Building filter..."
    make -C "$ROOT_DIR/printer" >/dev/null
fi

echo "  Building round-trip tools..."
"$CXX" $CFLAGS "$SCRIPT_DIR/make_raster.cc" -o "$WORK/make_raster" $LIB_CUPS
"$CXX" -std=c++11 -O2 "$SCRIPT_DIR/brdecode.cc" -o "$WORK/brdecode"

echo "  Generating raster + expected image..."
"$WORK/make_raster" "$WORK/in.raster" "$WORK/expected.pbm"

echo "  Running filter..."
"$ROOT_DIR/printer/rastertokm1590mf" 1 test "round trip" 1 "" \
    < "$WORK/in.raster" > "$WORK/out.br3" 2> "$WORK/filter.log"
cat "$WORK/filter.log"

echo "  Decoding filter output..."
"$WORK/brdecode" "$WORK/out.br3" "$WORK/out" >/dev/null

if ! cmp -s "$WORK/expected.pbm" "$WORK/out-1.pbm"; then
    echo "FAIL: decoded bitmap differs from the original." >&2
    echo "  expected: $WORK/expected.pbm" >&2
    echo "  actual:   $WORK/out-1.pbm" >&2
    exit 1
fi

if ! grep -q "PJL SET MEDIATYPE = PLAIN" "$WORK/out.br3"; then
    echo "FAIL: expected PJL MEDIATYPE=PLAIN in filter output." >&2
    exit 1
fi

echo "  OK: raster -> 1030 -> raster round-trip is lossless."

echo "  Checking option mapping (1200HQ, duplex, thick, MP tray, Letter)..."
"$WORK/make_raster" "$WORK/opt.raster" "$WORK/opt.pbm" \
    1200 1 THICK 4 Letter
"$ROOT_DIR/printer/rastertokm1590mf" 2 test "options" 1 "" \
    < "$WORK/opt.raster" > "$WORK/opt.br3" 2>/dev/null

for expected in \
    "PJL SET RAS1200MODE = TRUE" \
    "PJL SET RESOLUTION = 600" \
    "PJL SET SOURCETRAY = MP" \
    "PJL SET MEDIATYPE = THICK" \
    "PJL SET PAPER = LETTER"
do
    if ! grep -q "$expected" "$WORK/opt.br3"; then
        echo "FAIL: missing '$expected' in PJL header." >&2
        exit 1
    fi
done

if ! grep -aq "$(printf '\033&l2S')" "$WORK/opt.br3"; then
    echo "FAIL: duplex command (ESC&l2S) not emitted." >&2
    exit 1
fi

echo "  OK: resolution, tray, media type, paper and duplex map correctly."

