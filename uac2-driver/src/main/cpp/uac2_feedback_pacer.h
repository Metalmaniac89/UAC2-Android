#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace tonex::uac2 {

// UAC2 Asynchronous ISO OUT feedback parser & fractional-accumulator packet pacer.
//
// Supports:
// - High-Speed / SuperSpeed 4-byte LE 16.16 fixed-point feedback (e.g. TONEX Plug EP 0x83,
//   44100 / 8000 = 5.5125 frames/microframe -> 0x00058333).
// - Full-Speed 3-byte LE 10.14 fixed-point feedback (samples per 1 ms frame).
// - Automatic sanity validation (+/-5% of nominal rate); rejects zero or corrupt packets.
// - Exact 32.32 fixed-point fractional accumulator emitting integer frame counts per USB
//   service interval, clamped to maxFramesPerPacket (wMaxPacketSize / frameBytes).
// - Optional capture-locked EMA fallback when no explicit feedback endpoint is present.
//
// Threading model:
// - init() is called before streaming starts.
// - updateFromFeedbackPacket(), updateFromCaptureFallback(), and nextPacketFrames() are
//   called exclusively on the real-time USB event thread (zero locks, zero allocations).
// - Telemetry getters (currentRateMilliHz(), currentRateHz(), hasValidFeedback(), etc.)
//   are lock-free and safe to call from any thread.
class Uac2FeedbackPacer {
public:
    Uac2FeedbackPacer() = default;

    void init(
        uint32_t sampleRateHz,
        bool isHighOrSuperSpeed,
        uint8_t dataEndpointInterval,
        uint32_t maxFramesPerPacket) noexcept;

    // Parses a raw UAC2 explicit feedback packet (4-byte 16.16 for HS/SS, 3-byte 10.14 for FS).
    // Returns true if the value was within +/-5% of nominal and accepted; false if rejected.
    bool updateFromFeedbackPacket(const uint8_t* data, size_t len) noexcept;

    // Optional IN-locked pacing fallback used ONLY when explicit feedback has never been received.
    // Smoothly tracks observed capture frames per data interval, clamped within +/-2% of nominal.
    void updateFromCaptureFallback(uint32_t capturedFramesInInterval) noexcept;

    // Advances the 32.32 fractional accumulator by one USB service interval and returns the
    // exact integer number of frames to pack into the next ISO OUT packet (<= maxFramesPerPacket).
    uint32_t nextPacketFrames() noexcept;

    uint32_t nominalSampleRateHz() const noexcept { return nominalSampleRateHz_; }
    uint32_t intervalsPerSecond() const noexcept { return intervalsPerSecond_; }
    uint32_t maxFramesPerPacket() const noexcept { return maxFramesPerPacket_; }

    // Lock-free telemetry accessors (safe from any thread).
    uint64_t currentRateMilliHz() const noexcept {
        return currentRateMilliHz_.load(std::memory_order_relaxed);
    }
    double currentRateHz() const noexcept {
        return static_cast<double>(currentRateMilliHz()) / 1000.0;
    }
    bool hasValidFeedback() const noexcept {
        return hasValidFeedback_.load(std::memory_order_relaxed);
    }
    uint64_t feedbackAcceptedCount() const noexcept {
        return feedbackAcceptedCount_.load(std::memory_order_relaxed);
    }
    uint64_t feedbackRejectedCount() const noexcept {
        return feedbackRejectedCount_.load(std::memory_order_relaxed);
    }

private:
    static uint64_t fixed32_32ToMilliHz(uint64_t rateFixed32_32, uint32_t intervalsPerSec) noexcept;

    // Immutable after init()
    uint32_t nominalSampleRateHz_ = 44100u;
    uint32_t intervalsPerSecond_ = 8000u;
    uint32_t maxFramesPerPacket_ = 7u;
    bool isHighOrSuperSpeed_ = true;
    uint8_t intervalShift_ = 0u;
    uint32_t nominalQuotient_ = 5u;
    uint32_t nominalRemainder_ = 4100u;
    uint64_t nominalRateFixed32_32_ = 0u;
    uint64_t minRateFixed32_32_ = 0u;
    uint64_t maxRateFixed32_32_ = 0u;
    uint64_t minFallbackRateFixed32_32_ = 0u;
    uint64_t maxFallbackRateFixed32_32_ = 0u;

    // RT USB thread state
    bool usingExactNominal_ = true;
    uint32_t nominalAccum_ = 0u;
    uint64_t currentRateFixed32_32_ = 0u;
    uint64_t fallbackEmaFixed32_32_ = 0u;
    uint64_t phaseFixed32_32_ = 0u;

    // Lock-free telemetry
    std::atomic<uint64_t> currentRateMilliHz_{0u};
    std::atomic<bool> hasValidFeedback_{false};
    std::atomic<uint64_t> feedbackAcceptedCount_{0u};
    std::atomic<uint64_t> feedbackRejectedCount_{0u};
};

} // namespace tonex::uac2
