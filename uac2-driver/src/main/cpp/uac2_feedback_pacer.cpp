#include "uac2_feedback_pacer.h"

#include <algorithm>

namespace tonex::uac2 {

namespace {

inline uint32_t readU24Le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16);
}

inline uint32_t readU32Le(const uint8_t* p) noexcept {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

} // namespace

uint64_t Uac2FeedbackPacer::fixed32_32ToMilliHz(
    uint64_t rateFixed32_32,
    uint32_t intervalsPerSec) noexcept {
    const uint64_t whole = rateFixed32_32 >> 32;
    const uint64_t frac = rateFixed32_32 & 0xFFFFFFFFULL;
    const uint64_t scale = static_cast<uint64_t>(intervalsPerSec) * 1000ULL;
    return whole * scale + ((frac * scale + (1ULL << 31)) >> 32);
}

void Uac2FeedbackPacer::init(
    uint32_t sampleRateHz,
    bool isHighOrSuperSpeed,
    uint8_t dataEndpointInterval,
    uint32_t maxFramesPerPacket) noexcept {
    constexpr uint32_t kMinSampleRateHz = 1000u;
    constexpr uint32_t kMaxSampleRateHz = 1536000u;
    nominalSampleRateHz_ = sampleRateHz > 0u
        ? std::clamp(sampleRateHz, kMinSampleRateHz, kMaxSampleRateHz)
        : 44100u;
    isHighOrSuperSpeed_ = isHighOrSuperSpeed;
    maxFramesPerPacket_ = maxFramesPerPacket;

    const uint8_t clampedInterval = std::clamp<uint8_t>(
        dataEndpointInterval == 0u ? 1u : dataEndpointInterval,
        1u,
        16u);
    const uint32_t baseIntervalsPerSec = isHighOrSuperSpeed ? 8000u : 1000u;
    const uint8_t maxShift = isHighOrSuperSpeed ? 12u : 9u;
    intervalShift_ = static_cast<uint8_t>(std::min<uint8_t>(clampedInterval - 1u, maxShift));
    intervalsPerSecond_ = std::max<uint32_t>(1u, baseIntervalsPerSec >> intervalShift_);

    nominalQuotient_ = nominalSampleRateHz_ / intervalsPerSecond_;
    nominalRemainder_ = nominalSampleRateHz_ % intervalsPerSecond_;

    // Exact rounded 32.32 fixed-point nominal samples per USB service interval.
    // Note: nominalSampleRateHz_ <= 1,536,000 fits in 21 bits so (sampleRateHz << 32) never overflows uint64_t.
    const uint64_t numerator =
        (static_cast<uint64_t>(nominalSampleRateHz_) << 32) +
        static_cast<uint64_t>(intervalsPerSecond_ / 2u);
    nominalRateFixed32_32_ = numerator / static_cast<uint64_t>(intervalsPerSecond_);

    // Sanity bounds: +/-5% for explicit UAC2 feedback, +/-2% for IN-locked fallback.
    // Divide before multiply on the upper bits to guarantee zero uint64_t overflow at any rate.
    const uint64_t fivePercent = nominalRateFixed32_32_ / 20u;
    const uint64_t twoPercent = nominalRateFixed32_32_ / 50u;
    minRateFixed32_32_ = nominalRateFixed32_32_ - fivePercent;
    maxRateFixed32_32_ = nominalRateFixed32_32_ + fivePercent;
    minFallbackRateFixed32_32_ = nominalRateFixed32_32_ - twoPercent;
    maxFallbackRateFixed32_32_ = nominalRateFixed32_32_ + twoPercent;

    usingExactNominal_ = true;
    nominalAccum_ = 0u;
    currentRateFixed32_32_ = nominalRateFixed32_32_;
    fallbackEmaFixed32_32_ = nominalRateFixed32_32_;
    phaseFixed32_32_ = 0u;

    currentRateMilliHz_.store(
        static_cast<uint64_t>(nominalSampleRateHz_) * 1000ULL,
        std::memory_order_relaxed);
    hasValidFeedback_.store(false, std::memory_order_relaxed);
    feedbackAcceptedCount_.store(0u, std::memory_order_relaxed);
    feedbackRejectedCount_.store(0u, std::memory_order_relaxed);
}

bool Uac2FeedbackPacer::updateFromFeedbackPacket(const uint8_t* data, size_t len) noexcept {
    if (!data || nominalRateFixed32_32_ == 0u) {
        feedbackRejectedCount_.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    // Per USB 2.0 §5.12.4.2 & UAC2 §4.10.2.1:
    // - HS/SS 4-byte 16.16 feedback reports samples per microframe (125 us).
    // - FS 3-byte 10.14 feedback reports samples per frame (1 ms).
    // Multiply by 2^(bInterval - 1) to convert into samples per data-endpoint service interval.
    uint64_t baseFixed32_32 = 0u;
    if (isHighOrSuperSpeed_ && len >= 4u) {
        const uint32_t raw16_16 = readU32Le(data);
        baseFixed32_32 = static_cast<uint64_t>(raw16_16) << 16;
    } else if (len >= 3u) {
        const uint32_t raw10_14 = readU24Le(data);
        baseFixed32_32 = static_cast<uint64_t>(raw10_14) << 18;
    } else {
        feedbackRejectedCount_.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    auto inRange = [this](uint64_t v) noexcept -> bool {
        return v != 0u && v >= minRateFixed32_32_ && v <= maxRateFixed32_32_;
    };

    // Guard shift overflow before scaling baseFixed32_32 by 2^intervalShift_
    uint64_t candidateFixed32_32 = 0u;
    if (intervalShift_ == 0u) {
        candidateFixed32_32 = baseFixed32_32;
    } else {
        const uint64_t maxShiftable = UINT64_MAX >> intervalShift_;
        if (baseFixed32_32 <= maxShiftable) {
            candidateFixed32_32 = baseFixed32_32 << intervalShift_;
        }
        // Fallback for non-compliant devices that report samples per data service interval directly
        if (!inRange(candidateFixed32_32) && inRange(baseFixed32_32)) {
            candidateFixed32_32 = baseFixed32_32;
        }
    }

    if (!inRange(candidateFixed32_32)) {
        feedbackRejectedCount_.fetch_add(1u, std::memory_order_relaxed);
        return false;
    }

    if (usingExactNominal_) {
        // Preserve fractional phase across nominal -> feedback transition
        phaseFixed32_32_ = (static_cast<uint64_t>(nominalAccum_) << 32) /
                           static_cast<uint64_t>(intervalsPerSecond_);
        usingExactNominal_ = false;
    }

    currentRateFixed32_32_ = candidateFixed32_32;
    hasValidFeedback_.store(true, std::memory_order_relaxed);
    feedbackAcceptedCount_.fetch_add(1u, std::memory_order_relaxed);
    currentRateMilliHz_.store(
        fixed32_32ToMilliHz(candidateFixed32_32, intervalsPerSecond_),
        std::memory_order_relaxed);
    return true;
}

void Uac2FeedbackPacer::updateFromCaptureFallback(uint32_t capturedFramesInInterval) noexcept {
    if (hasValidFeedback_.load(std::memory_order_relaxed) || nominalRateFixed32_32_ == 0u) {
        return;
    }

    if (usingExactNominal_) {
        phaseFixed32_32_ = (static_cast<uint64_t>(nominalAccum_) << 32) /
                           static_cast<uint64_t>(intervalsPerSecond_);
        usingExactNominal_ = false;
    }

    // Exponential moving average with alpha = 1/512 (~64 ms time constant at 8000 Hz)
    const uint64_t sampleFixed = static_cast<uint64_t>(capturedFramesInInterval) << 32;
    if (sampleFixed >= fallbackEmaFixed32_32_) {
        fallbackEmaFixed32_32_ += (sampleFixed - fallbackEmaFixed32_32_) >> 9;
    } else {
        fallbackEmaFixed32_32_ -= (fallbackEmaFixed32_32_ - sampleFixed) >> 9;
    }

    const uint64_t clamped = std::clamp(
        fallbackEmaFixed32_32_,
        minFallbackRateFixed32_32_,
        maxFallbackRateFixed32_32_);
    currentRateFixed32_32_ = clamped;
    currentRateMilliHz_.store(
        fixed32_32ToMilliHz(clamped, intervalsPerSecond_),
        std::memory_order_relaxed);
}

uint32_t Uac2FeedbackPacer::nextPacketFrames() noexcept {
    uint32_t frames = 0u;
    if (usingExactNominal_) {
        frames = nominalQuotient_;
        nominalAccum_ += nominalRemainder_;
        if (nominalAccum_ >= intervalsPerSecond_) {
            nominalAccum_ -= intervalsPerSecond_;
            ++frames;
        }
    } else {
        phaseFixed32_32_ += currentRateFixed32_32_;
        frames = static_cast<uint32_t>(phaseFixed32_32_ >> 32);
        phaseFixed32_32_ &= 0xFFFFFFFFULL;
    }
    if (maxFramesPerPacket_ > 0u && frames > maxFramesPerPacket_) {
        frames = maxFramesPerPacket_;
    }
    return frames;
}

} // namespace tonex::uac2
