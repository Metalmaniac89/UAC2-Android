#include "pcm_decoder.h"

#include <algorithm>

namespace tonex::uac2 {

namespace {

// Exact IEEE-754 power-of-two scaling constants.
constexpr float kScaleInt16 = 1.0f / 32768.0f;       // 2^-15
constexpr float kScaleInt32 = 1.0f / 2147483648.0f;  // 2^-31

} // namespace

PcmFormat detectPcmFormat(uint8_t subslotSize, uint8_t bitResolution) noexcept {
    if (subslotSize == 4 && (bitResolution == 24 || bitResolution == 32)) {
        return PcmFormat::S32_LE;
    }
    if (subslotSize == 3 && bitResolution == 24) {
        return PcmFormat::S24_3LE;
    }
    if (subslotSize == 2 && bitResolution == 16) {
        return PcmFormat::S16_LE;
    }
    return PcmFormat::Unknown;
}

size_t bytesPerSample(PcmFormat format) noexcept {
    switch (format) {
        case PcmFormat::S16_LE: return 2u;
        case PcmFormat::S24_3LE: return 3u;
        case PcmFormat::S32_LE: return 4u;
        case PcmFormat::Unknown:
        default:
            return 0u;
    }
}

const char* pcmFormatName(PcmFormat format) noexcept {
    switch (format) {
        case PcmFormat::S16_LE: return "S16_LE";
        case PcmFormat::S24_3LE: return "S24_3LE";
        case PcmFormat::S32_LE: return "S32_LE";
        case PcmFormat::Unknown:
        default:
            return "UNKNOWN";
    }
}

size_t decodePcmToFloat(
    const uint8_t* src,
    size_t srcBytes,
    PcmFormat format,
    uint8_t channels,
    float* dstInterleaved,
    size_t dstMaxFrames) noexcept {
    if (!src || !dstInterleaved || channels == 0 || dstMaxFrames == 0) {
        return 0u;
    }

    const size_t sampleBytes = bytesPerSample(format);
    if (sampleBytes == 0u) {
        return 0u;
    }

    const size_t frameBytes = sampleBytes * static_cast<size_t>(channels);
    if (frameBytes == 0u || srcBytes < frameBytes) {
        return 0u;
    }

    const size_t availableFrames = srcBytes / frameBytes;
    const size_t framesToDecode = std::min(availableFrames, dstMaxFrames);
    const size_t totalSamples = framesToDecode * static_cast<size_t>(channels);

    const uint8_t* p = src;
    switch (format) {
        case PcmFormat::S32_LE: {
            for (size_t i = 0; i < totalSamples; ++i, p += 4) {
                const uint32_t raw =
                    static_cast<uint32_t>(p[0]) |
                    (static_cast<uint32_t>(p[1]) << 8) |
                    (static_cast<uint32_t>(p[2]) << 16) |
                    (static_cast<uint32_t>(p[3]) << 24);
                const int32_t s = static_cast<int32_t>(raw);
                dstInterleaved[i] = static_cast<float>(s) * kScaleInt32;
            }
            break;
        }
        case PcmFormat::S24_3LE: {
            for (size_t i = 0; i < totalSamples; ++i, p += 3) {
                // Place 24-bit LE sample in upper 24 bits of int32_t to sign-extend cleanly,
                // then scale by 2^-31 (identical to sign-extended 24-bit * 2^-23).
                const uint32_t raw =
                    (static_cast<uint32_t>(p[0]) << 8) |
                    (static_cast<uint32_t>(p[1]) << 16) |
                    (static_cast<uint32_t>(p[2]) << 24);
                const int32_t s = static_cast<int32_t>(raw);
                dstInterleaved[i] = static_cast<float>(s) * kScaleInt32;
            }
            break;
        }
        case PcmFormat::S16_LE: {
            for (size_t i = 0; i < totalSamples; ++i, p += 2) {
                const uint32_t raw =
                    static_cast<uint32_t>(p[0]) |
                    (static_cast<uint32_t>(p[1]) << 8);
                const int16_t s = static_cast<int16_t>(static_cast<uint16_t>(raw));
                dstInterleaved[i] = static_cast<float>(s) * kScaleInt16;
            }
            break;
        }
        case PcmFormat::Unknown:
        default:
            return 0u;
    }

    return framesToDecode;
}

} // namespace tonex::uac2
