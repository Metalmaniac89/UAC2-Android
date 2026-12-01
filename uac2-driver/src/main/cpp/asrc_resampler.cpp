#include "asrc_resampler.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace tonex::uac2 {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr uint32_t kFadeInFrames = 32;
constexpr float kGainSmoothAlpha = 0.005f;

double sinc(double x) noexcept {
    if (std::fabs(x) < 1e-12) {
        return 1.0;
    }
    const double pix = kPi * x;
    return std::sin(pix) / pix;
}

float sanitizeSample(float s) noexcept {
    if (!std::isfinite(s)) {
        return 0.0f;
    }
    return std::clamp(s, -1.0f, 1.0f);
}

} // namespace

bool AsrcResampler::init(const Config& config) {
    if (!std::isfinite(config.nominalSrcRateHz) || config.nominalSrcRateHz <= 0.0 ||
        !std::isfinite(config.nominalDstRateHz) || config.nominalDstRateHz <= 0.0 ||
        config.channels == 0 || config.channels > kMaxChannels) {
        return false;
    }

    const double ratio = config.nominalSrcRateHz / config.nominalDstRateHz;
    if (!std::isfinite(ratio) || ratio < 0.05 || ratio > 20.0) {
        return false;
    }

    config_ = config;
    channels_ = config.channels;
    nominalRatio_ = ratio;
    maxTrimRatio_ = std::clamp(
        std::isfinite(config.maxTrimRatio) ? config.maxTrimRatio : 0.01,
        0.0001,
        0.05);
    targetFillFrames_ = std::max<size_t>(config.targetFillFrames, 64u);

    // Derive discrete-time PI gains from desired natural frequency (omega_n) and damping (zeta):
    // Closed-loop plant gain G = nominalSrcRateHz / targetFillFrames_ [1/s]
    // s^2 + (G * Kp) * s + (G * Ki) = s^2 + 2*zeta*omega_n*s + omega_n^2
    const double wn = std::clamp(
        std::isfinite(config.naturalFreqRadPerSec) ? config.naturalFreqRadPerSec : 1.5,
        0.1,
        10.0);
    const double zeta = std::clamp(
        std::isfinite(config.dampingRatio) ? config.dampingRatio : 0.90,
        0.5,
        2.0);
    const double plantGain = config.nominalSrcRateHz / static_cast<double>(targetFillFrames_);
    kp_ = (2.0 * zeta * wn) / plantGain;
    ki_ = (wn * wn) / plantGain;

    // Allocate staging & polyphase LUT once
    staging_.assign(kStagingCapacityFrames * static_cast<size_t>(channels_), 0.0f);
    buildKernelTable(nominalRatio_);

    reset();
    return true;
}

void AsrcResampler::buildKernelTable(double nominalRatio) {
    kernelLut_.assign((kNumPhases + 1u) * kTaps, 0.0f);

    // Anti-aliasing cutoff:
    // - Upsampling (ratio <= 1.0): preserve bandwidth up to ~0.92 * Nyquist.
    // - Downsampling (ratio > 1.0): scale cutoff inversely with ratio to reject images.
    const double fc = std::clamp(
        (nominalRatio > 1.0) ? (0.90 / nominalRatio) : 0.92,
        0.10,
        0.95);

    for (size_t p = 0; p <= kNumPhases; ++p) {
        const double frac = static_cast<double>(p) / static_cast<double>(kNumPhases);
        double row[kTaps];
        double sum = 0.0;
        for (size_t t = 0; t < kTaps; ++t) {
            // Tap t covers index (idx - 3 + t), so distance from (idx + frac) is:
            const double x = (static_cast<double>(t) - static_cast<double>(kLookbackFrames)) - frac;
            // Blackman window over [-4, +4]
            const double u = (x + static_cast<double>(kHalfTaps)) / static_cast<double>(kTaps);
            const double clampedU = std::clamp(u, 0.0, 1.0);
            const double win = 0.42 - 0.5 * std::cos(2.0 * kPi * clampedU) +
                               0.08 * std::cos(4.0 * kPi * clampedU);
            const double h = sinc(fc * x) * win;
            row[t] = h;
            sum += h;
        }
        const double invSum = (std::fabs(sum) > 1e-12) ? (1.0 / sum) : 1.0;
        float* dstRow = kernelLut_.data() + p * kTaps;
        for (size_t t = 0; t < kTaps; ++t) {
            dstRow[t] = static_cast<float>(row[t] * invSum);
        }
    }
}

void AsrcResampler::reset() noexcept {
    if (!staging_.empty()) {
        std::fill(staging_.begin(), staging_.end(), 0.0f);
    }
    // Pre-seed kLookbackFrames zero frames so the first real sample sits at readPos_ = 3.0.
    stagingFrames_ = kLookbackFrames;
    readPos_ = static_cast<double>(kLookbackFrames);

    currentRatio_ = nominalRatio_;
    primed_ = false;
    fillEmaInitialized_ = false;
    fillEma_ = static_cast<double>(targetFillFrames_);
    integralState_ = 0.0;
    fillEmaAlpha_ = 0.1;

    currentGain_ = 1.0f;
    fadeInRemaining_ = kFadeInFrames;
    underrunCount_ = 0;
    totalOutputFrames_ = 0;
}

void AsrcResampler::compactStaging() noexcept {
    if (channels_ == 0) {
        return;
    }
    const size_t idx = static_cast<size_t>(readPos_);
    if (idx <= kLookbackFrames) {
        return;
    }
    const size_t dropFrames = std::min(idx - kLookbackFrames, stagingFrames_);
    if (dropFrames == 0) {
        return;
    }
    const size_t remaining = stagingFrames_ - dropFrames;
    const size_t ch = static_cast<size_t>(channels_);
    if (remaining > 0) {
        std::memmove(
            staging_.data(),
            staging_.data() + dropFrames * ch,
            remaining * ch * sizeof(float));
    }
    stagingFrames_ = remaining;
    readPos_ -= static_cast<double>(dropFrames);
}

size_t AsrcResampler::refillFromRing(SpscAudioRingBuffer& ring, size_t maxFramesToPull) noexcept {
    if (channels_ == 0 || staging_.empty() || maxFramesToPull == 0) {
        return 0;
    }
    if (stagingFrames_ + maxFramesToPull > kStagingCapacityFrames) {
        compactStaging();
    }
    const size_t freeFrames = (stagingFrames_ < kStagingCapacityFrames)
        ? (kStagingCapacityFrames - stagingFrames_)
        : 0u;
    const size_t toPull = std::min(freeFrames, maxFramesToPull);
    if (toPull == 0) {
        return 0;
    }
    const size_t ch = static_cast<size_t>(channels_);
    const size_t got = ring.readFrames(staging_.data() + stagingFrames_ * ch, toPull);
    stagingFrames_ += got;
    return got;
}

void AsrcResampler::interpolateFrame(size_t idx, double frac, float* dst, float gain) const noexcept {
    const double phasePos = std::clamp(frac, 0.0, 0.999999999) * static_cast<double>(kNumPhases);
    const size_t p0 = std::min<size_t>(static_cast<size_t>(phasePos), kNumPhases - 1u);
    const float alpha = static_cast<float>(phasePos - static_cast<double>(p0));

    const float* row0 = kernelLut_.data() + p0 * kTaps;
    const float* row1 = row0 + kTaps;

    float coeffs[kTaps];
    for (size_t t = 0; t < kTaps; ++t) {
        coeffs[t] = row0[t] + alpha * (row1[t] - row0[t]);
    }

    const size_t ch = static_cast<size_t>(channels_);
    const size_t baseFrame = idx - kLookbackFrames;
    const float* basePtr = staging_.data() + baseFrame * ch;

    for (size_t c = 0; c < ch; ++c) {
        float acc = 0.0f;
        for (size_t t = 0; t < kTaps; ++t) {
            acc += coeffs[t] * basePtr[t * ch + c];
        }
        dst[c] = sanitizeSample(acc * gain);
    }
}

bool AsrcResampler::processFromRing(
    SpscAudioRingBuffer& ring,
    float* outInterleaved,
    size_t outFrames,
    float targetGain) noexcept {
    if (!outInterleaved || outFrames == 0 || channels_ == 0 || kernelLut_.empty()) {
        return false;
    }

    const size_t ch = static_cast<size_t>(channels_);
    const float clampedTargetGain = std::isfinite(targetGain)
        ? std::clamp(targetGain, 0.0f, 4.0f)
        : 0.0f;

    // Total unread frames currently buffered (ring + staging lookahead)
    const double stagingQueued = (static_cast<double>(stagingFrames_) > readPos_)
        ? (static_cast<double>(stagingFrames_) - readPos_)
        : 0.0;
    const double totalQueued = static_cast<double>(ring.availableFrames()) + stagingQueued;

    // Priming phase: wait until ring fills to targetFillFrames_ so we have balanced headroom
    // for both USB URB bursts and AAudio callback jitter.
    if (!primed_) {
        if (totalQueued < static_cast<double>(targetFillFrames_)) {
            std::memset(outInterleaved, 0, outFrames * ch * sizeof(float));
            currentGain_ = clampedTargetGain;
            return false;
        }
        primed_ = true;
        fillEma_ = totalQueued;
        fillEmaInitialized_ = true;
        fadeInRemaining_ = kFadeInFrames;
        // Reset staging history cleanly to lookback zeros on prime start
        std::fill(staging_.begin(), staging_.begin() + kLookbackFrames * ch, 0.0f);
        stagingFrames_ = kLookbackFrames;
        readPos_ = static_cast<double>(kLookbackFrames);
    }

    // Measure midpoint fill across this callback cycle so ring occupancy stays symmetrically
    // centered at targetFillFrames_ (rather than peaking at targetFillFrames_ right before pull).
    const double halfBurstIn = 0.5 * static_cast<double>(outFrames) * nominalRatio_;
    const double midQueued = std::max(0.0, totalQueued - halfBurstIn);

    // Update PI fill-level drift controller once per output callback block
    const double dtSec = static_cast<double>(outFrames) / config_.nominalDstRateHz;
    // Smooth out ~4 ms USB URB / AAudio burst sawtooth with ~120 ms EMA time constant
    const double tauSec = 0.12;
    const double emaAlpha = std::clamp(dtSec / (tauSec + dtSec), 0.005, 0.25);
    if (!fillEmaInitialized_) {
        fillEma_ = midQueued;
        fillEmaInitialized_ = true;
    } else {
        fillEma_ += emaAlpha * (midQueued - fillEma_);
    }

    // Positive error = ring is fuller than target -> consume slightly faster (increase ratio)
    const double errNorm = (fillEma_ - static_cast<double>(targetFillFrames_)) /
                           static_cast<double>(targetFillFrames_);
    const double pTerm = kp_ * errNorm;
    double nextIntegral = integralState_ + ki_ * errNorm * dtSec;
    nextIntegral = std::clamp(nextIntegral, -maxTrimRatio_, maxTrimRatio_);
    const double trim = std::clamp(pTerm + nextIntegral, -maxTrimRatio_, maxTrimRatio_);

    // Conditional integration anti-windup: only commit integral when not saturating further
    const bool saturatingHigh = (pTerm + nextIntegral > maxTrimRatio_) && (errNorm > 0.0);
    const bool saturatingLow = (pTerm + nextIntegral < -maxTrimRatio_) && (errNorm < 0.0);
    if (!saturatingHigh && !saturatingLow) {
        integralState_ = nextIntegral;
    }

    currentRatio_ = nominalRatio_ * (1.0 + trim);

    // Produce exactly outFrames output samples (strictly bounded loop)
    for (size_t i = 0; i < outFrames; ++i) {
        const size_t idx = static_cast<size_t>(readPos_);
        if (idx + kLookaheadFrames >= stagingFrames_) {
            compactStaging();
            const size_t remOut = outFrames - i;
            const size_t estInNeeded = static_cast<size_t>(
                std::ceil(static_cast<double>(remOut) * currentRatio_)) + kLookaheadFrames + 2u;
            const size_t curIdx = static_cast<size_t>(readPos_);
            const size_t haveAhead = (stagingFrames_ > curIdx) ? (stagingFrames_ - curIdx) : 0u;
            const size_t pullCount = (estInNeeded > haveAhead) ? (estInNeeded - haveAhead) : 1u;
            refillFromRing(ring, pullCount);
            const size_t updatedIdx = static_cast<size_t>(readPos_);
            if (updatedIdx + kLookaheadFrames >= stagingFrames_) {
                // Underrun: cleanly zero-fill remainder and re-prime on next callbacks
                const size_t remFrames = outFrames - i;
                std::memset(outInterleaved + i * ch, 0, remFrames * ch * sizeof(float));
                ++underrunCount_;
                primed_ = false;
                fillEmaInitialized_ = false;
                fadeInRemaining_ = kFadeInFrames;
                totalOutputFrames_ += i;
                return false;
            }
        }

        const size_t finalIdx = static_cast<size_t>(readPos_);
        const double frac = readPos_ - static_cast<double>(finalIdx);

        currentGain_ += kGainSmoothAlpha * (clampedTargetGain - currentGain_);
        float effectiveGain = currentGain_;
        if (fadeInRemaining_ > 0) {
            const float env = static_cast<float>(kFadeInFrames - fadeInRemaining_) /
                              static_cast<float>(kFadeInFrames);
            effectiveGain *= env;
            --fadeInRemaining_;
        }

        interpolateFrame(finalIdx, frac, outInterleaved + i * ch, effectiveGain);
        readPos_ += currentRatio_;
    }

    if (static_cast<size_t>(readPos_) >= 256u) {
        compactStaging();
    }
    totalOutputFrames_ += outFrames;
    return true;
}

void AsrcResampler::processBlock(
    const float* inInterleaved,
    size_t inFrames,
    float* outInterleaved,
    size_t maxOutFrames,
    size_t& outConsumedInFrames,
    size_t& outProducedFrames) noexcept {
    outConsumedInFrames = 0;
    outProducedFrames = 0;
    if (!outInterleaved || maxOutFrames == 0 || channels_ == 0 || kernelLut_.empty()) {
        return;
    }

    const size_t ch = static_cast<size_t>(channels_);
    const double step = nominalRatio_;

    while (outProducedFrames < maxOutFrames) {
        // Refill staging from caller's input buffer whenever needed
        if (static_cast<size_t>(readPos_) + kLookaheadFrames >= stagingFrames_) {
            compactStaging();
            const size_t freeFrames = (stagingFrames_ < kStagingCapacityFrames)
                ? (kStagingCapacityFrames - stagingFrames_)
                : 0u;
            const size_t availIn = (inInterleaved && outConsumedInFrames < inFrames)
                ? (inFrames - outConsumedInFrames)
                : 0u;
            const size_t toCopy = std::min(freeFrames, availIn);
            if (toCopy > 0) {
                std::memcpy(
                    staging_.data() + stagingFrames_ * ch,
                    inInterleaved + outConsumedInFrames * ch,
                    toCopy * ch * sizeof(float));
                stagingFrames_ += toCopy;
                outConsumedInFrames += toCopy;
            }
        }

        const size_t idx = static_cast<size_t>(readPos_);
        if (idx + kLookaheadFrames >= stagingFrames_) {
            break;
        }
        const double frac = readPos_ - static_cast<double>(idx);
        interpolateFrame(idx, frac, outInterleaved + outProducedFrames * ch, 1.0f);
        readPos_ += step;
        ++outProducedFrames;
    }

    if (static_cast<size_t>(readPos_) >= 256u) {
        compactStaging();
    }
    totalOutputFrames_ += outProducedFrames;
}

size_t AsrcResampler::flushBlock(float* outInterleaved, size_t maxOutFrames) noexcept {
    if (!outInterleaved || maxOutFrames == 0 || channels_ == 0 || kernelLut_.empty()) {
        return 0;
    }
    // Feed kLookaheadFrames zeros to flush the remaining buffered samples cleanly
    float zeros[kLookaheadFrames * kMaxChannels] = {};
    size_t consumed = 0;
    size_t produced = 0;
    processBlock(zeros, kLookaheadFrames, outInterleaved, maxOutFrames, consumed, produced);
    return produced;
}

} // namespace tonex::uac2
