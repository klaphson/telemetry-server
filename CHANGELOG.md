# Changelog

## 1.0.0-rc.1 (unreleased)

First release candidate for the Linux telemetry server. The server version
and the TLRY protocol version advance independently.

### Interfaces

- Added `--version` and expanded `--help` with defaults and limits. Existing
  server options and defaults are unchanged.
- Retained TLRY v1 on TCP and in storage. Existing 32-byte records need no
  conversion. Both Reader modes use the same file format.

### Included in the first release candidate

- IPv4 TCP ingestion with per-client framing, a bounded shared queue and
  backpressure. The default listener is `127.0.0.1:9000`.
- A separate Reader process by default, with an experimental thread mode.
  File rotation, byte-based sync and recovery of incomplete file tails.
- Optional metrics, Reader heartbeat reports and a systemd unit with
  readiness notification.
- A common 10-second process shutdown wait for draining, syncing and
  exiting, including when a suspended Reader has queued data.

### Upgrade notes

Keep the listener on a trusted network. TLRY v1 provides no authentication,
encryption or delivery acknowledgements. Forced termination can lose pending
data. Check [storage requirements](docs/storage.md#choosing-a-data-file)
and [upgrade steps](docs/operations.md#startup-and-shutdown) before deployment.
