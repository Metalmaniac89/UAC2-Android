#pragma once

#include "pcm_decoder.h"
#include "spsc_ring_buffer.h"
#include "uac2_descriptors.h"
#include "usb_context.h"

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct libusb_transfer;

namespace tonex::uac2 {

struct Uac2CaptureConfig {
    uint32_t requestedSampleRateHz = 44100; // 0 = auto from GET_RANGE / GET_CUR
    uint32_t numUrbs = 12;                  // clamped to [4, 32]
    uint32_t packetsPerUrb = 0;             // 0 = auto (32 for HS/SS, 8 for FS)
    uint32_t ringCapacityFrames = 16384;    // ~371 ms @ 44.1 kHz (rounded up to power-of-two)
};

struct Uac2CaptureStreamInfo {
    bool ok = false;
    std::string errorMessage;

    uint32_t sampleRateHz = 0;
    uint8_t channels = 0;
    uint8_t subslotSize = 0;
    uint8_t bitResolution = 0;
    uint8_t acInterface = 0;
    uint8_t asInInterface = 0;
    uint8_t activeAltSetting = 0;
    uint8_t endpointAddress = 0;
    uint16_t packetSizeBytes = 0;
    uint32_t numUrbs = 0;
    uint32_t packetsPerUrb = 0;
    uint32_t ringCapacityFrames = 0;
    bool hasClockValid = false;
    bool clockValid = false;
    std::string pcmFormat;
    std::string usbSpeed;
};

struct Uac2CaptureStats {
    uint64_t totalFramesCaptured = 0;
    uint64_t totalPacketsOk = 0;
    uint64_t totalPacketsEmpty = 0;
    uint64_t totalPacketErrors = 0;
    uint64_t totalTransferErrors = 0;
    uint64_t ringOverruns = 0;
    uint64_t ringDroppedFrames = 0;
    uint32_t ringAvailableFrames = 0;
    uint32_t inFlightUrbs = 0;
    bool running = false;
    bool disconnected = false;
    int32_t lastErrorCode = 0;
};

// Real-time userspace UAC2 Isochronous IN capture session.
//
// Threading & lifetime model:
// - start() wraps the Android UsbDeviceConnection FD, configures AC/AS IN interfaces,
//   clock source, and feature unit, activates alt setting, and launches a dedicated
//   high-priority USB event thread running a pipelined async ISO IN URB pool.
// - The libusb ISO completion callback runs exclusively on the USB event thread with
//   ZERO heap allocations, ZERO locks, ZERO JNI calls, and ZERO per-packet logging,
//   pushing decoded float32 frames into a lock-free SpscAudioRingBuffer.
// - Consumer threads pull audio via readSamples() and poll lock-free telemetry via getStats().
// - stop() cleanly cancels & drains all URBs, joins the USB event thread, restores alt 0,
//   releases interfaces, best-effort re-attaches kernel drivers, and calls libusb_close()
//   and libusb_exit(). The caller (Kotlin) MUST close UsbDeviceConnection ONLY after stop() returns.
class Uac2CaptureSession {
public:
    Uac2CaptureSession() = default;
    ~Uac2CaptureSession();

    Uac2CaptureSession(const Uac2CaptureSession&) = delete;
    Uac2CaptureSession& operator=(const Uac2CaptureSession&) = delete;

    Uac2CaptureStreamInfo start(
        int fd,
        int expectedVid,
        int expectedPid,
        const uint8_t* fallbackRawDescriptors,
        size_t fallbackRawLen,
        const Uac2CaptureConfig& config);

    void stop();

    // Consumer-only lock-free pull API. Returns number of frames copied to outInterleaved.
    size_t readSamples(float* outInterleaved, size_t maxFrames) noexcept;

    // Thread-safe lock-free telemetry snapshot.
    Uac2CaptureStats getStats() const noexcept;

    uint8_t channels() const noexcept { return channels_; }

private:
    struct UrbSlot {
        Uac2CaptureSession* session = nullptr;
        libusb_transfer* transfer = nullptr;
        std::vector<uint8_t> buffer;
        bool inFlight = false; // Accessed exclusively on usbThread_ (and after join)
    };

    static void isoTransferCallback(libusb_transfer* transfer) noexcept;
    void handleIsoCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept;
    void usbThreadMain();
    void teardownUsbResourcesLocked();

    std::mutex lifecycleMutex_;
    UsbContext ctx_;
    WrappedUsbDevice wrapped_;
    SpscAudioRingBuffer ring_;
    std::vector<UrbSlot> urbs_;
    std::thread usbThread_;

    // Stream geometry (immutable while usbThread_ is running)
    uint8_t acInterface_ = 0;
    uint8_t asInInterface_ = 0;
    uint8_t activeAltSetting_ = 0;
    uint8_t endpointAddress_ = 0;
    uint8_t channels_ = 0;
    PcmFormat pcmFormat_ = PcmFormat::Unknown;
    uint16_t packetSizeBytes_ = 0;
    uint32_t packetsPerUrb_ = 0;

    // Interface claim/detach bookkeeping (protected by lifecycleMutex_)
    bool acDetached_ = false;
    bool acClaimed_ = false;
    bool asDetached_ = false;
    bool asClaimed_ = false;

    // Startup handshake (usbThread_ -> start())
    std::mutex startMutex_;
    std::condition_variable startCv_;
    bool startSignaled_ = false;
    int startSubmittedCount_ = 0;
    int startFirstError_ = 0;

    // Event loop wake pointer (owned by usbThread_)
    int* eventCompletedPtr_ = nullptr;

    // Lock-free state & telemetry
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> disconnected_{false};
    std::atomic<uint32_t> inFlightCount_{0};
    std::atomic<int32_t> lastErrorCode_{0};

    std::atomic<uint64_t> totalFramesCaptured_{0};
    std::atomic<uint64_t> totalPacketsOk_{0};
    std::atomic<uint64_t> totalPacketsEmpty_{0};
    std::atomic<uint64_t> totalPacketErrors_{0};
    std::atomic<uint64_t> totalTransferErrors_{0};
};

// Serializes Uac2CaptureStreamInfo + sessionHandle into a JSON string for JNI handoff.
std::string toCaptureStartJson(const Uac2CaptureStreamInfo& info, int64_t sessionHandle);

} // namespace tonex::uac2
