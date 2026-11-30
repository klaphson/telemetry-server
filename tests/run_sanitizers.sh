#!/usr/bin/env bash
set -euo pipefail

if (( $# < 1 )); then
    echo "Usage: $0 BUILD_DIR [CTEST_OPTIONS...]" >&2
    exit 2
fi

build_dir=$(cd -- "$1" && pwd -P)
shift
log_dir=$(mktemp -d "$build_dir/sanitizer-logs.XXXXXX")

# Own these options rather than inheriting settings that suppress failures.
export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:log_path=$log_dir/asan"
export UBSAN_OPTIONS="halt_on_error=1:print_stacktrace=1"
export TELEMETRY_SANITIZER_CAPTURE=1

status=0
ctest --test-dir "$build_dir" --no-tests=error -V "$@" 2>&1 \
    | tee "$log_dir/ctest.log" || status=$?

# A lifecycle test may deliberately expect a nonzero child exit. Fail even
# when CTest is green if a sanitizer emitted a report. GCC's combined runtime
# may send UBSan diagnostics to stderr instead of the ASan report files.
shopt -s nullglob
for report in "$log_dir"/asan.*; do
    if [[ -s "$report" ]]; then
        echo "Sanitizer diagnostic: $report" >&2
        cat -- "$report" >&2
        status=1
    fi
done
if grep -E 'runtime error:|AddressSanitizer:|LeakSanitizer:|UndefinedBehaviorSanitizer:' \
    "$log_dir/ctest.log"; then
    echo 'Sanitizer diagnostic found in CTest output' >&2
    status=1
fi

echo "Sanitizer diagnostic directory: $log_dir"
exit "$status"
