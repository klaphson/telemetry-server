# Telemetry server architecture

The Server counts a frame as accepted when it publishes it to shared
memory. Only the Reader writes files. The [64-frame example](#what-survives-a-restart)
shows how much data can still be waiting for a sync after the queue empties.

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

Solid arrows trace the original [32-byte frame](protocol.md) from TCP to
disk. Dashed arrows indicate wakeups.

1. [Server::readClient](../Server/src/Server.cpp) appends each `recv()` result
   to that socket's [Buffer](../Server/include/Buffer.hpp). If a read returns
   13 bytes and the next returns 51, the first publishes nothing and the
   second can publish two complete frames. Server disconnects a client if
   its pending input exceeds 64 KiB.
2. Server checks complete frames with the [codec](protocol.md#codec-api)
   and publishes the valid prefix in one ring operation. Given valid A,
   malformed B and valid C together, Server publishes A, closes that
   connection and discards B and C.
3. [Reader::run](../Reader/src/Reader.cpp) copies a batch out of the ring,
   decodes each frame again and buffers the original bytes for
   [FileStore](storage.md). If an IPC frame is corrupt, Reader attempts
   to write the valid prefix before reporting failure.

## Ownership and startup

[main](../src/main.cpp) validates [CLI settings](configuration.md) and blocks
`SIGINT` and `SIGTERM` (also `SIGCHLD` in process mode). It creates the shared
mapping and two eventfds, then starts one Reader. The Server owns the
listener, epoll instance and client sockets. The Reader owns FileStore and
its directory and file descriptors. Both borrow the ring and eventfds.

| Reader mode | Default `process` | Experimental `thread` |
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

Foreground runs also wait for Reader. The [systemd unit](operations.md)
requires the ready notification within 30 seconds. Once running, optional
[heartbeat metrics](operations.md#monitoring) report suspected stalls.

## Shared memory and flow control

[SharedRingBuffer](../Ipc/src/SharedRingBuffer.cpp) has one producer
(Server) and one consumer (Reader). Even with hundreds of clients only the
Server's event loop publishes frames. Adding another producer or consumer
would require a different synchronization protocol.

The anonymous `MAP_SHARED` mapping contains **131,072 slots × 32 bytes**
plus metadata. The two sides use lock-free atomics on the supported Linux
platform. The indices count frames. Only the slot address wraps modulo
capacity. A batch that crosses the end of the array takes two copies.
The [batch API](../Ipc/include/SharedRingBuffer.hpp) takes nonempty spans
of whole frames. `tryPushBatch()` and `tryPopBatch()` return the number of
frames transferred, which can be smaller than requested or zero.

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
    A -->|"SIGINT or SIGTERM"| D["Close listener and clients"]
    P -->|"SIGINT or SIGTERM"| D
    D --> F["Close producer and wake Reader"]
    F --> R["Reader drains ring and syncs file"]
    R -->|"Reader exits"| E["Collect result"]
```

The gap between thresholds prevents rapid switching. During a pause, Server
disables listener reads and removes client descriptors from epoll, keeping
their sockets open. This preserves unread data if a peer half-closes.
Resumption can occur well below 1 MiB because Reader announces space after
draining. If a batch unexpectedly exceeds available capacity, Server wakes
Reader for any published prefix and fails the service.

## What survives a restart?

Run the [monitoring test](../tests/monitoring_metrics.cpp) from the repository
root. The environment variable makes the harness print captured child logs.

```bash
make build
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

If a crash leaves another 17 bytes in the file, [recovery](storage.md#restart-and-failures)
trims the 2,065-byte file back to 2,048 bytes and syncs it. TLRY provides
no application acknowledgement to tell a sender which frames survived.

## Shutdown and failure paths

On `SIGINT` or `SIGTERM`, Server closes the listener and clients, then returns
even if frames remain in the ring. Unread TCP bytes and partial client buffers
can be lost. Main closes the producer and wakes Reader. Reader drains published
frames, flushes the last batch and checks for both producer closure and an
empty ring before the final sync. It reports EOF on success. Main checks
Reader's result. The last Server metric can still show queued bytes while
Reader finishes.

If a single signal batch contains a shutdown request and Reader termination,
Server reports failure. Stop and continue notifications alone leave the
service running. In process mode the child requests `SIGKILL` on parent
death with `PR_SET_PDEATHSIG`, then checks that its parent is still alive.

**Process mode gives Reader 10 seconds to finish** once main starts waiting
for the child. Draining the queue, flushing, syncing and exiting share this
deadline. If Reader resumes in time, shutdown can still succeed. On timeout,
main logs `ring_pending_bytes`, sends `SIGKILL`, spends up to two more
seconds trying to reap the child and returns failure. Forced termination can
lose data. The queue count excludes bytes already in Reader's buffers or
awaiting sync.

Thread mode has no timed join. The systemd unit applies its own 30-second
stop timeout.

| Event | Observable outcome | CTest example |
| --- | --- | --- |
| Storage open fails or port is busy | Startup fails without a ready notification. | `telemetry_readiness_process` |
| Invalid TCP header | Only the offending connection closes. Valid prefix survives. | `telemetry_protocol_ingress_thread` |
| Write stops after 16 bytes | Reader reports a storage error and the service fails. | `telemetry_monitoring_write_failure_process` |
| Reader stops and resumes | Heartbeat can report a stall and recover. | `telemetry_monitoring_watchdog` |
| Reader stays suspended during shutdown | Server fails after the timeout with an empty or nonempty queue. | `telemetry_process_failure_stopped-reader-timeout`, `telemetry_process_failure_queued-reader-timeout` |
| Reader resumes during shutdown | The queued frame reaches the file intact and Reader reports EOF. | `telemetry_process_failure_queued-reader-resume` |
| Reader stops and dies before Server handles SIGCHLD | Server detects the exit even if signals coalesce. | `telemetry_process_failure_coalesced-reader-exit` |
| Server dies in process mode | Linux delivers the configured parent-death signal to Reader. | `telemetry_process_failure_parent-killed` |
| Crash during a burst | Restart keeps the aligned file prefix. Missing frames need sender-side handling. | `telemetry_crash_restart_process` |

Run the [failure and recovery tests](development.md#failure-and-recovery-tests)
in an isolated test environment. They kill test processes and check surviving
bytes. Power loss and physical storage faults are outside their scope.
