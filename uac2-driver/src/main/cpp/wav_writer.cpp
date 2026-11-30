#include "wav_writer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace tonex::uac2 {

namespace {

void writeU16Le(uint8_t* dst, uint16_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void writeU32Le(uint8_t* dst, uint32_t v) noexcept {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

uint16_t wavFormatTag(WavSampleFormat format) noexcept {
    switch (format) {
        case WavSampleFormat::Pcm16:
        case WavSampleFormat::Pcm24:
            return 1u; // WAVE_FORMAT_PCM
        case WavSampleFormat::Float32:
            return 3u; // WAVE_FORMAT_IEEE_FLOAT
    }
    return 1u;
}

uint16_t wavBitsPerSample(WavSampleFormat format) noexcept {
    switch (format) {
        case WavSampleFormat::Pcm16: return 16u;
        case WavSampleFormat::Pcm24: return 24u;
        case WavSampleFormat::Float32: return 32u;
    }
    return 16u;
}

} // namespace

bool buildWavHeader(
    uint32_t sampleRateHz,
    uint16_t channels,
    WavSampleFormat format,
    uint32_t dataBytes,
    uint8_t outHeader[kWavHeaderBytes]) noexcept {
    if (!outHeader || sampleRateHz == 0 || channels == 0) {
        return false;
    }
    if (dataBytes > std::numeric_limits<uint32_t>::max() - 36u) {
        return false;
    }

    const uint16_t formatTag = wavFormatTag(format);
    const uint16_t bitsPerSample = wavBitsPerSample(format);
    const uint32_t bytesPerSample = static_cast<uint32_t>(bitsPerSample / 8u);
    const uint32_t blockAlign32 = static_cast<uint32_t>(channels) * bytesPerSample;
    if (blockAlign32 > std::numeric_limits<uint16_t>::max()) {
        return false;
    }
    const uint64_t byteRate64 = static_cast<uint64_t>(sampleRateHz) * blockAlign32;
    if (byteRate64 > std::numeric_limits<uint32_t>::max()) {
        return false;
    }

    const uint16_t blockAlign = static_cast<uint16_t>(blockAlign32);
    const uint32_t byteRate = static_cast<uint32_t>(byteRate64);
    const uint32_t riffChunkSize = 36u + dataBytes;

    // RIFF header (12 bytes)
    outHeader[0] = 'R';
    outHeader[1] = 'I';
    outHeader[2] = 'F';
    outHeader[3] = 'F';
    writeU32Le(outHeader + 4, riffChunkSize);
    outHeader[8] = 'W';
    outHeader[9] = 'A';
    outHeader[10] = 'V';
    outHeader[11] = 'E';

    // fmt  subchunk (24 bytes)
    outHeader[12] = 'f';
    outHeader[13] = 'm';
    outHeader[14] = 't';
    outHeader[15] = ' ';
    writeU32Le(outHeader + 16, 16u); // Subchunk1Size = 16 for PCM / basic IEEE float
    writeU16Le(outHeader + 20, formatTag);
    writeU16Le(outHeader + 22, channels);
    writeU32Le(outHeader + 24, sampleRateHz);
    writeU32Le(outHeader + 28, byteRate);
    writeU16Le(outHeader + 32, blockAlign);
    writeU16Le(outHeader + 34, bitsPerSample);

    // data subchunk header (8 bytes)
    outHeader[36] = 'd';
    outHeader[37] = 'a';
    outHeader[38] = 't';
    outHeader[39] = 'a';
    writeU32Le(outHeader + 40, dataBytes);
    return true;
}

void encodeFloatToPcm16(const float* src, size_t sampleCount, uint8_t* dst) noexcept {
    if (!src || !dst || sampleCount == 0) {
        return;
    }
    for (size_t i = 0; i < sampleCount; ++i) {
        float v = src[i];
        if (!std::isfinite(v)) {
            v = 0.0f;
        }
        v = std::clamp(v, -1.0f, 1.0f);
        const long scaled = std::lround(static_cast<double>(v) * 32768.0);
        const int16_t s = static_cast<int16_t>(std::clamp<long>(scaled, -32768L, 32767L));
        const uint16_t u = static_cast<uint16_t>(s);
        dst[i * 2u] = static_cast<uint8_t>(u & 0xFFu);
        dst[i * 2u + 1u] = static_cast<uint8_t>((u >> 8) & 0xFFu);
    }
}

void encodeFloatToPcm24(const float* src, size_t sampleCount, uint8_t* dst) noexcept {
    if (!src || !dst || sampleCount == 0) {
        return;
    }
    for (size_t i = 0; i < sampleCount; ++i) {
        float v = src[i];
        if (!std::isfinite(v)) {
            v = 0.0f;
        }
        v = std::clamp(v, -1.0f, 1.0f);
        const long long scaled = std::llround(static_cast<double>(v) * 8388608.0);
        const int32_t s = static_cast<int32_t>(std::clamp<long long>(scaled, -8388608LL, 8388607LL));
        const uint32_t u = static_cast<uint32_t>(s);
        dst[i * 3u] = static_cast<uint8_t>(u & 0xFFu);
        dst[i * 3u + 1u] = static_cast<uint8_t>((u >> 8) & 0xFFu);
        dst[i * 3u + 2u] = static_cast<uint8_t>((u >> 16) & 0xFFu);
    }
}

WavFileWriter::~WavFileWriter() {
    close();
}

bool WavFileWriter::open(
    const std::string& path,
    uint32_t sampleRateHz,
    uint16_t channels,
    WavSampleFormat format) {
    close();
    uint8_t header[kWavHeaderBytes] = {};
    if (!buildWavHeader(sampleRateHz, channels, format, 0u, header)) {
        return false;
    }

    std::FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) {
        return false;
    }

    if (std::fwrite(header, 1u, kWavHeaderBytes, f) != kWavHeaderBytes) {
        std::fclose(f);
        return false;
    }

    file_ = f;
    sampleRateHz_ = sampleRateHz;
    channels_ = channels;
    format_ = format;
    framesWritten_ = 0;
    dataBytesWritten_ = 0;
    return true;
}

bool WavFileWriter::writeFloatFrames(const float* interleaved, size_t numFrames) {
    if (!file_ || !interleaved || numFrames == 0) {
        return file_ != nullptr && numFrames == 0;
    }

    const uint64_t bytesPerSample = static_cast<uint64_t>(wavBitsPerSample(format_) / 8u);
    const uint64_t frameBytes = static_cast<uint64_t>(channels_) * bytesPerSample;
    if (frameBytes == 0u) {
        return false;
    }

    const uint64_t maxDataBytes = static_cast<uint64_t>(std::numeric_limits<uint32_t>::max() - 36u);
    if (dataBytesWritten_ >= maxDataBytes ||
        static_cast<uint64_t>(numFrames) > (maxDataBytes - dataBytesWritten_) / frameBytes) {
        return false;
    }

    const uint64_t byteCount64 = static_cast<uint64_t>(numFrames) * frameBytes;
    if (byteCount64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
        return false;
    }
    const size_t sampleCount = numFrames * static_cast<size_t>(channels_);
    const size_t byteCount = static_cast<size_t>(byteCount64);

    scratch_.resize(byteCount);
    switch (format_) {
        case WavSampleFormat::Pcm16:
            encodeFloatToPcm16(interleaved, sampleCount, scratch_.data());
            break;
        case WavSampleFormat::Pcm24:
            encodeFloatToPcm24(interleaved, sampleCount, scratch_.data());
            break;
        case WavSampleFormat::Float32:
            for (size_t i = 0; i < sampleCount; ++i) {
                uint32_t bits = 0;
                const float v = std::isfinite(interleaved[i]) ? interleaved[i] : 0.0f;
                std::memcpy(&bits, &v, sizeof(bits));
                writeU32Le(scratch_.data() + i * 4u, bits);
            }
            break;
    }

    if (std::fwrite(scratch_.data(), 1u, byteCount, file_) != byteCount) {
        return false;
    }

    framesWritten_ += numFrames;
    dataBytesWritten_ += byteCount;
    return true;
}

bool WavFileWriter::close() {
    if (!file_) {
        return true;
    }

    bool ok = true;
    uint8_t header[kWavHeaderBytes] = {};
    const uint32_t clampedDataBytes = static_cast<uint32_t>(
        std::min<uint64_t>(dataBytesWritten_, std::numeric_limits<uint32_t>::max() - 36u));
    if (buildWavHeader(sampleRateHz_, channels_, format_, clampedDataBytes, header)) {
        if (std::fseek(file_, 0L, SEEK_SET) == 0) {
            if (std::fwrite(header, 1u, kWavHeaderBytes, file_) != kWavHeaderBytes) {
                ok = false;
            }
        } else {
            ok = false;
        }
    } else {
        ok = false;
    }

    if (std::fflush(file_) != 0) {
        ok = false;
    }
    if (std::fclose(file_) != 0) {
        ok = false;
    }
    file_ = nullptr;
    return ok;
}

} // namespace tonex::uac2
