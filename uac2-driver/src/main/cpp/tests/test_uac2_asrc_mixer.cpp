#include "asrc_resampler.h"
#include "spsc_ring_buffer.h"
#include "uac2_mixer.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace tonex::uac2;

namespace {

int gFailures = 0;

void expect(bool cond, const std::string& msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++gFailures;
    }
}

constexpr double kPi = 3.14159265358979323846;

struct SpectralMetrics {
    double sinadDb = 0.0;
    double thdDb = 0.0;
    double fundamentalDb = -200.0;
};

// Computes Hann-windowed DFT SINAD and THD for a single channel of interleaved stereo output.
SpectralMetrics analyzeSineSpectrum(
    const std::vector<float>& interleaved,
    size_t channels,
    size_t channelIndex,
    size_t startFrame,
    size_t fftLen,
    double sampleRateHz,
    double toneFreqHz) {
    std::vector<double> windowed(fftLen, 0.0);
    for (size_t n = 0; n < fftLen; ++n) {
        const double w = 0.5 * (1.0 - std::cos(2.0 * kPi * static_cast<double>(n) /
                                               static_cast<double>(fftLen)));
        windowed[n] = static_cast<double>(interleaved[(startFrame + n) * channels + channelIndex]) * w;
    }

    const size_t half = fftLen / 2;
    const size_t fundBin = static_cast<size_t>(std::llround(toneFreqHz * static_cast<double>(fftLen) / sampleRateHz));

    auto binPower = [&](size_t k) -> double {
        double re = 0.0;
        double im = 0.0;
        const double w = 2.0 * kPi * static_cast<double>(k) / static_cast<double>(fftLen);
        for (size_t n = 0; n < fftLen; ++n) {
            const double angle = w * static_cast<double>(n);
            re += windowed[n] * std::cos(angle);
            im -= windowed[n] * std::sin(angle);
        }
        return re * re + im * im;
    };

    double sigPower = 0.0;
    double noiseDistPower = 0.0;
    double harmonicPower = 0.0;

    for (size_t k = 2; k < half; ++k) {
        const double p = binPower(k);
        // Hann mainlobe spans fundBin +/- 2 bins
        if (k + 2 >= fundBin && k <= fundBin + 2) {
            sigPower += p;
        } else {
            noiseDistPower += p;
            // Track 2nd..5th harmonics
            for (size_t h = 2; h <= 5; ++h) {
                const size_t hBin = fundBin * h;
                if (hBin < half && k + 1 >= hBin && k <= hBin + 1) {
                    harmonicPower += p;
                    break;
                }
            }
        }
    }

    SpectralMetrics m;
    m.sinadDb = 10.0 * std::log10(std::max(sigPower, 1e-30) / std::max(noiseDistPower, 1e-30));
    m.thdDb = 10.0 * std::log10(std::max(harmonicPower, 1e-30) / std::max(sigPower, 1e-30));
    m.fundamentalDb = 10.0 * std::log10(std::max(sigPower, 1e-30));
    return m;
}

void testAsrc60sTonexTo48k() {
    constexpr double kActualSrcRate = 44099.08; // Measured TONEX Plug crystal
    constexpr double kActualDstRate = 48000.00; // Android HAL 48 kHz
    constexpr double kNominalSrcRate = 44100.0;
    constexpr double kNominalDstRate = 48000.0;
    constexpr uint8_t kChannels = 2;
    constexpr size_t kRingCapacity = 2048;
    constexpr size_t kTargetFill = 1024;
    constexpr double kDurationSec = 60.0;
    constexpr double kTickSec = 0.004; // 4 ms bursts (matching 32 HS microframes & 192-frame AAudio bursts)
    constexpr size_t kTotalTicks = static_cast<size_t>(kDurationSec / kTickSec); // 15000 ticks
    constexpr size_t kOutBurstFrames = 192; // 192 / 48000 = exact 4.0 ms
    // Exact integer DFT bin (bin 80 of 4096 @ 48 kHz = 937.5 Hz) for zero spectral leakage
    constexpr double kToneFreqHz = 937.5;

    SpscAudioRingBuffer ring;
    expect(ring.init(kRingCapacity, kChannels), "48k sim: ring init");

    AsrcResampler asrc;
    AsrcResampler::Config cfg;
    cfg.nominalSrcRateHz = kNominalSrcRate;
    cfg.nominalDstRateHz = kNominalDstRate;
    cfg.channels = kChannels;
    cfg.targetFillFrames = kTargetFill;
    cfg.maxTrimRatio = 0.01;
    expect(asrc.init(cfg), "48k sim: asrc init");

    std::vector<float> inBurst(512 * kChannels, 0.0f);
    std::vector<float> outBurst(kOutBurstFrames * kChannels, 0.0f);

    // Capture last 8192 output frames (~170 ms at t ≈ 59.8s) for spectral analysis
    constexpr size_t kCaptureTailFrames = 8192;
    std::vector<float> tailOut;
    tailOut.reserve(kCaptureTailFrames * kChannels);

    double srcFracAccum = 0.0;
    uint64_t srcSampleIndex = 0;
    double minSteadyFill = 1e9;
    double maxSteadyFill = 0.0;
    double sumSteadyFill = 0.0;
    size_t steadyCount = 0;

    for (size_t tick = 0; tick < kTotalTicks; ++tick) {
        srcFracAccum += kActualSrcRate * kTickSec;
        const size_t produceIn = static_cast<size_t>(srcFracAccum);
        srcFracAccum -= static_cast<double>(produceIn);

        for (size_t i = 0; i < produceIn; ++i) {
            const double t = static_cast<double>(srcSampleIndex++) / kActualSrcRate;
            const double phase = 2.0 * kPi * kToneFreqHz * t;
            inBurst[i * 2 + 0] = static_cast<float>(0.8 * std::sin(phase));
            inBurst[i * 2 + 1] = static_cast<float>(0.5 * std::cos(phase));
        }
        ring.writeFrames(inBurst.data(), produceIn);
        const double preFill = static_cast<double>(ring.availableFrames());

        asrc.processFromRing(ring, outBurst.data(), kOutBurstFrames, 1.0f);
        const double postFill = static_cast<double>(ring.availableFrames());

        // Steady-state metrics over last 10 seconds (t = 50..60s)
        if (tick >= kTotalTicks - 2500u) {
            const double fill = 0.5 * (preFill + postFill);
            if (fill < minSteadyFill) minSteadyFill = fill;
            if (fill > maxSteadyFill) maxSteadyFill = fill;
            sumSteadyFill += fill;
            ++steadyCount;
        }

        // Record tail samples near end of 60s soak
        if (tick >= kTotalTicks - 50u) {
            tailOut.insert(tailOut.end(), outBurst.begin(), outBurst.end());
        }
    }

    const double meanSteadyFill = sumSteadyFill / static_cast<double>(steadyCount);
    const double trueRatio = kActualSrcRate / kActualDstRate;
    const double ratioErrPct = std::fabs(asrc.currentRatio() - trueRatio) / trueRatio * 100.0;

    const SpectralMetrics leftSpec = analyzeSineSpectrum(
        tailOut, kChannels, 0, 1024, 4096, kActualDstRate, kToneFreqHz);
    const SpectralMetrics rightSpec = analyzeSineSpectrum(
        tailOut, kChannels, 1, 1024, 4096, kActualDstRate, kToneFreqHz);

    std::cout << "[ASRC 44099.08->48000 60s] meanFill=" << meanSteadyFill
              << " [" << minSteadyFill << "," << maxSteadyFill << "]"
              << " ratioErr=" << ratioErrPct << "%"
              << " L_SINAD=" << leftSpec.sinadDb << "dB L_THD=" << leftSpec.thdDb << "dB"
              << " R_SINAD=" << rightSpec.sinadDb << "dB R_THD=" << rightSpec.thdDb << "dB"
              << " overruns=" << ring.overrunEvents()
              << " underruns=" << asrc.underrunCount() << "\n";

    expect(ring.overrunEvents() == 0, "48k sim: zero ring overruns over 60s");
    expect(asrc.underrunCount() == 0, "48k sim: zero ASRC underruns over 60s");
    expect(asrc.isPrimed(), "48k sim: remains primed");
    expect(std::fabs(meanSteadyFill - static_cast<double>(kTargetFill)) < 40.0,
           "48k sim: steady-state mean fill converged near 1024");
    expect(minSteadyFill > 900.0 && maxSteadyFill < 1150.0,
           "48k sim: steady-state fill tightly bounded around midpoint");
    expect(ratioErrPct < 0.05, "48k sim: pitch/ratio drift < 0.05%");
    expect(leftSpec.sinadDb > 75.0, "48k sim: left channel SINAD > 75 dB");
    expect(rightSpec.sinadDb > 75.0, "48k sim: right channel SINAD > 75 dB");
    expect(leftSpec.thdDb < -80.0, "48k sim: left channel THD < -80 dB");
    expect(rightSpec.thdDb < -80.0, "48k sim: right channel THD < -80 dB");
}

void testAsrc60sTonexTo44103() {
    constexpr double kActualSrcRate = 44099.08;
    constexpr double kActualDstRate = 44103.50; // ~100 ppm faster consumer oscillator
    constexpr uint8_t kChannels = 2;
    constexpr size_t kRingCapacity = 2048;
    constexpr size_t kTargetFill = 1024;
    constexpr double kDurationSec = 60.0;
    constexpr double kTickSec = 0.004;
    constexpr size_t kTotalTicks = static_cast<size_t>(kDurationSec / kTickSec);

    SpscAudioRingBuffer ring;
    expect(ring.init(kRingCapacity, kChannels), "44.1k drift sim: ring init");

    AsrcResampler asrc;
    AsrcResampler::Config cfg;
    cfg.nominalSrcRateHz = 44100.0;
    cfg.nominalDstRateHz = 44100.0;
    cfg.channels = kChannels;
    cfg.targetFillFrames = kTargetFill;
    cfg.maxTrimRatio = 0.01;
    expect(asrc.init(cfg), "44.1k drift sim: asrc init");

    std::vector<float> inBurst(512 * kChannels, 0.0f);
    std::vector<float> outBurst(512 * kChannels, 0.0f);

    double srcFracAccum = 0.0;
    double dstFracAccum = 0.0;
    uint64_t srcIdx = 0;
    double sumSteadyFill = 0.0;
    size_t steadyCount = 0;

    for (size_t tick = 0; tick < kTotalTicks; ++tick) {
        srcFracAccum += kActualSrcRate * kTickSec;
        const size_t produceIn = static_cast<size_t>(srcFracAccum);
        srcFracAccum -= static_cast<double>(produceIn);

        for (size_t i = 0; i < produceIn; ++i) {
            const float s = static_cast<float>(0.6 * std::sin(2.0 * kPi * 440.0 * static_cast<double>(srcIdx++) / kActualSrcRate));
            inBurst[i * 2 + 0] = s;
            inBurst[i * 2 + 1] = -s;
        }
        ring.writeFrames(inBurst.data(), produceIn);
        const double preFill = static_cast<double>(ring.availableFrames());

        dstFracAccum += kActualDstRate * kTickSec;
        const size_t pullOut = static_cast<size_t>(dstFracAccum);
        dstFracAccum -= static_cast<double>(pullOut);

        asrc.processFromRing(ring, outBurst.data(), pullOut, 1.0f);
        const double postFill = static_cast<double>(ring.availableFrames());

        if (tick >= kTotalTicks - 2500u) {
            sumSteadyFill += 0.5 * (preFill + postFill);
            ++steadyCount;
        }
    }

    const double meanFill = sumSteadyFill / static_cast<double>(steadyCount);
    const double trueRatio = kActualSrcRate / kActualDstRate;
    const double ratioErrPct = std::fabs(asrc.currentRatio() - trueRatio) / trueRatio * 100.0;

    std::cout << "[ASRC 44099.08->44103.50 60s] meanFill=" << meanFill
              << " ratioErr=" << ratioErrPct << "%"
              << " overruns=" << ring.overrunEvents()
              << " underruns=" << asrc.underrunCount() << "\n";

    expect(ring.overrunEvents() == 0, "44.1k drift sim: zero overruns");
    expect(asrc.underrunCount() == 0, "44.1k drift sim: zero underruns");
    expect(std::fabs(meanFill - static_cast<double>(kTargetFill)) < 40.0,
           "44.1k drift sim: mean fill converged near 1024");
    expect(ratioErrPct < 0.05, "44.1k drift sim: pitch/ratio drift < 0.05%");
}

void testAsrcDownsample48kTo44100() {
    AsrcResampler resampler;
    AsrcResampler::Config cfg;
    cfg.nominalSrcRateHz = 48000.0;
    cfg.nominalDstRateHz = 44100.0;
    cfg.channels = 2;
    expect(resampler.init(cfg), "48k->44.1k downsample init");

    // 1 second of coherent sine @ 48 kHz (exact bin 93 of 4096 @ 44100 Hz ≈ 1001.29 Hz)
    constexpr size_t kInTotal = 48000;
    constexpr double kDownToneHz = 93.0 * 44100.0 / 4096.0;
    std::vector<float> in(kInTotal * 2);
    for (size_t i = 0; i < kInTotal; ++i) {
        const float v = static_cast<float>(0.7 * std::sin(2.0 * kPi * kDownToneHz * static_cast<double>(i) / 48000.0));
        in[i * 2 + 0] = v;
        in[i * 2 + 1] = v;
    }

    std::vector<float> out;
    out.reserve(45000 * 2);
    std::vector<float> outChunk(512 * 2);

    size_t inOffset = 0;
    for (size_t iter = 0; iter < 500 && inOffset < kInTotal; ++iter) {
        const size_t chunkIn = std::min<size_t>(256, kInTotal - inOffset);
        size_t consumed = 0;
        size_t produced = 0;
        resampler.processBlock(
            in.data() + inOffset * 2,
            chunkIn,
            outChunk.data(),
            512,
            consumed,
            produced);
        inOffset += consumed;
        out.insert(out.end(), outChunk.begin(), outChunk.begin() + static_cast<ptrdiff_t>(produced * 2));
        if (consumed == 0 && produced == 0) {
            break;
        }
    }
    const size_t flushed = resampler.flushBlock(outChunk.data(), 512);
    out.insert(out.end(), outChunk.begin(), outChunk.begin() + static_cast<ptrdiff_t>(flushed * 2));

    const size_t outFrames = out.size() / 2;
    expect(outFrames >= 44080 && outFrames <= 44120,
           "48k->44.1k downsample output frame count ≈ 44100 (got " + std::to_string(outFrames) + ")");

    const SpectralMetrics spec = analyzeSineSpectrum(out, 2, 0, 10000, 4096, 44100.0, kDownToneHz);
    std::cout << "[ASRC 48k->44.1k downsample] outFrames=" << outFrames
              << " SINAD=" << spec.sinadDb << "dB THD=" << spec.thdDb << "dB\n";
    expect(spec.sinadDb > 75.0, "48k->44.1k downsample SINAD > 75 dB");
}

void testAsrcBoundsNanAndUnderrunRecovery() {
    AsrcResampler bad;
    AsrcResampler::Config badCfg;
    badCfg.nominalSrcRateHz = 0.0;
    expect(!bad.init(badCfg), "ASRC rejects 0 Hz src rate");
    badCfg.nominalSrcRateHz = 44100.0;
    badCfg.channels = 0;
    expect(!bad.init(badCfg), "ASRC rejects 0 channels");
    badCfg.channels = 9;
    expect(!bad.init(badCfg), "ASRC rejects >8 channels");

    SpscAudioRingBuffer ring;
    expect(ring.init(256, 2), "bounds test: ring init");

    AsrcResampler asrc;
    AsrcResampler::Config cfg;
    cfg.nominalSrcRateHz = 44100.0;
    cfg.nominalDstRateHz = 48000.0;
    cfg.channels = 2;
    cfg.targetFillFrames = 128;
    expect(asrc.init(cfg), "bounds test: asrc init");

    // Feed NaN, Inf, and out-of-range values
    std::vector<float> dirty(200 * 2, 0.0f);
    for (size_t i = 0; i < 200; ++i) {
        if (i % 5 == 0) dirty[i * 2] = std::numeric_limits<float>::quiet_NaN();
        else if (i % 5 == 1) dirty[i * 2] = std::numeric_limits<float>::infinity();
        else if (i % 5 == 2) dirty[i * 2] = -std::numeric_limits<float>::infinity();
        else dirty[i * 2] = 5.0f;
        dirty[i * 2 + 1] = -3.0f;
    }
    ring.writeFrames(dirty.data(), 200);

    std::vector<float> out(128 * 2, 0.0f);
    const bool ok = asrc.processFromRing(ring, out.data(), 128, 1.0f);
    expect(ok, "bounds test: primed and processed dirty buffer");
    bool allFiniteClamped = true;
    for (float s : out) {
        if (!std::isfinite(s) || s < -1.0f || s > 1.0f) {
            allFiniteClamped = false;
            break;
        }
    }
    expect(allFiniteClamped, "bounds test: all outputs finite and clamped in [-1, 1]");

    // Trigger deliberate underrun by pulling without refilling
    bool triggeredUnderrun = false;
    for (int i = 0; i < 5; ++i) {
        if (!asrc.processFromRing(ring, out.data(), 128, 1.0f) && asrc.underrunCount() > 0) {
            triggeredUnderrun = true;
            break;
        }
    }
    expect(triggeredUnderrun, "bounds test: deliberate underrun detected cleanly");
    expect(!asrc.isPrimed(), "bounds test: enters re-prime state after underrun");

    // Refill and confirm clean re-prime
    std::vector<float> clean(160 * 2, 0.25f);
    ring.writeFrames(clean.data(), 160);
    expect(asrc.processFromRing(ring, out.data(), 64, 0.5f), "bounds test: re-primes cleanly after refill");
    expect(asrc.isPrimed(), "bounds test: primed == true after recovery");
}

void testUac2MixerMathAndRangeParsing() {
    // 1. 1/256 dB fixed-point conversions
    expect(std::fabs(uac2VolumeRawToDb(0x0000) - 0.0f) < 1e-6f, "0x0000 -> 0.0 dB");
    expect(std::fabs(uac2VolumeRawToDb(static_cast<int16_t>(-1536)) - (-6.0f)) < 1e-6f, "-1536 -> -6.0 dB");
    expect(std::fabs(uac2VolumeRawToDb(static_cast<int16_t>(3200)) - 12.5f) < 1e-6f, "+3200 -> +12.5 dB");
    expect(std::fabs(uac2VolumeRawToDb(kUac2VolumeSilenceRaw) - (-128.0f)) < 1e-6f, "0x8000 -> -128.0 dB");

    expect(uac2VolumeDbToRaw(0.0f) == 0, "0.0 dB -> 0");
    expect(uac2VolumeDbToRaw(-6.0f) == -1536, "-6.0 dB -> -1536");
    expect(uac2VolumeDbToRaw(12.5f) == 3200, "+12.5 dB -> +3200");
    expect(uac2VolumeDbToRaw(-200.0f) == kUac2VolumeMinFiniteRaw, "-200 dB clamps to 0x8001");
    expect(uac2VolumeDbToRaw(200.0f) == kUac2VolumeMaxRaw, "+200 dB clamps to 0x7FFF");
    expect(uac2VolumeDbToRaw(std::numeric_limits<float>::quiet_NaN()) == 0, "NaN -> 0");
    expect(uac2VolumeDbToRaw(-std::numeric_limits<float>::infinity()) == kUac2VolumeMinFiniteRaw, "-Inf -> 0x8001");

    // 2. Single sub-range parsing: [-64.0 dB .. 0.0 dB], step 0.5 dB (res = 128)
    // -64 * 256 = -16384 = 0xC000, 0 = 0x0000, +128 = 0x0080
    const uint8_t singleRange[] = {
        0x01, 0x00, // wNumSubRanges = 1
        0x00, 0xC0, // dMIN = -16384 (-64.0 dB)
        0x00, 0x00, // dMAX = 0 (0.0 dB)
        0x80, 0x00, // dRES = 128 (0.5 dB)
    };
    std::vector<Uac2VolumeSubRange> ranges;
    expect(parseUac2VolumeRangeResponse(singleRange, sizeof(singleRange), ranges),
           "parse single sub-range succeeds");
    expect(ranges.size() == 1, "single sub-range count == 1");
    expect(ranges[0].minRaw == -16384 && ranges[0].maxRaw == 0 && ranges[0].resRaw == 128,
           "single sub-range values exact");

    float minDb = 0.0f, maxDb = 0.0f, resDb = 0.0f;
    summarizeUac2VolumeRanges(ranges, minDb, maxDb, resDb);
    expect(std::fabs(minDb - (-64.0f)) < 1e-4f, "summary minDb == -64.0");
    expect(std::fabs(maxDb - 0.0f) < 1e-4f, "summary maxDb == 0.0");
    expect(std::fabs(resDb - 0.5f) < 1e-4f, "summary resDb == 0.5");

    // Clamping & 0.5 dB step quantization
    expect(clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(-80.0f), ranges) == -16384,
           "clamp below min -> -64.0 dB");
    expect(clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(+6.0f), ranges) == 0,
           "clamp above max -> 0.0 dB");
    // -10.2 dB -> nearest 0.5 dB step is -10.0 dB (-2560)
    expect(clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(-10.2f), ranges) == -2560,
           "-10.2 dB quantizes to -10.0 dB");
    // -10.3 dB -> nearest 0.5 dB step is -10.5 dB (-2688)
    expect(clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(-10.3f), ranges) == -2688,
           "-10.3 dB quantizes to -10.5 dB");

    // 3. Multi-subrange & invalid/truncated handling
    const uint8_t multiRange[] = {
        0x02, 0x00, // 2 sub-ranges
        0x00, 0xE0, 0x00, 0xF0, 0x00, 0x01, // [-32.0 .. -16.0], res 1.0 dB
        0x00, 0xF8, 0x00, 0x00, 0x80, 0x00, // [-8.0 .. 0.0], res 0.5 dB
    };
    expect(parseUac2VolumeRangeResponse(multiRange, sizeof(multiRange), ranges),
           "parse multi sub-range succeeds");
    expect(ranges.size() == 2, "multi sub-range count == 2");
    // -10.0 dB is closer to -8.0 dB (dist 2 dB) than -16.0 dB (dist 6 dB)
    expect(clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(-10.0f), ranges) == -2048,
           "-10.0 dB snaps to closer sub-range boundary (-8.0 dB)");

    const uint8_t truncated[] = {0x01, 0x00, 0x00, 0xC0};
    expect(!parseUac2VolumeRangeResponse(truncated, sizeof(truncated), ranges),
           "truncated RANGE response rejected");

    // 3b. Singleton 0x8000 (-inf silence) sub-range alongside finite [-64..0 dB] sub-range
    const uint8_t silencePlusFinite[] = {
        0x02, 0x00,
        0x00, 0x80, 0x00, 0x80, 0x00, 0x00, // {0x8000, 0x8000, 0} silence sentinel
        0x00, 0xC0, 0x00, 0x00, 0x80, 0x00, // [-64.0 .. 0.0], res 0.5 dB
    };
    expect(parseUac2VolumeRangeResponse(silencePlusFinite, sizeof(silencePlusFinite), ranges),
           "parse silence+finite sub-ranges succeeds");
    summarizeUac2VolumeRanges(ranges, minDb, maxDb, resDb);
    expect(std::fabs(minDb - (-64.0f)) < 1e-4f, "silence+finite summary minDb ignores singleton 0x8000");
    expect(std::fabs(maxDb - 0.0f) < 1e-4f, "silence+finite summary maxDb == 0.0");
    expect(std::fabs(resDb - 0.5f) < 1e-4f, "silence+finite summary resDb == 0.5");

    // 4. JSON serialization sanity
    Uac2HardwareMixerInfo info;
    info.capture.available = true;
    info.capture.featureUnitId = 2;
    info.capture.channels = 2;
    info.capture.muteWritable = true;
    info.capture.volumeWritable = true;
    info.capture.softwareFallback = true;
    info.capture.minDb = -60.0f;
    info.capture.maxDb = 6.0f;
    info.capture.resDb = 0.5f;
    info.capture.currentDb = -6.0f;
    const std::string json = toHardwareMixerJson(info);
    expect(json.find("\"featureUnitId\":2") != std::string::npos, "JSON contains capture FU 2");
    expect(json.find("\"softwareFallback\":true") != std::string::npos, "JSON contains softwareFallback=true");
    expect(json.find("\"currentDb\":-6.0000") != std::string::npos, "JSON contains -6.0000 dB");

    // 5. Software DSP linear gain conversion
    expect(std::fabs(uac2DbToLinearGain(0.0f, false) - 1.0f) < 1e-5f, "0 dB unmuted -> 1.0");
    expect(std::fabs(uac2DbToLinearGain(-6.0f, false) - 0.501187f) < 1e-3f, "-6 dB unmuted -> ~0.501");
    expect(uac2DbToLinearGain(0.0f, true) == 0.0f, "muted -> 0.0");
    expect(uac2DbToLinearGain(-100.0f, false) == 0.0f, "<= -96 dB -> 0.0");
    expect(uac2DbToLinearGain(std::numeric_limits<float>::quiet_NaN(), false) == 0.0f, "NaN -> 0.0");
}

void testAsrc60sLowLatency1024Ring() {
    constexpr double kActualSrcRate = 44099.08;
    constexpr double kActualDstRate = 48000.00;
    constexpr uint8_t kChannels = 2;
    constexpr size_t kRingCapacity = 1024;
    constexpr size_t kTargetFill = 512;
    constexpr double kTickSec = 0.004;
    constexpr size_t kTotalTicks = 15000; // 60s
    constexpr size_t kOutBurstFrames = 192;
    constexpr double kToneFreqHz = 937.5;

    SpscAudioRingBuffer ring;
    expect(ring.init(kRingCapacity, kChannels), "low-lat 1024 ring init");

    AsrcResampler asrc;
    AsrcResampler::Config cfg;
    cfg.nominalSrcRateHz = 44100.0;
    cfg.nominalDstRateHz = 48000.0;
    cfg.channels = kChannels;
    cfg.targetFillFrames = kTargetFill;
    cfg.maxTrimRatio = 0.01;
    expect(asrc.init(cfg), "low-lat 1024 asrc init");

    std::vector<float> inBurst(512 * kChannels, 0.0f);
    std::vector<float> outBurst(kOutBurstFrames * kChannels, 0.0f);
    std::vector<float> tailOut;
    tailOut.reserve(8192 * kChannels);

    double srcFrac = 0.0;
    uint64_t srcIdx = 0;
    double sumFill = 0.0;
    size_t steadyCount = 0;

    for (size_t tick = 0; tick < kTotalTicks; ++tick) {
        srcFrac += kActualSrcRate * kTickSec;
        const size_t nIn = static_cast<size_t>(srcFrac);
        srcFrac -= static_cast<double>(nIn);
        for (size_t i = 0; i < nIn; ++i) {
            const double t = static_cast<double>(srcIdx++) / kActualSrcRate;
            const float v = static_cast<float>(0.8 * std::sin(2.0 * kPi * kToneFreqHz * t));
            inBurst[i * 2] = v;
            inBurst[i * 2 + 1] = v;
        }
        ring.writeFrames(inBurst.data(), nIn);
        const double preFill = static_cast<double>(ring.availableFrames());
        asrc.processFromRing(ring, outBurst.data(), kOutBurstFrames, 1.0f);
        const double postFill = static_cast<double>(ring.availableFrames());
        if (tick >= kTotalTicks - 2500u) {
            sumFill += 0.5 * (preFill + postFill);
            ++steadyCount;
        }
        if (tick >= kTotalTicks - 50u) {
            tailOut.insert(tailOut.end(), outBurst.begin(), outBurst.end());
        }
    }

    const double meanFill = sumFill / static_cast<double>(steadyCount);
    const SpectralMetrics spec = analyzeSineSpectrum(tailOut, kChannels, 0, 1024, 4096, kActualDstRate, kToneFreqHz);
    std::cout << "[ASRC low-lat 1024-ring 60s] meanFill=" << meanFill
              << " SINAD=" << spec.sinadDb << "dB overruns=" << ring.overrunEvents()
              << " underruns=" << asrc.underrunCount() << "\n";
    expect(ring.overrunEvents() == 0, "low-lat 1024 ring: 0 overruns");
    expect(asrc.underrunCount() == 0, "low-lat 1024 ring: 0 underruns");
    expect(std::fabs(meanFill - static_cast<double>(kTargetFill)) < 40.0, "low-lat 1024 ring: locked near 512");
    expect(spec.sinadDb > 75.0, "low-lat 1024 ring: SINAD > 75 dB");
}

void testAsrc60sBluetoothLargeBurst960() {
    // Simulates a Bluetooth A2DP HAL opening with framesPerBurst = 960 @ 48 kHz (20 ms)
    // pulling 882 input frames per callback against 4 ms USB HS URB deliveries (176f/tick).
    // With 4096-frame monitor ring and dynamic targetFill = ceil(960*44100/48000) + 177 + 128 = 1187:
    // verifies 0 underruns, 0 overruns, locked fill, and >75 dB SINAD.
    constexpr double kActualSrcRate = 44099.08;
    constexpr double kActualDstRate = 48000.00;
    constexpr uint8_t kChannels = 2;
    constexpr size_t kRingCapacity = 4096;
    constexpr size_t kTargetFill = 1187;
    constexpr double kUsbTickSec = 0.004; // 4 ms USB HS URB
    constexpr size_t kTotalUsbTicks = 15000; // 60s
    constexpr size_t kBtBurstFrames = 960; // 20 ms @ 48 kHz (every 5 USB ticks)
    constexpr double kToneFreqHz = 937.5;

    SpscAudioRingBuffer ring;
    expect(ring.init(kRingCapacity, kChannels), "BT 960-burst sim: ring init");

    AsrcResampler asrc;
    AsrcResampler::Config cfg;
    cfg.nominalSrcRateHz = 44100.0;
    cfg.nominalDstRateHz = 48000.0;
    cfg.channels = kChannels;
    cfg.targetFillFrames = kTargetFill;
    cfg.maxTrimRatio = 0.01;
    expect(asrc.init(cfg), "BT 960-burst sim: asrc init");

    std::vector<float> inBurst(512 * kChannels, 0.0f);
    std::vector<float> outBurst(kBtBurstFrames * kChannels, 0.0f);
    std::vector<float> tailOut;
    tailOut.reserve(9600 * kChannels);

    double srcFrac = 0.0;
    uint64_t srcIdx = 0;
    double sumFill = 0.0;
    size_t steadyCount = 0;

    for (size_t tick = 0; tick < kTotalUsbTicks; ++tick) {
        srcFrac += kActualSrcRate * kUsbTickSec;
        const size_t nIn = static_cast<size_t>(srcFrac);
        srcFrac -= static_cast<double>(nIn);
        for (size_t i = 0; i < nIn; ++i) {
            const double t = static_cast<double>(srcIdx++) / kActualSrcRate;
            const float v = static_cast<float>(0.8 * std::sin(2.0 * kPi * kToneFreqHz * t));
            inBurst[i * 2] = v;
            inBurst[i * 2 + 1] = v;
        }
        ring.writeFrames(inBurst.data(), nIn);

        // Pull 960 output frames every 20 ms (every 5 USB ticks)
        if ((tick % 5u) == 4u) {
            const double preFill = static_cast<double>(ring.availableFrames());
            asrc.processFromRing(ring, outBurst.data(), kBtBurstFrames, 1.0f);
            const double postFill = static_cast<double>(ring.availableFrames());
            if (tick >= kTotalUsbTicks - 2500u) {
                sumFill += 0.5 * (preFill + postFill);
                ++steadyCount;
            }
            if (tick >= kTotalUsbTicks - 50u) {
                tailOut.insert(tailOut.end(), outBurst.begin(), outBurst.end());
            }
        }
    }

    const double meanFill = sumFill / static_cast<double>(steadyCount);
    const SpectralMetrics spec = analyzeSineSpectrum(tailOut, kChannels, 0, 1024, 4096, kActualDstRate, kToneFreqHz);
    std::cout << "[ASRC BT 960f-burst 4096-ring 60s] meanFill=" << meanFill
              << " SINAD=" << spec.sinadDb << "dB overruns=" << ring.overrunEvents()
              << " underruns=" << asrc.underrunCount() << "\n";
    expect(ring.overrunEvents() == 0, "BT 960-burst sim: 0 overruns");
    expect(asrc.underrunCount() == 0, "BT 960-burst sim: 0 underruns");
    expect(asrc.isPrimed(), "BT 960-burst sim: remains primed");
    expect(std::fabs(meanFill - static_cast<double>(kTargetFill)) < 80.0, "BT 960-burst sim: locked near target");
    expect(spec.sinadDb > 75.0, "BT 960-burst sim: SINAD > 75 dB");
}

} // namespace

int main() {
    testAsrc60sTonexTo48k();
    testAsrc60sTonexTo44103();
    testAsrc60sLowLatency1024Ring();
    testAsrc60sBluetoothLargeBurst960();
    testAsrcDownsample48kTo44100();
    testAsrcBoundsNanAndUnderrunRecovery();
    testUac2MixerMathAndRangeParsing();

    if (gFailures == 0) {
        std::cout << "ALL ASRC & MIXER TESTS PASSED.\n";
        return 0;
    }
    std::cerr << gFailures << " TEST(S) FAILED.\n";
    return 1;
}
