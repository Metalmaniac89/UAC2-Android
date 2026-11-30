#include "pcm_decoder.h"
#include "spsc_ring_buffer.h"
#include "wav_writer.h"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

using namespace tonex::uac2;

int gFailures = 0;

std::ostream& operator<<(std::ostream& os, PcmFormat fmt) {
    return os << pcmFormatName(fmt);
}

void expectTrue(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": expected true: " << expr << "\n";
        ++gFailures;
    }
}

template <typename A, typename B>
void expectEq(const A& actual, const B& expected, const char* exprA, const char* exprB, int line) {
    if (!(actual == expected)) {
        std::cerr << "[FAIL] line " << line << ": " << exprA << " (" << actual
                  << ") != " << exprB << " (" << expected << ")\n";
        ++gFailures;
    }
}

void expectNear(float actual, float expected, float eps, const char* exprA, const char* exprB, int line) {
    if (!(std::fabs(actual - expected) <= eps)) {
        std::cerr << "[FAIL] line " << line << ": " << exprA << " (" << actual
                  << ") not within " << eps << " of " << exprB << " (" << expected << ")\n";
        ++gFailures;
    }
}

#define EXPECT_TRUE(x) expectTrue((x), #x, __LINE__)
#define EXPECT_EQ(a, b) expectEq((a), (b), #a, #b, __LINE__)
#define EXPECT_NEAR(a, b, eps) expectNear((a), (b), (eps), #a, #b, __LINE__)

uint16_t readU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void testSpscBasicWrapAndOverrun() {
    SpscAudioRingBuffer ring;
    EXPECT_TRUE(!ring.init(100, 0)); // 0 channels rejected
    EXPECT_TRUE(ring.init(100, 2));  // rounds up to 128 frames
    EXPECT_EQ(ring.capacityFrames(), size_t{128});
    EXPECT_EQ(ring.channels(), uint8_t{2});
    EXPECT_EQ(ring.availableFrames(), size_t{0});
    EXPECT_EQ(ring.freeFrames(), size_t{128});

    // Write 100 stereo frames with unique values
    std::vector<float> in(100 * 2);
    for (size_t i = 0; i < 100; ++i) {
        in[i * 2] = static_cast<float>(i);
        in[i * 2 + 1] = -static_cast<float>(i) - 0.5f;
    }
    EXPECT_EQ(ring.writeFrames(in.data(), 100), size_t{100});
    EXPECT_EQ(ring.availableFrames(), size_t{100});
    EXPECT_EQ(ring.freeFrames(), size_t{28});

    // Attempt to write 50 more frames -> only 28 fit, 22 dropped, 1 overrun event
    std::vector<float> extra(50 * 2);
    for (size_t i = 0; i < 50; ++i) {
        extra[i * 2] = 1000.0f + static_cast<float>(i);
        extra[i * 2 + 1] = -1000.0f - static_cast<float>(i);
    }
    EXPECT_EQ(ring.writeFrames(extra.data(), 50), size_t{28});
    EXPECT_EQ(ring.availableFrames(), size_t{128});
    EXPECT_EQ(ring.freeFrames(), size_t{0});
    EXPECT_EQ(ring.overrunEvents(), uint64_t{1});
    EXPECT_EQ(ring.droppedFrames(), uint64_t{22});

    // Writing when completely full writes 0 and increments overrun stats
    EXPECT_EQ(ring.writeFrames(extra.data(), 10), size_t{0});
    EXPECT_EQ(ring.overrunEvents(), uint64_t{2});
    EXPECT_EQ(ring.droppedFrames(), uint64_t{32});

    // Read 70 frames (advances read index to 70, still before wrap)
    std::vector<float> out(128 * 2, 0.0f);
    EXPECT_EQ(ring.readFrames(out.data(), 70), size_t{70});
    for (size_t i = 0; i < 70; ++i) {
        EXPECT_EQ(out[i * 2], static_cast<float>(i));
        EXPECT_EQ(out[i * 2 + 1], -static_cast<float>(i) - 0.5f);
    }
    EXPECT_EQ(ring.availableFrames(), size_t{58});

    // Write 60 frames -> wraps around capacity boundary (128 -> 60)
    std::vector<float> wrapIn(60 * 2);
    for (size_t i = 0; i < 60; ++i) {
        wrapIn[i * 2] = 2000.0f + static_cast<float>(i);
        wrapIn[i * 2 + 1] = -2000.0f - static_cast<float>(i);
    }
    EXPECT_EQ(ring.writeFrames(wrapIn.data(), 60), size_t{60});
    EXPECT_EQ(ring.availableFrames(), size_t{118});

    // Read remaining 118 frames across wrap boundary
    EXPECT_EQ(ring.readFrames(out.data(), 128), size_t{118});
    // First 30 are frames 70..99 from first batch
    for (size_t i = 0; i < 30; ++i) {
        EXPECT_EQ(out[i * 2], static_cast<float>(70 + i));
        EXPECT_EQ(out[i * 2 + 1], -static_cast<float>(70 + i) - 0.5f);
    }
    // Next 28 are frames 0..27 from extra batch
    for (size_t i = 0; i < 28; ++i) {
        EXPECT_EQ(out[(30 + i) * 2], 1000.0f + static_cast<float>(i));
        EXPECT_EQ(out[(30 + i) * 2 + 1], -1000.0f - static_cast<float>(i));
    }
    // Final 60 are frames 0..59 from wrapIn batch
    for (size_t i = 0; i < 60; ++i) {
        EXPECT_EQ(out[(58 + i) * 2], 2000.0f + static_cast<float>(i));
        EXPECT_EQ(out[(58 + i) * 2 + 1], -2000.0f - static_cast<float>(i));
    }
    EXPECT_EQ(ring.availableFrames(), size_t{0});
    EXPECT_EQ(ring.readFrames(out.data(), 16), size_t{0});
}

void testSpscConcurrentStress() {
    constexpr size_t kTotalFrames = 200000;
    SpscAudioRingBuffer ring(1024, 2);

    std::atomic<bool> producerDone{false};
    std::atomic<size_t> mismatchCount{0};

    std::thread producer([&]() {
        float batch[16 * 2];
        size_t sent = 0;
        while (sent < kTotalFrames) {
            // Simulate TONEX Plug 5–7 frame HS microframe bursts
            const size_t burst = std::min<size_t>(5 + (sent % 3), kTotalFrames - sent);
            for (size_t i = 0; i < burst; ++i) {
                const uint32_t seq = static_cast<uint32_t>(sent + i);
                batch[i * 2] = static_cast<float>(seq & 0xFFFFu);
                batch[i * 2 + 1] = static_cast<float>((seq >> 16) & 0xFFFFu);
            }
            size_t offset = 0;
            while (offset < burst) {
                const size_t free = ring.freeFrames();
                if (free == 0) {
                    std::this_thread::yield();
                    continue;
                }
                const size_t chunk = std::min(free, burst - offset);
                const size_t written = ring.writeFrames(batch + offset * 2, chunk);
                offset += written;
            }
            sent += burst;
        }
        producerDone.store(true, std::memory_order_release);
    });

    std::thread consumer([&]() {
        float out[137 * 2];
        size_t received = 0;
        while (received < kTotalFrames) {
            const size_t got = ring.readFrames(out, 137);
            if (got == 0) {
                if (producerDone.load(std::memory_order_acquire) && ring.availableFrames() == 0) {
                    break;
                }
                std::this_thread::yield();
                continue;
            }
            for (size_t i = 0; i < got; ++i) {
                const uint32_t seq = static_cast<uint32_t>(received + i);
                const float expL = static_cast<float>(seq & 0xFFFFu);
                const float expR = static_cast<float>((seq >> 16) & 0xFFFFu);
                if (out[i * 2] != expL || out[i * 2 + 1] != expR) {
                    mismatchCount.fetch_add(1, std::memory_order_relaxed);
                }
            }
            received += got;
        }
        EXPECT_EQ(received, kTotalFrames);
    });

    producer.join();
    consumer.join();

    EXPECT_EQ(mismatchCount.load(), size_t{0});
    EXPECT_EQ(ring.overrunEvents(), uint64_t{0});
    EXPECT_EQ(ring.availableFrames(), size_t{0});
}

void testPcmDecoderS32TonexFormat() {
    EXPECT_EQ(detectPcmFormat(4, 24), PcmFormat::S32_LE);
    EXPECT_EQ(detectPcmFormat(4, 32), PcmFormat::S32_LE);
    EXPECT_EQ(detectPcmFormat(3, 24), PcmFormat::S24_3LE);
    EXPECT_EQ(detectPcmFormat(2, 16), PcmFormat::S16_LE);
    EXPECT_EQ(detectPcmFormat(1, 8), PcmFormat::Unknown);

    // 7 stereo frames = 56 bytes (exact TONEX Plug wMaxPacketSize=56, MSB-aligned 24-in-32 S32_LE)
    const int32_t samples[14] = {
        0x00000000,                        // 0.0
        static_cast<int32_t>(0x80000000u), // -1.0 (full-scale neg)
        0x7FFFFF00,                        // +(2^23 - 1) / 2^23 (~+0.99999988)
        0x40000000,                        // +0.5
        static_cast<int32_t>(0xC0000000u), // -0.5
        0x20000000,                        // +0.25
        static_cast<int32_t>(0xE0000000u), // -0.25
        0x7FFFFFFF,                        // full 32-bit max
        static_cast<int32_t>(0x80000100u), // -(2^23 - 1) / 2^23
        0x00000100,                        // +1 LSB of 24-bit
        static_cast<int32_t>(0xFFFFFF00u), // -1 LSB of 24-bit
        0x10000000,                        // +0.125
        static_cast<int32_t>(0xF0000000u), // -0.125
        0x00000000,
    };

    uint8_t raw[56] = {};
    for (size_t i = 0; i < 14; ++i) {
        const uint32_t u = static_cast<uint32_t>(samples[i]);
        raw[i * 4 + 0] = static_cast<uint8_t>(u & 0xFFu);
        raw[i * 4 + 1] = static_cast<uint8_t>((u >> 8) & 0xFFu);
        raw[i * 4 + 2] = static_cast<uint8_t>((u >> 16) & 0xFFu);
        raw[i * 4 + 3] = static_cast<uint8_t>((u >> 24) & 0xFFu);
    }

    float out[14] = {};
    const size_t decoded = decodePcmToFloat(raw, sizeof(raw), PcmFormat::S32_LE, 2, out, 7);
    EXPECT_EQ(decoded, size_t{7});
    EXPECT_NEAR(out[0], 0.0f, 1e-7f);
    EXPECT_NEAR(out[1], -1.0f, 1e-7f);
    EXPECT_NEAR(out[2], 8388607.0f / 8388608.0f, 1e-7f);
    EXPECT_NEAR(out[3], 0.5f, 1e-7f);
    EXPECT_NEAR(out[4], -0.5f, 1e-7f);
    EXPECT_NEAR(out[5], 0.25f, 1e-7f);
    EXPECT_NEAR(out[6], -0.25f, 1e-7f);
    EXPECT_NEAR(out[9], 1.0f / 8388608.0f, 1e-9f);
    EXPECT_NEAR(out[10], -1.0f / 8388608.0f, 1e-9f);
    EXPECT_NEAR(out[11], 0.125f, 1e-7f);
    EXPECT_NEAR(out[12], -0.125f, 1e-7f);

    // Partial/unaligned trailing bytes: 15 bytes = 1 complete stereo S32_LE frame (8 bytes) + 7 stray bytes
    float partialOut[4] = {-99.0f, -99.0f, -99.0f, -99.0f};
    EXPECT_EQ(decodePcmToFloat(raw, 15, PcmFormat::S32_LE, 2, partialOut, 2), size_t{1});
    EXPECT_NEAR(partialOut[0], 0.0f, 1e-7f);
    EXPECT_NEAR(partialOut[1], -1.0f, 1e-7f);
    EXPECT_EQ(partialOut[2], -99.0f); // untouched

    // Fewer bytes than 1 frame -> 0 frames
    EXPECT_EQ(decodePcmToFloat(raw, 7, PcmFormat::S32_LE, 2, partialOut, 2), size_t{0});
    // Destination clamp
    EXPECT_EQ(decodePcmToFloat(raw, sizeof(raw), PcmFormat::S32_LE, 2, partialOut, 2), size_t{2});
    // Null/zero safety
    EXPECT_EQ(decodePcmToFloat(nullptr, 16, PcmFormat::S32_LE, 2, partialOut, 2), size_t{0});
    EXPECT_EQ(decodePcmToFloat(raw, 16, PcmFormat::S32_LE, 0, partialOut, 2), size_t{0});
    EXPECT_EQ(decodePcmToFloat(raw, 16, PcmFormat::Unknown, 2, partialOut, 2), size_t{0});
}

void testPcmDecoderS24AndS16() {
    // S24_3LE stereo: 2 frames = 12 bytes
    const uint8_t s24Raw[13] = {
        0x00, 0x00, 0x80, // -1.0 (0x800000)
        0xFF, 0xFF, 0x7F, // +(2^23 - 1)/2^23 (0x7FFFFF)
        0x00, 0x00, 0x40, // +0.5
        0x00, 0x00, 0xC0, // -0.5
        0xAA,             // trailing stray byte (ignored)
    };
    float out24[4] = {};
    EXPECT_EQ(decodePcmToFloat(s24Raw, sizeof(s24Raw), PcmFormat::S24_3LE, 2, out24, 4), size_t{2});
    EXPECT_NEAR(out24[0], -1.0f, 1e-7f);
    EXPECT_NEAR(out24[1], 8388607.0f / 8388608.0f, 1e-7f);
    EXPECT_NEAR(out24[2], 0.5f, 1e-7f);
    EXPECT_NEAR(out24[3], -0.5f, 1e-7f);

    // S16_LE stereo: 2 frames = 8 bytes + 3 stray bytes
    const uint8_t s16Raw[11] = {
        0x00, 0x80, // -32768 -> -1.0
        0xFF, 0x7F, // +32767 -> 32767/32768
        0x00, 0x40, // +16384 -> +0.5
        0x00, 0xC0, // -16384 -> -0.5
        0x11, 0x22, 0x33,
    };
    float out16[4] = {};
    EXPECT_EQ(decodePcmToFloat(s16Raw, sizeof(s16Raw), PcmFormat::S16_LE, 2, out16, 4), size_t{2});
    EXPECT_NEAR(out16[0], -1.0f, 1e-7f);
    EXPECT_NEAR(out16[1], 32767.0f / 32768.0f, 1e-7f);
    EXPECT_NEAR(out16[2], 0.5f, 1e-7f);
    EXPECT_NEAR(out16[3], -0.5f, 1e-7f);
}

void testWavHeaderAndWriter() {
    uint8_t hdr[kWavHeaderBytes] = {};

    // 10 seconds of 44,100 Hz stereo 16-bit PCM = 441,000 frames * 4 bytes = 1,764,000 bytes
    const uint32_t dataBytes16 = 44100u * 10u * 2u * 2u;
    EXPECT_TRUE(buildWavHeader(44100u, 2u, WavSampleFormat::Pcm16, dataBytes16, hdr));
    EXPECT_EQ(std::memcmp(hdr + 0, "RIFF", 4), 0);
    EXPECT_EQ(readU32Le(hdr + 4), 36u + dataBytes16);
    EXPECT_EQ(std::memcmp(hdr + 8, "WAVE", 4), 0);
    EXPECT_EQ(std::memcmp(hdr + 12, "fmt ", 4), 0);
    EXPECT_EQ(readU32Le(hdr + 16), 16u);
    EXPECT_EQ(readU16Le(hdr + 20), uint16_t{1});      // PCM
    EXPECT_EQ(readU16Le(hdr + 22), uint16_t{2});      // stereo
    EXPECT_EQ(readU32Le(hdr + 24), uint32_t{44100});  // sampleRate
    EXPECT_EQ(readU32Le(hdr + 28), uint32_t{176400}); // byteRate = 44100 * 4
    EXPECT_EQ(readU16Le(hdr + 32), uint16_t{4});      // blockAlign
    EXPECT_EQ(readU16Le(hdr + 34), uint16_t{16});     // bitsPerSample
    EXPECT_EQ(std::memcmp(hdr + 36, "data", 4), 0);
    EXPECT_EQ(readU32Le(hdr + 40), dataBytes16);

    // 24-bit PCM header check
    const uint32_t dataBytes24 = 44100u * 2u * 3u;
    EXPECT_TRUE(buildWavHeader(44100u, 2u, WavSampleFormat::Pcm24, dataBytes24, hdr));
    EXPECT_EQ(readU16Le(hdr + 20), uint16_t{1});
    EXPECT_EQ(readU32Le(hdr + 28), uint32_t{264600}); // 44100 * 6
    EXPECT_EQ(readU16Le(hdr + 32), uint16_t{6});
    EXPECT_EQ(readU16Le(hdr + 34), uint16_t{24});

    // IEEE Float32 header check
    EXPECT_TRUE(buildWavHeader(48000u, 2u, WavSampleFormat::Float32, 800u, hdr));
    EXPECT_EQ(readU16Le(hdr + 20), uint16_t{3}); // IEEE_FLOAT
    EXPECT_EQ(readU16Le(hdr + 32), uint16_t{8});
    EXPECT_EQ(readU16Le(hdr + 34), uint16_t{32});

    // Invalid params rejected
    EXPECT_TRUE(!buildWavHeader(0u, 2u, WavSampleFormat::Pcm16, 0u, hdr));
    EXPECT_TRUE(!buildWavHeader(44100u, 0u, WavSampleFormat::Pcm16, 0u, hdr));
    EXPECT_TRUE(!buildWavHeader(44100u, 2u, WavSampleFormat::Pcm16, 0xFFFFFFF0u, hdr));

    // Streaming WavFileWriter round-trip test
    const std::string tmpPath = "test_uac2_roundtrip.wav";
    const float testFrames[4 * 2] = {
        -1.0f, 1.0f,
        0.5f, -0.5f,
        0.0f, std::numeric_limits<float>::quiet_NaN(),
        2.5f, -2.5f, // out-of-range clamped cleanly
    };
    {
        WavFileWriter writer;
        EXPECT_TRUE(writer.open(tmpPath, 44100u, 2u, WavSampleFormat::Pcm16));
        EXPECT_TRUE(writer.writeFloatFrames(testFrames, 4));
        EXPECT_EQ(writer.framesWritten(), uint64_t{4});
        EXPECT_EQ(writer.dataBytesWritten(), uint64_t{16});
        EXPECT_TRUE(writer.close());
    }

    std::FILE* f = std::fopen(tmpPath.c_str(), "rb");
    EXPECT_TRUE(f != nullptr);
    if (f) {
        uint8_t fileBytes[kWavHeaderBytes + 16] = {};
        const size_t nRead = std::fread(fileBytes, 1, sizeof(fileBytes), f);
        std::fclose(f);
        std::remove(tmpPath.c_str());

        EXPECT_EQ(nRead, sizeof(fileBytes));
        EXPECT_EQ(std::memcmp(fileBytes, "RIFF", 4), 0);
        EXPECT_EQ(readU32Le(fileBytes + 4), uint32_t{36 + 16});
        EXPECT_EQ(readU32Le(fileBytes + 40), uint32_t{16});

        // Verify decoded PCM16 samples
        const int16_t s0 = static_cast<int16_t>(readU16Le(fileBytes + 44));
        const int16_t s1 = static_cast<int16_t>(readU16Le(fileBytes + 46));
        const int16_t s2 = static_cast<int16_t>(readU16Le(fileBytes + 48));
        const int16_t s3 = static_cast<int16_t>(readU16Le(fileBytes + 50));
        const int16_t s4 = static_cast<int16_t>(readU16Le(fileBytes + 52));
        const int16_t s5 = static_cast<int16_t>(readU16Le(fileBytes + 54));
        const int16_t s6 = static_cast<int16_t>(readU16Le(fileBytes + 56));
        const int16_t s7 = static_cast<int16_t>(readU16Le(fileBytes + 58));

        EXPECT_EQ(s0, int16_t{-32768});
        EXPECT_EQ(s1, int16_t{32767});
        EXPECT_EQ(s2, int16_t{16384});
        EXPECT_EQ(s3, int16_t{-16384});
        EXPECT_EQ(s4, int16_t{0});
        EXPECT_EQ(s5, int16_t{0});     // NaN sanitized to 0
        EXPECT_EQ(s6, int16_t{32767}); // +2.5 clamped
        EXPECT_EQ(s7, int16_t{-32768}); // -2.5 clamped
    }

    // Overflow guard: huge numFrames must be rejected safely without allocating or wrapping
    {
        const std::string ovfPath = "test_uac2_overflow.wav";
        WavFileWriter writer;
        EXPECT_TRUE(writer.open(ovfPath, 44100u, 2u, WavSampleFormat::Pcm16));
        const float dummy[2] = {0.0f, 0.0f};
        EXPECT_TRUE(!writer.writeFloatFrames(dummy, std::numeric_limits<size_t>::max()));
        EXPECT_TRUE(!writer.writeFloatFrames(dummy, static_cast<size_t>(0x40000000u)));
        EXPECT_EQ(writer.framesWritten(), uint64_t{0});
        EXPECT_EQ(writer.dataBytesWritten(), uint64_t{0});
        EXPECT_TRUE(writer.close());
        std::remove(ovfPath.c_str());
    }

    // PCM24 encoding verification (-1.0, +1.0, 0.0, NaN)
    {
        const float in24[4] = {-1.0f, 1.0f, 0.0f, std::numeric_limits<float>::infinity()};
        uint8_t out24[12] = {};
        encodeFloatToPcm24(in24, 4, out24);
        // -8388608 = 0x800000 LE -> 00 00 80
        EXPECT_EQ(out24[0], uint8_t{0x00});
        EXPECT_EQ(out24[1], uint8_t{0x00});
        EXPECT_EQ(out24[2], uint8_t{0x80});
        // +8388607 = 0x7FFFFF LE -> FF FF 7F
        EXPECT_EQ(out24[3], uint8_t{0xFF});
        EXPECT_EQ(out24[4], uint8_t{0xFF});
        EXPECT_EQ(out24[5], uint8_t{0x7F});
        // 0.0 and +Inf sanitized -> 00 00 00
        EXPECT_EQ(out24[6], uint8_t{0x00});
        EXPECT_EQ(out24[7], uint8_t{0x00});
        EXPECT_EQ(out24[8], uint8_t{0x00});
        EXPECT_EQ(out24[9], uint8_t{0x00});
        EXPECT_EQ(out24[10], uint8_t{0x00});
        EXPECT_EQ(out24[11], uint8_t{0x00});
    }
}

void testTonexPlugIsoMicroframeBurstToWavRegression() {
    // End-to-end hardware regression matching TONEX Plug (1963:00d5) verified on both
    // Samsung Galaxy S23 Ultra (Snapdragon 8 Gen 2) and Galaxy Tab S10+ (MediaTek Dimensity 9300+):
    //   - 44,100 Hz stereo, MSB-aligned 24-in-32 S32_LE (8 bytes/frame), EP 0x84, wMaxPacketSize=56
    //   - Async HS microframe cadence (~5.5125 frames / 125 us -> 0, 5, 6, or 7 frames per packet)
    //   - 16,384-frame lock-free SPSC ring -> 16-bit PCM WAV output
    constexpr uint32_t kSampleRate = 44100u;
    constexpr uint8_t kChannels = 2u;
    constexpr size_t kTotalFrames = 4410u; // 100 ms stereo capture
    constexpr double kPi = 3.14159265358979323846;

    const PcmFormat fmt = detectPcmFormat(/*subslotSize=*/4, /*bitResolution=*/24);
    EXPECT_EQ(fmt, PcmFormat::S32_LE);

    SpscAudioRingBuffer ring(16384u, kChannels);
    EXPECT_EQ(ring.capacityFrames(), size_t{16384});

    // Simulate realistic HS microframe packet sizes (including empty 0-byte and full 56-byte wMaxPacketSize)
    const size_t packetFramePattern[] = {5, 6, 5, 6, 6, 5, 0, 7, 6, 5, 6, 5};
    constexpr size_t kPatternLen = sizeof(packetFramePattern) / sizeof(packetFramePattern[0]);

    std::vector<float> refLeft(kTotalFrames);
    std::vector<float> refRight(kTotalFrames);

    size_t produced = 0;
    size_t pktIdx = 0;
    uint8_t rawPkt[56] = {};
    float decodeBuf[16 * 2] = {};

    const std::string wavPath = "test_tonex_tabs10plus_regression.wav";
    {
        WavFileWriter writer;
        EXPECT_TRUE(writer.open(wavPath, kSampleRate, kChannels, WavSampleFormat::Pcm16));

        std::vector<float> pullBuf(1024 * kChannels);
        size_t consumed = 0;

        while (produced < kTotalFrames) {
            // Produce one 32-microframe URB (4 ms) at a time
            for (int uframe = 0; uframe < 32 && produced < kTotalFrames; ++uframe, ++pktIdx) {
                const size_t pktFrames = std::min(
                    packetFramePattern[pktIdx % kPatternLen],
                    kTotalFrames - produced);
                const size_t pktBytes = pktFrames * kChannels * 4u;
                EXPECT_TRUE(pktBytes <= 56u); // Must never exceed TONEX Plug wMaxPacketSize=56

                for (size_t f = 0; f < pktFrames; ++f) {
                    const size_t n = produced + f;
                    // Distinct L (1 kHz) and R (440 Hz) tones to catch any channel swap or pitch error
                    const double l = 0.5 * std::sin(2.0 * kPi * 1000.0 * static_cast<double>(n) / kSampleRate);
                    const double r = 0.25 * std::cos(2.0 * kPi * 440.0 * static_cast<double>(n) / kSampleRate);
                    refLeft[n] = static_cast<float>(l);
                    refRight[n] = static_cast<float>(r);

                    // Encode as MSB-aligned 24-in-32 S32_LE (bits 31..8 payload, bits 7..0 zero)
                    const int32_t l24 = static_cast<int32_t>(std::llround(l * 8388608.0));
                    const int32_t r24 = static_cast<int32_t>(std::llround(r * 8388608.0));
                    const uint32_t l32 = static_cast<uint32_t>(l24) << 8;
                    const uint32_t r32 = static_cast<uint32_t>(r24) << 8;

                    const size_t off = f * 8u;
                    rawPkt[off + 0] = static_cast<uint8_t>(l32 & 0xFFu);
                    rawPkt[off + 1] = static_cast<uint8_t>((l32 >> 8) & 0xFFu);
                    rawPkt[off + 2] = static_cast<uint8_t>((l32 >> 16) & 0xFFu);
                    rawPkt[off + 3] = static_cast<uint8_t>((l32 >> 24) & 0xFFu);
                    rawPkt[off + 4] = static_cast<uint8_t>(r32 & 0xFFu);
                    rawPkt[off + 5] = static_cast<uint8_t>((r32 >> 8) & 0xFFu);
                    rawPkt[off + 6] = static_cast<uint8_t>((r32 >> 16) & 0xFFu);
                    rawPkt[off + 7] = static_cast<uint8_t>((r32 >> 24) & 0xFFu);
                }

                if (pktBytes > 0) {
                    const size_t dec = decodePcmToFloat(rawPkt, pktBytes, fmt, kChannels, decodeBuf, 16);
                    EXPECT_EQ(dec, pktFrames);
                    EXPECT_EQ(ring.writeFrames(decodeBuf, dec), dec);
                }
                produced += pktFrames;
            }

            // Consumer drains at ~20 ms intervals (every 5 URBs) or when finishing
            if (ring.availableFrames() >= 882u || produced >= kTotalFrames) {
                while (true) {
                    const size_t got = ring.readFrames(pullBuf.data(), 1024u);
                    if (got == 0) break;
                    EXPECT_TRUE(writer.writeFloatFrames(pullBuf.data(), got));
                    consumed += got;
                }
            }
        }

        EXPECT_EQ(consumed, kTotalFrames);
        EXPECT_EQ(ring.overrunEvents(), uint64_t{0});
        EXPECT_EQ(ring.droppedFrames(), uint64_t{0});
        EXPECT_EQ(writer.framesWritten(), static_cast<uint64_t>(kTotalFrames));
        EXPECT_TRUE(writer.close());
    }

    // Verify exact WAV output size, header fields, and reconstructed L/R tone fidelity
    const size_t expectedDataBytes = kTotalFrames * kChannels * 2u;
    const size_t expectedFileBytes = kWavHeaderBytes + expectedDataBytes;
    std::FILE* f = std::fopen(wavPath.c_str(), "rb");
    EXPECT_TRUE(f != nullptr);
    if (f) {
        std::vector<uint8_t> wav(expectedFileBytes, 0);
        const size_t nRead = std::fread(wav.data(), 1, wav.size(), f);
        std::fclose(f);
        std::remove(wavPath.c_str());

        EXPECT_EQ(nRead, expectedFileBytes);
        EXPECT_EQ(std::memcmp(wav.data(), "RIFF", 4), 0);
        EXPECT_EQ(readU32Le(wav.data() + 4), static_cast<uint32_t>(36u + expectedDataBytes));
        EXPECT_EQ(readU32Le(wav.data() + 24), kSampleRate);
        EXPECT_EQ(readU16Le(wav.data() + 22), uint16_t{2});
        EXPECT_EQ(readU16Le(wav.data() + 34), uint16_t{16});
        EXPECT_EQ(readU32Le(wav.data() + 40), static_cast<uint32_t>(expectedDataBytes));

        float maxErrL = 0.0f;
        float maxErrR = 0.0f;
        for (size_t n = 0; n < kTotalFrames; ++n) {
            const size_t off = kWavHeaderBytes + n * 4u;
            const int16_t sL = static_cast<int16_t>(readU16Le(wav.data() + off));
            const int16_t sR = static_cast<int16_t>(readU16Le(wav.data() + off + 2u));
            const float fL = static_cast<float>(sL) / 32768.0f;
            const float fR = static_cast<float>(sR) / 32768.0f;
            maxErrL = std::max(maxErrL, std::fabs(fL - refLeft[n]));
            maxErrR = std::max(maxErrR, std::fabs(fR - refRight[n]));
        }
        // Within 1 LSB of 16-bit PCM quantization (~3.05e-5)
        EXPECT_TRUE(maxErrL < 5e-5f);
        EXPECT_TRUE(maxErrR < 5e-5f);
    }
}

} // namespace

int main() {
    testSpscBasicWrapAndOverrun();
    testSpscConcurrentStress();
    testPcmDecoderS32TonexFormat();
    testPcmDecoderS24AndS16();
    testWavHeaderAndWriter();
    testTonexPlugIsoMicroframeBurstToWavRegression();

    if (gFailures == 0) {
        std::cout << "ALL UAC2 AUDIO PIPELINE TESTS PASSED\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "FAILED WITH " << gFailures << " ERRORS\n";
    return EXIT_FAILURE;
}
