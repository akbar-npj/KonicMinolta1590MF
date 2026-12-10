#!/bin/bash
# Round-trip tests for km1590mf-topdf (text/JPEG/PNG -> PDF).
#
#   bash tests/test_topdf.sh
#
# Needs pdfinfo + pdftotext (poppler-utils).  The JPEG case is skipped when
# neither `convert` nor `magick` is available.

set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
TOPDF="$ROOT/printer/km1590mf-topdf"
TMP=$(mktemp -d)
fail=0

pass() { printf '  \033[32mok\033[0m   %s\n' "$1"; }
bad()  { printf '  \033[31mFAIL\033[0m %s\n' "$1"; fail=1; }
skip() { printf '  \033[33mskip\033[0m %s\n' "$1"; }

trap 'rm -rf "$TMP"' EXIT

[ -x "$TOPDF" ] || { echo "not built: $TOPDF (run make in printer/)"; exit 1; }
command -v pdfinfo >/dev/null || { echo "pdfinfo missing (poppler-utils)"; exit 1; }

echo "== text/plain"
printf 'Konica Minolta pagepro 1590MF\n(parens) and \\backslash\\\n' > "$TMP/t.txt"
"$TOPDF" 1 u t 1 PageSize=A4 "$TMP/t.txt" > "$TMP/t.pdf" || bad "filter failed"
[ "$(pdfinfo "$TMP/t.pdf" 2>/dev/null | awk '/^Pages:/{print $2}')" = "1" ] \
    && pass "one page" || bad "page count"
if command -v pdftotext >/dev/null; then
    txt=$(pdftotext "$TMP/t.pdf" - 2>/dev/null)
    case "$txt" in
        *"pagepro 1590MF"*) pass "text survives the round trip" ;;
        *) bad "text missing: $txt" ;;
    esac
    case "$txt" in
        *"(parens) and \\backslash\\"*) pass "parentheses and backslash escaped" ;;
        *) bad "escaping broken: $txt" ;;
    esac
fi

echo "== pagination"
python3 - "$TMP/long.txt" <<'EOF'
import sys
with open(sys.argv[1], "w") as f:
    for i in range(1, 201):
        f.write("line %03d %s\n" % (i, "y" * 100))
EOF
"$TOPDF" 1 u t 1 PageSize=A4 "$TMP/long.txt" > "$TMP/long.pdf"
pages=$(pdfinfo "$TMP/long.pdf" 2>/dev/null | awk '/^Pages:/{print $2}')
[ "${pages:-0}" -gt 1 ] && pass "200 long lines -> $pages pages" || bad "no pagination ($pages)"

echo "== PageSize is honoured"
"$TOPDF" 1 u t 1 PageSize=Letter "$TMP/t.txt" > "$TMP/letter.pdf"
case "$(pdfinfo "$TMP/letter.pdf" 2>/dev/null)" in
    *"612 x 792"*) pass "Letter MediaBox" ;;
    *) bad "Letter size not applied" ;;
esac

echo "== image/png"
python3 - "$TMP/i.png" <<'EOF'
import struct, sys, zlib
w, h = 64, 48
raw = b"".join(b"\x00" + bytes([(x * 4) % 256, (y * 5) % 256, 128] * 1) * w
               for y in range(h) for x in [0])
# one row per line, RGB triples
rows = []
for y in range(h):
    row = bytearray([0])
    for x in range(w):
        row += bytes([(x * 4) % 256, (y * 5) % 256, 128])
    rows.append(bytes(row))
raw = b"".join(rows)
def chunk(t, d):
    c = t + d
    return struct.pack(">I", len(d)) + c + struct.pack(">I", zlib.crc32(c) & 0xffffffff)
png = b"\x89PNG\r\n\x1a\n"
png += chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
png += chunk(b"IDAT", zlib.compress(raw, 9))
png += chunk(b"IEND", b"")
open(sys.argv[1], "wb").write(png)
EOF
"$TOPDF" 1 u t 1 PageSize=A4 "$TMP/i.png" > "$TMP/i.pdf" || bad "png filter failed"
if command -v pdfimages >/dev/null; then
    pdfimages -list "$TMP/i.pdf" 2>/dev/null | grep -q " 64 *48 " \
        && pass "PNG embedded at 64x48 (Flate)" || bad "PNG image missing"
else
    grep -q "FlateDecode" "$TMP/i.pdf" && pass "PNG Flate stream present" || bad "no Flate stream"
fi

echo "== image/jpeg"
CONV=""
command -v convert >/dev/null && CONV=convert
[ -z "$CONV" ] && command -v magick >/dev/null && CONV=magick
if [ -n "$CONV" ]; then
    $CONV -size 80x60 xc:navy "$TMP/i.jpg" 2>/dev/null
    "$TOPDF" 1 u t 1 PageSize=A4 "$TMP/i.jpg" > "$TMP/j.pdf" || bad "jpeg filter failed"
    if command -v pdfimages >/dev/null; then
        pdfimages -list "$TMP/j.pdf" 2>/dev/null | grep -q " jpeg " \
            && pass "JPEG passed through as DCTDecode" || bad "JPEG image missing"
    else
        grep -q "DCTDecode" "$TMP/j.pdf" && pass "DCTDecode stream present" || bad "no DCT stream"
    fi
else
    skip "no ImageMagick, cannot build a JPEG"
fi

echo "== bad input"
printf '' > "$TMP/empty"
"$TOPDF" 1 u t 1 PageSize=A4 "$TMP/empty" >/dev/null 2>/dev/null
[ $? -ne 0 ] && pass "empty input rejected" || bad "empty input accepted"

echo
if [ $fail -eq 0 ]; then echo "all topdf tests passed"; else echo "topdf tests FAILED"; fi
exit $fail
