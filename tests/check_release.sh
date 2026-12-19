#!/usr/bin/env bash
set -euo pipefail
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=0

cd -- "$(dirname -- "$0")/.."
work=$(mktemp -d "$PWD/build-repro.XXXXXXXX")
trap 'rm -rf -- "$work"' EXIT

# Test for embedded paths as well as differences between clean builds.
mkdir "$work/other-source"
cp -R CMakeLists.txt Common Config Ipc Protocol Reader Server Storage src "$work/other-source/"
build_server() {
    cmake -S "$1" -B "$2" -G Ninja -DCMAKE_BUILD_TYPE=Release \
        -DBUILD_TESTING=OFF -DTELEMETRY_ENABLE_HARDENING=ON
    cmake --build "$2" --target telemetry-server
}
build_server "$PWD" "$work/first"
build_server "$work/other-source" "$work/second"

cmp "$work/first/telemetry-server" "$work/second/telemetry-server"
bash tests/check_elf_hardening.sh "$work/first/telemetry-server"
# The first changelog entry identifies the version under review.
version=$(awk '$1 == "##" { print $2; exit }' CHANGELOG.md)
test -n "$version"
timeout 15s bash tests/check_cli.sh "$work/first/telemetry-server" "$version"
echo "Reproducible Release build PASS"
(cd "$work/first" && sha256sum telemetry-server)
