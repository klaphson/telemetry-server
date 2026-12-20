# Preparing a telemetry-server release

## Compatibility for 1.x

Keep the documented [server options, defaults and value ranges](configuration.md)
compatible across 1.x releases. New options can be added. A successful
shutdown exits with status 0. Invalid arguments, startup failures and
reported storage failures exit with status 1.

Use `telemetry-server --version` in scripts. It prints one line,
`telemetry-server <version>`, including any prerelease suffix. Help and
diagnostic wording may change. The C++ API, benchmark tools and internal
thread scheduling are outside the compatibility guarantee.

Preserve [TLRY v1](protocol.md) on TCP, in active files and in archives.
Each record is exactly 32 bytes, big-endian, with no extra file header.
Existing complete records need no migration. A future incompatible layout
needs a distinct protocol version and an explicit storage migration plan.

Run the focused checks from the repository root on Linux.

```bash
make build
./build/telemetry-server --version
ctest --test-dir build --output-on-failure --no-tests=error \
    -R '^telemetry_(cli|v1_compat_(process|thread))$'
```

The [CLI test](../tests/check_cli.sh) checks output streams, exit status
and option names. In each Reader mode the [compatibility test](../tests/multi_client_tcp.cpp)
starts with one complete record and a seven-byte tail. It checks recovery,
sends a second frame over TCP, then compares all 64 bytes after clean
shutdown. The test vectors are independent of the codec under test.

## Reproducible builds

Use a clean checkout and the same Linux architecture, compiler, linker,
system libraries, CMake, Ninja and build flags for both builds. Run
`make release-check` with the [build tools](../README.md#quick-start),
Bash, GNU core utilities, `cmp` and `readelf`. No test dependencies are
downloaded.

The [check](../tests/check_release.sh) builds the hardened Release server
twice from different absolute source and build paths. It compares the
executables byte for byte, checks ELF hardening, tests the CLI against the
first [changelog](../CHANGELOG.md) entry and prints SHA-256. Temporary
builds are removed on exit. Different toolchains may produce different hashes.

To keep a binary, use a fresh build directory and compare its digest with
the check on the same host.

```bash
export LC_ALL=C TZ=UTC SOURCE_DATE_EPOCH=0
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF -DTELEMETRY_ENABLE_HARDENING=ON
cmake --build build-release --target telemetry-server
./build-release/telemetry-server --version
sha256sum build-release/telemetry-server
```

## Release checklist

- [ ] Review the CLI and TLRY compatibility checks above. Record any
      upgrade steps and known limitations in the changelog.
- [ ] Set the numeric project version and the suffix in
      [CMakeLists.txt](../CMakeLists.txt). For a final release remove the
      `-rc.N` suffix and date the first changelog entry. Keep its heading
      in the form `## VERSION (DATE)`.
- [ ] On the exact commit to be released, verify [CI](../.github/workflows/ci.yml)
      including Debug, Release, sanitizers, fuzzing, static checks and packaging.
      Verify the [long tests](development.md#stress-and-soak-tests) on the
      same commit. Pushes to `release/v*` branches run them automatically.
      If merging creates a new commit, dispatch CI on it with `run_stress`.
- [ ] Run `make release-check` and compare the retained binary as above.
      Record the commit, toolchain versions, architecture and SHA-256.
- [ ] On an isolated systemd host, verify [installation, readiness and stop](operations.md)
      in both Reader modes. Test restart with a copy of existing data.
      Check EOF, exit status and file contents. Rehearse rollback with the
      previous binary and unit.
- [ ] Confirm the reviewed commit is on `main` and its version matches the
      intended tag. Tag that commit as `v<version>` and publish the reviewed
      release notes and checksums for any distributed binaries.
