#pragma once

#include "aaudio_monitor.h"
#include "pcm_decoder.h"
#include "pcm_encoder.h"
#include "spsc_ring_buffer.h"
#include "uac2_descriptors.h"
#include "uac2_feedback_pacer.h"
#include "uac2_mixer.h"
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
    uint32_t requestedSampleRateHz = 44100;       // 0 = auto from GET_RANGE / GET_CUR
    uint32_t numUrbs = 12;                        // clamped to [4, 32]
    uint32_t packetsPerUrb = 0;                   // 0 = auto (32 for HS/SS, 8 for FS)
    uint32_t ringCapacityFrames = 16384;          // ~371 ms @ 44.1 kHz (rounded up to power-of-two)
    bool enablePlayback = true;                   // enable full-duplex ISO OUT + Feedback when available
    uint32_t playbackRingCapacityFrames = 16384;  // ~371 ms @ 44.1 kHz (rounded up to power-of-two)
    uint32_t playbackNumUrbs = 0;                 // 0 = match numUrbs; clamped to [4, 32]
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

    // Full-duplex playback metadata (populated when playbackEnabled == true)
    bool playbackEnabled = false;
    uint8_t asOutInterface = 0;
    uint8_t playbackAltSetting = 0;
    uint8_t playbackEndpointAddress = 0;
    uint16_t playbackPacketSizeBytes = 0;
    uint8_t playbackChannels = 0;
    uint8_t playbackSubslotSize = 0;
    uint8_t playbackBitResolution = 0;
    uint32_t playbackRingCapacityFrames = 0;
    std::string playbackPcmFormat;
    bool hasFeedbackEndpoint = false;
    uint8_t feedbackEndpointAddress = 0;
    uint16_t feedbackPacketSizeBytes = 0;
    uint8_t feedbackInterval = 0;
    uint32_t playbackNumUrbs = 0;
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

    // Full-duplex playback & feedback telemetry
    bool playbackEnabled = false;
    uint64_t playbackFramesWritten = 0;
    uint64_t playbackUnderruns = 0;
    uint32_t playbackRingAvailableFrames = 0;
    uint64_t feedbackRateMilliHz = 0;
    uint64_t playbackPacketsOk = 0;
    uint64_t playbackPacketErrors = 0;
    uint64_t feedbackPacketsOk = 0;

    // Live cross-clock AAudio + ASRC monitor telemetry
    bool monitorActive = false;
    uint32_t monitorSampleRateHz = 0;
    uint64_t monitorUnderruns = 0;
    uint64_t monitorLatencyMicros = 0;
};

// Real-time userspace UAC2 Full-Duplex (Isochronous IN + OUT + Feedback IN) engine.
//
// Threading & lifetime model:
// - start() wraps the Android UsbDeviceConnection FD, configures AC/AS IN (and optionally AS OUT)
//   interfaces, clock source, and feature units (leaving CDC-ACM untouched), activates alt
//   settings, and launches a dedicated high-priority USB event thread running up to three
//   concurrent async URB pools (ISO IN, ISO OUT, and ISO Feedback IN).
// - All three libusb ISO completion callbacks run exclusively on the single USB event thread
//   with ZERO heap allocations, ZERO mutex locks, ZERO JNI calls, and ZERO per-packet logging:
//     * ISO IN decodes PCM into capture SpscAudioRingBuffer (`ring_`) and optionally directly
//       into `monitorRing_` for zero-JNI-hop ASRC + AAudio live monitoring.
//     * ISO Feedback IN parses 16.16/10.14 feedback into `feedbackPacer_`.
//     * ISO OUT pulls frames from playback SpscAudioRingBuffer (`playbackRing_`), encodes via
//       `pcm_encoder` at exact packet lengths paced by `feedbackPacer_`, and cleanly zero-fills
//       silence whenever idle or underrunning (never stalls USB).
// - Audio threads pull captured frames via readSamples() and push playback frames via
//   writePlaybackSamples(), while UI threads poll lock-free telemetry via getStats().
// - Hardware mixer control transfers (Feature Units FU 2 & FU 5) execute off the RT ISO thread
//   under `controlMutex_` and never race with `teardownUsbResourcesLocked()`.
// - stop() cleanly stops AAudio live monitoring, cancels & drains all URB pools, joins the USB
//   event thread, restores alt 0 on AS IN and AS OUT, releases interfaces, re-attaches AC
//   interface first (auto-reclaiming sibling AS interfaces for Linux snd-usb-audio), and calls
//   libusb_close() and libusb_exit().
//   The caller (Kotlin) MUST close UsbDeviceConnection ONLY after stop() returns.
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

    // Consumer-only lock-free capture pull API. Returns number of frames copied to outInterleaved.
    size_t readSamples(float* outInterleaved, size_t maxFrames) noexcept;

    // Non-blocking playback push API. Returns number of frames accepted into the playback ring
    // (<= numFrames, zero-dropping on backpressure). Calling with numFrames == 0 marks a clean
    // end-of-playback so draining the remaining queued frames transitions to silence with 0
    // spurious underruns.
    size_t writePlaybackSamples(const float* interleaved, size_t numFrames) noexcept;

    // Pure NDK AAudio + ASRC live monitor controls (safe to call from control/IO threads).
    bool startAudioMonitor(int32_t outputDeviceId, float gain);
    void stopAudioMonitor();
    void setAudioMonitorGain(float gain) noexcept;

    // Thread-synchronized hardware Feature Unit mixer controls (off RT ISO thread).
    Uac2HardwareMixerInfo getHardwareMixerInfo();
    bool setCaptureMute(bool muted);
    bool setCaptureVolumeDb(float volumeDb);
    bool setPlaybackMute(bool muted);
    bool setPlaybackVolumeDb(float volumeDb);

    // Thread-safe lock-free telemetry snapshot.
    Uac2CaptureStats getStats() const noexcept;

    uint8_t channels() const noexcept { return channels_; }
    uint8_t playbackChannels() const noexcept { return playbackChannels_; }
    bool isPlaybackEnabled() const noexcept { return playbackEnabled_; }
    bool isStoppedOrDisconnected() const noexcept {
        return stopRequested_.load(std::memory_order_acquire) ||
               disconnected_.load(std::memory_order_acquire) ||
               !running_.load(std::memory_order_acquire);
    }

private:
    struct UrbSlot {
        Uac2CaptureSession* session = nullptr;
        libusb_transfer* transfer = nullptr;
        std::vector<uint8_t> buffer;
        bool inFlight = false; // Accessed exclusively on usbThread_ (and after join)
    };

    static void isoTransferCallback(libusb_transfer* transfer) noexcept;
    static void isoOutTransferCallback(libusb_transfer* transfer) noexcept;
    static void isoFeedbackTransferCallback(libusb_transfer* transfer) noexcept;

    void handleIsoCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept;
    void handleIsoOutCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept;
    void handleIsoFeedbackCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept;
    void fillPlaybackTransfer(UrbSlot& slot, libusb_transfer* transfer) noexcept;

    void probeFeatureUnitMixerLocked(
        libusb_device_handle* handle,
        uint8_t featureUnitId,
        uint8_t channels,
        const Uac2FeatureUnit* fuDesc,
        bool isCapturePath,
        Uac2FeatureUnitMixerState& outState);
    bool setFeatureUnitMuteLocked(
        Uac2FeatureUnitMixerState& state,
        bool muted,
        std::atomic<float>& swGainTarget);
    bool setFeatureUnitVolumeLocked(
        Uac2FeatureUnitMixerState& state,
        float volumeDb,
        std::atomic<float>& swGainTarget);

    void usbThreadMain();
    void teardownUsbResourcesLocked();

    std::mutex lifecycleMutex_;
    std::mutex controlMutex_;       // Guards UAC2 control transfers & mixerInfo_ against teardown; NEVER acquired on RT threads
    std::mutex playbackWriteMutex_; // Producer-side guard only; NEVER acquired on usbThread_
    UsbContext ctx_;
    WrappedUsbDevice wrapped_;
    SpscAudioRingBuffer ring_;
    SpscAudioRingBuffer playbackRing_;
    SpscAudioRingBuffer monitorRing_; // Dedicated lock-free stereo ring for zero-JNI-hop ASRC + AAudio monitor
    Uac2FeedbackPacer feedbackPacer_;
    AaudioLiveMonitor monitor_;
    std::vector<UrbSlot> urbs_;
    std::vector<UrbSlot> outUrbs_;
    std::vector<UrbSlot> fbUrbs_;
    std::thread usbThread_;

    // Capture stream geometry (immutable while usbThread_ is running)
    uint32_t sampleRateHz_ = 0;
    uint8_t acInterface_ = 0;
    uint8_t asInInterface_ = 0;
    uint8_t activeAltSetting_ = 0;
    uint8_t endpointAddress_ = 0;
    uint8_t captureInterval_ = 0;
    uint8_t channels_ = 0;
    PcmFormat pcmFormat_ = PcmFormat::Unknown;
    uint16_t packetSizeBytes_ = 0;
    uint32_t packetsPerUrb_ = 0;

    // Playback + Feedback stream geometry (immutable while usbThread_ is running)
    bool playbackEnabled_ = false;
    uint8_t asOutInterface_ = 0;
    uint8_t playbackAltSetting_ = 0;
    uint8_t playbackEndpointAddress_ = 0;
    uint8_t playbackInterval_ = 0;
    uint8_t playbackChannels_ = 0;
    uint8_t playbackSubslotSize_ = 0;
    uint8_t playbackBitResolution_ = 0;
    PcmFormat playbackPcmFormat_ = PcmFormat::Unknown;
    uint16_t playbackPacketSizeBytes_ = 0;
    uint32_t playbackPacketsPerUrb_ = 0;
    bool hasFeedbackEndpoint_ = false;
    uint8_t feedbackEndpointAddress_ = 0;
    uint16_t feedbackPacketSizeBytes_ = 0;
    uint8_t feedbackInterval_ = 0;
    uint32_t feedbackPacketsPerUrb_ = 0;

    // Hardware mixer state & control gate (protected by controlMutex_)
    bool controlClosed_ = true;
    Uac2HardwareMixerInfo mixerInfo_{};

    // RT thread playback active & smoothed software DSP gain tracking (accessed exclusively on usbThread_)
    bool playbackHadAudio_ = false;
    float captureSwGainCurrent_ = 1.0f;
    float playbackSwGainCurrent_ = 1.0f;

    // Interface claim/detach bookkeeping (protected by lifecycleMutex_)
    bool acDetached_ = false;
    bool acClaimed_ = false;
    bool asDetached_ = false;
    bool asClaimed_ = false;
    bool asOutDetached_ = false;
    bool asOutClaimed_ = false;

    // Startup handshake (usbThread_ -> start())
    std::mutex startMutex_;
    std::condition_variable startCv_;
    bool startSignaled_ = false;
    int startSubmittedCount_ = 0;
    int startOutSubmittedCount_ = 0;
    int startFbSubmittedCount_ = 0;
    int startFirstError_ = 0;

    // Event loop wake pointer (owned by usbThread_)
    int* eventCompletedPtr_ = nullptr;

    // Lock-free state & telemetry
    std::atomic<bool> stopRequested_{false};
    std::atomic<bool> running_{false};
    std::atomic<bool> disconnected_{false};
    std::atomic<bool> playbackProducerActive_{false};
    std::atomic<bool> monitorFeedEnabled_{false};
    std::atomic<float> captureSwGainTarget_{1.0f};
    std::atomic<float> playbackSwGainTarget_{1.0f};
    std::atomic<uint32_t> inFlightCount_{0};
    std::atomic<int32_t> lastErrorCode_{0};

    std::atomic<uint64_t> totalFramesCaptured_{0};
    std::atomic<uint64_t> totalPacketsOk_{0};
    std::atomic<uint64_t> totalPacketsEmpty_{0};
    std::atomic<uint64_t> totalPacketErrors_{0};
    std::atomic<uint64_t> totalTransferErrors_{0};

    std::atomic<uint64_t> playbackFramesWritten_{0};
    std::atomic<uint64_t> playbackUnderruns_{0};
    std::atomic<uint64_t> playbackPacketsOk_{0};
    std::atomic<uint64_t> playbackPacketErrors_{0};
    std::atomic<uint64_t> feedbackPacketsOk_{0};
};

// Serializes Uac2CaptureStreamInfo + sessionHandle into a JSON string for JNI handoff.
std::string toCaptureStartJson(const Uac2CaptureStreamInfo& info, int64_t sessionHandle);

} // namespace tonex::uac2
