#!/usr/bin/env bash
set -euo pipefail

# Intended for a fresh GitHub-hosted Linux runner. Tests remain unprivileged;
# only creation/removal of a dedicated, bounded tmpfs uses sudo.
if [[ $# != 1 || ( "${CI_SANITIZERS:-}" != ON && "${CI_SANITIZERS:-}" != OFF ) ]]; then
    echo "Usage: CI_SANITIZERS=ON|OFF $0 BUILD_DIR" >&2
    exit 2
fi
build_dir=$(cd -- "$1" && pwd -P)
script_dir=$(cd -- "$(dirname -- "$0")" && pwd -P)
mount_dir=$(mktemp -d "${RUNNER_TEMP:?RUNNER_TEMP must name the hosted runner temporary directory}/telemetry-enospc.XXXXXX")
mounted=0
cleanup() {
    local status=$?
    trap - EXIT
    if (( mounted )); then
        sudo umount -- "$mount_dir" || exit 1
    fi
    rmdir -- "$mount_dir" || exit 1
    exit "$status"
}
trap cleanup EXIT
sudo mount -t tmpfs -o "size=512k,mode=0700,uid=$(id -u),gid=$(id -g),nosuid,nodev,noexec" \
    tmpfs "$mount_dir"
mounted=1
export TELEMETRY_ENOSPC_DIR="$mount_dir"

# CTest can return zero for SKIP_RETURN_CODE, and LastTest.log may even
# describe a skipped test as passed. Use the machine-readable JUnit result.
mkdir -p "$build_dir/Testing/Temporary"
report="$build_dir/Testing/Temporary/ci-junit.xml"
rm -f -- "$report"
if [[ "$CI_SANITIZERS" == ON ]]; then
    bash "$script_dir/run_sanitizers.sh" "$build_dir" -j 1 --output-junit "$report"
else
    ctest --test-dir "$build_dir" --no-tests=error --output-on-failure -j 1 \
        --output-junit "$report"
fi

python3 "$script_dir/check_ci_report.py" "$report"
