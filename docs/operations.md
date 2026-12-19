# Running and monitoring telemetry-server

## Install with systemd

The [service unit](../packaging/systemd/telemetry-server.service) runs as
`telemetry:telemetry`, binds to `127.0.0.1:9000` and logs metrics every
10 seconds with per-record output disabled. Review the [security model](security.md)
and stop any other listener on port 9000 before installation.

From the repository root on a Linux host with systemd, build the release
binary and check its hardening with `readelf` from binutils.

```bash
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF
cmake --build build-release
bash tests/check_elf_hardening.sh build-release/telemetry-server
```

Create the service account once if it does not already exist.

```bash
sudo useradd --system --user-group --no-create-home \
    --home-dir /var/lib/telemetry-server --shell /usr/sbin/nologin telemetry
```

Install the binary and unit, enable startup at boot and check the service.

```bash
sudo install -m 0755 build-release/telemetry-server /usr/local/bin/telemetry-server
sudo install -m 0644 packaging/systemd/telemetry-server.service \
    /etc/systemd/system/telemetry-server.service
sudo systemctl daemon-reload
sudo systemctl enable --now telemetry-server.service
sudo systemctl status telemetry-server.service
sudo journalctl -u telemetry-server.service -f
```

systemd creates `/var/lib/telemetry-server` with mode `0750` for
`telemetry.bin` and its archives. The unit sets `UMask=0027` and
`ProtectSystem=strict`. If you change the data path, also update the
writable directories and [file permissions](storage.md#choosing-a-data-file).
To change [arguments](configuration.md) in a drop-in, reset `ExecStart=`
before specifying the complete replacement command.

## Startup and shutdown

The unit waits up to 30 seconds for `READY=1`. The Server sends it after
Reader opens and recovers the file and Server registers the listening socket.
An invalid or unreachable `NOTIFY_SOCKET` fails startup. It accepts absolute
Unix socket paths and Linux abstract addresses starting with `@`. Leave it
unset in a foreground shell.

If startup fails, check `sudo journalctl -u telemetry-server.service -b -n 100`
for a busy port, unsafe data file, missing directory or notification error.
systemd retries failures after two seconds, subject to its start limits.

To upgrade, pause senders and run `sudo systemctl stop telemetry-server.service`.
Check for `[reader] EOF` and a successful exit. The unit allows 30 seconds
for [shutdown](architecture.md#shutdown-and-failure-paths). Keep the previous
binary and unit together for rollback. Install the new pair, reload systemd
and start the unit. Verify status and metrics before resuming senders.
Check format compatibility before reverting to an older binary.

## Monitoring

For a foreground run, enable one-second reports with
`./build/telemetry-server --stats-interval-ms 1000 --quiet`. With reporting
enabled, both components log while idle and on normal return. They sample
independently, so compare settled counters as in the
[64-frame example](architecture.md#what-survives-a-restart). Rates use
elapsed monotonic time. Blocked I/O or logging can delay reports.

| Server `[metrics]` | Meaning |
| --- | --- |
| `accepted_total`, `accepted_per_sec` | Frames published to the ring and their rate |
| `clients_active`, `clients_limit`, `clients_rejected_total` | Current connections, effective limit and cumulative excess connections closed |
| `ring_pending_bytes`, `ring_fill_percent` | Current queue occupancy |
| `backpressure_pauses`, `backpressure_resumes` | Times Server paused and resumed accepting and reading clients |
| `protocol_errors` | Malformed frames. Incomplete tails at EOF are logged separately. |

| Reader `[reader-metrics]` | Meaning |
| --- | --- |
| `consumed_total` | Frames copied out of the ring, including any still buffered |
| `written_bytes_total`, `written_bytes_per_sec` | New bytes written, including partial writes, and their rate |
| `synced_bytes_total`, `unsynced_bytes` | New bytes covered by successful `fdatasync()` calls and the remaining written bytes |
| `sync_successes` | Successful file syncs, excluding directory syncs |
| `storage_errors`, `status` | Failed storage operations and Reader state (`running`, `success` or `failure`) |

Reader also reports `write_latency_samples`, `write_p50_us`, `write_p95_us`,
`write_p99_us` and matching `sync_*` fields. Each successful positive
`write()` or successful `fdatasync()` contributes one sample. The cumulative
[histograms](../Storage/include/LatencyHistogram.hpp) report bucket upper
bounds in microseconds (3 µs rounds up to 4 µs). With no samples, percentiles
are zero. These timings exclude failed calls, directory syncs and queueing.

### Diagnosing a stalled Reader

After each running report, Reader advances a heartbeat. Server reports
`reader_heartbeat_seq` and the time since it observed a change in
`reader_heartbeat_age_ms`. The `reader_stall_threshold_ms` is the larger of
3,000 ms and three report intervals.

`reader_health` starts at `starting`, becomes `responsive` on a heartbeat
and changes to `suspected_stall` after the threshold without progress.
A new heartbeat clears the warning. Check disk space, storage errors, log
output and Reader scheduling. The heartbeat tracks reporting activity.
It provides no delivery guarantee and triggers no automatic restart.
