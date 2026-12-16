# Security model

## Scope and trust boundaries

Telemetry Server is a Linux C++20 service, not an Internet-facing authenticated collector.
The supported baseline is a trusted host, an unprivileged service account, a trusted
storage directory and local clients or a deliberately restricted trusted network.
Treat all incoming TCP bytes and connection lifetimes as untrusted even on loopback.
An administrator controls CLI options, the service unit and filesystem permissions.
Host root, the kernel, the toolchain and the filesystem implementation are trusted.
A hostile process with the service UID, arbitrary host compromise, and malicious
administrators are outside the isolation guarantees. The development container,
including its debugging privileges and Docker socket, is not a production sandbox.

```text
Untrusted TCP clients
         |
         | IPv4 TCP / 32-byte TLRY frames (no client authentication)
         v
  Server: epoll, per-client buffers, codec validation
         |
         | bounded mmap SPSC ring + eventfd notifications
         v
  Reader: separate process (default) or thread (experimental)
         |
         | append / rotation / fdatasync / directory fsync
         v
  Trusted storage directory and files

  Operator -> CLI / systemd configuration
  Server and Reader -> diagnostic logs
```

The two Reader modes have the same trust assumptions. A child process shares
the service identity and IPC; a thread shares the entire address space.
Neither is a privilege separation boundary. The primary assets are
telemetry integrity, availability, confidentiality, storage and host resources,
and accurate diagnostics about accepted versus durable data.

## Threat register

Priority is qualitative and deployment-dependent, not a measured likelihood
or CVSS score. High means a residual risk that can invalidate safe operation
in the relevant deployment; medium means a narrower or conditional risk.
Existing tests cover specified behaviors, not absence of all vulnerabilities.

| ID / STRIDE category | Threat | Existing controls and evidence | Residual risk / disposition |
| --- | --- | --- | --- |
| S1 — Spoofing | Unauthorized sender, forged sensor ID | Default 127.0.0.1, explicit numeric bind; bind-address process/thread tests | High for untrusted clients: no authentication or authorization, local clients can forge IDs. Do not expose directly to untrusted networks. Require authenticated transport and identity binding before such deployment. |
| T1 — Tampering | Invalid or fragmented binary input | Fixed 32-byte frame, header checks, bounded pending data; codec fuzz and protocol-ingress tests in both modes | Medium: validation checks framing, not semantic plausibility, timestamps or replay; arbitrary IEEE payloads are accepted by design. |
| T2 — Tampering | Unsafe storage inode and partial-tail recovery | O_NOFOLLOW, nonblocking open, fstat regular/owner/link/write checks before truncation; path-safety and recovery tests | High if storage directory is untrusted: parent symlinks, concurrent replacement, same-UID writers and archive collisions are not comprehensively prevented. Require private trusted directory and a single writer. |
| R1 — Repudiation | Claimed delivery or persistence not supported by evidence | Accepted/consumed/written/synced metrics, exact-record and crash/restart tests | Medium: no authenticated provenance, delivery ACK, deduplication, tamper-evident audit or exactly-once guarantee. A complete frame on disk is not necessarily durable. |
| I1 — Information disclosure | Telemetry intercepted or read from storage/logs | Loopback default, 0640 new segments, 0750 systemd state directory, dedicated UID | High on untrusted transport: plaintext TCP and logs; existing read permissions are not tightened automatically. Restrict log access and use quiet mode where appropriate. Encryption and authenticated transport are required before untrusted network use. |
| D1 — Denial of service | Excessive connections and descriptor exhaustion | Configured client limit, RLIMIT_NOFILE headroom, 64 accept attempts per dispatch; client-limit and fd-limit tests | High: idle clients can fill slots; inherited FDs may exhaust reserve; no connection rate limit or idle deadline. Use network controls; prioritize bounded session lifetimes. |
| D2 — Denial of service | Sustained valid traffic or stalled Reader | 64 KiB pending input limit per client, 4 MiB ring, backpressure, watchdog and opt-in long tests | High: unbounded recv dispatch under continuous input, possible starvation, stalled I/O or log sink; watchdog is diagnostic, not automatic recovery. No hard end-to-end memory or latency bound. |
| D3 — Denial of service | Exhausted disk or interrupted writes | Segment rotation, fdatasync, partial-tail recovery; real ENOSPC, write-failure and crash/restart tests | High: segment size is not a total quota; no retention policy. Monitor filesystem space and use deployment-level quotas; retention must preserve durability requirements. SIGKILL tests are not power-loss tests. |
| E1 — Elevation of privilege | Memory corruption or excessive process authority | Release PIE/RELRO/stack protector/FORTIFY, restricted systemd unit, sanitizer/fuzz/static analysis | Medium on trusted host: mitigations are incomplete; sandbox runtime not verified by syntax check; same UID and shared IPC do not isolate privileges. |

## Verification and release policy

- Normal CI must execute both Reader modes for malformed ingress, bind policy,
  client admission and low descriptor limits. Required JUnit cases must not be skipped.
- Storage recovery includes real ENOSPC, unsafe inode rejection, restart/rotation
  and write-failure tests. The ENOSPC test uses a bounded dedicated filesystem in CI.
- Debug, Release, ASan/UBSan, thread-mode TSan, codec fuzz and clang-tidy remain
  separate signals. Stress/soak is opt-in or scheduled, not a proof of fairness.
- Release ELF properties are checked with readelf. The systemd unit is syntax
  checked in CI; a real service startup, stop and restart in both modes is still
  necessary before deployment on the target host.
- No production claim of public-network readiness while S1/I1 remain open.
  A trusted local deployment still needs quotas/monitoring and a private state
  directory. Do not infer safety from a green CI badge alone.

## Static analysis rollout

Stage 31 adds six checks for POSIX status handling, ignored results, narrowing,
sizeof, suspicious memset and memory manipulation. The report-only trial
(commit 0087873) found one project diagnostic: ignored inet_ntop return
in Server.cpp. The result is now checked, with an explicit unknown-address
fallback that preserves client admission. Existing bind tests also verify
normal IPv4 peer logging. All six checks are promoted to errors; the
original correctness checks remain errors. This is not a comprehensive
audit of unchecked returns, casts or memory safety.
The configured unused-return list is selective, not a general audit of all syscalls.
In particular, cleanup close errors require an explicit policy: on Linux do not
blindly retry close after failure. Explicit casts, return-value checks and
non-trivial object representations still require human review.

Future tasks and their status are maintained in GitHub Issue #1; this document
describes the security assumptions and residual risks rather than a second roadmap.
