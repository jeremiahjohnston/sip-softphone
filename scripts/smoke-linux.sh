#!/usr/bin/env bash
# CI smoke test for a built Linux app. Starts it, checks it stays up and
# writes its log, opens a tel: link through a second launch (which must hand
# the link to the running copy and exit), then quits it and looks for panics.
# Needs an X display and a D-Bus session bus, e.g.:
#   xvfb-run -a dbus-run-session -- scripts/smoke-linux.sh sip-softphone
#   xvfb-run -a dbus-run-session -- scripts/smoke-linux.sh ./App.AppImage --appimage-extract-and-run
set -uo pipefail
[ $# -ge 1 ] || { echo "usage: $0 <command> [args...]" >&2; exit 2; }

data="${XDG_DATA_HOME:-$HOME/.local/share}"
logdir="$data/dev.jeremiah.sipsoftphone/logs"
rm -rf "$logdir"
out=$(mktemp)
pid=""

fail() {
  echo "::error title=Linux smoke test ($1)::$2"
  echo "--- app output ---"; cat "$out"
  [ -f "$logdir/sip.log" ] && { echo "--- sip.log ---"; cat "$logdir/sip.log"; }
  [ -n "$pid" ] && kill "$pid" 2>/dev/null
  exit 1
}

"$@" >"$out" 2>&1 &
pid=$!
sleep 10
kill -0 "$pid" 2>/dev/null || { wait "$pid"; fail "$1" "the app exited within 10 seconds (status $?)"; }
[ -f "$logdir/sip.log" ] || fail "$1" "no log at $logdir/sip.log"
grep -q "^SIP Softphone .* on linux" "$logdir/sip.log" || fail "$1" "the log has no start line"

# A second launch with a link hands it over and exits.
timeout 30 "$@" "tel:5551234" >>"$out" 2>&1 || fail "$1" "the second launch didn't exit cleanly (status $?)"
for _ in $(seq 20); do
  grep -q "open link tel:5551234" "$logdir/sip.log" && break
  sleep 0.5
done
grep -q "open link tel:5551234" "$logdir/sip.log" || fail "$1" "the running app never got the tel: link"
kill -0 "$pid" 2>/dev/null || fail "$1" "the app exited after the second launch"

kill "$pid"
wait "$pid" 2>/dev/null
pid=""
# The AppImage runtime may leave the app itself running.
pkill -x sip-softphone 2>/dev/null; sleep 1
if grep -qi "panic" "$out" "$logdir/sip.log"; then fail "$1" "panic in the output or log"; fi
echo "--- sip.log ---"; cat "$logdir/sip.log"
echo "Smoke test passed: $*"
