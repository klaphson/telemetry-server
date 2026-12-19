#ifndef SHARED_RING_BUFFER_HPP
#define SHARED_RING_BUFFER_HPP

#include "TelemetryCodec.hpp"

#include <cstddef>
#include <cstdint>
#include <span>

// Exactly one producer and one consumer may use the ring. Create it before fork()
// and keep each mapping alive while in use. Callers handle wakeups and process exits.
class SharedRingBuffer
{
  public:
    static constexpr std::size_t capacityBytes = 4 * 1024 * 1024;

    static constexpr std::size_t capacityFrames = capacityBytes / telemetry::protocol::kFrameSize;

    static_assert(capacityBytes % telemetry::protocol::kFrameSize == 0);

    SharedRingBuffer() = default;
    ~SharedRingBuffer();

    SharedRingBuffer(const SharedRingBuffer &) = delete;

    SharedRingBuffer &operator=(const SharedRingBuffer &) = delete;

    SharedRingBuffer(SharedRingBuffer &&) = delete;

    SharedRingBuffer &operator=(SharedRingBuffer &&) = delete;

    [[nodiscard]]
    bool create();

    [[nodiscard]]
    bool tryPush(std::span<const std::byte> frame) noexcept;

    [[nodiscard]]
    bool tryPop(std::span<std::byte> frame) noexcept;

    // Pass a nonempty span of whole frames. Each call returns the number of frames
    // transferred, which can be less than requested or zero.
    [[nodiscard]]
    std::size_t tryPushBatch(std::span<const std::byte> frames) noexcept;

    [[nodiscard]]
    std::size_t tryPopBatch(std::span<std::byte> frames) noexcept;

    [[nodiscard]]
    std::size_t pendingFrames() const noexcept;

    [[nodiscard]]
    std::size_t pendingBytes() const noexcept;

    [[nodiscard]]
    bool empty() const noexcept;

    [[nodiscard]]
    bool full() const noexcept;

    // Close after the final push, then wake the consumer to drain any queued frames.
    void closeProducer() noexcept;

    [[nodiscard]]
    bool producerClosed() const noexcept;

    // Only the Reader advances the heartbeat.
    void publishReaderHeartbeat() noexcept;

    [[nodiscard]] std::uint64_t readerHeartbeat() const noexcept;

  private:
    struct Layout;

    Layout* m_layout = nullptr;
    std::size_t m_mappingSize = 0;
};

#endif
