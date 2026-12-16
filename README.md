# telemetry-server

An educational Linux telemetry server written in C++20. It accepts fixed-size
binary telemetry frames on IPv4 loopback (127.0.0.1), TCP port 9000 by default, validates them, and forwards
them through a shared memory ring to a reader process that decodes the records,
appends their binary frames to rotating files, and prints their fields.

## Architecture

Six static libraries, `Config`, `Server`, `Reader`, `Protocol`, `Storage`, and
`Ipc`, are linked into one executable, `telemetry-server`. Both `Server` and
`Reader` use the binary codec provided by `Protocol`; `Reader` uses `Storage` to
persist frames. TCP connections, the shared ring, and the data file use the same
32-byte frames.

```text
TCP clients → Server (parent process) → shared ring → Reader (child process)
                                                       ├→ Storage → active file + archived segments
                                                       └→ stdout
```

`src/main.cpp` parses and validates CLI options through `Config`, then creates
the shared ring and two eventfds and calls `fork()`. It passes the selected port
to the `Server` constructor through `ServerConfig` and the file and storage
settings to the reader through `ReaderConfig`. The parent calls
`Server::run(ring, dataReadyFd, spaceReadyFd, signalFd, readerPid)`; the child calls
`Reader::run(ring, dataReadyFd, spaceReadyFd, readerConfig)` directly.
Both processes run the same executable, without launching a separate Reader
executable through `exec()`.

- `Config` provides `AppConfig` defaults, CLI parsing, validation, and usage text.
  Help and argument errors exit before any shared ring, child process, or listener
  is created.
- `main()` owns the shared ring and eventfd descriptors and waits for the child
  with `waitpid()` when the server returns. It blocks `SIGINT`, `SIGTERM`, and
  `SIGCHLD` before forking and gives the parent a `signalfd` for shutdown and
  child-state notifications.
- `Server` uses nonblocking sockets and `epoll` to accept connections, read
  binary frames, and push frames into the shared ring. `handleEvent()` dispatches
  one event; `run()` owns the wait loop and cleanup.
- `Server::m_clients` stores each client's input buffer. `ClientState` is a
  private nested struct. Disconnection and shutdown close client sockets and
  remove their entries; the destructor closes any remaining client sockets.
- `Buffer`, defined in `Server/include/Buffer.hpp`, holds bytes in `data`, tracks
  the consumed prefix with `offset`, and compacts it when needed. Client input
  uses a 4 KiB compaction threshold.
- `SharedRingBuffer`, provided by `Ipc`, holds up to 4 MiB of frames in an anonymous
  shared mapping created before `fork()`. Exactly one producer pushes frames and
  one consumer pops them. The server pauses ingress at 3 MiB and checks the 1 MiB
  resume threshold on space-ready notifications. The server notifies the reader
  once after every TCP recv() that publishes complete frames, rather than once
  per frame. The reader notifies the server after draining all available frames.
- `Reader` pops complete frames from the ring, decodes them, appends them to
  storage, and prints their fields. It blocks on the data-ready eventfd when idle.
  Invalid IPC frames, eventfd errors, or storage errors cause a failure exit.
- `FileStore`, provided by `Storage`, owns the active file and parent directory
  descriptors. It appends complete frames, recovers an incomplete trailing frame
  on open, rotates files at a configurable size limit, and syncs after a
  configurable number of appended bytes. It also exposes `sync()` for
  `fdatasync()` at clean reader EOF.

The libraries borrow the ring and eventfd descriptors; `main()` owns their
lifetimes. Client connections belong to `Server`.

On `SIGINT` or `SIGTERM`, the server stops accepting clients, closes existing
client connections, and waits for the shared ring to drain. The parent then marks
the producer closed and wakes the reader through the data-ready eventfd. The
reader syncs its data file before logging EOF and returning success. Input that
has not been queued is not part of this drain. The ring's close flag and eventfd
notifications are separate operations performed by the caller.

The server monitors `SIGCHLD` for the reader's PID. A delivered reader exit,
signal kill, or core dump notification stops the server with failure, even if the
reader exited with code zero. This works while idle, without another client
write. Reader stop and continue notifications are logged without initiating
shutdown; notifications for other child PIDs are ignored. If one signal batch
contains both reader termination and a shutdown request, reader failure takes
precedence. `main()` reaps the reader with `waitpid()` after the server returns
and reports a nonzero exit code or terminating signal.

Child-state notifications can merge. On each `SIGCHLD`, the server also checks
whether the Reader has exited without reaping it; `main()` retains responsibility
for collecting the child. In process mode the Reader is killed if its parent dies.

`main()` configures stdout for line buffering before `fork()`, including when
output is redirected to a file. Buffering individual `<<` insertions until a
newline reduces interleaved partial log lines. Ordering between the two
processes can still vary.

## Project layout

```text
CMakeLists.txt                 Project settings, executable, and tests
src/main.cpp                  Configuration wiring, shared IPC setup, and process management
Config/
    CMakeLists.txt            Config static library
    include/AppConfig.hpp    Runtime settings and defaults
    include/ConfigParser.hpp CLI parsing status and usage API
    src/ConfigParser.cpp     Argument parsing, validation, and usage text
    test/ConfigParserTest.cpp  Catch2 CLI configuration tests
Server/
    CMakeLists.txt            Server static library
    include/Server.hpp        Server interface and client state
    include/Buffer.hpp        Client byte storage, offset tracking, and compaction
    src/Server.cpp            TCP and epoll handling
    test/                     Catch2 client buffer, backpressure, and signal unit tests
Reader/
    CMakeLists.txt            Reader static library
    include/Reader.hpp        Reader interface
    src/Reader.cpp            Shared ring consumption, frame decoding, and persistence
Ipc/
    CMakeLists.txt            Ipc static library
    include/SharedRingBuffer.hpp  Shared ring API and capacity
    include/EventFd.hpp       Eventfd notification helpers
    src/SharedRingBuffer.cpp  Shared mapping and frame queue
    src/EventFd.cpp           Eventfd reads and writes with EINTR handling
    test/SharedRingBufferTest.cpp  Catch2 shared ring and fork tests
Protocol/
    CMakeLists.txt            Protocol static library
    include/TelemetryRecord.hpp  Telemetry data fields and equality comparison
    include/TelemetryCodec.hpp    Binary codec API and frame constants
    src/TelemetryCodec.cpp     Binary encoding, decoding, and error descriptions
    test/TelemetryCodecTest.cpp  Catch2 codec unit tests
Storage/
    CMakeLists.txt            Storage static library
    include/FileStore.hpp    Storage configuration, append and sync API
    src/FileStore.cpp        File writes, rotation, syncing, and partial-tail recovery
    test/FileStoreTest.cpp   Catch2 storage unit tests
tests/process_smoke.sh        Binary TCP/shared ring flow and reader-failure integration test
tests/graceful_shutdown.sh    SIGTERM drain, persistence, reader signals, and failure tests
packaging/systemd/telemetry-server.service  systemd service unit for a Linux host
```

## Build and run on Linux

Requirements: a C++20 compiler, CMake 3.24 or newer, Ninja, and Make.
The server uses Linux APIs including `epoll`, `accept4()`, `mmap()`, `eventfd()`, and `signalfd()`.

From the project root:

```bash
make build
./build/telemetry-server
```

`make run` builds and starts the server in one command. Stop the foreground
application with Ctrl+C.

By default, the reader creates or appends to `telemetry.bin` in the current
working directory. To select a different file:

```bash
./build/telemetry-server --data-file /tmp/telemetry.bin
```

The parent directory must already exist. The reader needs permission to read and
search the directory, create and rename files there, and append to the active
file.

`make run-service` builds the debug executable and starts it in the foreground
as the `telemetry` user through `runuser`, with data stored at
`/var/lib/telemetry-server/telemetry.bin`. It requires root privileges, an existing
`telemetry` account, and a writable data directory. On a native Linux host, create
the account using the command in [Run as a systemd service](#run-as-a-systemd-service)
if needed, then run:

```bash
sudo install -d -o telemetry -g telemetry -m 0750 /var/lib/telemetry-server
sudo make run-service
```

The `telemetry` user must also be able to access the checkout and execute the
built binary. This Make target starts a foreground process; use the systemd unit
below to manage the installed application as a service.

The equivalent CMake commands are:

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
```

### Malformed frames and stream fragmentation (Stage 29.2)

The Server socketpair tests exercise every two-part split (1–31 bytes),
bytewise delivery, each corrupted header byte, valid-prefix preservation,
rejection of a valid suffix after a malformed frame, and every incomplete
EOF tail. Each invalid stream is isolated from an independent valid client.
They check exact IPC bytes, eventfd notifications, accepted frames and
protocol error counters. Truncated EOF is logged separately by current policy.

The TCP integration scenarios run with both Reader modes using the same
C++20 harness, covering all two-part write splits, all eight header-byte
mutations, representative incomplete EOF tails, reconnection, exact file
contents and graceful shutdown. A TCP write boundary is not a recv boundary;
the deterministic socketpair handler tests establish the actual split coverage.
A peer close is not an application ACK or a durability guarantee.

```bash
make test
ctest --test-dir build -R 'ServerBackpressureTest\.(all two-part|bytewise|malformed headers|EOF discards)|^telemetry_protocol_ingress_' --output-on-failure
make sanitizer-build
bash tests/run_sanitizers.sh build-sanitized -R 'ServerBackpressureTest\.(all two-part|bytewise|malformed headers|EOF discards)|^telemetry_protocol_ingress_'
```

These tests do not change production protocol validation, buffer limits or
backpressure. Sustained saturation is a separate later scenario.

### Fuzz testing (Stage 29.3)

The seeded C++20 codec harness generates arbitrary lengths (0–128), valid
headers with random payload bits, targeted corruptions of each header field,
mixed errors and unaligned inputs. An independent wire-format oracle checks
error priority, field values (including floating-point bits), and exact
encode/decode round trips. Two CTest seeds run 4096 cases each; a failure
prints the seed, iteration, input alignment and hexadecimal bytes.
The Server socketpair fixture also runs 96 seeded streams with randomized
fragment sizes, valid prefixes, invalid headers and incomplete EOF tails,
checking exact IPC bytes, counters, notifications and client isolation.

```bash
make fuzz-test
# Longer deterministic campaign, with the same instrumented codec:
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    ./build-sanitized/Protocol/test/telemetry-codec-fuzz-test 12345 100000
```

For coverage-guided fuzzing, install Clang with libFuzzer and use the optional
separate build. It instruments the production codec source as well as the
shared oracle; it does not require Catch2 or alter the normal GCC build.

```bash
make fuzz-build
mkdir -p build-fuzz/corpus build-fuzz/artifacts
printf 'TLRY\000\001\000\040' > build-fuzz/corpus/valid
dd if=/dev/zero bs=24 count=1 status=none >> build-fuzz/corpus/valid
./build-fuzz/Protocol/telemetry-codec-libfuzzer build-fuzz/corpus \
    -max_len=128 -max_total_time=60 -seed=12345 \
    -artifact_prefix=build-fuzz/artifacts/
```

Replay an actual saved failing input by passing its path instead of a corpus
directory. Preserve the artifact and add a regression test before fixing
the defect. The seeded campaigns are reproducible; libFuzzer's time-bounded
campaigns and evolving corpus are not guaranteed identical across runs.
No finite campaign proves absence of bugs, and codec coverage does not
exercise TCP scheduling, storage, or whole-server resource exhaustion.

### Stress and soak testing (Stage 29.4)

Opt-in long tests use the existing native C++20 harness, fresh temporary
files, production Server/Reader and 1-second metrics. No production code,
watermarks or existing test deadlines change.

- Finite burst (both Reader modes): 131072 hot frames plus a one-frame TCP
  probe, without the functional test's file-credit window. Report probe
  connection/send/close time and whether the hot sender was active before
  and after the probe. Require exact final file contents and graceful exit.
  Overlap is diagnostic, not proof of fairness under indefinite saturation;
  TCP peer close is not storage acknowledgement.
- Soak (both modes): 16 epochs, each at least one second, four concurrent
  clients of 4096 frames each. Drain to the expected file size every epoch,
  reconnect and sample /proc RSS and descriptor counts. Verify all frames
  at the end. Resource samples are observational, not leak assertions.
- Forced backpressure (process only): stop the test-owned Reader, confirm
  stopped state, send 98304 frames (3 MiB), observe ingress pause, queue
  a probe connection, resume Reader and observe ingress resume. Require
  exact final data including the probe. Failure cleanup kills the owned
  process group, including a stopped Reader. Linux parent-death signals
  protect the Server and process-mode Reader if the harness itself is killed
  before cleanup. Thread-mode fault injection cannot use SIGSTOP on just
  the Reader.

```bash
make stress-test
# Verbose metrics and resource samples:
ctest --test-dir build-stress -L '^long$' -V
# Longer soak (1..64 epochs, at most 32 MiB, below the 64 MiB segment limit):
./build-stress/telemetry-multi-client-test ./build-stress/telemetry-server --soak process 64
./build-stress/telemetry-multi-client-test ./build-stress/telemetry-server --soak thread 64
```

The separate Release build avoids interpreting sanitizer overhead as
production throughput. For a separate sanitizer stress experiment configure
a different Debug build with both TELEMETRY_ENABLE_SANITIZERS and
TELEMETRY_ENABLE_STRESS_TESTS enabled; run the strict runner with
-L '^long$'. Long CTest cases have a 240-second outer deadline; slower
instrumented or emulated environments may exceed it. Do not silently relax
the checks or infer a production defect from a timing failure alone.
Normal make test and make sanitizer-test leave the long cases disabled
unless explicitly configured otherwise. These scenarios do not exercise
rotation or prove a hard bound on latency, memory growth or starvation.

### Crash and restart under load (Stage 29.5)

Three bounded CTest scenarios reuse the native TCP harness:
Server SIGKILL in process and thread modes, and Reader SIGKILL in process mode.
Each starts with 2048 frames and observes successful synchronization of
64 KiB, then submits 4096 more frames on an open connection. Process-mode
tests stop the Reader before the new frames, observe the accepted count
and check that the file is unchanged: queued IPC data is deliberately lost.
Thread mode submits another 128 frames and an incomplete TCP tail before
killing the process; the surviving complete hot prefix is timing-dependent.

After checking the expected exit, the harness validates every byte of the
crash image. It adopts and reaps the orphan process Reader after Server
death. If the crash image is aligned, the harness explicitly adds a synthetic
17-byte partial tail while offline; SIGKILL alone need not cause a torn write.
The restarted Server uses the same port and data file, truncates the tail,
preserves the complete prefix and accepts 1024 new frames. Final graceful
shutdown, exact records and a successful sync metric for new bytes are checked.

```bash
make crash-restart-test
ctest --test-dir build -R '^telemetry_crash_restart_' -V
make sanitizer-build
bash tests/run_sanitizers.sh build-sanitized -R '^telemetry_crash_restart_'
```

All signals target only test-owned processes. The tests use fresh temporary
files and the normal 64 MiB segment limit with a test-specific 64 KiB sync
threshold. They do not model power loss, prove durable delivery of accepted
TCP/IPC frames, or implement automatic retries or exactly-once delivery.
Intentional SIGKILL skips normal leak checks for the killed process.
No existing test timeouts or production defaults change.

### Continuous integration (Stage 30.1)

The [CI workflow](.github/workflows/ci.yml) runs on pushes, pull requests
targeting main, nightly, and on manual dispatch. Ubuntu 24.04 matches the development
image's distribution. The independent clang-format 18 job checks tracked
C/C++ files without rewriting them; GCC Debug, Release, and ASan/UBSan jobs run CTest, including Catch2, the Python benchmark-harness tests,
process/TCP tests, seeded fuzzing and crash recovery. Benchmark tools are
built so their CPU-profiler self-test is registered, not to measure speed.

```bash
make format-check
make test
make sanitizer-test
```

CI uses fresh build directories, limits parallel compilation to two jobs
and runs CTest serially. The sanitizer job uses the strict existing runner.
A dedicated 512 KiB tmpfs on the ephemeral hosted runner makes genuine
ENOSPC mandatory; only mount/unmount use sudo, not project test binaries.
The runner fails if mounting, testing or cleanup fails. Test and sanitizer
logs are uploaded even on failure and retained for seven days.
The five Release long tests run nightly and can also be started with the
manual workflow option run_stress. A bounded Clang libFuzzer campaign runs
on each workflow, ThreadSanitizer checks threaded TCP integration, and CI
builds the development image and validates the systemd unit. Profiling measurements and static analysis are not part of this
workflow. CI does not configure branch protection; after
a successful first run, required checks can be configured in GitHub settings.
Push and PR events can both run for the same branch; superseded runs of
the same event/ref are cancelled.

### Security review (Stage 31.4)

See [Security model](docs/security.md) for deployment assumptions, trust
boundaries, threat register, regression coverage and residual risks.
This is a threat model, not a penetration-test report or a security certification.

The six security checks listed below were first enabled in diagnostic mode.
The trial found an ignored inet_ntop result in Server.cpp; the Server now
logs an explicit unknown peer address if conversion fails, without changing
connection admission. After reviewing the trial, all six checks are errors
alongside the original correctness checks. The unused return-value check
uses an explicit project-specific POSIX function list rather than the
tool's default function list; cleanup close() remains a separate review.
No automatic fixes or new global suppressions.
CI also requires the existing client/descriptor-limit, protocol-ingress,
watchdog and storage-failure regression cases in its JUnit report.

### Process and storage hardening (Stage 31.3)

New segments are created with mode 0640 (further restricted by umask).
On reopen, the active file must be regular, owned by the effective UID,
have exactly one hard link and not be group/world writable. These checks
use fstat on the open descriptor before partial-tail recovery. Final
symlinks are refused with O_NOFOLLOW; O_NONBLOCK avoids blocking on FIFO
open, and O_NOCTTY prevents acquiring a controlling terminal.
A rejected active file is closed before returning failure. Existing
read permissions are not silently changed: audit older files and migrate
ownership/permissions deliberately while the service is stopped.
Use a trusted, non-shared writable storage directory (systemd uses mode
0750); this is not containment against malicious parent-path components,
concurrent pathname replacement, devices in an untrusted directory or
multiple writers. No automatic privilege escalation is attempted.

The systemd unit already uses User/Group=telemetry, NoNewPrivileges and
filesystem restrictions. It now clears bounding and ambient capabilities,
restricts new socket families to AF_INET and AF_UNIX, disallows creating
or joining namespaces, locks personality, restricts real-time scheduling
and protects clock and kernel logs. These are service-only restrictions;
the debugging container and direct CLI are unchanged. Use an unprivileged
port (normally 9000). The existing packaging CI validates unit syntax,
not a live sandbox; verify both Reader modes on a systemd host before
production deployment.

Optimized builds (Release, RelWithDebInfo, MinSizeRel) enable
TELEMETRY_ENABLE_HARDENING by default: stack-protector-strong, PIE, glibc
FORTIFY_SOURCE=2, full RELRO and a non-executable stack. The compiler flags
cover the Server and its static libraries; linker flags cover the Server
executable. Debug and TELEMETRY_ENABLE_SANITIZERS builds are unaffected.
This policy uses GCC/Clang and Linux ELF linkers, and mitigates some
exploitation techniques rather than preventing all memory errors.
The Release CI checks the executable with readelf; stack protector
symbol presence is evidence of instrumentation, not proof every function
is protected. FORTIFY is a compile-time policy, not inferred from symbols.

```bash
ctest --test-dir build -R '^telemetry_storage_recovery_path-safety$' -V
cmake -S . -B build-bench -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-bench --target telemetry-server
bash tests/check_elf_hardening.sh build-bench/telemetry-server
systemd-analyze security telemetry-server.service
```

A CI regression on the previous main showed interleaved Server/Reader
startup messages in thread mode. Normal stdout logging now uses C++20
osyncstream through a shared helper; each message is emitted together
relative to other users of that helper in the same process. This does
not promise atomic ordering across processes or stdout/stderr. Existing
bind tests still require the exact listening address and real TCP behavior.

The storage test verifies rejection of final symlinks, dangling symlinks,
hard links, FIFO with/without reader and unsafe write permissions;
rejected opens cannot append, safe files can reopen, and active/rotated
segments retain mode 0640 under umask 0000. Ownership enforcement is
not exercised by changing UID in the unprivileged test.

### Network exposure (Stage 31.2)

The default listener is now 127.0.0.1:9000, not 0.0.0.0:9000.
This intentionally changes behavior for remote clients. The new
--bind-address option accepts only numeric IPv4 addresses using inet_pton;
hostnames, IPv6 and invalid literals are rejected before startup. A valid
but unavailable local address fails bind; there is no fallback to wildcard.

```bash
./build/telemetry-server --bind-address 127.0.0.1 --quiet
ss -ltn 'sport = :9000'
# Only for a trusted network, with an appropriate host firewall:
# ./build/telemetry-server --bind-address 192.168.1.10 --quiet
ctest --test-dir build -R '^telemetry_bind_address_' -V
```

Use the actual local IPv4 address for a specific interface, or explicitly
request 0.0.0.0 to bind all IPv4 interfaces. Binding is not authentication,
encryption, a source-address ACL or a firewall. Do not expose this protocol
directly to the public Internet. Local processes can still connect.
The supplied systemd unit explicitly binds loopback; an administrator may
override ExecStart via a systemd drop-in (reset ExecStart first and retain
other arguments). Compose publishes no ports and is a development setup.
Container loopback is private to its network namespace; host port publishing
requires a suitable container bind address and a deliberately restricted
host-side mapping. Do not publish a wildcard listener indiscriminately.

Both Reader modes are tested using Linux 127.0.0.1 and 127.0.0.2:
default and explicit single-address binding must reject the other address,
while an explicit wildcard must accept both. All admitted records are
verified exactly. These local tests do not verify external firewall rules.

### Connection and descriptor limits (Stage 31.1)

The Server admits at most the configured max-clients (default 256, range
1..4096). At startup its effective limit is the smaller of the configured
value and the finite soft RLIMIT_NOFILE minus 32 reserved descriptors.
A soft limit of 32 or lower fails startup. The reserve is a conservative
policy, not an exact accounting of inherited or future descriptors.
The effective limit is logged and reported as clients_limit; excess accepted
TCP sockets are immediately closed, without registration or per-rejection
logging. clients_rejected_total counts those closures. A TCP handshake
does not guarantee application admission. Existing connections are retained
and slots become available after disconnect. Each listener dispatch makes
at most 64 accept attempts; remaining backlog is reported by level-triggered
epoll. Actual EMFILE/ENFILE remains a fatal error with explicit diagnostics
and normal cleanup, rather than a busy loop.

```bash
./build/telemetry-server --max-clients 64 --stats-interval-ms 1000 --quiet
ctest --test-dir build -R '^telemetry_(client-limit|fd-limit)_' -V
```

Four TCP regression tests cover both Reader modes, limit 2 and a test-owned
child with soft RLIMIT_NOFILE=64 (effective limit 32), three excess connections,
continued service of existing clients, slot reuse and exact persisted data.
The limit does not authenticate clients, cap total disk consumption, impose
idle timeouts or guarantee fairness of reads under sustained traffic.
The default and headroom are policy choices, not measured capacity limits.

### Static analysis (Stage 30.2)

Clang-tidy 18 uses a separate CMake Debug configuration with Clang 18,
tests disabled, benchmark tools enabled, and an exported compilation database.
The Python driver analyzes tracked non-test C/C++ translation units,
excluding directories named test or tests at any depth. Catch2 is not
downloaded for this configuration. Benchmark tools remain in scope.
Every non-test source must have a compile command. Tracked non-test
headers remain eligible for diagnostics when included (directly or
transitively) by an analyzed source. No standalone header translation
units are generated. Function definitions in included headers can be
analyzed, subject to the enabled checks, preprocessing and template
instantiation. Headers included only by excluded tests or not included
at all are not covered; standalone header self-sufficiency is not checked.

```bash
# Rebuild the development image to install the new tools, or on Ubuntu 24.04:
sudo apt-get install clang-18 clang-tidy-18 python3
make tidy
```

The initial policy enables the Clang static analyzer plus targeted
use-after-move and dangling-handle checks. Findings from these checks are
errors; no automatic fixes, global suppressions or naming/style rules
are enabled. The analyzer does not execute the program and cannot prove
freedom from races, deadlocks or protocol/storage failures. Runtime tests,
sanitizers and clang-format remain independent checks.

Check rollout (introduce in small batches after reviewing diagnostics
and adding appropriate regression tests):

| Stage | Candidate checks | Purpose |
| --- | --- | --- |
| 31 — Security (mandatory) | `bugprone-posix-return`, `bugprone-unused-return-value`, `cppcoreguidelines-narrowing-conversions` | POSIX return conventions, ignored errors (configure checked functions), narrowing conversions |
| 31 — Security (mandatory) | `bugprone-sizeof-expression`, `bugprone-suspicious-memset-usage`, `bugprone-undefined-memory-manipulation` | Buffer sizes and unsafe memory operations |
| 32 — Service maintenance | `bugprone-exception-escape`, `bugprone-unused-raii`, `concurrency-mt-unsafe` | Exception boundaries, resource lifetimes, unsafe library calls |
| 33 — Architecture | `misc-include-cleaner`, `misc-header-include-cycle`, `misc-definitions-in-headers`, `modernize-use-override` | Include hygiene, cycles, header definitions and virtual interfaces |
| 34 — Release review | `performance-unnecessary-value-param`, `performance-unnecessary-copy-initialization`, `performance-for-range-copy` | Candidate copies to review against measurements before changing behavior |

Review these checks with Clang 18; report-only trials before making a new
check mandatory. Do not blanket-enable groups or apply automatic fixes.
Intentional POSIX casts, wire-format conversions and RAII must be reviewed
in context. Performance changes require measurements. Keep runtime tests
and format checks on tests; exclusion applies only to static analysis.

The CI job uses the same Make target, analyzes non-test sources serially
and saves its log for seven days. It does not replace existing Debug, Release,
sanitizer, fuzz, packaging or scheduled stress jobs. Branch-protection
settings must still be configured separately if required.

### Sanitizer test suite (Stage 29)

Run AddressSanitizer (ASan), LeakSanitizer (LSan) and
UndefinedBehaviorSanitizer (UBSan) against the existing CTest suite:

```bash
make sanitizer-test
```

This configures and builds a separate Debug directory, `build-sanitized`,
with ASan/UBSan instrumentation and non-recovering sanitizer checks.
Normal Debug and Release benchmark binaries are unaffected.

To run a focused selection after building:

```bash
make sanitizer-build
bash tests/run_sanitizers.sh build-sanitized -R '^telemetry_monitoring_'
```

The runner uses strict ASAN_OPTIONS/UBSAN_OPTIONS, stores verbose CTest output
and per-process ASan reports in a fresh `build-sanitized/sanitizer-logs.*`
directory, and fails if a captured sanitizer diagnostic is found even when
CTest itself passes. The integration harnesses expose child logs in this mode,
including logs of expected failures. Do not use CTest flags that suppress
test execution or output. A nonzero runner exit is a failure; inspect the
diagnostic directory and fix the root cause before merging.

The multi-client fairness test bounds the hot sender to 8192 outstanding
frames (256 KiB) using conservative credit from observed complete file
frames after subtracting all expected non-hot frames. It still sends while
the probe is in flight, requires further hot-sender progress, and verifies
every expected frame after graceful shutdown. This is a functional fairness
test, not a saturation benchmark; unbounded offered load and prolonged
backpressure belong in separate stress scenarios. Existing deadlines and
production backpressure thresholds are unchanged.

Run without a debugger or tracer: LSan is incompatible with ptrace. Tests
that intentionally use SIGKILL or _exit cannot perform normal exit leak checks.
File-size limits may truncate diagnostics, and failures before diagnostic
initialization may only appear as a failed test. ASan/UBSan do not prove
absence of memory bugs, data races or deadlocks, and sanitizer builds are
not suitable for throughput benchmarking. An ENOSPC test marked Skipped
still needs the isolated tmpfs setup described below; it is not a pass.

## Command-line options

Run `./build/telemetry-server --help` (or `-h`) to print usage and exit successfully.
With no arguments, the server uses these defaults:

| Option | Default | Requirements |
| --- | --- | --- |
| `--bind-address IPv4` | `127.0.0.1` | Numeric IPv4 bind address; `0.0.0.0` explicitly enables all IPv4 interfaces |
| `--port PORT` | `9000` | Integer from 1 through 65535 |
| `--max-clients N` | `256` | Integer from 1 through 4096; reduced by descriptor headroom |
| `--data-file PATH` | `telemetry.bin` | Nonempty path; parent directory must already exist |
| `--segment-bytes BYTES` | `67108864` (64 MiB) | At least 32 bytes and a multiple of 32 |
| `--sync-bytes BYTES` | `1048576` (1 MiB) | Zero to disable byte-based syncing, or at most the segment size |
| `--quiet` | Off | Suppress per-record Server and Reader logs; startup and errors remain visible |

Supply each value as a separate argument, such as `--port 9100`.
The `--port=9100` form and positional arguments are not supported. Numeric
values must be unsigned decimal integers without signs, whitespace, fractions,
or unit suffixes; values that overflow their destination type are rejected.
Byte counts use `std::size_t`.

For example, use port 9100, 8 MiB segments, and a 256 KiB sync interval:

```bash
./build/telemetry-server \
    --port 9100 \
    --data-file /tmp/telemetry.bin \
    --segment-bytes 8388608 \
    --sync-bytes 262144
```

The sync interval need not be a multiple of 32. Storage settings are validated
together after parsing, so either option may appear first. When setting a segment
size below the default 1 MiB sync interval, also lower `--sync-bytes` or set it to
zero. For example, `--segment-bytes 32 --sync-bytes 0` is valid, while
`--segment-bytes 32` alone is not. Disabling byte-based syncing still leaves
syncing on rotation and clean shutdown enabled.

Invalid arguments print a diagnostic and usage to stderr, then exit with failure
before starting the server or reader. Examples of rejected arguments:

| Arguments | Reason |
| --- | --- |
| `--port 0`, `--port 70000` | Port outside the allowed range |
| `--port abc` | Non-numeric port |
| `--segment-bytes 31` | Segment smaller than one 32-byte frame |
| `--segment-bytes 33` | Segment not aligned to 32 bytes |
| `--segment-bytes 32 --sync-bytes 64` | Sync interval exceeds segment size |
| `--unknown` | Unknown option |
| `--port` | Missing value; all value-taking options require one |
| `--data-file ""` | Empty data file path |

## Send telemetry

With the server running, use another **Bash** terminal on the same host or inside
the same container. These examples use Bash's `/dev/tcp` support. Every frame is
32 bytes, without a newline or separator. They assume the default port 9000;
replace it with the selected port if you started the server with `--port`.

### One complete frame

```bash
exec 3<>/dev/tcp/127.0.0.1/9000
printf '\x54\x4c\x52\x59\x00\x01\x00\x20\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x00\x00\x00\x00\x03\x3f\xf0\x00\x00\x00\x00\x00\x00' >&3
exec 3>&-
```

Expected reader output:

```text
[reader] telemetry: sensor=1 metric=2 timestamp_ns=3 value=1
```

### One frame in two steps

Run both steps in the same Bash session. First, open the connection and send the
first 16 bytes:

```bash
exec 3<>/dev/tcp/127.0.0.1/9000
printf '\x54\x4c\x52\x59\x00\x01\x00\x20\x00\x00\x00\x01\x00\x00\x00\x02' >&3
```

Then send the remaining 16 bytes and close the connection:

```bash
printf '\x00\x00\x00\x00\x00\x00\x00\x03\x3f\xf0\x00\x00\x00\x00\x00\x00' >&3
exec 3>&-
```

The server waits until the complete frame is available before decoding it.

### Two frames with one printf

`%b` interprets the byte escapes in each argument. This sends 64 bytes containing
two frames, with timestamps `3` and `4` and values `1.0` and `2.0`:

```bash
exec 3<>/dev/tcp/127.0.0.1/9000
printf '%b%b' \
    '\x54\x4c\x52\x59\x00\x01\x00\x20\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x00\x00\x00\x00\x03\x3f\xf0\x00\x00\x00\x00\x00\x00' \
    '\x54\x4c\x52\x59\x00\x01\x00\x20\x00\x00\x00\x01\x00\x00\x00\x02\x00\x00\x00\x00\x00\x00\x00\x04\x40\x00\x00\x00\x00\x00\x00\x00' >&3
exec 3>&-
```

Expected reader output:

```text
[reader] telemetry: sensor=1 metric=2 timestamp_ns=3 value=1
[reader] telemetry: sensor=1 metric=2 timestamp_ns=4 value=2
```

One `printf` does not guarantee one TCP read. The server assembles fragmented
frames and processes multiple complete frames received together. The reader
receives complete frames from the shared ring.

Keep each quoted byte string on one line. A backslash followed by a newline
**inside single quotes** adds literal bytes `5c 0a`, corrupting the frame.
For example, inserting them after `TLRY` produces `unsupported version`, since
version bytes must be `00 01`. Shell continuation backslashes belong outside the
quotes, as in the two-frame example. Use `>&3` to write to the open connection.

### Limits and errors

- Invalid frame headers disconnect the client with a protocol-error log.
- A client that reaches EOF with an incomplete frame is disconnected and its
  trailing bytes are discarded; the server logs the partial frame.
- The server disconnects clients whose pending input exceeds 64 KiB.
- At 3 MiB of pending IPC data, the server pauses accepting and reading clients
  after processing the complete frames in the current receive. On a space-ready
  notification, it resumes if pending data is at most 1 MiB, unless it is shutting
  down. The reader sends this notification after draining all currently available
  frames, so resumption can wait until the ring is empty.
- The shared ring holds at most 4 MiB of pending frame data. An enqueue that would
  exceed this hard limit fails and stops the server with an error.
- While ingress is paused, client sockets are temporarily removed from epoll,
  but stay open. This avoids repeated hangup events and preserves unread TCP
  bytes if a sender closes its write side. On resume, clients are registered
  again, and the server reads remaining data before honoring EOF. An explicit
  shutdown still closes clients and may discard unqueued TCP data.

## Binary telemetry codec

The API in `Protocol/include/TelemetryCodec.hpp` lives in the
`telemetry::protocol` namespace. `TelemetryRecord` contains `sensorId` and
`metricId` (`std::uint32_t`), `timestampNs` (`std::uint64_t`, in nanoseconds),
and `value` (`double`).

Version 1 uses a fixed 32-byte frame. All multibyte fields are stored in
big-endian order:

| Byte offset | Size (bytes) | Field | Encoding / expected value |
| --- | --- | --- | --- |
| 0 | 4 | Magic | `0x544C5259` (ASCII `TLRY`) |
| 4 | 2 | Version | Unsigned integer, `1` |
| 6 | 2 | Declared frame size | Unsigned integer, `32` |
| 8 | 4 | Sensor ID | Unsigned integer |
| 12 | 4 | Metric ID | Unsigned integer |
| 16 | 8 | Timestamp | Unsigned integer, nanoseconds |
| 24 | 8 | Value | IEEE 754 binary64 bits |

`encode(record)` returns a `Frame` (`std::array<std::byte, 32>`).
The codec requires a 64-bit IEEE 754 `double` and preserves its bit pattern,
including signed zero, infinities, and NaN payloads.

`decode(frame)` accepts a `std::span<const std::byte>` containing exactly one
complete frame, including when its starting address is unaligned. The caller
must assemble fragmented input and separate concatenated frames before decoding.
Validation checks the actual size, magic, version, and declared size in that order,
returning `InvalidSize`, `InvalidMagic`, `UnsupportedVersion`, or
`InvalidDeclaredFrameSize` on failure.

The returned `DecodeResult` contains `record` and `error`; its explicit boolean
conversion is true when `error == DecodeError::None`. `toString(error)` provides
a readable error description. For example:

```cpp
#include "TelemetryCodec.hpp"

#include <iostream>

void codecExample()
{
    using namespace telemetry::protocol;
    const TelemetryRecord input{42, 7, 1'000'000'000ULL, 23.5};
    const Frame frame = encode(input);
    const DecodeResult result = decode(frame);
    if (result) {
        std::cout << result.record.value << '\n';
    } else {
        std::cerr << toString(result.error) << '\n';
    }
}
```

Link the `Protocol` CMake target to use the codec and its public include directory.

## Monitoring (Stage 28 — initial diagnostics)

Use `--stats-interval-ms 1000` to emit a structured `[metrics]` line approximately
once per second, in either `--reader-mode process` or `thread`. Periodic reporting
is **disabled by default** (`0`) to avoid changing benchmark throughput. The
valid nonzero interval is 100..60000 ms.

Each line contains `accepted_total`, `accepted_per_sec`, `clients_active`,
`ring_pending_bytes`, `ring_fill_percent`, `backpressure_pauses`,
`backpressure_resumes`, and `protocol_errors`. The rate uses monotonic elapsed
time between observations, not a fixed assumed interval. The final line is
emitted on shutdown, including runs shorter than the configured interval.

**Important:** `accepted_total` counts frames successfully published to shared
memory; it is **not a durable-storage acknowledgment**.

The same interval enables independent `[reader-metrics]` lines:
`consumed_total` counts frames popped from IPC; `written_bytes_total` counts
bytes accepted by successful write calls (including partial writes);
`synced_bytes_total` counts new bytes covered by successful file fdatasync
calls, including before rotation. Existing file contents are excluded.
`unsynced_bytes` is the difference of those counters; it is not the number
of dirty pages in the kernel. `written_bytes_per_sec` uses monotonic elapsed
time. `sync_successes` counts successful file fdatasync calls, not directory
fsync calls. `storage_errors` counts failed Reader storage operations (open,
append or final sync), not individual failed syscalls. `status` is running,
success or failure; a final line is emitted on normal Reader return.
A successful sync is not an independent hardware durability proof.

The Reader uses poll on its data-ready eventfd to report even when idle.
A blocked storage call, busy event loop, or blocked stdout can delay reports.
No report is guaranteed after SIGKILL or an uncaught exception. The two
streams are independently sampled; do not subtract unrelated samples as
an exact queue-depth measurement. Counters are maintained even when reporting
is disabled. Latency collection, unlike the byte counters, is opt-in:
no per-operation clock reads are added when reporting is disabled.

Reader metrics include `write_latency_samples`, `write_p50_us`,
`write_p95_us`, `write_p99_us` and the corresponding `sync_*` fields.
Each sample is the elapsed monotonic time of one successful positive
`write()` or successful `fdatasync()` syscall, rounded up to microseconds.
Partial successful writes are separate samples. Failed calls and EINTR
attempts are excluded, as are directory fsync, rotation as a whole,
IPC waiting, and end-to-end frame latency.

The histograms are cumulative for the FileStore lifetime, including rotation
and the final sync. They use 65 power-of-two buckets and nearest-rank
percentiles reported as bucket upper bounds (e.g. 3 us is reported as 4 us).
A zero sample count means no measurements; its percentiles are all zero.
Small sample counts, bucket rounding and changing write sizes limit the
interpretation of percentiles; do not treat them as exact tail timings.
A blocked syscall is not sampled until it returns successfully.
With monitoring enabled, the Reader publishes an atomic heartbeat sequence in
the shared mapping after each running report, including while idle. The Server
observes it independently in its own metrics reports:
`reader_heartbeat_seq`, `reader_heartbeat_age_ms`,
`reader_stall_threshold_ms` and `reader_health` (starting, responsive,
suspected_stall). Age is time since the Server last observed a sequence
change, not the exact time since publication. The suspicion threshold is
max(3000 ms, 3 * stats interval); observation is limited by Server scheduling
and report cadence. No heartbeat after the startup grace period also produces
suspected_stall. A new heartbeat clears suspicion.

This diagnostic watchdog does not terminate or restart either component.
A stalled syscall, SIGSTOP, scheduler delay or blocked Reader logging may
cause suspicion; it is not proof of disk failure. The heartbeat is not a
durability acknowledgment or proof of per-frame progress. Actual exits use
the existing process/thread completion paths; final Server reports show the
last observed heartbeat, not exit status. Once the Server event loop exits,
the watchdog stops; final Reader shutdown uses existing lifecycle handling
(process timeout, thread join). A stalled Server cannot monitor itself.

Native monitoring tests check idle heartbeat in both modes, process
SIGSTOP/SIGCONT stall and recovery, and a partial write followed by EFBIG
using a child-only RLIMIT_FSIZE. Failure-test diagnostics travel over a pipe
so the file-size limit does not truncate logs. These are diagnostic tests,
not a hardware power-loss or genuine ENOSPC experiment.

```bash
./build/telemetry-server --reader-mode process --stats-interval-ms 1000 --quiet
make monitoring-test
```

## File storage

The active file and archived segments contain consecutive 32-byte wire frames,
including each frame's protocol header, with no extra file header or separators.
The reader validates each frame and appends its original bytes before printing
the telemetry log. Restarting the server with the same path preserves complete
frames and resumes appending, rotating before the next append if needed. New
files are created with mode `0640`, subject to the process umask.

### Configuration and rotation

`FileStore` accepts an optional `FileStoreConfig` in its constructor. The reader
sets it from the CLI configuration: `--segment-bytes` controls `maxSegmentBytes`,
and `--sync-bytes` controls `syncEveryBytes`.

| Setting | Default | Requirements |
| --- | --- | --- |
| `maxSegmentBytes` | 64 MiB (`64 * 1024 * 1024`) | At least 32 bytes and a multiple of 32 |
| `syncEveryBytes` | 1 MiB (`1 * 1024 * 1024`) | Zero to disable byte-based syncing, or at most `maxSegmentBytes` |

`openFile()` rejects invalid configuration. For example, a library caller can
configure smaller segments and a shorter sync interval:

```cpp
FileStore store{FileStoreConfig{
    .maxSegmentBytes = 8 * 1024 * 1024,
    .syncEveryBytes = 256 * 1024,
}};
```

Before appending a frame that would exceed `maxSegmentBytes`, storage syncs and
closes the active file, renames it in the same directory, and creates a new file
at the original path. Frames are never split across segments. A file exactly at
the limit rotates on the next append. An existing file larger than the limit
also rotates on the next append; it is not split into smaller archives.

Archive names have the form
`<filename>.<seconds>.<nanoseconds>.<sequence>.segment`. The timestamp comes from
`CLOCK_REALTIME`, and the sequence starts at zero for each `FileStore` instance.
For example, `telemetry.bin` can become
`telemetry.bin.1700000000.123456789.0.segment`. Archives are retained indefinitely;
the segment limit does not cap total disk usage. Use one writer per data path.

### Recovery and durability

When opening a file whose size is not a multiple of 32, `FileStore` truncates the
trailing incomplete frame, syncs the truncated file, and logs the number of
removed bytes. The active data path must refer to a regular file. Recovery checks
file length only; it does not validate existing complete frames, repair their
contents, or inspect archived segments. Use a dedicated telemetry file for the
data path.

Writes handle partial writes and retry interrupted system calls. After a complete
frame brings the bytes appended since the last successful sync to at least
`syncEveryBytes`, `appendFrame()` calls `fdatasync()` before returning success.
The interval need not be a multiple of 32; it is checked after each complete
frame. This is a byte threshold, not a timer.

Storage also calls `fdatasync()` before rotation, and the reader calls it after
the producer closes and the ring drains. Setting `syncEveryBytes` to zero
disables only byte-based syncing.
The parent directory is synced with `fsync()` after creating an active file and
after renaming a segment. The `FileStore` destructor closes descriptors without
an explicit sync; library callers should call `sync()` before successful shutdown.

A printed record may still be awaiting the next sync and therefore does not
guarantee durability after a system crash or power loss. Opening, appending,
recovery, rotation, or sync failures make the reader exit with failure; the parent
reports `[main] reader exited code=1`. If the reader is killed by a signal, the
parent instead reports `[main] reader terminated by signal=N`, where `N` is the
signal number.

### Stage 27: restart and storage failure checks (C++20)

`tests/storage_recovery.cpp` is a separate CTest executable linked against
production `Storage` and `Protocol`. It checks three Linux scenarios:

- `restart`: simulate a process crash leaving 11 bytes of an incomplete frame,
  restart `FileStore`, truncate only the incomplete tail, and append the next
  frame without corrupting the preceding complete frame;
- `rotation`: reopen `FileStore` twice with a two-frame segment limit and
  verify that both archives and the active file contain every expected frame;
- `write-failure`: enforce `RLIMIT_FSIZE` in an isolated subprocess, so a
  partial `write()` is followed by `EFBIG`. Confirm that append reports
  failure and the next startup removes the incomplete tail before appending.

After `make build`, run:

```bash
make storage-recovery-test
ctest --test-dir build -R '^telemetry_storage_recovery_' --output-on-failure
```

`RLIMIT_FSIZE` tests the short-write/error path deterministically; **`EFBIG`
from a file-size limit is not `ENOSPC` from an actually full filesystem**.

### Genuine ENOSPC on an isolated tmpfs

`telemetry_storage_recovery_enospc` tests a real filesystem-full condition.
`tests/storage_enospc.cpp` creates a private mount namespace and a 512 KiB
`tmpfs`, fills it until `write()` returns `ENOSPC`, and verifies that
`FileStore` reports failure rather than silently accepting a partial batch.
It then deletes only its own filler file, reopens the stored telemetry, checks
that only an incomplete tail was removed, and verifies all surviving records
and a new appended frame byte-for-byte. The test never fills shared `/dev/shm`,
`/tmp`, or the service's data volume.

If Linux user/mount namespaces are disabled (for example by Docker security
settings), the executable returns **77** and CTest marks it **Skipped**, not
Passed. To run it without user namespaces, provide an **empty, dedicated,
size-limited tmpfs mount** to the devcontainer and use the environment variable
`TELEMETRY_ENOSPC_DIR=/path/to/dedicated/tmpfs`. The test validates that the
path is a separate `tmpfs` mount with capacity at most 1 MiB; a normal disk,
`/dev/shm`, or an unsafe large mount is rejected. A temporary Compose override
can mount `tmpfs` at `/tmp/telemetry-enospc` with `size=524288`, for example.

```bash
make storage-recovery-test
# Optional: test with a dedicated mount when namespaces are unavailable:
TELEMETRY_ENOSPC_DIR=/tmp/telemetry-enospc ctest --test-dir build \
  -R '^telemetry_storage_recovery_enospc$' --output-on-failure -V
```

`ENOSPC` verifies a full filesystem, not the effect of a sudden power loss.
A successful `fdatasync()` and directory `fsync()` rely on the OS and storage
stack honoring their durability contracts; these tests cannot prove hardware
or controller behavior during a power failure.

## Tests

Stop any server using port 9000 before running:

```bash
make test
```

Or, after building:

```bash
ctest --test-dir build --output-on-failure
```

Catch2 unit tests cover:

- CLI configuration: defaults, runtime options, invalid ports, malformed numbers
  and overflow, undersized or unaligned segments, sync intervals larger than the
  segment (including the default interval), unknown options and positional
  arguments, missing values for every option, and empty data paths. Tests check
  error status and diagnostics, plus valid port and storage boundaries, both
  storage-option orders, disabled syncing, and both help flags.
- The binary codec: known wire bytes, integer boundaries, exact floating-point
  bits, truncated and oversized input, invalid headers, unaligned input, and
  error descriptions.
- Client buffer compaction and preservation of unread bytes.
- Shared ring frame preservation, visibility across `fork()`, and draining after
  producer closure.
- File storage: exact bytes and size after appending two frames, removal of
  an incomplete trailing frame on open, and rotation before a third frame exceeds
  a two-frame segment limit, checking the active and archived file sizes.
- Server backpressure: pause/resume, exact binary frame preservation, partial
  frames across a pause, stopping before the next receive, shutdown, and error
  propagation, using a shared ring, eventfds, and nonblocking socket pairs.
  Tests also check batched data-ready notifications, incomplete TCP frames,
  valid frames before protocol errors, buffered frames on half-closed clients
  during backpressure, and eventfd error handling.
- Server signals: empty input, repeated shutdown requests, reader termination
  while running or draining, nonterminal reader events, unrelated signals and
  child PIDs, batched notifications, and reader-failure precedence over shutdown.

These unit tests do not bind port 9000. Run all Catch2 tests with:

```bash
ctest --test-dir build -R '^(ConfigParserTest|TelemetryCodecTest|FileStoreTest|SharedRingBufferTest|BufferTest|ServerBackpressureTest|ServerSignalTest)\.' --output-on-failure
```

Run just the CLI configuration tests after building:

```bash
ctest --test-dir build -R '^ConfigParserTest\.' --output-on-failure
```

`Protocol` and its codec tests are already included by the root CMake setup.
Run just the codec tests after building:

```bash
ctest --test-dir build -R '^TelemetryCodecTest\.' --output-on-failure
```

Run just the storage tests after building:

```bash
ctest --test-dir build -R '^FileStoreTest\.' --output-on-failure
```

Run just the signal tests after building:

```bash
ctest --test-dir build -R '^ServerSignalTest\.' --output-on-failure
```

CMake uses an installed Catch2 3 package when available; otherwise it downloads
Catch2 v3.8.1 during configuration, which requires network access. Configure with
`-DBUILD_TESTING=OFF` to build without tests or Catch2.

The test suite includes Catch2 cases, process and threaded smoke tests,
and Python benchmark harness checks. CTest runs the native C++20 multiclient
TCP tests in both Reader modes regardless of Python availability.
Coverage gaps still include merged child-state notifications, unexpected parent
death, and unread-frame preservation during paused disconnects.

The Bash smoke test sends a fragmented binary frame followed by another frame,
checks decoded reader output, then terminates the reader to verify that the parent
reports failure and the terminating signal. The graceful-shutdown test first
stops and continues the reader to verify nonterminal child notifications. It then
sends a valid frame, waits for its output, sends `SIGTERM`, and checks the drain
messages, reader EOF, and successful process exit. It uses a temporary data path
and checks that the file contains exactly 32 bytes after shutdown. Additional runs
verify that killing an idle reader fails without further traffic and that a
storage-open failure reports the reader's exit code. Process-exit waits are bounded
even when the script runs outside CTest. Cleanup removes the temporary file.
The smoke test uses the default data path,
so it creates or appends to `telemetry.bin` in its working directory (`build`
when run through the CTest command above).

The process tests require Linux `/proc`, Bash TCP redirection, `stat -c` support,
and a free port 9000. CTest gives each a 15-second timeout and a shared resource
lock so they do not run concurrently. To check for intermittent process or
logging failures:

```bash
ctest --test-dir build --output-on-failure \
    -R '^telemetry_(process_smoke|graceful_shutdown)$' --repeat until-fail:100
```

## Process lifetime and fault injection (Stage 26)

On Linux, process mode sets `PR_SET_PDEATHSIG` to `SIGKILL` in the
forked Reader and checks `getppid()` immediately afterward to close the
fork-to-prctl race. If the Server parent dies unexpectedly, the Reader
is terminated instead of remaining indefinitely blocked on `eventfd`.
**This is an emergency containment mechanism, not a durability guarantee:**
a killed Reader can lose data not yet synced to the filesystem.

On normal process-mode shutdown, the Server closes the producer, wakes
Reader and waits for its final flush/sync. Waiting for the Reader is
now bounded at 10 seconds; on timeout, the parent sends `SIGKILL`,
tries to reap the child for up to another 2 seconds, then returns failure.
A Reader stuck in uninterruptible kernel I/O may remain unreaped until
that I/O resolves; the Server must not block indefinitely on it.
The 10-second bound is a failure policy, not a guarantee of successful
storage synchronization. A slow or stalled disk could trigger it.
The experimental `--reader-mode thread` still uses `std::jthread::join()`
and does **not** have an equivalent hard timeout; forcefully cancelling
an arbitrary C++ thread would be unsafe.

The C++20 `tests/process_failure.cpp` harness runs five scenarios,
each with a temporary data directory, an ephemeral TCP port, a bounded
wait, and process-group cleanup on failure:

- `reader-killed`: kill Reader with SIGKILL, ensure Server fails;
- `parent-killed`: kill Server with SIGKILL, ensure Reader no longer
  runs (a zombie awaiting reaping by the container's init is acceptable);
- `stopped-reader-timeout`: stop Reader with SIGSTOP, request SIGTERM
  and check bounded failure instead of an infinite `waitpid()`;
- `graceful-process` / `graceful-thread`: transmit 256 frames, shut
  down cleanly, and verify byte-exact persisted records and Reader EOF.

```bash
make process-failure-test
ctest --test-dir build -R '^telemetry_process_failure_' --repeat until-fail:5 \
    --output-on-failure
```

These tests are Linux-specific and depend on `/proc` and normal POSIX
signals. Run them in the development container, not against the deployed
service. Readers exiting unexpectedly and SIGCHLD stop/continue are also
covered by existing smoke and Catch2 signal tests. The tests do not
simulate a power cut, filesystem corruption, uninterruptible kernel
I/O or all possible combined signal-delivery races.

## Multi-client TCP integration tests (Stage 25)

The native C++20 executable `telemetry-multi-client-test`, implemented in
`tests/multi_client_tcp.cpp`, exercises concurrent loopback clients
against the **unmodified** Server/Reader binary in both
`--reader-mode process` and `--reader-mode thread`. It checks:

- Three concurrent fast clients and deliberately slow, fragmented, and idle
  senders, with per-client sequence numbers and sensor IDs.
- A client that disconnects after a truncated final frame; only its complete
  frames must be stored.
- A client with an invalid 32-byte protocol frame, followed by another
  valid connection to prove that one bad client does not stop the server.
- A sustained sending client alongside a short fragmented probe: the probe
  must appear in the data file **while** fast traffic continues, and the fast
  client must continue making progress afterward.
- Graceful shutdown and byte-exact verification of **every persisted frame**.

The global order among connections is intentionally unconstrained.
TCP guarantees ordering *within* a connection only; the verifier checks
that each sensor's sequence is strictly increasing without missing or
duplicate records. Scenarios are bounded by timeouts, use a temporary
storage directory and an ephemeral loopback port, and kill the test's
process group if the server fails.

```bash
make multi-client-test
# or after make build:
ctest --test-dir build -R '^telemetry_multi_client_' --output-on-failure
```

The native `--self-test` validates the data-file verifier without
starting a server. The integration suite is compiled and linked against
the real C++20 Protocol codec, using `std::jthread`, `std::barrier` and
POSIX sockets instead of Python. It requires no Python interpreter.
The integration tests confirm progress under this
particular bounded workload; **they do not mathematically prove starvation
freedom under arbitrary continuous traffic**. Other process-failure and
large-scale overload tests belong to later roadmap stages.

## Docker development

The included Dockerfile provides the Linux compiler and debugging tools. Start
and enter the development container from the host:

```bash
make docker-shell
```

Inside the container, the repository is mounted at `/workspace`:

```bash
make run
```

The image also creates the `telemetry` user and group and prepares
`/var/lib/telemetry-server` with mode `0750`, owned by that account. To run as this
user with persistent storage, use the following instead of `make run` inside the
container's root shell:

```bash
make run-service
```

Compose mounts the `telemetry-data` named volume at `/var/lib/telemetry-server`,
so the active data file and archived segments written by `make run-service`
persist across container recreation. `make run` uses `telemetry.bin` in the
mounted checkout by default. Both commands run in the foreground; stop the
server with Ctrl+C before switching between them.

```bash
docker compose exec dev bash
```

The Compose configuration does not publish port 9000 to the host, so run the
telemetry example inside the container. Run `make test` there after stopping the
server. `make docker-build` builds the image; `make docker-run` builds and runs
the application in a temporary container.

The `.devcontainer` configuration also supports opening the project in the
provided development container.

The image includes the Docker CLI, Compose, and Buildx. Compose mounts the
host's `/var/run/docker.sock` into the development container, so Docker commands
inside it operate on the host's Docker engine and existing containers:

```bash
docker ps
docker compose version
docker buildx version
```

If an existing container reports `docker: command not found`, run
`bash .devcontainer/setup.sh` inside it to install the missing Docker CLI,
Compose, and Buildx. Check access to the host engine with `docker ps`.

After changing the Dockerfile or socket mount, use **Dev Containers: Rebuild
Container** in VS Code. Bind mount source paths passed to Docker are resolved
on the host; `/workspace` is the path inside the development container. Run
the project's `docker compose up` and `make docker-shell` commands from the host
so that the relative repository mounts resolve correctly.

VS Code extensions and server settings are stored in
`.devcontainer/.local/vscode-server/`; Codex configuration, plugins, and skills
are stored in `.devcontainer/.local/codex/`. Compose mounts these host directories
at `/root/.vscode-server` and `/root/.codex`, so their contents survive container
rebuilds. The local directories are excluded from Git and the Docker build
context. Keep them to retain your installed extensions and plugins.

When applying this configuration to an existing container for the first time,
run the following inside that container before rebuilding. Skip this step if
the directories are already mounted:

```bash
mkdir -p .devcontainer/.local/vscode-server .devcontainer/.local/codex
cp -a /root/.vscode-server/. .devcontainer/.local/vscode-server/
tar -C /root/.codex --exclude=./ipc --exclude=./.tmp -cf - . \
    | tar -C .devcontainer/.local/codex -xf -
```

Then use **Dev Containers: Rebuild Container** in VS Code.

## Run as a systemd service

The unit in `packaging/systemd/telemetry-server.service` runs the server as the
`telemetry` user and group, with the executable at
`/usr/local/bin/telemetry-server`. Use these commands on a Linux host running
systemd, from the repository root. Stop any other server using port 9000 first.

Build a release executable without the test dependencies:

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF
cmake --build build-release
```

Create the service account once (skip this step if it already exists):

```bash
sudo useradd --system --user-group --no-create-home \
    --home-dir /var/lib/telemetry-server --shell /usr/sbin/nologin telemetry
```

Install the executable and unit, then enable the service at boot and start it:

```bash
sudo install -m 0755 build-release/telemetry-server /usr/local/bin/telemetry-server
sudo install -m 0644 packaging/systemd/telemetry-server.service \
    /etc/systemd/system/telemetry-server.service
sudo systemctl daemon-reload
sudo systemctl enable --now telemetry-server.service
```

The unit binds to 127.0.0.1 on port 9000, uses 64 MiB segments, and a 1 MiB sync interval. systemd
creates `/var/lib/telemetry-server` with mode `0750`, owned by the service
account. The reader writes `telemetry.bin` and its archived segments there.
The unit applies a `0027` umask and restricts filesystem writes using
`ProtectSystem=strict`; its state directory remains writable. If you change the
data path, also adjust the unit's writable-directory settings and permissions.

Inspect service status and follow the server and reader logs:

```bash
sudo systemctl status telemetry-server.service
sudo journalctl -u telemetry-server.service -f
```

The unit restarts the application after failures with a two-second delay.
To stop it, allowing up to 30 seconds for shutdown:

```bash
sudo systemctl stop telemetry-server.service
```

After editing the installed unit, run `sudo systemctl daemon-reload` followed by
`sudo systemctl restart telemetry-server.service`. To update the executable,
stop the service, repeat the executable installation command, and start it with
`sudo systemctl start telemetry-server.service`.

## Batched Reader storage writes

The Reader now stages up to **64 KiB (2048 telemetry frames)** and passes
complete frames to `FileStore::appendFrames()`. Under sustained load, this
can replace thousands of 32-byte `write()` calls with a few larger writes.
The Reader also flushes smaller, partially filled batches before waiting on
`eventfd`, so a slow or stopped sender does not leave data stranded in memory.

`FileStore` splits incoming batches at the configured segment boundary
and durability threshold. It still rotates only **before** a new frame would
exceed the segment limit and preserves `fdatasync()` after the configured
number of bytes (rounded to complete frames). Existing `appendFrame()` calls
remain supported.

To measure the effect, compare the same workload on the base commit and
this branch using `make benchmark-matrix` (without `strace`). Then run
`make profile-syscalls` with tracing to compare the number of Reader
`write()` calls, not throughput under tracing. Actual batch sizes depend
on how much data is waiting in the shared ring when Reader drains it.

## Experimental Reader thread

The default `--reader-mode process` runs Reader in a child. On Linux,
`--reader-mode thread` runs Reader in a `std::jthread` while Server keeps
its epoll loop in the main thread.

```bash
./build/telemetry-server --reader-mode thread --data-file telemetry-thread.bin
```

Both modes use the same shared ring, IPC batches, backpressure thresholds,
and FileStore. In thread mode, Reader publishes its exit code atomically
and signals an eventfd registered in Server's epoll instance. An early Reader
exit stops Server with failure. On normal shutdown, main closes the producer
side of the ring, wakes Reader to finish writing and syncing, then joins it.
The process owns the ring and eventfds until Reader has joined.

Build a single Release binary with `make benchmark-build` and compare both modes
with the same workload. Use separate CSV paths to keep both results.

```bash
bash bench/run_benchmark.sh 1000000 128 19000 --reader-mode process --repeat 5 \
  --csv build-bench/reader-process.csv
bash bench/run_benchmark.sh 1000000 128 19000 --reader-mode thread --repeat 5 \
  --csv build-bench/reader-thread.csv
```

The benchmark checks the order and contents of persisted frames in both modes.
The thread shares the failure domain of the Server process.

## TCP end-to-end benchmark

The optional benchmark generates 32-byte telemetry frames using the existing
`Protocol::encode()` and sends them through loopback TCP. After storage and
graceful shutdown, it checks **every record**, including magic, version, size,
sensor, metric, sequential timestamp and value. Verification occurs after
the measured interval, so it does not inflate the throughput timing.

The Linux runner uses `inotify` for file-change notifications and `pidfd`
(if available) to detect process exit. It also checks the file size at least
every 100 ms because Docker Desktop host-mounted filesystems may fail to
deliver inotify notifications. When notifications work, no polling delay
is added. Unlike the previous shell loop, there is no mandatory 50 ms sleep
after each notification. Startup occurs before
the timed interval; the end-to-end measurement includes sender startup,
TCP, Server/Reader processing, shutdown and final synchronization.

Build Release binaries and run the default experiment:

```bash
make benchmark
```

Run one custom experiment using the existing arguments (frames, batch, port):

```bash
bash bench/run_benchmark.sh 500000 128 19000
```

To run three repeats for each batch size and export the individual results:

```bash
bash bench/run_benchmark.sh 500000 128 19000 \
  --batches 1,32,128,512 --repeat 3 \
  --csv build-bench/benchmark_results.csv
```

Or use `make benchmark-matrix`. After every batch, the runner prints
median, minimum and maximum throughput across that batch's repeated runs.
The CSV stores one row per completed run; it is overwritten when another
invocation uses the same path. Build output and results under `build-bench/`
are Git-ignored. The run limit is 1,000,000 frames (32 MB), under the
default segment rotation threshold.

The `--quiet` option disables per-record stdout logging, not errors or
lifecycle logs. The script checks persisted frame contents and Reader EOF.
`sender_frames_per_second` measures delivery into TCP, whereas
`end_to_end_frames_per_second` measures the whole pipeline and shutdown.
The tests depend on standard-library Python 3 and Linux inotify; no extra
Python packages are necessary.

Run `make benchmark-test` for Python correctness tests. CTest also includes
them when Python 3 is available. Repeat measurements under comparable
host load; Docker Desktop and `strace` introduce measurement overhead.

## Profiling system calls with strace

The syscall profiler answers **which syscalls the Server and Reader perform
and how often**. It traces the parent and its forked child separately, without
changing the C++ application:

```bash
make profile-syscalls
```

The target builds the same Release binaries as the benchmark and runs a
**10,000-frame** workload (default batch 128 on TCP port 19000). A small workload
keeps detailed per-process traces manageable. Customize it:

```bash
python3 bench/profile_syscalls.py --frames 20000 --batch 128 \
  --port 19000 --output build-bench/syscall-profile
```

The profiler starts Server and Reader normally, **then attaches strace**
to both process PIDs before sending data. This avoids tracing the initial
fork and makes it easier to diagnose whether tracing changes startup
behavior. The flags `-ff -T -s 0 -yy` write separate `trace.<PID>`
files for Server and Reader; `-T` adds elapsed wall time to each
completed syscall. The summary includes per-process call and error counts,
saved to `syscalls.csv`. The profiler also checks the original order
and exact contents of persisted frames.

For reliable file notifications inside Docker Desktop, the profiler writes
temporary telemetry data to a native Linux directory under `/tmp` instead
of the host-mounted `/workspace`. It removes those temporary telemetry bytes
when finished, but **retains** `trace.<PID>`, `server.log`, `strace.log`
and `syscalls.csv` under `build-bench/syscall-profile/`. This means
syscall counts remain useful, but storage latency is not directly comparable
to benchmark runs using a different filesystem.

The script prints each PID, confirms successful attachment to **both**
processes and displays the trace directory. `--timeout 90` allows a
longer storage wait for slow hosts. An unsuccessful run keeps raw trace files
and shows the most recent syscalls, process states and strace messages
directly in the terminal, so failures are easier to debug.

Outputs:

```text
build-bench/syscall-profile/server.log
build-bench/syscall-profile/strace.log
build-bench/syscall-profile/trace.<server PID>
build-bench/syscall-profile/trace.<reader PID>
build-bench/syscall-profile/syscalls.csv
```

Read the results by comparing **call counts**: after the 64 KiB
Reader batching optimization, Reader `write` calls should be far fewer
than the number of stored frames. The exact count depends on occupancy
of the shared ring, rotation and sync boundaries. Server `recvfrom`
calls correspond to socket reads. `read` also includes eventfd/signalfd activity,
and `write` can include lifecycle logs; inspect the trace's file
descriptor paths (`-yy`) when in doubt.

**Do not interpret `elapsed_seconds` as CPU time.**
`-T` measures wall time inside a syscall, so blocking
`epoll_wait()` or `eventfd_read()` may appear
expensive even when the process is sleeping. `strace` perturbs
scheduling and performance, so never compare throughput under strace with
the normal benchmark. Use `perf` later for CPU hotspots.

The Ubuntu devcontainer's Dockerfile includes `strace`, and Compose
adds `SYS_PTRACE` and `seccomp=unconfined`. If
`strace` reports `Operation not permitted`,
rebuild/recreate the development container with the current Compose
configuration. Do not grant tracing privileges to the production service.

Unit-test the profiler's parser with:

```bash
make benchmark-test
```

## IPC batching: default and only production path

Server and Reader always use batched SPSC ring transfers. The Server
validates complete TCP frames and publishes the valid prefix using
`tryPushBatch()`; the Reader retrieves up to 4 KiB at a time through
`tryPopBatch()`, then stages up to 64 KiB for file writes. A batch
returns its actual number of frames, which may be smaller than requested.

Batch methods copy at most two contiguous ranges across the wrap boundary
and publish or release the entire batch through a single atomic
`memory_order_release` store. The opposite process reads the index with
`memory_order_acquire`. This ring is strictly single-producer,
single-consumer (SPSC).

The low-level single-frame `tryPush()` and `tryPop()` API remains
available for unit tests, but production Server and Reader do not select
a scalar mode. There is no CMake option for scalar IPC.

The original five-run comparison measured medians of **14.60 million
frames/s** for batched IPC and **11.11 million frames/s** for scalar IPC.
Two further five-run measurements with the simplified, batched-only
version reached medians of **14.09** and **13.83 million frames/s**.
All 20 runs verified the persisted frame count and ordering. Performance
varies with host load and scheduling; these results are not guarantees.

Run a batched-only repeatable benchmark:

```bash
make benchmark-ipc
```

The output is saved in `build-ipc-results/batched.csv`. Existing
`make benchmark-matrix` remains available for TCP sender batch-size
comparisons. Tests cover partial batches, wraparound, full ring,
single-frame API interoperation and forked SPSC ordering, including
Server rejection of a full ring and notification after partial publication.

## CPU profiling with a separate C++20 controller and Linux perf

**Profiling** means measuring where a running program spends CPU time,
rather than only how long the whole workload takes. Unlike `strace`,
which counts Linux system calls, `perf record` samples executing code
and can identify expensive C++ functions.

`bench/profile_cpu.cpp` executable controls the standard Linux
`perf` tool. It does **not** insert timers or instrumentation into
Server, Reader or FileStore, and it is **not** linked into
`telemetry-server`.

The profiler uses **temporary native Linux copies** of the Server and sender binaries,
which avoids symbol-resolution failures observed on Docker Desktop VirtioFS.
The original build files and production code stay unchanged. The copies are
removed after profiling; `perf buildid-cache` keeps symbols for later review.

The sequence is:

```text
telemetry-profile-cpu (C++20 controller)
    |
    +-- perf record (sample CPU)
          |
          +-- python3 bench/run_benchmark.py (existing workload only)
                |
                +-- telemetry-load (TCP sender)
                +-- telemetry-server (parent)
                      +-- Reader (forked child)
    |
    +-- validate the existing benchmark's CSV results
    +-- perf report --stdio (CPU hotspots by PID and symbol)
```

The Python script above is **only the existing benchmark and data
verification harness**. The new profiler orchestration, process
spawning, timeouts and report validation are C++20. The controller uses
`posix_spawnp()` to start tools, `waitpid()` to monitor them,
a separate process group to terminate timed-out workloads, and C++20
`std::filesystem`, `std::chrono`, and `std::from_chars`.

`perf record` inherits profiling for child processes by default.
That includes Server and Reader. Its report is separated by
**PID (process identifier)**, library and function name. The recording also includes the sender and Python benchmark, but the
**hotspot report filters to `telemetry-serve`** (Linux's 15-character process
name for `telemetry-server`) and aggregates samples across benchmark runs.
The percentages are relative to the filtered Server and Reader CPU samples,
not to wall time. Counter mode (`--mode stat`) still measures the entire
process tree, including Python.

To compile and run a test that requires no `perf` permissions:

```bash
make profile-cpu-test
```

The development image includes `linux-tools-generic` and exposes its actual
`perf` binary in `/usr/local/bin`. Rebuild the devcontainer after updating
the Dockerfile. To repair an existing Ubuntu development container without
rebuilding, run as root:

```bash
apt-get update
apt-get install -y --no-install-recommends linux-tools-generic
perf_bin="$(find /usr/lib/linux-tools -name perf -print | sort -V | tail -n 1)"
test -x "$perf_bin" && ln -s "$perf_bin" /usr/local/bin/perf
perf --version
```

Ubuntu's `/usr/bin/perf` launcher selects tools using the running kernel's
version. Docker Desktop uses a LinuxKit kernel, so that launcher can report
`perf not found for kernel ...` even after installation. The symlink above
bypasses the launcher; the sampling check below verifies whether the
packaged binary works with the host kernel. Alternatively, pass the actual
binary path with `telemetry-profile-cpu --perf /path/to/perf --check`.

Then check whether the kernel permits sampling:

```bash
make profile-cpu-check
```

If it prints `perf sampling check: OK`, capture CPU samples:

```bash
make profile-cpu
```

The default run records 20 verified workloads of 1,000,000 frames each,
with TCP batch size 128. Custom command:

```bash
./build-perf/telemetry-profile-cpu --frames 500000 --batch 128 --repeat 5
./build-perf/telemetry-profile-cpu --mode stat --frames 1000000 --repeat 10
./build-perf/telemetry-profile-cpu --help
```

The separate `build-perf/` CMake build uses Release optimizations and
adds `-g -fno-omit-frame-pointer` so `perf` can resolve function
names and stack frames. This does not change the normal Release build.

Files are written into `build-perf/cpu-profile/`:

- `perf.data`: binary sample recording
- `report.txt`: filtered, relative CPU hotspot report grouped by DSO and C++ symbol (with sample counts)
- `record.log`: output from the benchmark wrapped by `perf`
- `record_runs.csv`: fully validated benchmark runs
- `check.log`: kernel permission-check diagnostics
- `telemetry-server-buildid.log` and `telemetry-load-buildid.log`: symbol cache diagnostics
- `stat.txt`, `stat_runs.csv`: optional CPU counters in `--mode stat`

**Important limitations:** `perf` is an external Linux tool, not
implemented from scratch in C++. Linux `perf_event_open()` may be
blocked by the kernel used by Docker Desktop even for root; this is
not solved by changing the programming language. Install the
kernel-matched `perf` / `linux-tools` package on native Linux if
needed. Do **not** grant extra privileges to a production service
to make development profiling work.

Samples are statistical, not exact per-function timings. The profiler
rejects reports without named telemetry-server functions; if this happens,
inspect `report.txt` and `perf buildid-list -i build-perf/cpu-profile/perf.data`.
For more detailed investigation, inspect the raw file using `perf report`.
A separate CPU profile recorded over the whole tree can include Python, but
the generated `report.txt` filters it out.
Profiling can
change scheduling; use `make benchmark-matrix` rather than `perf` for
throughput comparisons. `--mode both` performs two **separate**
workloads for sampling and counters.

## Formatting and Git hooks

C++ formatting uses clang-format 18 and the repository's `.clang-format`.
The development image includes clang-format and pre-commit. Rebuild an existing
Compose container from the host to install them:

```bash
docker compose up -d --build dev
```

For native Ubuntu development, install `clang-format-18` and `pre-commit` with
`apt-get install`. Inside the development container (or your native Linux checkout):

```bash
make hooks    # Install the Git pre-commit hook once per checkout
make format   # Format all tracked C/C++ files
```

Dev Containers check for `pre-commit`, `clang-format-18`, `nano`, `bash-completion`,
the Docker CLI, Compose, and Buildx
and install any missing tools when created, on every container start, and whenever VS Code
attaches. The setup also reinstalls the Git hook each time, so reopening VS Code
or rebuilding the container keeps it ready. Packages are installed only when
missing. The setup also configures nano as Git's editor, and the image and Bash
configuration set `EDITOR`, `VISUAL`, and `GIT_EDITOR` to `nano`, so commit message
editing works after container rebuilds. Run Git commits in the environment where
the tools and hook were installed.
The setup also refreshes `~/.bashrc` from `docker/bashrc`, which loads Bash and
Git tab completion in interactive terminals. Keep shell customizations in
`docker/bashrc` so they survive restarts and rebuilds. After setup repairs an
existing container, open a new terminal or run `source ~/.bashrc` in the current
one to load completion.
The hook formats staged C/C++ files before each commit. If it changes files,
review and stage those changes, then commit again. `make format` also exits with
a nonzero status when it changes files; run it again to confirm formatting passes.

## Observe the processes

While the application runs, use a second Linux terminal:

```bash
ps -ef --forest | grep telemetry-server
cat /proc/<PID>/status
ls -l /proc/<PID>/fd
```

To trace process creation and waiting, start the application under `strace`:

```bash
strace -f -e trace=process ./build/telemetry-server
```

## C++ note: `[[nodiscard]]`

`Buffer::empty()` and `Buffer::pendingBytes()` use
`[[nodiscard]]` to warn when a caller ignores their results:

```cpp
const bool isEmpty = buffer.empty();
```

The attribute does not change runtime behavior. An explicit cast to `void`,
such as `(void)buffer.empty()`, indicates an intentionally discarded result.
 --output-on-failure -V
```

These tests simulate process failure or a full filesystem, **not power loss**.
A successful `fdatasync()` / directory `fsync()` is the operating system's
contract at the relevant boundary; neither test can prove behavior of storage
hardware, caches or filesystems during sudden power loss.

## Tests

Stop any server using port 9000 before running:

```bash
make test
```

Or, after building:

```bash
ctest --test-dir build --output-on-failure
```

Catch2 unit tests cover:

- CLI configuration: defaults, runtime options, invalid ports, malformed numbers
  and overflow, undersized or unaligned segments, sync intervals larger than the
  segment (including the default interval), unknown options and positional
  arguments, missing values for every option, and empty data paths. Tests check
  error status and diagnostics, plus valid port and storage boundaries, both
  storage-option orders, disabled syncing, and both help flags.
- The binary codec: known wire bytes, integer boundaries, exact floating-point
  bits, truncated and oversized input, invalid headers, unaligned input, and
  error descriptions.
- Client buffer compaction and preservation of unread bytes.
- Shared ring frame preservation, visibility across `fork()`, and draining after
  producer closure.
- File storage: exact bytes and size after appending two frames, removal of
  an incomplete trailing frame on open, and rotation before a third frame exceeds
  a two-frame segment limit, checking the active and archived file sizes.
- Server backpressure: pause/resume, exact binary frame preservation, partial
  frames across a pause, stopping before the next receive, shutdown, and error
  propagation, using a shared ring, eventfds, and nonblocking socket pairs.
  Tests also check batched data-ready notifications, incomplete TCP frames,
  valid frames before protocol errors, buffered frames on half-closed clients
  during backpressure, and eventfd error handling.
- Server signals: empty input, repeated shutdown requests, reader termination
  while running or draining, nonterminal reader events, unrelated signals and
  child PIDs, batched notifications, and reader-failure precedence over shutdown.

These unit tests do not bind port 9000. Run all Catch2 tests with:

```bash
ctest --test-dir build -R '^(ConfigParserTest|TelemetryCodecTest|FileStoreTest|SharedRingBufferTest|BufferTest|ServerBackpressureTest|ServerSignalTest)\.' --output-on-failure
```

Run just the CLI configuration tests after building:

```bash
ctest --test-dir build -R '^ConfigParserTest\.' --output-on-failure
```

`Protocol` and its codec tests are already included by the root CMake setup.
Run just the codec tests after building:

```bash
ctest --test-dir build -R '^TelemetryCodecTest\.' --output-on-failure
```

Run just the storage tests after building:

```bash
ctest --test-dir build -R '^FileStoreTest\.' --output-on-failure
```

Run just the signal tests after building:

```bash
ctest --test-dir build -R '^ServerSignalTest\.' --output-on-failure
```

CMake uses an installed Catch2 3 package when available; otherwise it downloads
Catch2 v3.8.1 during configuration, which requires network access. Configure with
`-DBUILD_TESTING=OFF` to build without tests or Catch2.

The test suite includes Catch2 cases, process and threaded smoke tests,
and Python benchmark harness checks. CTest runs the native C++20 multiclient
TCP tests in both Reader modes regardless of Python availability.
Coverage gaps still include merged child-state notifications, unexpected parent
death, and unread-frame preservation during paused disconnects.

The Bash smoke test sends a fragmented binary frame followed by another frame,
checks decoded reader output, then terminates the reader to verify that the parent
reports failure and the terminating signal. The graceful-shutdown test first
stops and continues the reader to verify nonterminal child notifications. It then
sends a valid frame, waits for its output, sends `SIGTERM`, and checks the drain
messages, reader EOF, and successful process exit. It uses a temporary data path
and checks that the file contains exactly 32 bytes after shutdown. Additional runs
verify that killing an idle reader fails without further traffic and that a
storage-open failure reports the reader's exit code. Process-exit waits are bounded
even when the script runs outside CTest. Cleanup removes the temporary file.
The smoke test uses the default data path,
so it creates or appends to `telemetry.bin` in its working directory (`build`
when run through the CTest command above).

The process tests require Linux `/proc`, Bash TCP redirection, `stat -c` support,
and a free port 9000. CTest gives each a 15-second timeout and a shared resource
lock so they do not run concurrently. To check for intermittent process or
logging failures:

```bash
ctest --test-dir build --output-on-failure \
    -R '^telemetry_(process_smoke|graceful_shutdown)$' --repeat until-fail:100
```

## Process lifetime and fault injection (Stage 26)

On Linux, process mode sets `PR_SET_PDEATHSIG` to `SIGKILL` in the
forked Reader and checks `getppid()` immediately afterward to close the
fork-to-prctl race. If the Server parent dies unexpectedly, the Reader
is terminated instead of remaining indefinitely blocked on `eventfd`.
**This is an emergency containment mechanism, not a durability guarantee:**
a killed Reader can lose data not yet synced to the filesystem.

On normal process-mode shutdown, the Server closes the producer, wakes
Reader and waits for its final flush/sync. Waiting for the Reader is
now bounded at 10 seconds; on timeout, the parent sends `SIGKILL`,
tries to reap the child for up to another 2 seconds, then returns failure.
A Reader stuck in uninterruptible kernel I/O may remain unreaped until
that I/O resolves; the Server must not block indefinitely on it.
The 10-second bound is a failure policy, not a guarantee of successful
storage synchronization. A slow or stalled disk could trigger it.
The experimental `--reader-mode thread` still uses `std::jthread::join()`
and does **not** have an equivalent hard timeout; forcefully cancelling
an arbitrary C++ thread would be unsafe.

The C++20 `tests/process_failure.cpp` harness runs five scenarios,
each with a temporary data directory, an ephemeral TCP port, a bounded
wait, and process-group cleanup on failure:

- `reader-killed`: kill Reader with SIGKILL, ensure Server fails;
- `parent-killed`: kill Server with SIGKILL, ensure Reader no longer
  runs (a zombie awaiting reaping by the container's init is acceptable);
- `stopped-reader-timeout`: stop Reader with SIGSTOP, request SIGTERM
  and check bounded failure instead of an infinite `waitpid()`;
- `graceful-process` / `graceful-thread`: transmit 256 frames, shut
  down cleanly, and verify byte-exact persisted records and Reader EOF.

```bash
make process-failure-test
ctest --test-dir build -R '^telemetry_process_failure_' --repeat until-fail:5 \
    --output-on-failure
```

These tests are Linux-specific and depend on `/proc` and normal POSIX
signals. Run them in the development container, not against the deployed
service. Readers exiting unexpectedly and SIGCHLD stop/continue are also
covered by existing smoke and Catch2 signal tests. The tests do not
simulate a power cut, filesystem corruption, uninterruptible kernel
I/O or all possible combined signal-delivery races.

## Multi-client TCP integration tests (Stage 25)

The native C++20 executable `telemetry-multi-client-test`, implemented in
`tests/multi_client_tcp.cpp`, exercises concurrent loopback clients
against the **unmodified** Server/Reader binary in both
`--reader-mode process` and `--reader-mode thread`. It checks:

- Three concurrent fast clients and deliberately slow, fragmented, and idle
  senders, with per-client sequence numbers and sensor IDs.
- A client that disconnects after a truncated final frame; only its complete
  frames must be stored.
- A client with an invalid 32-byte protocol frame, followed by another
  valid connection to prove that one bad client does not stop the server.
- A sustained sending client alongside a short fragmented probe: the probe
  must appear in the data file **while** fast traffic continues, and the fast
  client must continue making progress afterward.
- Graceful shutdown and byte-exact verification of **every persisted frame**.

The global order among connections is intentionally unconstrained.
TCP guarantees ordering *within* a connection only; the verifier checks
that each sensor's sequence is strictly increasing without missing or
duplicate records. Scenarios are bounded by timeouts, use a temporary
storage directory and an ephemeral loopback port, and kill the test's
process group if the server fails.

```bash
make multi-client-test
# or after make build:
ctest --test-dir build -R '^telemetry_multi_client_' --output-on-failure
```

The native `--self-test` validates the data-file verifier without
starting a server. The integration suite is compiled and linked against
the real C++20 Protocol codec, using `std::jthread`, `std::barrier` and
POSIX sockets instead of Python. It requires no Python interpreter.
The integration tests confirm progress under this
particular bounded workload; **they do not mathematically prove starvation
freedom under arbitrary continuous traffic**. Other process-failure and
large-scale overload tests belong to later roadmap stages.

## Docker development

The included Dockerfile provides the Linux compiler and debugging tools. Start
and enter the development container from the host:

```bash
make docker-shell
```

Inside the container, the repository is mounted at `/workspace`:

```bash
make run
```

The image also creates the `telemetry` user and group and prepares
`/var/lib/telemetry-server` with mode `0750`, owned by that account. To run as this
user with persistent storage, use the following instead of `make run` inside the
container's root shell:

```bash
make run-service
```

Compose mounts the `telemetry-data` named volume at `/var/lib/telemetry-server`,
so the active data file and archived segments written by `make run-service`
persist across container recreation. `make run` uses `telemetry.bin` in the
mounted checkout by default. Both commands run in the foreground; stop the
server with Ctrl+C before switching between them.

```bash
docker compose exec dev bash
```

The Compose configuration does not publish port 9000 to the host, so run the
telemetry example inside the container. Run `make test` there after stopping the
server. `make docker-build` builds the image; `make docker-run` builds and runs
the application in a temporary container.

The `.devcontainer` configuration also supports opening the project in the
provided development container.

The image includes the Docker CLI, Compose, and Buildx. Compose mounts the
host's `/var/run/docker.sock` into the development container, so Docker commands
inside it operate on the host's Docker engine and existing containers:

```bash
docker ps
docker compose version
docker buildx version
```

If an existing container reports `docker: command not found`, run
`bash .devcontainer/setup.sh` inside it to install the missing Docker CLI,
Compose, and Buildx. Check access to the host engine with `docker ps`.

After changing the Dockerfile or socket mount, use **Dev Containers: Rebuild
Container** in VS Code. Bind mount source paths passed to Docker are resolved
on the host; `/workspace` is the path inside the development container. Run
the project's `docker compose up` and `make docker-shell` commands from the host
so that the relative repository mounts resolve correctly.

VS Code extensions and server settings are stored in
`.devcontainer/.local/vscode-server/`; Codex configuration, plugins, and skills
are stored in `.devcontainer/.local/codex/`. Compose mounts these host directories
at `/root/.vscode-server` and `/root/.codex`, so their contents survive container
rebuilds. The local directories are excluded from Git and the Docker build
context. Keep them to retain your installed extensions and plugins.

When applying this configuration to an existing container for the first time,
run the following inside that container before rebuilding. Skip this step if
the directories are already mounted:

```bash
mkdir -p .devcontainer/.local/vscode-server .devcontainer/.local/codex
cp -a /root/.vscode-server/. .devcontainer/.local/vscode-server/
tar -C /root/.codex --exclude=./ipc --exclude=./.tmp -cf - . \
    | tar -C .devcontainer/.local/codex -xf -
```

Then use **Dev Containers: Rebuild Container** in VS Code.

## Run as a systemd service

The unit in `packaging/systemd/telemetry-server.service` runs the server as the
`telemetry` user and group, with the executable at
`/usr/local/bin/telemetry-server`. Use these commands on a Linux host running
systemd, from the repository root. Stop any other server using port 9000 first.

Build a release executable without the test dependencies:

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=OFF
cmake --build build-release
```

Create the service account once (skip this step if it already exists):

```bash
sudo useradd --system --user-group --no-create-home \
    --home-dir /var/lib/telemetry-server --shell /usr/sbin/nologin telemetry
```

Install the executable and unit, then enable the service at boot and start it:

```bash
sudo install -m 0755 build-release/telemetry-server /usr/local/bin/telemetry-server
sudo install -m 0644 packaging/systemd/telemetry-server.service \
    /etc/systemd/system/telemetry-server.service
sudo systemctl daemon-reload
sudo systemctl enable --now telemetry-server.service
```

The unit binds to 127.0.0.1 on port 9000, uses 64 MiB segments, and a 1 MiB sync interval. systemd
creates `/var/lib/telemetry-server` with mode `0750`, owned by the service
account. The reader writes `telemetry.bin` and its archived segments there.
The unit applies a `0027` umask and restricts filesystem writes using
`ProtectSystem=strict`; its state directory remains writable. If you change the
data path, also adjust the unit's writable-directory settings and permissions.

Inspect service status and follow the server and reader logs:

```bash
sudo systemctl status telemetry-server.service
sudo journalctl -u telemetry-server.service -f
```

The unit restarts the application after failures with a two-second delay.
To stop it, allowing up to 30 seconds for shutdown:

```bash
sudo systemctl stop telemetry-server.service
```

After editing the installed unit, run `sudo systemctl daemon-reload` followed by
`sudo systemctl restart telemetry-server.service`. To update the executable,
stop the service, repeat the executable installation command, and start it with
`sudo systemctl start telemetry-server.service`.

## Batched Reader storage writes

The Reader now stages up to **64 KiB (2048 telemetry frames)** and passes
complete frames to `FileStore::appendFrames()`. Under sustained load, this
can replace thousands of 32-byte `write()` calls with a few larger writes.
The Reader also flushes smaller, partially filled batches before waiting on
`eventfd`, so a slow or stopped sender does not leave data stranded in memory.

`FileStore` splits incoming batches at the configured segment boundary
and durability threshold. It still rotates only **before** a new frame would
exceed the segment limit and preserves `fdatasync()` after the configured
number of bytes (rounded to complete frames). Existing `appendFrame()` calls
remain supported.

To measure the effect, compare the same workload on the base commit and
this branch using `make benchmark-matrix` (without `strace`). Then run
`make profile-syscalls` with tracing to compare the number of Reader
`write()` calls, not throughput under tracing. Actual batch sizes depend
on how much data is waiting in the shared ring when Reader drains it.

## Experimental Reader thread

The default `--reader-mode process` runs Reader in a child. On Linux,
`--reader-mode thread` runs Reader in a `std::jthread` while Server keeps
its epoll loop in the main thread.

```bash
./build/telemetry-server --reader-mode thread --data-file telemetry-thread.bin
```

Both modes use the same shared ring, IPC batches, backpressure thresholds,
and FileStore. In thread mode, Reader publishes its exit code atomically
and signals an eventfd registered in Server's epoll instance. An early Reader
exit stops Server with failure. On normal shutdown, main closes the producer
side of the ring, wakes Reader to finish writing and syncing, then joins it.
The process owns the ring and eventfds until Reader has joined.

Build a single Release binary with `make benchmark-build` and compare both modes
with the same workload. Use separate CSV paths to keep both results.

```bash
bash bench/run_benchmark.sh 1000000 128 19000 --reader-mode process --repeat 5 \
  --csv build-bench/reader-process.csv
bash bench/run_benchmark.sh 1000000 128 19000 --reader-mode thread --repeat 5 \
  --csv build-bench/reader-thread.csv
```

The benchmark checks the order and contents of persisted frames in both modes.
The thread shares the failure domain of the Server process.

## TCP end-to-end benchmark

The optional benchmark generates 32-byte telemetry frames using the existing
`Protocol::encode()` and sends them through loopback TCP. After storage and
graceful shutdown, it checks **every record**, including magic, version, size,
sensor, metric, sequential timestamp and value. Verification occurs after
the measured interval, so it does not inflate the throughput timing.

The Linux runner uses `inotify` for file-change notifications and `pidfd`
(if available) to detect process exit. It also checks the file size at least
every 100 ms because Docker Desktop host-mounted filesystems may fail to
deliver inotify notifications. When notifications work, no polling delay
is added. Unlike the previous shell loop, there is no mandatory 50 ms sleep
after each notification. Startup occurs before
the timed interval; the end-to-end measurement includes sender startup,
TCP, Server/Reader processing, shutdown and final synchronization.

Build Release binaries and run the default experiment:

```bash
make benchmark
```

Run one custom experiment using the existing arguments (frames, batch, port):

```bash
bash bench/run_benchmark.sh 500000 128 19000
```

To run three repeats for each batch size and export the individual results:

```bash
bash bench/run_benchmark.sh 500000 128 19000 \
  --batches 1,32,128,512 --repeat 3 \
  --csv build-bench/benchmark_results.csv
```

Or use `make benchmark-matrix`. After every batch, the runner prints
median, minimum and maximum throughput across that batch's repeated runs.
The CSV stores one row per completed run; it is overwritten when another
invocation uses the same path. Build output and results under `build-bench/`
are Git-ignored. The run limit is 1,000,000 frames (32 MB), under the
default segment rotation threshold.

The `--quiet` option disables per-record stdout logging, not errors or
lifecycle logs. The script checks persisted frame contents and Reader EOF.
`sender_frames_per_second` measures delivery into TCP, whereas
`end_to_end_frames_per_second` measures the whole pipeline and shutdown.
The tests depend on standard-library Python 3 and Linux inotify; no extra
Python packages are necessary.

Run `make benchmark-test` for Python correctness tests. CTest also includes
them when Python 3 is available. Repeat measurements under comparable
host load; Docker Desktop and `strace` introduce measurement overhead.

## Profiling system calls with strace

The syscall profiler answers **which syscalls the Server and Reader perform
and how often**. It traces the parent and its forked child separately, without
changing the C++ application:

```bash
make profile-syscalls
```

The target builds the same Release binaries as the benchmark and runs a
**10,000-frame** workload (default batch 128 on TCP port 19000). A small workload
keeps detailed per-process traces manageable. Customize it:

```bash
python3 bench/profile_syscalls.py --frames 20000 --batch 128 \
  --port 19000 --output build-bench/syscall-profile
```

The profiler starts Server and Reader normally, **then attaches strace**
to both process PIDs before sending data. This avoids tracing the initial
fork and makes it easier to diagnose whether tracing changes startup
behavior. The flags `-ff -T -s 0 -yy` write separate `trace.<PID>`
files for Server and Reader; `-T` adds elapsed wall time to each
completed syscall. The summary includes per-process call and error counts,
saved to `syscalls.csv`. The profiler also checks the original order
and exact contents of persisted frames.

For reliable file notifications inside Docker Desktop, the profiler writes
temporary telemetry data to a native Linux directory under `/tmp` instead
of the host-mounted `/workspace`. It removes those temporary telemetry bytes
when finished, but **retains** `trace.<PID>`, `server.log`, `strace.log`
and `syscalls.csv` under `build-bench/syscall-profile/`. This means
syscall counts remain useful, but storage latency is not directly comparable
to benchmark runs using a different filesystem.

The script prints each PID, confirms successful attachment to **both**
processes and displays the trace directory. `--timeout 90` allows a
longer storage wait for slow hosts. An unsuccessful run keeps raw trace files
and shows the most recent syscalls, process states and strace messages
directly in the terminal, so failures are easier to debug.

Outputs:

```text
build-bench/syscall-profile/server.log
build-bench/syscall-profile/strace.log
build-bench/syscall-profile/trace.<server PID>
build-bench/syscall-profile/trace.<reader PID>
build-bench/syscall-profile/syscalls.csv
```

Read the results by comparing **call counts**: after the 64 KiB
Reader batching optimization, Reader `write` calls should be far fewer
than the number of stored frames. The exact count depends on occupancy
of the shared ring, rotation and sync boundaries. Server `recvfrom`
calls correspond to socket reads. `read` also includes eventfd/signalfd activity,
and `write` can include lifecycle logs; inspect the trace's file
descriptor paths (`-yy`) when in doubt.

**Do not interpret `elapsed_seconds` as CPU time.**
`-T` measures wall time inside a syscall, so blocking
`epoll_wait()` or `eventfd_read()` may appear
expensive even when the process is sleeping. `strace` perturbs
scheduling and performance, so never compare throughput under strace with
the normal benchmark. Use `perf` later for CPU hotspots.

The Ubuntu devcontainer's Dockerfile includes `strace`, and Compose
adds `SYS_PTRACE` and `seccomp=unconfined`. If
`strace` reports `Operation not permitted`,
rebuild/recreate the development container with the current Compose
configuration. Do not grant tracing privileges to the production service.

Unit-test the profiler's parser with:

```bash
make benchmark-test
```

## IPC batching: default and only production path

Server and Reader always use batched SPSC ring transfers. The Server
validates complete TCP frames and publishes the valid prefix using
`tryPushBatch()`; the Reader retrieves up to 4 KiB at a time through
`tryPopBatch()`, then stages up to 64 KiB for file writes. A batch
returns its actual number of frames, which may be smaller than requested.

Batch methods copy at most two contiguous ranges across the wrap boundary
and publish or release the entire batch through a single atomic
`memory_order_release` store. The opposite process reads the index with
`memory_order_acquire`. This ring is strictly single-producer,
single-consumer (SPSC).

The low-level single-frame `tryPush()` and `tryPop()` API remains
available for unit tests, but production Server and Reader do not select
a scalar mode. There is no CMake option for scalar IPC.

The original five-run comparison measured medians of **14.60 million
frames/s** for batched IPC and **11.11 million frames/s** for scalar IPC.
Two further five-run measurements with the simplified, batched-only
version reached medians of **14.09** and **13.83 million frames/s**.
All 20 runs verified the persisted frame count and ordering. Performance
varies with host load and scheduling; these results are not guarantees.

Run a batched-only repeatable benchmark:

```bash
make benchmark-ipc
```

The output is saved in `build-ipc-results/batched.csv`. Existing
`make benchmark-matrix` remains available for TCP sender batch-size
comparisons. Tests cover partial batches, wraparound, full ring,
single-frame API interoperation and forked SPSC ordering, including
Server rejection of a full ring and notification after partial publication.

## CPU profiling with a separate C++20 controller and Linux perf

**Profiling** means measuring where a running program spends CPU time,
rather than only how long the whole workload takes. Unlike `strace`,
which counts Linux system calls, `perf record` samples executing code
and can identify expensive C++ functions.

`bench/profile_cpu.cpp` executable controls the standard Linux
`perf` tool. It does **not** insert timers or instrumentation into
Server, Reader or FileStore, and it is **not** linked into
`telemetry-server`.

The profiler uses **temporary native Linux copies** of the Server and sender binaries,
which avoids symbol-resolution failures observed on Docker Desktop VirtioFS.
The original build files and production code stay unchanged. The copies are
removed after profiling; `perf buildid-cache` keeps symbols for later review.

The sequence is:

```text
telemetry-profile-cpu (C++20 controller)
    |
    +-- perf record (sample CPU)
          |
          +-- python3 bench/run_benchmark.py (existing workload only)
                |
                +-- telemetry-load (TCP sender)
                +-- telemetry-server (parent)
                      +-- Reader (forked child)
    |
    +-- validate the existing benchmark's CSV results
    +-- perf report --stdio (CPU hotspots by PID and symbol)
```

The Python script above is **only the existing benchmark and data
verification harness**. The new profiler orchestration, process
spawning, timeouts and report validation are C++20. The controller uses
`posix_spawnp()` to start tools, `waitpid()` to monitor them,
a separate process group to terminate timed-out workloads, and C++20
`std::filesystem`, `std::chrono`, and `std::from_chars`.

`perf record` inherits profiling for child processes by default.
That includes Server and Reader. Its report is separated by
**PID (process identifier)**, library and function name. The recording also includes the sender and Python benchmark, but the
**hotspot report filters to `telemetry-serve`** (Linux's 15-character process
name for `telemetry-server`) and aggregates samples across benchmark runs.
The percentages are relative to the filtered Server and Reader CPU samples,
not to wall time. Counter mode (`--mode stat`) still measures the entire
process tree, including Python.

To compile and run a test that requires no `perf` permissions:

```bash
make profile-cpu-test
```

The development image includes `linux-tools-generic` and exposes its actual
`perf` binary in `/usr/local/bin`. Rebuild the devcontainer after updating
the Dockerfile. To repair an existing Ubuntu development container without
rebuilding, run as root:

```bash
apt-get update
apt-get install -y --no-install-recommends linux-tools-generic
perf_bin="$(find /usr/lib/linux-tools -name perf -print | sort -V | tail -n 1)"
test -x "$perf_bin" && ln -s "$perf_bin" /usr/local/bin/perf
perf --version
```

Ubuntu's `/usr/bin/perf` launcher selects tools using the running kernel's
version. Docker Desktop uses a LinuxKit kernel, so that launcher can report
`perf not found for kernel ...` even after installation. The symlink above
bypasses the launcher; the sampling check below verifies whether the
packaged binary works with the host kernel. Alternatively, pass the actual
binary path with `telemetry-profile-cpu --perf /path/to/perf --check`.

Then check whether the kernel permits sampling:

```bash
make profile-cpu-check
```

If it prints `perf sampling check: OK`, capture CPU samples:

```bash
make profile-cpu
```

The default run records 20 verified workloads of 1,000,000 frames each,
with TCP batch size 128. Custom command:

```bash
./build-perf/telemetry-profile-cpu --frames 500000 --batch 128 --repeat 5
./build-perf/telemetry-profile-cpu --mode stat --frames 1000000 --repeat 10
./build-perf/telemetry-profile-cpu --help
```

The separate `build-perf/` CMake build uses Release optimizations and
adds `-g -fno-omit-frame-pointer` so `perf` can resolve function
names and stack frames. This does not change the normal Release build.

Files are written into `build-perf/cpu-profile/`:

- `perf.data`: binary sample recording
- `report.txt`: filtered, relative CPU hotspot report grouped by DSO and C++ symbol (with sample counts)
- `record.log`: output from the benchmark wrapped by `perf`
- `record_runs.csv`: fully validated benchmark runs
- `check.log`: kernel permission-check diagnostics
- `telemetry-server-buildid.log` and `telemetry-load-buildid.log`: symbol cache diagnostics
- `stat.txt`, `stat_runs.csv`: optional CPU counters in `--mode stat`

**Important limitations:** `perf` is an external Linux tool, not
implemented from scratch in C++. Linux `perf_event_open()` may be
blocked by the kernel used by Docker Desktop even for root; this is
not solved by changing the programming language. Install the
kernel-matched `perf` / `linux-tools` package on native Linux if
needed. Do **not** grant extra privileges to a production service
to make development profiling work.

Samples are statistical, not exact per-function timings. The profiler
rejects reports without named telemetry-server functions; if this happens,
inspect `report.txt` and `perf buildid-list -i build-perf/cpu-profile/perf.data`.
For more detailed investigation, inspect the raw file using `perf report`.
A separate CPU profile recorded over the whole tree can include Python, but
the generated `report.txt` filters it out.
Profiling can
change scheduling; use `make benchmark-matrix` rather than `perf` for
throughput comparisons. `--mode both` performs two **separate**
workloads for sampling and counters.

## Formatting and Git hooks

C++ formatting uses clang-format 18 and the repository's `.clang-format`.
The development image includes clang-format and pre-commit. Rebuild an existing
Compose container from the host to install them:

```bash
docker compose up -d --build dev
```

For native Ubuntu development, install `clang-format-18` and `pre-commit` with
`apt-get install`. Inside the development container (or your native Linux checkout):

```bash
make hooks    # Install the Git pre-commit hook once per checkout
make format   # Format all tracked C/C++ files
```

Dev Containers check for `pre-commit`, `clang-format-18`, `nano`, `bash-completion`,
the Docker CLI, Compose, and Buildx
and install any missing tools when created, on every container start, and whenever VS Code
attaches. The setup also reinstalls the Git hook each time, so reopening VS Code
or rebuilding the container keeps it ready. Packages are installed only when
missing. The setup also configures nano as Git's editor, and the image and Bash
configuration set `EDITOR`, `VISUAL`, and `GIT_EDITOR` to `nano`, so commit message
editing works after container rebuilds. Run Git commits in the environment where
the tools and hook were installed.
The setup also refreshes `~/.bashrc` from `docker/bashrc`, which loads Bash and
Git tab completion in interactive terminals. Keep shell customizations in
`docker/bashrc` so they survive restarts and rebuilds. After setup repairs an
existing container, open a new terminal or run `source ~/.bashrc` in the current
one to load completion.
The hook formats staged C/C++ files before each commit. If it changes files,
review and stage those changes, then commit again. `make format` also exits with
a nonzero status when it changes files; run it again to confirm formatting passes.

## Observe the processes

While the application runs, use a second Linux terminal:

```bash
ps -ef --forest | grep telemetry-server
cat /proc/<PID>/status
ls -l /proc/<PID>/fd
```

To trace process creation and waiting, start the application under `strace`:

```bash
strace -f -e trace=process ./build/telemetry-server
```

## C++ note: `[[nodiscard]]`

`Buffer::empty()` and `Buffer::pendingBytes()` use
`[[nodiscard]]` to warn when a caller ignores their results:

```cpp
const bool isEmpty = buffer.empty();
```

The attribute does not change runtime behavior. An explicit cast to `void`,
such as `(void)buffer.empty()`, indicates an intentionally discarded result.
