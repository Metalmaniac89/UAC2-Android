#include "pcm_encoder.h"

#include <algorithm>
#include <cmath>

namespace tonex::uac2 {

namespace {

inline float sanitizeAndClamp(float sample) noexcept {
    if (!std::isfinite(sample)) {
        return 0.0f;
    }
    return std::clamp(sample, -1.0f, 1.0f);
}

} // namespace

size_t encodeFloatToPcm(
    const float* srcInterleaved,
    size_t numFrames,
    PcmFormat format,
    uint8_t channels,
    uint8_t bitResolution,
    uint8_t* dst,
    size_t dstMaxBytes) noexcept {
    if (!srcInterleaved || !dst || numFrames == 0u || channels == 0u || dstMaxBytes == 0u) {
        return 0u;
    }

    const size_t sampleBytes = bytesPerSample(format);
    if (sampleBytes == 0u) {
        return 0u;
    }

    const size_t frameBytes = sampleBytes * static_cast<size_t>(channels);
    if (frameBytes == 0u || dstMaxBytes < frameBytes) {
        return 0u;
    }

    const size_t maxFramesByDst = dstMaxBytes / frameBytes;
    const size_t framesToEncode = std::min(numFrames, maxFramesByDst);
    const size_t totalSamples = framesToEncode * static_cast<size_t>(channels);

    uint8_t* p = dst;
    switch (format) {
        case PcmFormat::S32_LE: {
            if (bitResolution == 24u) {
                // MSB-aligned 24-in-32 S32_LE (bits 31..8 payload, bits 7..0 zero)
                for (size_t i = 0; i < totalSamples; ++i, p += 4) {
                    const float clamped = sanitizeAndClamp(srcInterleaved[i]);
                    const int64_t q24 = std::clamp<int64_t>(
                        static_cast<int64_t>(std::llround(static_cast<double>(clamped) * 8388608.0)),
                        -8388608LL,
                        8388607LL);
                    const uint32_t u32 = static_cast<uint32_t>(static_cast<int32_t>(q24)) << 8;
                    p[0] = static_cast<uint8_t>(u32 & 0xFFu);
                    p[1] = static_cast<uint8_t>((u32 >> 8) & 0xFFu);
                    p[2] = static_cast<uint8_t>((u32 >> 16) & 0xFFu);
                    p[3] = static_cast<uint8_t>((u32 >> 24) & 0xFFu);
                }
            } else {
                // Full 32-bit signed LE
                for (size_t i = 0; i < totalSamples; ++i, p += 4) {
                    const float clamped = sanitizeAndClamp(srcInterleaved[i]);
                    const int64_t q32 = std::clamp<int64_t>(
                        static_cast<int64_t>(std::llround(static_cast<double>(clamped) * 2147483648.0)),
                        -2147483648LL,
                        2147483647LL);
                    const uint32_t u32 = static_cast<uint32_t>(static_cast<int32_t>(q32));
                    p[0] = static_cast<uint8_t>(u32 & 0xFFu);
                    p[1] = static_cast<uint8_t>((u32 >> 8) & 0xFFu);
                    p[2] = static_cast<uint8_t>((u32 >> 16) & 0xFFu);
                    p[3] = static_cast<uint8_t>((u32 >> 24) & 0xFFu);
                }
            }
            break;
        }
        case PcmFormat::S24_3LE: {
            for (size_t i = 0; i < totalSamples; ++i, p += 3) {
                const float clamped = sanitizeAndClamp(srcInterleaved[i]);
                const int64_t q24 = std::clamp<int64_t>(
                    static_cast<int64_t>(std::llround(static_cast<double>(clamped) * 8388608.0)),
                    -8388608LL,
                    8388607LL);
                const uint32_t u24 = static_cast<uint32_t>(static_cast<int32_t>(q24));
                p[0] = static_cast<uint8_t>(u24 & 0xFFu);
                p[1] = static_cast<uint8_t>((u24 >> 8) & 0xFFu);
                p[2] = static_cast<uint8_t>((u24 >> 16) & 0xFFu);
            }
            break;
        }
        case PcmFormat::S16_LE: {
            for (size_t i = 0; i < totalSamples; ++i, p += 2) {
                const float clamped = sanitizeAndClamp(srcInterleaved[i]);
                const long q16 = std::clamp<long>(
                    std::lround(clamped * 32768.0f),
                    -32768L,
                    32767L);
                const uint16_t u16 = static_cast<uint16_t>(static_cast<int16_t>(q16));
                p[0] = static_cast<uint8_t>(u16 & 0xFFu);
                p[1] = static_cast<uint8_t>((u16 >> 8) & 0xFFu);
            }
            break;
        }
        case PcmFormat::Unknown:
        default:
            return 0u;
    }

    return framesToEncode;
}

} // namespace tonex::uac2
