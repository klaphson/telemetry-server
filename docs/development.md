# Development and testing

Run commands from the repository root on Linux. See the [quick start](../README.md#quick-start)
for build tools. `make run` builds and starts the Debug server. For a build
without tests or Catch2, use the [release build commands](operations.md#install-with-systemd).

## Docker development

Run `make docker-shell` on the host to build and enter the
[development container](../compose.yaml). In `/workspace`, choose one
foreground command.

| Command | User and storage |
| --- | --- |
| `make run` | Current user, `telemetry.bin` in the mounted checkout |
| `make run-service` | `telemetry` user, persistent `telemetry-data` volume under `/var/lib/telemetry-server` |

Compose publishes no ports. Run `docker compose exec dev bash` on the host
to open a second shell for the [sender example](../README.md#quick-start).
The container has tracing privileges and access to the host Docker socket.
Use it only for trusted development. The [Dev Container setup](../.devcontainer/setup.sh)
installs missing tools and the Git hook. Rebuild the container after changing
the [Dockerfile](../Dockerfile) or mounts.

On a native host, `make run-service` needs root for `runuser`, the
[service account](operations.md#install-with-systemd), access to the executable
and a writable state directory. It runs in the foreground without systemd.

## Test commands

Stop any server using port 9000 before `make test`. The process tests use
Linux `/proc`, Bash TCP redirection and GNU `stat`. The process smoke test
appends to `build/telemetry.bin`. Python 3 enables benchmark harness tests.

| Command | Coverage |
| --- | --- |
| `make test` | Catch2 unit tests, seeded fuzzing and integration tests in both Reader modes |
| `make multi-client-test` | Concurrent, slow, idle and fragmented senders, per-client ordering and progress |
| `make monitoring-test` | Metrics, heartbeat stalls and recovery, partial writes |
| `make process-failure-test` | Parent or Reader death, coalesced signals, timeout and graceful drain |
| `make storage-recovery-test` | Reopen, rotation, unsafe paths, short writes and disk exhaustion |
| `make crash-restart-test` | Server or Reader termination under load and restart on the same file |
| `make benchmark-test` | Python benchmark and syscall profiler tests |

After `make build`, list available cases or filter by name. Use `-V` for logs.

```bash
ctest --test-dir build -N
ctest --test-dir build -R '^(ConfigParserTest|SharedRingBufferTest|FileStoreTest)\.' --output-on-failure
ctest --test-dir build -R '^telemetry_(readiness|bind_address|client-limit|fd-limit)_' --output-on-failure
```

## Failure and recovery tests

Run fault injection in an isolated test environment. The
[process tests](../tests/process_failure.cpp) send signals to test-owned
processes. The [crash tests](../tests/multi_client_tcp.cpp) sync a 64 KiB
baseline, kill a process during another burst and verify the surviving
bytes. If the file is aligned, the test adds a 17-byte tail offline to check
truncation on restart. It then verifies new records and clean shutdown.

To check [shutdown](architecture.md#shutdown-and-failure-paths) with a
suspended Reader, run these cases after `make build`. The two timeout cases
take about 10 seconds each. Look for `ring_pending_bytes=0` and
`ring_pending_bytes=32` in the timeout logs. The resume case checks EOF
and compares the saved frame byte for byte.

```bash
TELEMETRY_SANITIZER_CAPTURE=1 ctest --test-dir build -V --no-tests=error \
    -R '^telemetry_process_failure_(stopped-reader-timeout|queued-reader-(timeout|resume))$'
```

[Short-write tests](../tests/storage_recovery.cpp) use `RLIMIT_FSIZE` to
cause `EFBIG`. The [disk-full test](../tests/storage_enospc.cpp) fills a
private 512 KiB tmpfs to produce `ENOSPC`. If user or mount namespaces are
unavailable, exit code 77 means CTest skipped that case. To run it in this
environment, supply an **empty, dedicated tmpfs mount of at most 1 MiB**.
Never point this test at shared storage or a service volume.

```bash
TELEMETRY_ENOSPC_DIR=/tmp/telemetry-enospc ctest --test-dir build \
    -R '^telemetry_storage_recovery_enospc$' -V --no-tests=error
```

## Sanitizers

`make sanitizer-test` builds in `build-sanitized` with AddressSanitizer,
leak detection and UndefinedBehaviorSanitizer. The [runner](../tests/run_sanitizers.sh)
checks child diagnostics even for expected failures. Inspect
`build-sanitized/sanitizer-logs.*` on failure. Run outside a debugger or tracer
because leak detection conflicts with ptrace. Killed processes can bypass
exit-time leak checks.

```bash
make sanitizer-build
bash tests/run_sanitizers.sh build-sanitized -R '^telemetry_monitoring_'
```

## Protocol and fuzz tests

Socket-pair tests cover every two-part split of a frame, bytewise delivery,
header errors, incomplete tails and client isolation. TCP scenarios check
the stored bytes in both Reader modes. `make fuzz-test` runs the seeded codec
and stream tests under sanitizers.

```bash
ctest --test-dir build -R '^(TelemetryCodecTest\.|ServerBackpressureTest\.|telemetry_protocol_ingress_)' --output-on-failure
make fuzz-test
./build-sanitized/Protocol/test/telemetry-codec-fuzz-test 12345 100000
```

For coverage-guided fuzzing, use Clang with libFuzzer. Seed the corpus with
one valid frame and save failing inputs for replay.

```bash
make fuzz-build
mkdir -p build-fuzz/corpus build-fuzz/artifacts
printf 'TLRY\000\001\000\040' > build-fuzz/corpus/valid
dd if=/dev/zero bs=24 count=1 status=none >> build-fuzz/corpus/valid
./build-fuzz/Protocol/telemetry-codec-libfuzzer build-fuzz/corpus \
    -max_len=128 -max_total_time=60 -seed=12345 \
    -artifact_prefix=build-fuzz/artifacts/
```

To replay a failure, pass the saved input file as the sole argument to
`telemetry-codec-libfuzzer`.

## Stress and soak tests

`make stress-test` runs the optional Release tests in `build-stress`.
Both modes handle a finite burst alongside a probe and a 16-round soak
with four reconnecting clients. Process mode also suspends Reader to force
[backpressure](architecture.md#shared-memory-and-flow-control). The tests
verify final records. Resource samples and probe timings describe this
bounded workload only.

```bash
ctest --test-dir build-stress -L '^long$' -V
./build-stress/telemetry-multi-client-test ./build-stress/telemetry-server --soak thread 64
```

Use `process` or `thread` and 1–64 rounds for a custom soak.

## Formatting and CI

- `make format-check` checks tracked sources with clang-format 18.
  `make hooks` installs the pre-commit hook. `make format` applies formatting
  to tracked files. Review edits and run it again to check the result.
- `make tidy` uses Clang and clang-tidy 18, Python 3 and a separate
  `build-tidy` compilation database. The [driver](../tests/run_clang_tidy.py)
  checks tracked sources outside test directories, including benchmarks and
  the project headers they include. See [enabled checks](../.clang-tidy).
- [CI](../.github/workflows/ci.yml) runs Debug, Release, sanitizer, fuzz,
  formatting, static analysis and packaging jobs. It checks thread mode
  separately with ThreadSanitizer. The [report check](../tests/check_ci_report.py)
  rejects skipped or missing required cases. Release CI also runs
  [`make release-check`](releases.md#reproducible-builds). Long tests run
  nightly, on pushes to `release/v*` branches and on manual dispatch with
  `run_stress`.
