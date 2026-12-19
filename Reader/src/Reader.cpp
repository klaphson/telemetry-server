#include "Reader.hpp"

#include "EventFd.hpp"
#include "FileStore.hpp"
#include "Log.hpp"
#include "SharedRingBuffer.hpp"
#include "TelemetryCodec.hpp"
#include "TelemetryRecord.hpp"

#include <sys/poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <span>
#include <sstream>
#include <string_view>

using telemetry::logging::logInfo;

int Reader::run(SharedRingBuffer &ring, int dataReadyFd, int spaceReadyFd,
                const ReaderConfig &config) const
{
    using namespace telemetry::protocol;

    logInfo() << "[reader] pid=" << getpid() << '\n';

    FileStore store{FileStoreConfig{.maxSegmentBytes = config.maxSegmentBytes,
                                    .syncEveryBytes = config.syncEveryBytes,
                                    .measureLatency = config.statsIntervalMs != 0}};

    using Clock = std::chrono::steady_clock;
    const bool monitoring = config.statsIntervalMs != 0;
    const auto interval = std::chrono::milliseconds(config.statsIntervalMs);
    auto previousSample = Clock::now();
    auto nextSample = previousSample + interval;
    std::uint64_t consumedFrames = 0;
    std::uint64_t previousWritten = 0;
    std::uint64_t storageErrors = 0;

    const auto reportMetrics = [&](std::string_view status) {
        if (!monitoring) {
            return;
        }
        const auto now = Clock::now();
        if (status == "running" && now < nextSample) {
            return;
        }
        const auto storage = store.metrics();
        const double seconds =
            std::max(0.001, std::chrono::duration<double>(now - previousSample).count());
        const double rate = static_cast<double>(storage.writtenBytes - previousWritten) / seconds;

        const auto &writeLatency = store.writeLatency();
        const auto &syncLatency = store.syncLatency();
        std::ostringstream report;
        report << "[reader-metrics] consumed_total=" << consumedFrames
               << " written_bytes_total=" << storage.writtenBytes
               << " synced_bytes_total=" << storage.syncedBytes
               << " unsynced_bytes=" << storage.writtenBytes - storage.syncedBytes
               << " written_bytes_per_sec=" << std::fixed << std::setprecision(1) << rate
               << " sync_successes=" << storage.successfulSyncs
               << " storage_errors=" << storageErrors
               << " write_latency_samples=" << writeLatency.count()
               << " write_p50_us=" << writeLatency.percentile(50)
               << " write_p95_us=" << writeLatency.percentile(95)
               << " write_p99_us=" << writeLatency.percentile(99)
               << " sync_latency_samples=" << syncLatency.count()
               << " sync_p50_us=" << syncLatency.percentile(50)
               << " sync_p95_us=" << syncLatency.percentile(95)
               << " sync_p99_us=" << syncLatency.percentile(99) << " status=" << status << '\n';
        logInfo() << report.str();
        // A final report must not make a failed Reader appear healthy.
        if (status == "running") {
            ring.publishReaderHeartbeat();
        }
        previousSample = now;
        previousWritten = storage.writtenBytes;
        nextSample = now + interval;
    };

    const auto finish = [&](int result) {
        reportMetrics(result == EXIT_SUCCESS ? "success" : "failure");
        return result;
    };

    if (!store.openFile(config.dataFilePath)) {
        ++storageErrors;
        return finish(EXIT_FAILURE);
    }

    logInfo() << "[reader] reading telemetry from shared memory\n";

    constexpr std::size_t writeBatchBytes = 64 * 1024;
    static_assert(writeBatchBytes % kFrameSize == 0);
    std::array<std::byte, writeBatchBytes> batch{};
    std::size_t batchBytes = 0;

    const auto flushBatch = [&]() {
        if (batchBytes == 0) {
            return true;
        }
        if (!store.appendFrames({batch.data(), batchBytes})) {
            ++storageErrors;
            return false;
        }
        batchBytes = 0;
        return true;
    };

    const auto processFrame = [&](std::span<const std::byte> frame) {
        const DecodeResult decoded = decode(frame);

        if (!decoded) {
            // Persist valid records before a malformed IPC frame.
            if (!flushBatch()) {
                return false;
            }
            std::cerr << "[reader] invalid IPC frame: " << toString(decoded.error) << '\n';
            return false;
        }

        std::copy(frame.begin(), frame.end(), batch.data() + batchBytes);
        batchBytes += kFrameSize;
        if (batchBytes == batch.size() && !flushBatch()) {
            return false;
        }

        const TelemetryRecord &record = decoded.record;
        if (!config.quiet) {
            logInfo() << "[reader] telemetry:" << " sensor=" << record.sensorId
                      << " metric=" << record.metricId << " timestamp_ns=" << record.timestampNs
                      << " value=" << record.value << '\n';
        }
        return true;
    };

    // Several ring reads can contribute to one storage write.
    constexpr std::size_t ipcBatchBytes = 4096;
    static_assert(ipcBatchBytes % kFrameSize == 0);
    std::array<std::byte, ipcBatchBytes> ipcBatch{};

    // Before listen(), the first space notification signals successful storage recovery.
    if (!telemetry::ipc::notifyEvent(spaceReadyFd)) {
        return finish(EXIT_FAILURE);
    }

    while (true) {
        bool consumedAny = false;

        while (true) {
            const std::size_t popped = ring.tryPopBatch(ipcBatch);
            if (popped == 0) {
                break;
            }
            consumedAny = true;
            consumedFrames += static_cast<std::uint64_t>(popped);
            for (std::size_t index = 0; index < popped; ++index) {
                if (!processFrame({ipcBatch.data() + index * kFrameSize, kFrameSize})) {
                    return finish(EXIT_FAILURE);
                }
            }
            // A continuously busy ring must not prevent periodic sampling.
            reportMetrics("running");
        }

        // Flush before sleeping so a quiet producer cannot leave a partial batch buffered.
        if (!flushBatch()) {
            return finish(EXIT_FAILURE);
        }

        if (consumedAny) {
            if (!telemetry::ipc::notifyEvent(spaceReadyFd)) {
                return finish(EXIT_FAILURE);
            }
        }

        if (ring.producerClosed() && ring.empty()) {
            if (!store.sync()) {
                ++storageErrors;
                return finish(EXIT_FAILURE);
            }

            logInfo() << "[reader] EOF\n";
            return finish(EXIT_SUCCESS);
        }

        // Only this Reader consumes dataReadyFd, so a blocking read is safe after poll().
        reportMetrics("running");
        if (monitoring) {
            const auto remaining =
                std::chrono::ceil<std::chrono::milliseconds>(nextSample - Clock::now()).count();
            const int timeout = static_cast<int>(std::clamp<std::int64_t>(
                remaining, 0, static_cast<std::int64_t>(config.statsIntervalMs)));
            pollfd event{dataReadyFd, POLLIN, 0};
            const int ready = poll(&event, 1, timeout);
            if (ready == 0 || (ready == -1 && errno == EINTR)) {
                continue;
            }
            if (ready == -1 || (event.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0 ||
                (event.revents & POLLIN) == 0) {
                std::cerr << "[reader] dataReady poll failed\n";
                return finish(EXIT_FAILURE);
            }
        }

        // This wait does not detect producer death.
        if (!telemetry::ipc::consumeEvent(dataReadyFd)) {
            return finish(EXIT_FAILURE);
        }
    }
}
