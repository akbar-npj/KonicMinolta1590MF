#!/bin/sh
# Enable CUPS as an IPP Everywhere / Mopria gateway so Android's built-in
# print service can print natively to a host-based pagepro 1590MF.
#
# Android sends PDF (or PWG-Raster) over IPP; the printer cannot interpret
# either, so CUPS accepts the job and runs it through rastertokm1590mf.
#
# Usage: sudo ./android-gateway.sh [queue]
set -e

QUEUE="${1:-KM_pagepro_1590MF_net}"

if [ "$(id -u)" -ne 0 ]; then
    echo "Run as root: sudo $0 [queue]" >&2
    exit 1
fi

if ! lpstat -p "$QUEUE" >/dev/null 2>&1; then
    echo "CUPS queue '$QUEUE' not found. Install the driver first." >&2
    exit 1
fi

echo "Sharing '$QUEUE' and listening on all interfaces..."
cupsctl --share-printers --remote-any
lpadmin -p "$QUEUE" -o printer-is-shared=true

if command -v firewall-cmd >/dev/null 2>&1 && firewall-cmd --state >/dev/null 2>&1; then
    firewall-cmd --permanent --add-service=ipp  >/dev/null
    firewall-cmd --permanent --add-service=mdns >/dev/null
    firewall-cmd --reload >/dev/null
    echo "Opened ipp (631/tcp) and mdns (5353/udp) in firewalld."
fi

echo
echo "Advertised IPP endpoints:"
if command -v ippfind >/dev/null 2>&1; then
    ippfind -T 3 2>/dev/null | grep "$QUEUE" || true
fi
echo
echo "On Android: Settings -> Connected devices -> Connection preferences ->"
echo "Printing -> Default Print Service. Choose the entry whose model ends"
echo "with 'Open Source Driver' (this CUPS gateway), not the printer's own"
echo "raw IPP service, which only accepts Brother HBP data."
echo
echo "To revert: cupsctl --no-remote-any --no-share-printers"
