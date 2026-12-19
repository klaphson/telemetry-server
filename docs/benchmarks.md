# Benchmarks and profiling

See [performance conclusions](performance.md) for what we learned about
batching, Reader modes and storage syncs.

Run from the repository root on Linux with Python 3 and a free loopback
port (default 19000). Use an untraced Release build for throughput
comparisons. Keep host load and storage conditions similar between runs.

## TCP throughput

`make benchmark` builds in `build-bench` and sends 100,000 frames in batches
of 128. The [runner](../bench/run_benchmark.py) starts a quiet Server, waits
for readiness and times the workload. It checks Reader EOF and verifies
every persisted frame in order after timing ends.

- `sender_frames_per_second` measures how fast the sender writes to TCP.
- `end_to_end_frames_per_second` includes sender startup, TCP transfer,
  queueing, file writes, graceful shutdown and final sync.

Use `make benchmark-matrix` to compare sender batches of 1, 32, 128 and
512 frames with three runs each. `make benchmark-ipc` runs five trials of
1,000,000 frames each and replaces `build-ipc-results/batched.csv`. It
exercises the current [batched IPC implementation](architecture.md#shared-memory-and-flow-control).

## Compare Reader modes

Use the same Release build in both modes. Account for the difference in
[shutdown behavior](performance.md#reader-modes) when comparing short runs.
Pass the frame count, sender batch size and port in that order. Each
invocation replaces its CSV, so use a fresh directory for each comparison.

```bash
make benchmark-build
results=$(mktemp -d build-bench/reader.XXXXXXXX)
for mode in process thread; do
    bash bench/run_benchmark.sh 1000000 128 19000 --reader-mode "$mode" \
        --repeat 5 --csv "$results/reader-$mode.csv"
done
```

The runner accepts up to 1,000,000 frames per run, 4,096 frames per batch
and 20 repeats. Add `--batches 1,32,128,512` to vary sender batching while
keeping the IPC and storage batches fixed. The default CSV without `--csv`
is `build-bench/benchmark_results.csv`.

## System calls with strace

`make profile-syscalls` traces a 10,000-frame workload. The
[profiler](../bench/profile_syscalls.py) attaches to the Server and Reader
after startup and verifies the stored data. For a larger trace, run the
following after building the benchmarks.

```bash
python3 bench/profile_syscalls.py --frames 20000 --batch 128 \
    --port 19000 --output build-bench/syscall-profile
```

Inspect `syscalls.csv` for per-process call and error counts. Use the
descriptor paths in `trace.<PID>` to distinguish file writes from logging
and eventfd notifications. `elapsed_seconds` includes time spent blocked
inside system calls. Tracing affects throughput. Check `server.log` and
`strace.log` in the same directory if attachment fails.

## CPU sampling with perf

The [controller](../bench/profile_cpu.cpp) uses an optimized build with
symbols and frame pointers under `build-perf`. Run its self-test without
perf privileges, then check whether the kernel allows sampling.

```bash
make profile-cpu-test
make profile-cpu-check
```

If the sampling check succeeds, `make profile-cpu` records 20 runs of
1,000,000 frames. For a shorter run or process counters, use the controller
directly.

```bash
./build-perf/telemetry-profile-cpu --frames 500000 --batch 128 --repeat 5
./build-perf/telemetry-profile-cpu --mode stat --frames 500000 --repeat 5
```

In `build-perf/cpu-profile/`, `report.txt` shows relative Server and Reader
CPU samples by symbol. The raw `perf.data` and `stat.txt` counters include
the sender and Python runner. `--mode both` uses separate workloads for
sampling and counters. Check `record_runs.csv` and `stat_runs.csv` for the
verified runs.

If sampling fails, inspect `check.log` or use `--perf /path/to/perf --check`
with a compatible binary. Some container kernels block performance events.
Use a development host with profiling access and keep the service privileges
unchanged.
