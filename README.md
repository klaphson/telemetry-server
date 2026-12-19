# telemetry-server

An educational TCP server for Linux. It validates 32-byte TLRY telemetry
frames and queues them in shared memory. By default, a separate Reader
process appends the original bytes to rotating files.

## Quick start

Use GCC or Clang, CMake 3.24+, Ninja and Make. The default build fetches
Catch2 3 with Git if missing. Run these commands from the repository root.

```bash
make build
./build/telemetry-server
```

Wait for `[server] listening on 127.0.0.1:9000`. In a second terminal on the
same host or in the same container, send one frame with Python 3.

```bash
python3 - <<'PY'
import socket
import struct

frame = struct.pack("!4sHHIIQd", b"TLRY", 1, 32, 44, 7, 1, 44.0)
with socket.create_connection(("127.0.0.1", 9000)) as client:
    client.sendall(frame)
PY
```

Look for `[reader] telemetry: sensor=44 metric=7 timestamp_ns=1 value=44`.
Press Ctrl+C in the server terminal to drain the queue and sync `telemetry.bin`
in the working directory. Run `make test` once port 9000 is free.

TLRY has no delivery acknowledgement. A crash can lose queued or unsynced
frames. **Keep the listener on loopback or a trusted network.** Traffic is
unencrypted and clients are unauthenticated.

Run `./build/telemetry-server --version` to identify a build. See the
[changelog](CHANGELOG.md) for the current candidate and upgrade notes.

## Documentation

| Guide | What it covers |
| --- | --- |
| [Configuration](docs/configuration.md) | Command-line options, defaults and client limits |
| [Protocol](docs/protocol.md) | TLRY wire format, codec and malformed input |
| [Architecture](docs/architecture.md) | How Server and Reader use IPC for flow control and shutdown |
| [Storage](docs/storage.md) | File permissions, rotation, sync and recovery |
| [Operations](docs/operations.md) | systemd installation, metrics and troubleshooting |
| [Security](docs/security.md) | Trust boundaries, controls and remaining risks |
| [Development](docs/development.md) | Docker, tests, sanitizers, fuzzing and CI |
| [Releases](docs/releases.md) | CLI and TLRY compatibility, reproducible builds and release checklist |
| [Performance](docs/performance.md) | Lessons from batching, Reader modes and storage syncs |
| [Running benchmarks](docs/benchmarks.md) | Throughput, syscall tracing and CPU profiling |
