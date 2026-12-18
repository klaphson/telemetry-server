# Telemetry server architecture

**What survives a restart if the Server has accepted 64 frames?** The answer
depends on where the Reader got to. The Server counts a frame as accepted
when it publishes it to shared memory. Only the Reader writes files. TLRY v1
gives the sender no application-level acknowledgement.

## Follow one frame

```mermaid
flowchart TD
    C["TCP clients"] -->|"IPv4 byte streams"| S["Server · one epoll loop"]
    S -->|"Valid frames"| Q["Shared ring · 4 MiB"]
    Q -->|"Up to 128 frames per pop"| R["Reader · one consumer"]
    R -->|"Up to 2048 frames per append"| F["FileStore"]
    F --> A["Active file"]
    A -->|"Rename on rotation"| B["Archived segments"]
    S -.->|"dataReadyFd"| R
    R -.->|"spaceReadyFd"| S
```

Solid arrows trace data. Dashed arrows wake the other side. The same 32 bytes
travel through TCP, the ring and the file. The file has no outer header,
separators or connection identifiers.

The first record in the [monitoring test](../tests/monitoring_metrics.cpp)
has sensor 44, metric 7, timestamp 1 ns and value 44.0. All multibyte fields
use big-endian order.

| Byte range | TLRY v1 field | Bytes in this record |
| --- | --- | --- |
| 0–3 | Magic | `54 4c 52 59` |
| 4–5 | Version | `00 01` |
| 6–7 | Frame length including header | `00 20` |
| 8–11 | Sensor ID | `00 00 00 2c` |
| 12–15 | Metric ID | `00 00 00 07` |
| 16–23 | Timestamp in nanoseconds | `00 00 00 00 00 00 00 01` |
| 24–31 | IEEE 754 binary64 value | `40 46 00 00 00 00 00 00` |

1. [Server::readClient](../Server/src/Server.cpp) appends each `recv()` result
   to that socket's [Buffer](../Server/include/Buffer.hpp). If a read returns
   13 bytes and the next returns 51, the first publishes nothing and the
   second can publish two complete frames. Other clients have independent
   buffers.
2. [telemetry::protocol::decode](../Protocol/src/TelemetryCodec.cpp) checks the actual
   length, magic, version and declared length, in that order. The first
   malformed frame ends processing for that connection. Given valid A,
   malformed B and valid C together, Server publishes A, closes the client
   and discards B and C. An incomplete tail at EOF is logged separately.
3. Server publishes the valid prefix in one ring operation. It preserves
   order within a connection. Across clients, the event loop determines
   publication order. There is no timestamp sort or deduplication.
4. [Reader::run](../Reader/src/Reader.cpp) copies a batch out of the ring,
   decodes each frame again and stages the original bytes for storage.
   A corrupt IPC frame is a service failure. Reader first attempts to flush
   the valid prefix it has staged.

See the [codec API](../README.md#binary-telemetry-codec) for error codes and
the [security model](security.md) for trust boundaries. A valid header
establishes framing only. Any client can supply the sensor ID.

## Ownership and startup

[main](../src/main.cpp) validates CLI settings through
[Config](../Config/src/ConfigParser.cpp), blocks `SIGINT` and `SIGTERM`
(also `SIGCHLD` in process mode), creates
the mapping and two eventfds, then starts one Reader. The Server owns the
listener, epoll instance and client sockets. The Reader owns FileStore and
its directory and file descriptors. Both borrow the ring and eventfds.

| | Default `process` | Experimental `thread` |
| --- | --- | --- |
| Reader execution | Child after `fork()` in the same binary | `std::jthread` in the Server process |
| Shared state | Inherited mapping and descriptors, separate private buffers | One address space, same queue protocol |
| Early exit detection | `SIGCHLD` via `signalfd`, `waitid(WNOWAIT)` checks for coalesced exits | Atomic result and completion eventfd, with a 250 ms polling fallback |
| Final collection | Parent calls `waitpid()` | Main thread calls `join()` |

```mermaid
sequenceDiagram
    participant S as Server
    participant R as Reader
    participant F as FileStore
    participant D as systemd
    par Network setup
        S->>S: Bind address and prepare epoll
    and Storage setup
        R->>F: Open and validate active file
        opt Incomplete tail
            F->>F: Truncate and sync
        end
        F-->>R: Open succeeded
        R-->>S: First spaceReadyFd notification
    end
    S->>S: Listen and register listener
    opt NOTIFY_SOCKET configured
        S->>D: READY=1
    end
```

Binding and file recovery may finish in either order. The eventfd retains
the wakeup even if Reader signals before Server registers it. Before
`listen()` no client can have filled the ring, so the first space notification
uniquely identifies successful Reader startup. Server checks the rest of the
current epoll batch for shutdown or failure before starting the listener.

The [service unit](../packaging/systemd/telemetry-server.service) allows
30 seconds for startup. A failed notification fails startup. Foreground
runs without `NOTIFY_SOCKET` still wait for Reader. Once running, optional
[heartbeat metrics](../README.md#monitoring-stage-28--initial-diagnostics)
report suspected stalls. They never trigger a restart themselves.

## Shared memory and flow control

[SharedRingBuffer](../Ipc/src/SharedRingBuffer.cpp) has one producer
(Server) and one consumer (Reader). Even with hundreds of clients only the
Server's event loop publishes frames. Adding another producer or consumer
would require a different synchronization protocol.

The anonymous `MAP_SHARED` mapping contains **131,072 slots × 32 bytes**
plus metadata. The two sides use lock-free atomics on the supported Linux
platform. The indices count frames. Only the slot address wraps modulo
capacity. A batch that crosses the end of the array takes two copies.

| Owner | Operation | What the other side can do next |
| --- | --- | --- |
| Server | Acquire `tail`, copy into free slots, release-store `head` | Reader can acquire `head` and copy complete frames. |
| Reader | Acquire `head`, copy into a private 4 KiB buffer, release-store `tail` | Server can acquire `tail` and reuse those slots while Reader processes the copy. |

An empty ring can coexist with pending writes. Reader may still be decoding
its private copy or filling its 64 KiB storage batch.

[Eventfds](../Ipc/src/EventFd.cpp) count wakeups. A read can consume several
notifications at once. The receiver always consults the ring for the actual
amount of work.

- **Data available.** Server signals `dataReadyFd` once per `recv()` that
  published frames. Main also signals it after closing the producer.
- **Space available.** After the startup signal, Reader signals
  `spaceReadyFd` when it has consumed data, observed the ring empty and
  flushed the partial storage batch to FileStore.

```mermaid
flowchart TD
    A["Accept and read"] -->|"At least 3 MiB queued"| P["Pause all clients"]
    P -->|"Space notification and at most 1 MiB queued"| A
    A -->|"SIGINT or SIGTERM"| D["Close sockets and drain ring"]
    P -->|"SIGINT or SIGTERM"| D
    D -->|"Ring empty"| F["Close producer and wake Reader"]
    F -->|"Final sync and Reader exit"| E["Collect result"]
```

The gap between thresholds prevents rapid switching. During a pause Server
disables listener reads and removes client descriptors from epoll, keeping
their sockets open. This preserves unread data if a peer half-closes.
Resumption can occur well below 1 MiB because Reader announces space after
draining. If a batch unexpectedly exceeds available capacity, Server wakes
Reader for any published prefix and fails the service.

## What survives a restart?

Reproduce the 64-frame example from the repository root with a test build.
The environment variable makes the harness print captured child logs.

```bash
cmake -S . -B build -G Ninja -DBUILD_TESTING=ON -DCMAKE_BUILD_TYPE=Debug
cmake --build build --target telemetry-server telemetry-monitoring-test
TELEMETRY_SANITIZER_CAPTURE=1 ctest --test-dir build -V --no-tests=error \
    -R '^telemetry_monitoring_(process|thread)$'
```

Watch the two reports for the same fresh file. The default 1 MiB sync
threshold exceeds the 2,048 bytes sent by this test.

| Observation | `accepted_total` | `consumed_total` | `written_bytes_total` | `synced_bytes_total` |
| --- | ---: | ---: | ---: | ---: |
| Idle after the burst | 64 | 64 | 2048 | 0 |
| After clean shutdown | 64 | 64 | 2048 | 2048 |

Server and Reader sample independently. Compare settled values as above.
The test also compares every output byte with the encoded input.

- **Accepted** means published to the ring. Process death can lose queued data.
- **Consumed** means copied out of the ring. Reader can log a record while
  it is still in the staging buffer.
- **Written** counts bytes returned by successful `write()` calls. Even a
  partial write counts. These bytes may survive a process crash without a sync.
- **Synced** counts new bytes covered by successful `fdatasync()` calls.
  This relies on the filesystem and storage device honoring that request.

[FileStore](../Storage/src/FileStore.cpp) splits batches at whole-frame
boundaries for syncing and rotation. A full 64 MiB segment rotates before
the next append. FileStore syncs and closes the old file, renames it, syncs
the directory, creates the next active file and syncs the directory again.
Setting `--sync-bytes 0` disables the byte threshold. Rotation and clean EOF
still sync. See [storage settings](../README.md#configuration-and-rotation).

On restart, recovery checks the active inode and trims only the incomplete
tail. A 2,065-byte file becomes 2,048 bytes after truncation and sync.
Recovery cannot detect corruption inside a complete frame, replay lost IPC
data or identify duplicates from a retry. Archives stay untouched.

## Shutdown and failure paths

On `SIGINT` or `SIGTERM`, Server stops accepting and closes clients.
Only frames already published enter the drain. Unread TCP bytes and partial
client buffers can be lost. Once Server returns, main closes the producer
and wakes Reader. Reader checks for both producer closure and an empty ring,
syncs the file and reports EOF on success. Main also checks Reader's result.

If a single signal batch contains a shutdown request and Reader termination,
Server reports failure. Stop and continue notifications alone leave the
service running.

**The 10-second process timeout begins after Server returns.** Consider two
cases with a Reader suspended by `SIGSTOP` when Server receives `SIGTERM`.

- **Empty ring.** Server can return immediately. After the wait expires,
  main sends `SIGKILL` and spends up to another two seconds trying to reap
  the child. The [stopped-reader-timeout test](../tests/process_failure.cpp)
  covers this case.
- **One queued frame.** Server stays in the drain phase. The child wait
  has yet to begin, even after 10 seconds. Resuming Reader with `SIGCONT`
  lets it consume the frame and complete the normal shutdown sequence.

Thread mode has no timed join. The systemd unit applies its own 30-second
stop timeout. Forced termination can lose queued or staged data.

| Event | Observable outcome | CTest example |
| --- | --- | --- |
| Storage open fails or port is busy | Startup fails without a ready notification. | `telemetry_readiness_process` |
| Invalid TCP header | Only the offending connection closes. Valid prefix survives. | `telemetry_protocol_ingress_thread` |
| Write stops after 16 bytes | Reader reports a storage error and the service fails. | `telemetry_monitoring_write_failure_process` |
| Reader stops and resumes | Heartbeat can report a stall and recover. | `telemetry_monitoring_watchdog` |
| Reader stops and dies before Server handles SIGCHLD | Server detects the exit even if signals coalesce. | `telemetry_process_failure_coalesced-reader-exit` |
| Server dies in process mode | Linux delivers the configured parent-death signal to Reader. | `telemetry_process_failure_parent-killed` |
| Crash during a burst | Restart keeps the aligned file prefix. Missing frames need sender-side handling. | `telemetry_crash_restart_process` |

Run the [failure tests](../README.md#process-lifetime-and-fault-injection-stage-26)
and [crash tests](../README.md#crash-and-restart-under-load-stage-295) in an
isolated test environment. They kill test processes and check surviving bytes.
Power loss and physical storage faults are outside their scope.
