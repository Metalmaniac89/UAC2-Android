#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace tonex::uac2 {

constexpr size_t kWavHeaderBytes = 44u;

enum class WavSampleFormat {
    Pcm16,   // 16-bit signed PCM (wFormatTag = 1)
    Pcm24,   // 24-bit signed packed PCM (wFormatTag = 1)
    Float32, // 32-bit IEEE float (wFormatTag = 3)
};

// Builds a standard 44-byte RIFF/WAVE header (RIFF + fmt  + data chunks).
// Returns false on invalid parameters (zero sample rate or channels, or chunk size overflow).
bool buildWavHeader(
    uint32_t sampleRateHz,
    uint16_t channels,
    WavSampleFormat format,
    uint32_t dataBytes,
    uint8_t outHeader[kWavHeaderBytes]) noexcept;

// Encodes normalized float32 samples [-1.0, +1.0] into 16-bit signed LE PCM.
// dst must have capacity >= sampleCount * 2 bytes.
void encodeFloatToPcm16(const float* src, size_t sampleCount, uint8_t* dst) noexcept;

// Encodes normalized float32 samples [-1.0, +1.0] into 24-bit signed packed LE PCM.
// dst must have capacity >= sampleCount * 3 bytes.
void encodeFloatToPcm24(const float* src, size_t sampleCount, uint8_t* dst) noexcept;

// Streaming RIFF/WAVE file writer that patches RIFF and data chunk sizes on close().
class WavFileWriter {
public:
    WavFileWriter() = default;
    ~WavFileWriter();

    WavFileWriter(const WavFileWriter&) = delete;
    WavFileWriter& operator=(const WavFileWriter&) = delete;

    bool open(
        const std::string& path,
        uint32_t sampleRateHz,
        uint16_t channels,
        WavSampleFormat format = WavSampleFormat::Pcm16);

    bool writeFloatFrames(const float* interleaved, size_t numFrames);
    bool close();

    bool isOpen() const noexcept { return file_ != nullptr; }
    uint64_t framesWritten() const noexcept { return framesWritten_; }
    uint64_t dataBytesWritten() const noexcept { return dataBytesWritten_; }

private:
    std::FILE* file_ = nullptr;
    uint32_t sampleRateHz_ = 0;
    uint16_t channels_ = 0;
    WavSampleFormat format_ = WavSampleFormat::Pcm16;
    uint64_t framesWritten_ = 0;
    uint64_t dataBytesWritten_ = 0;
    std::vector<uint8_t> scratch_;
};

} // namespace tonex::uac2
