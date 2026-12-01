#pragma once

#include "pcm_decoder.h"

#include <cstddef>
#include <cstdint>

namespace tonex::uac2 {

// Encodes normalized [-1.0, +1.0] interleaved float32 audio frames into little-endian PCM bytes.
//
// Supported formats:
// - PcmFormat::S32_LE:
//     - bitResolution == 24: MSB-aligned 24-in-32 signed LE (TONEX Plug format; low byte = 0x00)
//     - otherwise (e.g. 32 or 0): full 32-bit signed LE
// - PcmFormat::S24_3LE: 24-bit packed signed LE
// - PcmFormat::S16_LE:  16-bit signed LE
//
// Guarantees:
// - Zero heap allocations, noexcept; safe to invoke inside a real-time libusb ISO OUT callback.
// - Non-finite samples (NaN, +/-Inf) are sanitized to 0; out-of-range values are clamped to [-1, +1].
// - Never writes past dstMaxBytes; returns the number of complete frames encoded into dst.
size_t encodeFloatToPcm(
    const float* srcInterleaved,
    size_t numFrames,
    PcmFormat format,
    uint8_t channels,
    uint8_t bitResolution,
    uint8_t* dst,
    size_t dstMaxBytes) noexcept;

} // namespace tonex::uac2
