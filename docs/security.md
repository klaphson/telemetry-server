# Security model

## Scope and trust boundaries

Run telemetry-server on a trusted Linux host under an unprivileged account.
Keep the listener on loopback or restrict it to a trusted network. **TLRY
has no authentication or encryption.** Even a local client can forge a
sensor ID. Treat TCP bytes and connection lifetimes as untrusted.

The administrator controls the [command line](configuration.md), service
unit and private [storage directory](storage.md#choosing-a-data-file).
The model trusts host root, the kernel, toolchain and filesystem. It assumes
no hostile process shares the service UID. Both [Reader modes](architecture.md#ownership-and-startup)
share that UID and the ring. Thread mode also shares the address space.
Neither mode isolates privileges.

The [development container](development.md#docker-development) has tracing
privileges and the host Docker socket. Keep it separate from deployment.

## Threat register

The STRIDE priorities below depend on deployment. High indicates a risk that
can prevent safe operation. Medium indicates a narrower or conditional risk.

| ID and threat | Existing controls | Remaining risk and response |
| --- | --- | --- |
| S1 · Spoofing | Loopback default, explicit numeric bind | **High** on untrusted networks. Require authenticated transport and bind sender identity to sensor IDs before allowing such traffic. |
| T1 · Input tampering | Fixed frame size, header checks, bounded pending data | **Medium**. Clients control timestamps and all value bits. Replay and implausible readings pass framing checks. |
| T2 · File tampering | Nonblocking open, `O_NOFOLLOW` and descriptor checks before truncation | **High** in shared directories. Parent symlinks, path replacement, same-UID writers and archive collisions remain possible. Use one writer and a private directory. |
| R1 · Repudiation | Separate accepted, consumed, written and synced counters | **Medium**. No authenticated provenance, delivery acknowledgement, deduplication or tamper-evident audit. |
| I1 · Information disclosure | Loopback, dedicated service account, mode `0640` for new files and `0750` for the state directory | **High** on untrusted transport. Encrypt and authenticate traffic before crossing that boundary. Restrict access to logs and older files. Use `--quiet` to omit readings. |
| D1 · Connection exhaustion | [Client limit](configuration.md#client-admission), descriptor reserve and bounded accept attempts | **High**. Idle clients can fill slots indefinitely and inherited descriptors can exhaust the reserve. Limit access at the network boundary. |
| D2 · Sustained traffic or stalled Reader | Bounded ring, backpressure and [heartbeat reports](operations.md#diagnosing-a-stalled-reader) | **High**. Continuous reads can starve other clients. Storage or logs can block progress. The heartbeat only reports suspected stalls. |
| D3 · Disk exhaustion | Rotation, file sync and partial-tail recovery | **High**. Archives grow without a quota. Monitor free space and manage retention according to durability requirements. |
| E1 · Elevation of privilege | Optimized build hardening and restricted [systemd unit](../packaging/systemd/telemetry-server.service) | **Medium** on a trusted host. Memory errors remain possible. Verify service restrictions on the deployment host. |

## Verification and release policy

- [CI](../.github/workflows/ci.yml) must exercise both Reader modes for
  malformed input, bind policy, client admission and low descriptor limits.
  Required cases must run without skips. [Storage tests](development.md#failure-and-recovery-tests)
  cover unsafe files, rotation, interrupted writes, restart and genuine
  `ENOSPC` on a dedicated filesystem. Process kills cannot simulate power loss.
- Review sanitizer, fuzz and static analysis results separately. The
  [clang-tidy configuration](../.clang-tidy) checks a specific list of
  POSIX return values. Review other error paths and casts manually.
- Optimized builds enable PIE, full RELRO, a non-executable stack, stack
  protection and `_FORTIFY_SOURCE=2` by default. The [ELF check](../tests/check_elf_hardening.sh)
  verifies binary properties and a stack protector reference. It cannot
  establish coverage of every function.
- CI checks unit syntax. Test [startup, stop and restart](operations.md)
  in both modes on the target host before deployment. Keep the service
  off public networks while S1 and I1 remain open.
