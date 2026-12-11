#!/bin/bash
# Test the km1590mf backend against a fake 9100 printer.
#
#   bash tests/test_ustatus_backend.sh [--real km1590mf://host]
#
# With --real the probe is run against a physical printer instead of the fake
# server; the job path still uses the fake one.

set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
BACKEND="$ROOT/printer/km1590mf"
PORT=${PORT:-19177}
fail=0

pass() { printf '  \033[32mok\033[0m   %s\n' "$1"; }
bad()  { printf '  \033[31mFAIL\033[0m %s\n' "$1"; fail=1; }

[ -x "$BACKEND" ] || { echo "backend not built: $BACKEND"; exit 1; }

export FAKE_LOG="${FAKE_LOG:-$(mktemp)}"
: > "$FAKE_LOG"

echo "== probe against the fake printer"
python3 "$HERE/fake_printer.py" --port "$PORT" --jam --verbose 2>/tmp/fake_printer.log &
FAKE=$!
trap 'kill $FAKE 2>/dev/null' EXIT
sleep 0.4

out=$("$BACKEND" --probe "km1590mf://127.0.0.1:$PORT" 2>&1)
rc=$?
if [ $rc -eq 0 ]; then pass "probe exits 0"; else bad "probe exit $rc: $out"; fi
case "$out" in
    *40000*Sleep*) pass "probe reports CODE=40000 Sleep" ;;
    *) bad "unexpected probe output: $out" ;;
esac
# probe mode parses only; it must not emit STATE lines to its caller.
case "$out" in
    *"STATE:"*) bad "probe emitted STATE: $out" ;;
    *) pass "probe is quiet" ;;
esac

echo "== job path: jam then clear"
# A page ends with a form feed, exactly like rastertokm1590mf's output.
printf 'job data\f\n' > /tmp/ustatus_job.txt
err=$(DEVICE_URI="km1590mf://127.0.0.1:$PORT" KM_STATUS_GRACE=3 \
      "$BACKEND" 1 user title 1 PageSize=A4 /tmp/ustatus_job.txt 2>&1 >/dev/null)
rc=$?
if [ $rc -eq 0 ]; then pass "backend exits 0"; else bad "backend exit $rc"; fi

case "$err" in
    *"STATE: +media-jam-error"*) pass "jam raises media-jam-error" ;;
    *) bad "no +media-jam-error in: $err" ;;
esac
case "$err" in
    *"STATE: -media-jam-error"*) pass "recovery clears media-jam-error" ;;
    *) bad "no -media-jam-error in: $err" ;;
esac
case "$err" in
    *"Paper Jam"*) pass "DISPLAY text is reported" ;;
    *) bad "DISPLAY text missing" ;;
esac

# cupsd treats "STATE: <text>" as a replacement for the whole reason set, so
# any non-differential STATE line turns the display text into a bogus reason.
echo "== reasons are differential only"
bare=$(printf '%s\n' "$err" | sed -n 's/^STATE: //p' | grep -v '^[+-]')
if [ -z "$bare" ]; then pass "no bare STATE: line"; else bad "bare STATE: line(s): $bare"; fi

echo "== the engine is left able to sleep"
if grep -q USTATUSOFF "$FAKE_LOG" 2>/dev/null; then
    pass "USTATUS is switched off after the job"
else
    bad "backend never sent USTATUS DEVICE=OFF"
fi

echo "== a reason that outlives the job is cleared"
kill $FAKE 2>/dev/null; wait $FAKE 2>/dev/null
python3 "$HERE/fake_printer.py" --port "$PORT" --jam --jam-sticky 2>/dev/null &
FAKE=$!
sleep 0.4
err=$(DEVICE_URI="km1590mf://127.0.0.1:$PORT" KM_STATUS_GRACE=2 \
      "$BACKEND" 1 user title 1 PageSize=A4 /tmp/ustatus_job.txt 2>&1 >/dev/null)
case "$err" in
    *"+media-jam-error"*) pass "sticky jam is raised" ;;
    *) bad "no +media-jam-error in: $err" ;;
esac
case "$err" in
    *"STATE: -media-jam-error"*) pass "reason cleared at exit" ;;
    *) bad "reason left behind: $err" ;;
esac

echo "== no jam: no reason is raised"
kill $FAKE 2>/dev/null; wait $FAKE 2>/dev/null
python3 "$HERE/fake_printer.py" --port "$PORT" 2>/dev/null &
FAKE=$!
sleep 0.4
err=$(DEVICE_URI="km1590mf://127.0.0.1:$PORT" KM_STATUS_GRACE=2 \
      "$BACKEND" 1 user title 1 PageSize=A4 /tmp/ustatus_job.txt 2>&1 >/dev/null)
case "$err" in
    *"+media-jam-error"*) bad "jam reason raised without a jam: $err" ;;
    *) pass "no jam reason" ;;
esac
# The managed reasons are cleared at job start so a stale one from an
# earlier job does not stick; that is the only reason a bare "-" is expected.
case "$err" in
    *"STATE: -media-jam-error"*) pass "stale reasons are cleared" ;;
    *) bad "no clear at job start: $err" ;;
esac

echo "== a printer with power save off is reported, not silently obeyed"
kill $FAKE 2>/dev/null; wait $FAKE 2>/dev/null
python3 "$HERE/fake_printer.py" --port "$PORT" --powersave-off 2>/dev/null &
FAKE=$!
sleep 0.4
err=$(DEVICE_URI="km1590mf://127.0.0.1:$PORT" KM_STATUS_GRACE=2 \
      "$BACKEND" 1 user title 1 PageSize=A4 /tmp/ustatus_job.txt 2>&1 >/dev/null)
case "$err" in
    *"power save is off"*) pass "power save off is reported" ;;
    *) bad "no power-save warning in: $err" ;;
esac

echo "== bad URI is rejected"
err=$("$BACKEND" 1 u t 1 opts 2>&1 >/dev/null)
rc=$?
if [ $rc -ne 0 ]; then pass "missing DEVICE_URI rejected (rc=$rc)"; else bad "missing DEVICE_URI accepted"; fi

if [ "${1:-}" = "--real" ] && [ -n "${2:-}" ]; then
    echo "== probe against the real printer"
    out=$("$BACKEND" --probe "$2" 2>&1)
    rc=$?
    if [ $rc -eq 0 ]; then pass "real probe: $out"; else bad "real probe failed: $out"; fi
fi

kill $FAKE 2>/dev/null
echo
if [ $fail -eq 0 ]; then echo "all backend tests passed"; else echo "backend tests FAILED"; fi
exit $fail
