#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace tonex::uac2 {

// Lock-free Single-Producer Single-Consumer (SPSC) ring buffer for interleaved float32 audio frames.
//
// Guarantees:
// - Producer (USB ISO IN callback thread) and consumer (audio pull thread) operate with zero locks
//   and zero heap allocations after init().
// - Reads and writes are always frame-aligned (never tears L/R channels).
// - Capacity in frames is always a power of two; monotonically increasing 64-bit frame counters
//   avoid full/empty ambiguity.
// - On overrun (buffer full), the producer writes as many complete frames as fit, drops the
//   remainder without blocking or overwriting unread frames, and increments overrun telemetry.
class SpscAudioRingBuffer {
public:
    static constexpr size_t kMinCapacityFrames = 64;
    static constexpr size_t kMaxCapacityFrames = 1u << 20; // 1M frames (~23s @ 44.1 kHz)

    SpscAudioRingBuffer() = default;

    SpscAudioRingBuffer(size_t requestedCapacityFrames, uint8_t channels) {
        init(requestedCapacityFrames, channels);
    }

    SpscAudioRingBuffer(const SpscAudioRingBuffer&) = delete;
    SpscAudioRingBuffer& operator=(const SpscAudioRingBuffer&) = delete;

    // Allocates backing storage. Must be called before concurrent producer/consumer access.
    bool init(size_t requestedCapacityFrames, uint8_t channels) {
        if (channels == 0) {
            return false;
        }
        const size_t clamped = std::clamp(requestedCapacityFrames, kMinCapacityFrames, kMaxCapacityFrames);
        size_t pow2 = kMinCapacityFrames;
        while (pow2 < clamped && pow2 < kMaxCapacityFrames) {
            pow2 <<= 1u;
        }

        channels_ = channels;
        capacityFrames_ = pow2;
        mask_ = pow2 - 1u;
        buffer_.assign(capacityFrames_ * static_cast<size_t>(channels_), 0.0f);
        reset();
        return true;
    }

    // Resets indices and counters. Must only be called when neither producer nor consumer is active.
    void reset() {
        writeFrameIdx_.store(0, std::memory_order_relaxed);
        readFrameIdx_.store(0, std::memory_order_relaxed);
        overrunEvents_.store(0, std::memory_order_relaxed);
        droppedFrames_.store(0, std::memory_order_relaxed);
    }

    // Producer-only: pushes up to numFrames interleaved float frames into the ring.
    // Returns the number of frames actually written. If < numFrames, increments overrun stats.
    size_t writeFrames(const float* interleaved, size_t numFrames) noexcept {
        if (!interleaved || numFrames == 0 || capacityFrames_ == 0) {
            return 0;
        }

        const uint64_t writeIdx = writeFrameIdx_.load(std::memory_order_relaxed);
        const uint64_t readIdx = readFrameIdx_.load(std::memory_order_acquire);
        const uint64_t used = writeIdx - readIdx;
        const size_t free = (used < capacityFrames_)
            ? static_cast<size_t>(capacityFrames_ - used)
            : 0u;

        size_t toWrite = numFrames;
        if (toWrite > free) {
            const size_t dropped = toWrite - free;
            overrunEvents_.fetch_add(1u, std::memory_order_relaxed);
            droppedFrames_.fetch_add(static_cast<uint64_t>(dropped), std::memory_order_relaxed);
            toWrite = free;
        }

        if (toWrite == 0) {
            return 0;
        }

        const size_t startSlot = static_cast<size_t>(writeIdx & mask_);
        const size_t firstFrames = std::min(toWrite, capacityFrames_ - startSlot);
        const size_t secondFrames = toWrite - firstFrames;
        const size_t ch = static_cast<size_t>(channels_);

        std::memcpy(
            buffer_.data() + startSlot * ch,
            interleaved,
            firstFrames * ch * sizeof(float));

        if (secondFrames > 0) {
            std::memcpy(
                buffer_.data(),
                interleaved + firstFrames * ch,
                secondFrames * ch * sizeof(float));
        }

        writeFrameIdx_.store(writeIdx + static_cast<uint64_t>(toWrite), std::memory_order_release);
        return toWrite;
    }

    // Consumer-only: pops up to maxFrames interleaved float frames from the ring.
    // Returns the number of frames actually read.
    size_t readFrames(float* outInterleaved, size_t maxFrames) noexcept {
        if (!outInterleaved || maxFrames == 0 || capacityFrames_ == 0) {
            return 0;
        }

        const uint64_t readIdx = readFrameIdx_.load(std::memory_order_relaxed);
        const uint64_t writeIdx = writeFrameIdx_.load(std::memory_order_acquire);
        const uint64_t avail = writeIdx - readIdx;
        const size_t toRead = static_cast<size_t>(std::min<uint64_t>(avail, maxFrames));

        if (toRead == 0) {
            return 0;
        }

        const size_t startSlot = static_cast<size_t>(readIdx & mask_);
        const size_t firstFrames = std::min(toRead, capacityFrames_ - startSlot);
        const size_t secondFrames = toRead - firstFrames;
        const size_t ch = static_cast<size_t>(channels_);

        std::memcpy(
            outInterleaved,
            buffer_.data() + startSlot * ch,
            firstFrames * ch * sizeof(float));

        if (secondFrames > 0) {
            std::memcpy(
                outInterleaved + firstFrames * ch,
                buffer_.data(),
                secondFrames * ch * sizeof(float));
        }

        readFrameIdx_.store(readIdx + static_cast<uint64_t>(toRead), std::memory_order_release);
        return toRead;
    }

    size_t availableFrames() const noexcept {
        const uint64_t writeIdx = writeFrameIdx_.load(std::memory_order_acquire);
        const uint64_t readIdx = readFrameIdx_.load(std::memory_order_acquire);
        const uint64_t avail = (writeIdx >= readIdx) ? (writeIdx - readIdx) : 0u;
        return static_cast<size_t>(std::min<uint64_t>(avail, capacityFrames_));
    }

    size_t freeFrames() const noexcept {
        const size_t avail = availableFrames();
        return (capacityFrames_ > avail) ? (capacityFrames_ - avail) : 0u;
    }

    size_t capacityFrames() const noexcept { return capacityFrames_; }
    uint8_t channels() const noexcept { return channels_; }
    uint64_t overrunEvents() const noexcept { return overrunEvents_.load(std::memory_order_relaxed); }
    uint64_t droppedFrames() const noexcept { return droppedFrames_.load(std::memory_order_relaxed); }

private:
    std::vector<float> buffer_;
    size_t capacityFrames_ = 0;
    size_t mask_ = 0;
    uint8_t channels_ = 0;

    // Separate cache lines to prevent false sharing between USB RT producer and audio consumer.
    alignas(64) std::atomic<uint64_t> writeFrameIdx_{0};
    alignas(64) std::atomic<uint64_t> readFrameIdx_{0};
    alignas(64) std::atomic<uint64_t> overrunEvents_{0};
    std::atomic<uint64_t> droppedFrames_{0};
};

} // namespace tonex::uac2
