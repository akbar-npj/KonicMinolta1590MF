#!/usr/bin/env bash
# Verifies that the SANE dll loader can find and initialise the backend.
#
# Uses a throwaway SANE_CONFIG_DIR and LD_LIBRARY_PATH so nothing is installed
# system-wide. With no printer attached, scanimage should simply report that no
# scanners were identified -- but the backend must load without errors.
set -e

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(dirname "$SCRIPT_DIR")"

if ! command -v scanimage >/dev/null 2>&1; then
    echo "  SKIP: scanimage not installed"
    exit 0
fi

make -C "$ROOT_DIR/scanner" >/dev/null

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/lib" "$WORK/etc"
ln -sf "$ROOT_DIR/scanner/libsane-km1590mf.so.1" "$WORK/lib/libsane-km1590mf.so.1"
printf 'km1590mf\n' > "$WORK/etc/dll.conf"

OUT="$(
    SANE_CONFIG_DIR="$WORK/etc" \
    LD_LIBRARY_PATH="$WORK/lib" \
    SANE_DEBUG_DLL=4 \
    scanimage -L 2>&1 || true
)"

if printf '%s\n' "$OUT" | grep -qi "couldn't find backend"; then
    echo "FAIL: dll loader could not find the backend" >&2
    printf '%s\n' "$OUT" >&2
    exit 1
fi
if printf '%s\n' "$OUT" | grep -qi "dlopen() failed"; then
    echo "FAIL: dlopen() failed" >&2
    printf '%s\n' "$OUT" >&2
    exit 1
fi
if ! printf '%s\n' "$OUT" | grep -q "libsane-km1590mf.so.1"; then
    echo "FAIL: backend library was not loaded" >&2
    printf '%s\n' "$OUT" >&2
    exit 1
fi

echo "  OK: SANE dll loader found and initialised libsane-km1590mf.so.1"
