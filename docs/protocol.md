# TLRY v1 protocol

Send consecutive 32-byte frames over IPv4 TCP without separators or newlines.
The active file and each archive use the same layout. All multibyte fields
are big-endian. The example bytes match the [quick start](../README.md#quick-start)
and the first frame in the [monitoring test](../tests/monitoring_metrics.cpp).

| Bytes | Field | Encoding | Example bytes (hex) |
| --- | --- | --- | --- |
| 0–3 | Magic | ASCII `TLRY` | `54 4c 52 59` |
| 4–5 | Version | Unsigned 16-bit, always 1 | `00 01` |
| 6–7 | Frame length including header | Unsigned 16-bit, always 32 | `00 20` |
| 8–11 | Sensor ID | Unsigned 32-bit | `00 00 00 2c` |
| 12–15 | Metric ID | Unsigned 32-bit | `00 00 00 07` |
| 16–23 | Timestamp in nanoseconds | Unsigned 64-bit | `00 00 00 00 00 00 00 01` |
| 24–31 | Value | IEEE 754 binary64 | `40 46 00 00 00 00 00 00` |

## TCP behavior

- TCP can split one frame across reads or combine several in a single read.
  Server buffers each connection separately and preserves its frame order.
  Frames from different connections can interleave.
- At the first invalid header, Server queues any preceding valid frames,
  closes that connection and discards the rest of its input. If the stream
  ends mid-frame, Server logs and discards the incomplete tail.
- The header checks allow arbitrary sensor IDs, timestamps and floating-point
  bits. There is no authentication, acknowledgement or deduplication.
  Retrying after a disconnect can duplicate records.

## Codec API

Link the `Protocol` CMake target and include
[`TelemetryCodec.hpp`](../Protocol/include/TelemetryCodec.hpp).
[`TelemetryRecord`](../Protocol/include/TelemetryRecord.hpp) holds the four
payload fields in wire order. `encode` returns a 32-byte `Frame` and preserves
the value's bit pattern, including signed zero, infinities and NaN payloads.

```cpp
#include "TelemetryCodec.hpp"
#include <iostream>

int main()
{
    using namespace telemetry::protocol;
    const Frame frame = encode({44, 7, 1, 44.0});
    const DecodeResult result = decode(frame);
    if (!result) {
        std::cerr << toString(result.error) << '\n';
        return 1;
    }
    std::cout << result.record.value << '\n';
}
```

[`decode`](../Protocol/src/TelemetryCodec.cpp) accepts a byte span containing
exactly one frame, even at an unaligned address. It reports the first failed
check in order.

| Check | `DecodeError` |
| --- | --- |
| Actual byte count | `InvalidSize` |
| Magic | `InvalidMagic` |
| Version | `UnsupportedVersion` |
| Length declared in the header | `InvalidDeclaredFrameSize` |

Use `result.record` only when the result converts to true (`DecodeError::None`).
See [protocol and fuzz tests](development.md#protocol-and-fuzz-tests) for
fragmented streams and malformed input.
