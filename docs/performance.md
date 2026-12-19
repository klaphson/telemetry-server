# Performance conclusions

## Shared-memory transfers

Moving frames through the [shared ring](architecture.md#shared-memory-and-flow-control)
one at a time was a CPU bottleneck. Batching improved end-to-end throughput
by spreading the cost of each shared index update across multiple frames.
The Server also wakes the Reader once per receive that publishes data.
Both sides still validate every frame.

## Reader writes

Buffering complete frames reduced file writes. The Reader flushes partial
batches before waiting for more input, so quiet senders do not leave records
waiting for a full batch. [FileStore](storage.md#rotation-and-sync) still
splits writes at sync and rotation boundaries.

## Reader modes

Thread mode finished short benchmarks faster. The benchmark includes
shutdown, and the parent process can spend part of that time waiting to
check whether the Reader has exited. To compare sustained ingestion, measure
throughput while both components are running. Process mode remains the default.

## Storage sync interval

Larger sync intervals reduced the number of file syncs but left more data
waiting for a sync. Disabling the threshold can concentrate that work at
shutdown. Choose [the sync interval](storage.md#rotation-and-sync) based on
how much unsynced data the application can tolerate. A short run with few
syncs gives little evidence about tail latency.

See the [benchmark guide](benchmarks.md) to run a comparison.
