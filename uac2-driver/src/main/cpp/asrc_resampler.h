#pragma once

#include "spsc_ring_buffer.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace tonex::uac2 {

// Pure C++17 zero-allocation Adaptive Sample Rate Converter (ASRC) for bridging
// asynchronous clock domains (e.g., TONEX Plug ~44,099.08 Hz <-> Android HAL 48,000 Hz).
//
// Design:
// - 8-tap Blackman-windowed sinc polyphase filter (256 phases + linear phase interpolation)
//   with per-phase DC normalization (exact unity gain, >85 dB SINAD, ~16 FMAs/stereo frame).
// - Critically-damped PI fill-level drift controller targeting ~50% occupancy in the input
//   SPSC ring buffer, nudging the resampling ratio within +/-maxTrimRatio (default +/-1.0%).
// - Zero heap allocations, zero locks, zero logging on process*() real-time paths.
// - Also supports fixed-ratio streaming resampling (processBlock) for backing-track conversion.
class AsrcResampler {
public:
    static constexpr size_t kTaps = 8;
    static constexpr size_t kHalfTaps = 4; // lookback = 3, lookahead = 4
    static constexpr size_t kLookbackFrames = 3;
    static constexpr size_t kLookaheadFrames = 4;
    static constexpr size_t kNumPhases = 256;
    static constexpr size_t kMaxChannels = 8;
    static constexpr size_t kStagingCapacityFrames = 1024;

    struct Config {
        double nominalSrcRateHz = 44100.0;
        double nominalDstRateHz = 48000.0;
        uint8_t channels = 2;
        size_t targetFillFrames = 1024;   // target midpoint occupancy in ring buffer
        double maxTrimRatio = 0.01;       // +/-1.0% max ratio trim around nominal
        double naturalFreqRadPerSec = 1.5; // PI closed-loop natural frequency (gentle ~2-3s settle)
        double dampingRatio = 0.90;       // near-critically damped (minimal overshoot)
    };

    AsrcResampler() = default;

    // Allocates internal staging buffer and builds the polyphase windowed-sinc LUT.
    // Must be called before real-time processing.
    bool init(const Config& config);

    // Resets phase, staging history, PI controller state, and telemetry without reallocating.
    void reset() noexcept;

    // Real-time adaptive pull from an SPSC ring buffer into outInterleaved (outFrames * channels).
    // - While priming (waiting for ring to reach targetFillFrames), outputs clean silence with 0 underruns.
    // - Smoothly ramps gain to avoid zipper noise on slider/mute changes.
    // - On underrun, cleanly fades/zero-fills the remainder and re-primes.
    // Returns true if audio was produced normally, false if priming or underrun occurred.
    bool processFromRing(
        SpscAudioRingBuffer& ring,
        float* outInterleaved,
        size_t outFrames,
        float targetGain = 1.0f) noexcept;

    // Fixed-ratio (non-adaptive) streaming resampler for offline/backing-track sample rate conversion.
    // Consumes up to inFrames from inInterleaved and produces up to maxOutFrames into outInterleaved.
    // Safe to call repeatedly across chunk boundaries; maintains exact fractional phase continuity.
    void processBlock(
        const float* inInterleaved,
        size_t inFrames,
        float* outInterleaved,
        size_t maxOutFrames,
        size_t& outConsumedInFrames,
        size_t& outProducedFrames) noexcept;

    // Flushes trailing lookahead frames (zeros) at end-of-stream for fixed-ratio processBlock.
    size_t flushBlock(float* outInterleaved, size_t maxOutFrames) noexcept;

    // Telemetry accessors (safe to read from consumer thread or after processing)
    double nominalRatio() const noexcept { return nominalRatio_; }
    double currentRatio() const noexcept { return currentRatio_; }
    double fillEstimateFrames() const noexcept { return fillEma_; }
    size_t targetFillFrames() const noexcept { return targetFillFrames_; }
    bool isPrimed() const noexcept { return primed_; }
    uint64_t underrunCount() const noexcept { return underrunCount_; }
    uint64_t totalOutputFrames() const noexcept { return totalOutputFrames_; }
    uint8_t channels() const noexcept { return channels_; }

private:
    void buildKernelTable(double nominalRatio);
    void compactStaging() noexcept;
    size_t refillFromRing(SpscAudioRingBuffer& ring, size_t maxFramesToPull) noexcept;
    void interpolateFrame(size_t idx, double frac, float* dst, float gain) const noexcept;

    Config config_{};
    uint8_t channels_ = 0;
    size_t targetFillFrames_ = 1024;

    double nominalRatio_ = 1.0;
    double currentRatio_ = 1.0;
    double maxTrimRatio_ = 0.01;
    double kp_ = 0.0;
    double ki_ = 0.0;
    double fillEmaAlpha_ = 0.1;

    // Polyphase LUT: (kNumPhases + 1) rows x kTaps floats
    std::vector<float> kernelLut_;

    // Staging history buffer: kStagingCapacityFrames x channels_ floats
    std::vector<float> staging_;
    size_t stagingFrames_ = 0;
    double readPos_ = 0.0;

    // Adaptive PI controller state
    bool primed_ = false;
    bool fillEmaInitialized_ = false;
    double fillEma_ = 0.0;
    double integralState_ = 0.0;

    // Click-free gain & fade-in smoothing
    float currentGain_ = 1.0f;
    uint32_t fadeInRemaining_ = 0;

    // Telemetry
    uint64_t underrunCount_ = 0;
    uint64_t totalOutputFrames_ = 0;
};

} // namespace tonex::uac2
