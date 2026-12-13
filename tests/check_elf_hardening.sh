#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C

if [[ $# != 1 ]]; then
    echo "Usage: $0 SERVER_ELF" >&2
    exit 2
fi
header=$(readelf -W -h "$1")
segments=$(readelf -W -l "$1")
dynamic=$(readelf -W -d "$1")
symbols=$(readelf -W -s "$1")
require_match() {
    if ! grep -Eq "$2" <<< "$1"; then
        echo "Missing ELF hardening: $3" >&2
        exit 1
    fi
}
require_match "$header" 'Type:[[:space:]]+DYN' 'PIE ELF type'
require_match "$dynamic" '\(FLAGS_1\).*PIE' 'PIE dynamic flag'
require_match "$segments" 'GNU_RELRO' 'RELRO segment'
require_match "$dynamic" '\(FLAGS(_1)?\).*([[:space:]]NOW|BIND_NOW)' 'eager binding'
require_match "$segments" 'GNU_STACK.*[[:space:]]RW[[:space:]]' 'non-executable stack'
require_match "$symbols" '__stack_chk_fail' 'stack protector reference'
echo "ELF hardening PASS: PIE, full RELRO, non-executable stack, stack protector"
