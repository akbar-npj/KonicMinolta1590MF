#!/bin/bash
# Cross-build the two binaries for musl/aarch64 and install them on an OpenWrt
# router, then point the queue at the status-reporting backend.
#
#   ./deploy-router.sh root@192.168.9.1 192.168.9.100 [QUEUE]
#
# Override the toolchain/sysroot with OPENWRT=... (default: the sibling
# msm8916-openwrt-clean tree) or CC=/CROSS_CFLAGS= if you have your own.

set -eu

ROUTER=${1:?usage: $0 root@router printer-ip [queue]}
PRINTER_IP=${2:?usage: $0 root@router printer-ip [queue]}
QUEUE=${3:-KM1590mf}

HERE=$(cd "$(dirname "$0")" && pwd)
OPENWRT=${OPENWRT:-$HERE/../../msm8916-openwrt-clean/openwrt}
TC=$(echo "$OPENWRT"/staging_dir/toolchain-aarch64_generic_gcc-*_musl)
SYSROOT=$(echo "$OPENWRT"/staging_dir/target-aarch64_generic_musl)
CC=${CC:-$TC/bin/aarch64-openwrt-linux-musl-gcc}

[ -x "$CC" ] || { echo "toolchain not found: $CC" >&2; exit 1; }
[ -d "$SYSROOT/usr/include" ] || { echo "sysroot not found: $SYSROOT" >&2; exit 1; }
# The wrapper otherwise warns three times per compile.
export STAGING_DIR="$OPENWRT/staging_dir"

echo "== cross-building"
make -C "$HERE" -B km1590mf km1590mf-topdf \
    CC="$CC" \
    CFLAGS="-O2 -Wall -Wextra --sysroot=$SYSROOT" \
    PNG_CFLAGS="-I$SYSROOT/usr/include" \
    PNG_LIBS="-L$SYSROOT/usr/lib -lpng16 -lz"

# dropbear refuses scp on some builds; `cat >` always works.
put() {
    ssh "$ROUTER" "cat > '$2' && chmod '$3' '$2'" < "$1"
    echo "  -> $2"
}

echo "== installing on $ROUTER"
put "$HERE/km1590mf-topdf" /usr/lib/cups/filter/km1590mf-topdf 755
put "$HERE/km1590mf" /usr/lib/cups/backend/km1590mf 700
for f in "$HERE"/mime/*.convs; do
    put "$f" "/usr/share/cups/mime/$(basename "$f")" 644
done

echo "== checking the device answers"
ssh "$ROUTER" "/usr/lib/cups/backend/km1590mf --probe km1590mf://$PRINTER_IP:9100" \
    || { echo "probe failed; queue left alone" >&2; exit 1; }

echo "== pointing $QUEUE at the backend"
ssh "$ROUTER" "lpadmin -p '$QUEUE' -v 'km1590mf://$PRINTER_IP:9100' && lpstat -v '$QUEUE'"

echo
echo "note: printer/km1590mf and printer/km1590mf-topdf are now musl/aarch64;"
echo "      run 'make -C printer -B' to restore the host build."
