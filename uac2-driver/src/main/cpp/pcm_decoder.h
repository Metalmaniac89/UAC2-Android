#pragma once

#include <cstddef>
#include <cstdint>

namespace tonex::uac2 {

enum class PcmFormat {
    Unknown = 0,
    S16_LE,   // 16-bit signed little-endian (bSubslotSize = 2, bBitResolution = 16)
    S24_3LE,  // 24-bit packed signed little-endian (bSubslotSize = 3, bBitResolution = 24)
    S32_LE,   // 32-bit signed LE, including MSB-aligned 24-in-32 (bSubslotSize = 4, bBitResolution = 24 or 32)
};

// Resolves a UAC2 Format Type I (bSubslotSize, bBitResolution) pair into a supported PcmFormat.
PcmFormat detectPcmFormat(uint8_t subslotSize, uint8_t bitResolution) noexcept;

// Returns byte width per channel sample (0 for Unknown).
size_t bytesPerSample(PcmFormat format) noexcept;

// Returns a human-readable format identifier (e.g. "S32_LE", "S24_3LE", "S16_LE").
const char* pcmFormatName(PcmFormat format) noexcept;

// Decodes interleaved little-endian PCM bytes into normalized [-1.0, +1.0] float32 frames.
// - Truncates any trailing partial-frame bytes safely without reading out of bounds.
// - Never allocates; safe to invoke inside a real-time libusb ISO completion callback.
// - Returns the number of complete frames written to dstInterleaved.
size_t decodePcmToFloat(
    const uint8_t* src,
    size_t srcBytes,
    PcmFormat format,
    uint8_t channels,
    float* dstInterleaved,
    size_t dstMaxFrames) noexcept;

} // namespace tonex::uac2
