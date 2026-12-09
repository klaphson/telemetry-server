#!/usr/bin/env bash
set -euo pipefail

# Intended for a fresh GitHub-hosted Linux runner. Tests remain unprivileged;
# only creation/removal of a dedicated, bounded tmpfs uses sudo.
if [[ $# != 1 || ( "$CI_SANITIZERS" != ON && "$CI_SANITIZERS" != OFF ) ]]; then
    echo "Usage: CI_SANITIZERS=ON|OFF $0 BUILD_DIR" >&2
    exit 2
fi
build_dir=$(cd -- "$1" && pwd -P)
script_dir=$(cd -- "$(dirname -- "$0")" && pwd -P)
mount_dir=$(mktemp -d "$RUNNER_TEMP/telemetry-enospc.XXXXXX")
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

# Keep the CTest result and diagnostics intact. No tests or skipped tests
# are errors in CI; the dedicated tmpfs makes real ENOSPC mandatory here.
if [[ "$CI_SANITIZERS" == ON ]]; then
    bash "$script_dir/run_sanitizers.sh" "$build_dir" -j 1
else
    ctest --test-dir "$build_dir" --no-tests=error --output-on-failure -j 1
fi

last_log="$build_dir/Testing/Temporary/LastTest.log"
if ! grep -Fq 'scenario=enospc surviving_frames=' "$last_log" ||
    grep -Eq '^Test (Skipped|Not Run)\.' "$last_log"; then
    echo "CI requires real ENOSPC coverage and no skipped tests" >&2
    exit 1
fi
