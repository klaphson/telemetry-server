#!/usr/bin/env bash
set -euo pipefail

log=$(mktemp)
server_pid=
reader_pid=
cleanup() {
    local status=$?
    if [[ -n "$server_pid" ]]; then
        kill "$server_pid" 2>/dev/null || true
        wait "$server_pid" 2>/dev/null || true
    fi
    if [[ -n "$reader_pid" ]]; then
        kill -KILL "$reader_pid" 2>/dev/null || true
    fi
    if ((status != 0)) || [[ "${TELEMETRY_SANITIZER_CAPTURE:-}" == 1 ]]; then
        cat "$log" >&2
    fi
    rm -f "$log"
    exit "$status"
}
trap cleanup EXIT

"$1" >"$log" 2>&1 &
server_pid=$!
for ((attempt = 0; attempt < 100; ++attempt)); do
    if grep -q 'listening on' "$log"; then
        break
    fi
    if ! kill -0 "$server_pid" 2>/dev/null; then
        cat "$log"
        exit 1
    fi
    sleep 0.05
done
grep -q 'listening on' "$log" || { cat "$log"; exit 1; }
reader_pid=$(cat "/proc/$server_pid/task/$server_pid/children")
reader_pid=${reader_pid// /}
[[ -n "$reader_pid" ]]

exec 3<>/dev/tcp/127.0.0.1/9000
# Send half a frame, then its remainder and a second complete frame.
printf '\x54\x4c\x52\x59\x00\x01\x00\x20\x00\x00\x00\x01\x00\x00\x00\x02' >&3
sleep 0.05
printf '%b%b' \
    '\x00\x00\x00\x00\x00\x00\x00\x03\x3f\xf0\x00\x00\x00\x00\x00\x00' \
    '\x54\x4c\x52\x59\x00\x01\x00\x20\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x00\x00\x00\x00\x04\x40\x00\x00\x00\x00\x00\x00\x00' >&3
exec 3>&-
for ((attempt = 0; attempt < 100; ++attempt)); do
    if grep -qF '[reader] telemetry: sensor=1 metric=2 timestamp_ns=3 value=1' "$log" &&
       grep -qF '[reader] telemetry: sensor=1 metric=2 timestamp_ns=4 value=2' "$log"; then
        break
    fi
    sleep 0.05
done
grep -qF '[reader] telemetry: sensor=1 metric=2 timestamp_ns=3 value=1' "$log"
grep -qF '[reader] telemetry: sensor=1 metric=2 timestamp_ns=4 value=2' "$log"

# A failed reader must wake the server and produce a failed process exit.
kill -KILL "$reader_pid"
reader_pid=
if wait "$server_pid"; then
    echo 'Expected failure after terminating the reader'
    exit 1
fi
server_pid=
grep -qF "[main] reader terminated by signal=$(kill -l KILL)" "$log"
