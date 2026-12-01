#include "pcm_decoder.h"
#include "pcm_encoder.h"
#include "spsc_ring_buffer.h"
#include "uac2_feedback_pacer.h"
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

void testPcmEncoderRoundTripAndEdgeCases() {
    // 1. TONEX Plug MSB-aligned 24-in-32 S32_LE (bSubslotSize=4, bBitResolution=24)
    const float src[10] = {
        0.0f,
        -1.0f,
        8388607.0f / 8388608.0f,
        0.5f,
        -0.5f,
        0.25f,
        -0.25f,
        1.0f / 8388608.0f,
        -1.0f / 8388608.0f,
        1.0f, // clamps to +8388607 / 8388608 (0x7FFFFF00) without wrapping
    };
    uint8_t s32Buf[5 * 2 * 4] = {};
    const size_t enc32 = encodeFloatToPcm(src, 5, PcmFormat::S32_LE, 2, 24, s32Buf, sizeof(s32Buf));
    EXPECT_EQ(enc32, size_t{5});

    // Verify exact MSB-aligned 24-in-32 wire bytes (low byte ALWAYS 0x00)
    for (size_t s = 0; s < 10; ++s) {
        EXPECT_EQ(s32Buf[s * 4 + 0], uint8_t{0x00});
    }
    EXPECT_EQ(readU32Le(s32Buf + 0 * 4), uint32_t{0x00000000u});
    EXPECT_EQ(readU32Le(s32Buf + 1 * 4), uint32_t{0x80000000u});
    EXPECT_EQ(readU32Le(s32Buf + 2 * 4), uint32_t{0x7FFFFF00u});
    EXPECT_EQ(readU32Le(s32Buf + 3 * 4), uint32_t{0x40000000u});
    EXPECT_EQ(readU32Le(s32Buf + 4 * 4), uint32_t{0xC0000000u});
    EXPECT_EQ(readU32Le(s32Buf + 7 * 4), uint32_t{0x00000100u});
    EXPECT_EQ(readU32Le(s32Buf + 8 * 4), uint32_t{0xFFFFFF00u});
    EXPECT_EQ(readU32Le(s32Buf + 9 * 4), uint32_t{0x7FFFFF00u});

    // Round-trip back through pcm_decoder
    float dec32[10] = {};
    EXPECT_EQ(decodePcmToFloat(s32Buf, sizeof(s32Buf), PcmFormat::S32_LE, 2, dec32, 5), size_t{5});
    for (size_t s = 0; s < 9; ++s) {
        EXPECT_NEAR(dec32[s], src[s], 1e-7f);
    }
    EXPECT_NEAR(dec32[9], 8388607.0f / 8388608.0f, 1e-7f);

    // 2. Full 32-bit S32_LE (bitResolution=32)
    const float full32In[4] = {-1.0f, 1.0f, 0.5f, -0.5f};
    uint8_t full32Buf[16] = {};
    EXPECT_EQ(encodeFloatToPcm(full32In, 2, PcmFormat::S32_LE, 2, 32, full32Buf, sizeof(full32Buf)), size_t{2});
    EXPECT_EQ(readU32Le(full32Buf + 0), uint32_t{0x80000000u});
    EXPECT_EQ(readU32Le(full32Buf + 4), uint32_t{0x7FFFFFFFu});
    EXPECT_EQ(readU32Le(full32Buf + 8), uint32_t{0x40000000u});
    EXPECT_EQ(readU32Le(full32Buf + 12), uint32_t{0xC0000000u});

    // 3. S24_3LE round-trip
    uint8_t s24Buf[5 * 2 * 3] = {};
    EXPECT_EQ(encodeFloatToPcm(src, 5, PcmFormat::S24_3LE, 2, 24, s24Buf, sizeof(s24Buf)), size_t{5});
    float dec24[10] = {};
    EXPECT_EQ(decodePcmToFloat(s24Buf, sizeof(s24Buf), PcmFormat::S24_3LE, 2, dec24, 5), size_t{5});
    for (size_t s = 0; s < 9; ++s) {
        EXPECT_NEAR(dec24[s], src[s], 1e-7f);
    }

    // 4. S16_LE round-trip
    const float s16In[6] = {-1.0f, 32767.0f / 32768.0f, 0.5f, -0.5f, 0.0f, 1.0f};
    uint8_t s16Buf[12] = {};
    EXPECT_EQ(encodeFloatToPcm(s16In, 3, PcmFormat::S16_LE, 2, 16, s16Buf, sizeof(s16Buf)), size_t{3});
    float dec16[6] = {};
    EXPECT_EQ(decodePcmToFloat(s16Buf, sizeof(s16Buf), PcmFormat::S16_LE, 2, dec16, 3), size_t{3});
    for (size_t s = 0; s < 5; ++s) {
        EXPECT_NEAR(dec16[s], s16In[s], 1e-5f);
    }
    EXPECT_NEAR(dec16[5], 32767.0f / 32768.0f, 1e-5f);

    // 5. NaN / +/-Inf sanitization, out-of-range clamping, and buffer capacity clamp
    const float dirty[6] = {
        std::numeric_limits<float>::quiet_NaN(),
        std::numeric_limits<float>::infinity(),
        -std::numeric_limits<float>::infinity(),
        2.5f,
        -3.5f,
        0.5f,
    };
    uint8_t dirtyOut[24] = {};
    EXPECT_EQ(encodeFloatToPcm(dirty, 3, PcmFormat::S32_LE, 2, 24, dirtyOut, sizeof(dirtyOut)), size_t{3});
    EXPECT_EQ(readU32Le(dirtyOut + 0), uint32_t{0x00000000u});  // NaN -> 0
    EXPECT_EQ(readU32Le(dirtyOut + 4), uint32_t{0x00000000u});  // +Inf -> 0
    EXPECT_EQ(readU32Le(dirtyOut + 8), uint32_t{0x00000000u});  // -Inf -> 0
    EXPECT_EQ(readU32Le(dirtyOut + 12), uint32_t{0x7FFFFF00u}); // +2.5 -> +FS
    EXPECT_EQ(readU32Le(dirtyOut + 16), uint32_t{0x80000000u}); // -3.5 -> -FS
    EXPECT_EQ(readU32Le(dirtyOut + 20), uint32_t{0x40000000u}); // +0.5

    // Buffer too small for all frames -> encodes only complete frames that fit
    uint8_t smallBuf[15] = {};
    EXPECT_EQ(encodeFloatToPcm(dirty, 3, PcmFormat::S32_LE, 2, 24, smallBuf, sizeof(smallBuf)), size_t{1});
    EXPECT_EQ(encodeFloatToPcm(dirty, 3, PcmFormat::S32_LE, 2, 24, smallBuf, 7), size_t{0});
    EXPECT_EQ(encodeFloatToPcm(nullptr, 3, PcmFormat::S32_LE, 2, 24, smallBuf, sizeof(smallBuf)), size_t{0});
    EXPECT_EQ(encodeFloatToPcm(dirty, 3, PcmFormat::Unknown, 2, 24, smallBuf, sizeof(smallBuf)), size_t{0});
}

void testUac2FeedbackPacerPrecisionAndClamping() {
    // 1. Nominal High-Speed 44,100 Hz (TONEX Plug: EP 0x03, bInterval=1 -> 8000 uframes/s, max 56/8 = 7 frames)
    Uac2FeedbackPacer pacer;
    pacer.init(/*sampleRateHz=*/44100u, /*isHighOrSuperSpeed=*/true, /*dataEndpointInterval=*/1u, /*maxFramesPerPacket=*/7u);
    EXPECT_EQ(pacer.intervalsPerSecond(), uint32_t{8000});
    EXPECT_EQ(pacer.maxFramesPerPacket(), uint32_t{7});
    EXPECT_TRUE(!pacer.hasValidFeedback());
    EXPECT_NEAR(static_cast<float>(pacer.currentRateHz()), 44100.0f, 0.01f);

    // Run 10 seconds (80,000 HS microframes) at nominal rate -> must average 44,100.00 Hz exactly
    uint64_t totalNominalFrames = 0;
    for (int i = 0; i < 80000; ++i) {
        const uint32_t n = pacer.nextPacketFrames();
        EXPECT_TRUE(n == 5u || n == 6u);
        EXPECT_TRUE(n <= 7u);
        totalNominalFrames += n;
    }
    EXPECT_EQ(totalNominalFrames, uint64_t{441000});

    // 2. Explicit 16.16 HS feedback: 0x00058333 = 361267 / 65536 = 5.512496948... -> 44,099.976 Hz
    auto writeU32LeLocal = [](uint8_t* p, uint32_t v) {
        p[0] = static_cast<uint8_t>(v & 0xFFu);
        p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
    };

    uint8_t fb[4] = {};
    writeU32LeLocal(fb, 0x00058333u);
    EXPECT_TRUE(pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    EXPECT_TRUE(pacer.hasValidFeedback());
    EXPECT_EQ(pacer.feedbackAcceptedCount(), uint64_t{1});
    EXPECT_NEAR(static_cast<float>(pacer.currentRateHz()), 44099.976f, 0.02f);

    // 3. Hardware-measured TONEX Plug crystal rate (~44,099.08 Hz):
    //    44099.08 / 8000 * 65536 = 361259.66336 -> dithers 2/3 at 0x0005832C (44099.121 Hz)
    //    and 1/3 at 0x0005832B (44098.999 Hz), averaging 44,099.080 Hz.
    pacer.init(44100u, true, 1u, 7u);
    uint64_t totalCrystalFrames = 0;
    for (int ms = 0; ms < 10000; ++ms) {
        const uint32_t rawFb = (ms % 3 == 0) ? 0x0005832Bu : 0x0005832Cu;
        writeU32LeLocal(fb, rawFb);
        EXPECT_TRUE(pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
        // 8 HS microframes per 1 ms (matching bInterval=4 on EP 0x83)
        for (int u = 0; u < 8; ++u) {
            const uint32_t n = pacer.nextPacketFrames();
            EXPECT_TRUE(n == 5u || n == 6u);
            totalCrystalFrames += n;
        }
    }
    const double measuredCrystalHz = static_cast<double>(totalCrystalFrames) / 10.0;
    EXPECT_NEAR(static_cast<float>(measuredCrystalHz), 44099.08f, 0.15f);

    // 4. Reject invalid / out-of-range (+/-5%) feedback packets without corrupting current rate
    const uint64_t rateBeforeReject = pacer.currentRateMilliHz();
    const uint64_t rejectedBefore = pacer.feedbackRejectedCount();

    writeU32LeLocal(fb, 0x00000000u); // zero
    EXPECT_TRUE(!pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    writeU32LeLocal(fb, 0xFFFFFFFFu); // huge overflow
    EXPECT_TRUE(!pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    writeU32LeLocal(fb, 0x00060000u); // 6.0 * 8000 = 48000 Hz (> +5% of 44100)
    EXPECT_TRUE(!pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    writeU32LeLocal(fb, 0x00050000u); // 5.0 * 8000 = 40000 Hz (< -5% of 44100)
    EXPECT_TRUE(!pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    EXPECT_TRUE(!pacer.updateFromFeedbackPacket(fb, 2)); // short packet
    EXPECT_TRUE(!pacer.updateFromFeedbackPacket(nullptr, 4));

    EXPECT_EQ(pacer.currentRateMilliHz(), rateBeforeReject);
    EXPECT_EQ(pacer.feedbackRejectedCount(), rejectedBefore + 6u);

    // 5. Clamping to tight maxFramesPerPacket (e.g. wMaxPacketSize=40 -> 5 frames max)
    Uac2FeedbackPacer tightPacer;
    tightPacer.init(44100u, true, 1u, /*maxFramesPerPacket=*/5u);
    for (int i = 0; i < 64; ++i) {
        EXPECT_TRUE(tightPacer.nextPacketFrames() <= 5u);
    }

    // 6. Full-Speed 3-byte 10.14 feedback (44.100 frames / 1 ms -> round(44.1 * 16384) = 722534 = 0x0B0666)
    Uac2FeedbackPacer fsPacer;
    fsPacer.init(44100u, /*isHighOrSuperSpeed=*/false, /*dataEndpointInterval=*/1u, /*maxFramesPerPacket=*/48u);
    EXPECT_EQ(fsPacer.intervalsPerSecond(), uint32_t{1000});
    const uint32_t fsRaw = 0x0B0666u;
    const uint8_t fsFb[3] = {
        static_cast<uint8_t>(fsRaw & 0xFFu),
        static_cast<uint8_t>((fsRaw >> 8) & 0xFFu),
        static_cast<uint8_t>((fsRaw >> 16) & 0xFFu),
    };
    EXPECT_TRUE(fsPacer.updateFromFeedbackPacket(fsFb, sizeof(fsFb)));
    EXPECT_NEAR(static_cast<float>(fsPacer.currentRateHz()), 44100.0f, 0.1f);
    uint64_t fsFrames = 0;
    for (int ms = 0; ms < 1000; ++ms) {
        const uint32_t n = fsPacer.nextPacketFrames();
        EXPECT_TRUE(n == 44u || n == 45u);
        fsFrames += n;
    }
    EXPECT_TRUE(fsFrames >= 44099u && fsFrames <= 44101u);

    // 7. High-Speed with bInterval > 1 (e.g. bInterval=4 -> 8 uframes = 1 ms/interval, 1000 intervals/sec):
    //    Per USB 2.0 §5.12.4.2, HS 16.16 feedback reports samples per microframe (0x00058333 = 5.5125),
    //    which scales by 2^(bInterval - 1) = 8 to 44.1 frames per 1 ms service interval.
    Uac2FeedbackPacer hsB4Pacer;
    hsB4Pacer.init(44100u, /*isHighOrSuperSpeed=*/true, /*dataEndpointInterval=*/4u, /*maxFramesPerPacket=*/48u);
    EXPECT_EQ(hsB4Pacer.intervalsPerSecond(), uint32_t{1000});
    writeU32LeLocal(fb, 0x00058333u); // 5.5125 frames/microframe
    EXPECT_TRUE(hsB4Pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    EXPECT_NEAR(static_cast<float>(hsB4Pacer.currentRateHz()), 44099.976f, 0.05f);
    uint64_t hsB4Frames = 0;
    for (int ms = 0; ms < 1000; ++ms) {
        const uint32_t n = hsB4Pacer.nextPacketFrames();
        EXPECT_TRUE(n == 44u || n == 45u);
        hsB4Frames += n;
    }
    EXPECT_TRUE(hsB4Frames >= 44099u && hsB4Frames <= 44101u);

    // Quirky HS bInterval=4 device reporting per-service-interval 16.16 (44.1 * 65536 = 0x002C199A)
    writeU32LeLocal(fb, 0x002C199Au);
    EXPECT_TRUE(hsB4Pacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    EXPECT_NEAR(static_cast<float>(hsB4Pacer.currentRateHz()), 44100.0f, 0.1f);

    // 8. Capture-locked EMA fallback (clamped to +/-2%) & handoff to explicit feedback
    Uac2FeedbackPacer fallbackPacer;
    fallbackPacer.init(44100u, true, 1u, 7u);
    // Feed artificially high capture frames (7/uframe) -> EMA must clamp at +2% (~44,982 Hz)
    for (int i = 0; i < 4000; ++i) {
        fallbackPacer.updateFromCaptureFallback(7u);
    }
    EXPECT_TRUE(!fallbackPacer.hasValidFeedback());
    EXPECT_NEAR(static_cast<float>(fallbackPacer.currentRateHz()), 44100.0f * 1.02f, 5.0f);
    // Once explicit feedback arrives, fallback is permanently ignored
    writeU32LeLocal(fb, 0x00058333u);
    EXPECT_TRUE(fallbackPacer.updateFromFeedbackPacket(fb, sizeof(fb)));
    EXPECT_TRUE(fallbackPacer.hasValidFeedback());
    const uint64_t rateAfterExplicit = fallbackPacer.currentRateMilliHz();
    fallbackPacer.updateFromCaptureFallback(7u);
    EXPECT_EQ(fallbackPacer.currentRateMilliHz(), rateAfterExplicit);

    // 9. Extreme sampleRateHz safety (0 -> 44100, UINT32_MAX -> clamped to 1,536,000 without overflow)
    Uac2FeedbackPacer extremePacer;
    extremePacer.init(0u, true, 1u, 7u);
    EXPECT_EQ(extremePacer.nominalSampleRateHz(), uint32_t{44100});
    extremePacer.init(std::numeric_limits<uint32_t>::max(), true, 1u, 256u);
    EXPECT_EQ(extremePacer.nominalSampleRateHz(), uint32_t{1536000});
    EXPECT_TRUE(extremePacer.nextPacketFrames() <= 256u);
}

} // namespace

int main() {
    testSpscBasicWrapAndOverrun();
    testSpscConcurrentStress();
    testPcmDecoderS32TonexFormat();
    testPcmDecoderS24AndS16();
    testPcmEncoderRoundTripAndEdgeCases();
    testUac2FeedbackPacerPrecisionAndClamping();
    testWavHeaderAndWriter();
    testTonexPlugIsoMicroframeBurstToWavRegression();

    if (gFailures == 0) {
        std::cout << "ALL UAC2 AUDIO PIPELINE TESTS PASSED\n";
        return EXIT_SUCCESS;
    }
    std::cerr << "FAILED WITH " << gFailures << " ERRORS\n";
    return EXIT_FAILURE;
}
