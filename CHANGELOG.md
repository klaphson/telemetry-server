# Changelog

## 1.0.0 (2026-12-20)

The first stable release of telemetry-server for Linux keeps the CLI,
defaults and TLRY v1 data format tested in 1.0.0-rc.1. Run
`telemetry-server --version` to confirm `telemetry-server 1.0.0`.

### Interfaces

- `--help` lists command-line options, defaults and limits.
- TCP, active files and rotated archives use the same 32-byte TLRY v1
  frames in both Reader modes. Existing complete records need no conversion.

### Server and storage

- IPv4 TCP ingestion with per-client framing, a bounded shared queue and
  backpressure. The default listener is `127.0.0.1:9000`.
- A separate Reader process by default, with an experimental thread mode.
  The Reader rotates files, syncs after a configurable number of bytes
  and trims incomplete records from the end of the active file on restart.
- Optional metrics, Reader heartbeat reports and a systemd unit with
  readiness notification.
- In process mode, the Reader has 10 seconds to drain queued frames, sync
  and exit once the parent starts waiting. Thread mode has no timed join.

### Upgrade notes

Keep the listener on a trusted network. TLRY v1 provides no authentication,
encryption or delivery acknowledgements. Forced termination can lose pending
data. Check [storage requirements](docs/storage.md#choosing-a-data-file)
and [upgrade steps](docs/operations.md#startup-and-shutdown) before deployment.
