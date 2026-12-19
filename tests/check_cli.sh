#!/usr/bin/env bash
set -euo pipefail

server=$(realpath -- "$1")
version=$2
work=$(mktemp -d)
work=$(realpath -- "$work")
trap 'rm -rf -- "$work"' EXIT
cd "$work"

# Query the real executable. These commands must exit before opening storage.
"$server" --version >version.out 2>version.err
printf 'telemetry-server %s\n' "$version" | cmp - version.out
test ! -s version.err
"$server" --help >help.out 2>help.err
"$server" -h >short.out 2>short.err
cmp help.out short.out
test ! -s help.err
test ! -s short.err
for option in reader-mode bind-address port max-clients data-file segment-bytes \
              sync-bytes stats-interval-ms quiet version help; do
    grep -Eq -- "--${option}([[:space:]]|$)" help.out || {
        echo "Missing --$option in help" >&2
        exit 1
    }
done

for argument in --unknown --port=9000 --data-file; do
    status=0
    "$server" "$argument" >invalid.out 2>invalid.err || status=$?
    if [[ $status != 1 || -s invalid.out ]] || ! grep -q '^usage: ' invalid.err; then
        echo "Unexpected status or output for $argument (exit $status)" >&2
        cat invalid.out invalid.err >&2
        exit 1
    fi
    if [[ ${TELEMETRY_SANITIZER_CAPTURE:-} == 1 ]]; then
        cat invalid.err >&2
    fi
done
test ! -e telemetry.bin
echo "CLI $version PASS"
