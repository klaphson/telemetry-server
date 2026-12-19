# Configuration

Run `./build/telemetry-server --help` or `-h` to print usage. Use
`./build/telemetry-server --version` for the server version. Both queries
write to stdout and exit successfully before opening storage or listening.
Use either query on its own. Parsing stops when it reaches a query option.
The [TLRY version](protocol.md) is independent of the server version.

Pass each value as a separate argument, as in `--port 9100`. Numbers are
unsigned decimal integers with no units. [Config](../Config/src/ConfigParser.cpp) rejects
unknown options, positional arguments and invalid values before startup,
prints diagnostics to stderr and exits with status 1.

## Command-line options

| Option | [Default](../Config/include/AppConfig.hpp) | Allowed values and behavior |
| --- | --- | --- |
| `--bind-address IPv4` | `127.0.0.1` | Numeric IPv4 address. `0.0.0.0` listens on all IPv4 interfaces. |
| `--port PORT` | `9000` | 1–65535 |
| `--max-clients N` | `256` | 1–4096, subject to the descriptor limit below |
| `--reader-mode MODE` | `process` | Child process or experimental `thread` in the Server process |
| `--data-file PATH` | `telemetry.bin` | Nonempty file path in an existing, writable directory |
| `--segment-bytes N` | `67108864` (64 MiB) | Positive multiple of 32 |
| `--sync-bytes N` | `1048576` (1 MiB) | 0 disables the byte threshold. Otherwise N must fit within one segment. |
| `--stats-interval-ms N` | `0` (off) | 100–60000 ms enables [metrics and heartbeat reports](operations.md#monitoring). |
| `--quiet` | Off | Suppress per-record logs. Connection events, errors and enabled metrics remain visible. |

For example, use 8 MiB segments, sync every 256 KiB and report once per second.

```bash
./build/telemetry-server --port 9100 --data-file readings.bin \
    --segment-bytes 8388608 --sync-bytes 262144 \
    --quiet --stats-interval-ms 1000
```

If you reduce the segment size below 1 MiB, also lower `--sync-bytes` or set
it to zero. [Storage](storage.md) still syncs on rotation and clean shutdown.
Both [Reader modes](architecture.md#ownership-and-startup) use the same file format.

## Client admission

Use loopback unless you have restricted access to a trusted network. An
unavailable bind address fails startup. There is no wildcard fallback.
Review the [security model](security.md) before allowing remote clients.

[Server](../Server/src/Server.cpp) reserves 32 descriptors. For a finite
soft `RLIMIT_NOFILE`, the effective client limit is the smaller of
`--max-clients` and the soft limit minus 32. A soft limit of 32 or less
prevents startup. Check `ulimit -n` in the launching shell and
`clients_limit` in the Server metrics.

Each listener event allows up to 64 accept attempts. At capacity the Server
closes new sockets and increments `clients_rejected_total`. Existing clients
keep their slots until disconnect, including idle clients. Actual descriptor
exhaustion (`EMFILE` or `ENFILE`) stops the service.
