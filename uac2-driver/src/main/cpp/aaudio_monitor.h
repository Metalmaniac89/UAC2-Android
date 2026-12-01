#pragma once

#include "asrc_resampler.h"
#include "spsc_ring_buffer.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

struct AAudioStreamStruct;
typedef struct AAudioStreamStruct AAudioStream;

namespace tonex::uac2 {

struct AaudioMonitorStats {
    bool active = false;
    uint32_t sampleRateHz = 0;
    uint64_t underruns = 0;
    uint64_t latencyMicros = 0;
};

// Pure Android NDK AAudio live output monitor bridged from the USB ISO IN clock domain
// via AsrcResampler + lock-free SpscAudioRingBuffer.
//
// Real-time safety invariants:
// - dataCallback performs ZERO locks, ZERO heap allocations, ZERO JNI, ZERO logging.
// - errorCallback NEVER closes the AAudioStream inline (avoids AAudio deadlock); instead it
//   signals a dedicated lightweight recovery worker thread to close & reopen cleanly on
//   AAUDIO_ERROR_DISCONNECTED (e.g., Bluetooth headset reconnect).
// - Never falls back to an unspecified USB device if the explicitly requested output device
//   vanishes, preventing accidental routing loops back to the detached TONEX Plug.
class AaudioLiveMonitor {
public:
    AaudioLiveMonitor() = default;
    ~AaudioLiveMonitor();

    AaudioLiveMonitor(const AaudioLiveMonitor&) = delete;
    AaudioLiveMonitor& operator=(const AaudioLiveMonitor&) = delete;

    // Starts or switches live monitoring onto outputDeviceId (> 0 = explicit Android AudioDeviceInfo.id,
    // 0 = AAudio default/unspecified) reading from *monitorRing (must remain allocated until stop()).
    // Sets *feedEnabledFlag = true once AAudio stream is running and false before closing.
    bool start(
        SpscAudioRingBuffer* monitorRing,
        std::atomic<bool>* feedEnabledFlag,
        uint32_t usbSampleRateHz,
        int32_t outputDeviceId,
        float gain);

    // Stops live monitoring, closes the AAudio stream, and joins the recovery worker thread.
    // Safe to call repeatedly or when not started.
    void stop();

    // Thread-safe lock-free gain update (0.0f = mute, 1.0f = 0 dB, smoothed inside AsrcResampler).
    void setGain(float gain) noexcept;

    // Thread-safe lock-free telemetry snapshot.
    AaudioMonitorStats getStats() const noexcept;

private:
    void stopLocked();
    bool openAndStartStreamLocked(bool isRecovery);
    void closeStreamLocked();
    void drainRingWhileStopped(SpscAudioRingBuffer* ring);
    void recoveryThreadMain();

    static int32_t dataCallback(
        AAudioStream* stream,
        void* userData,
        void* audioData,
        int32_t numFrames) noexcept;

    static void errorCallback(
        AAudioStream* stream,
        void* userData,
        int32_t error) noexcept;

    // Lock hierarchy (strictly ordered; never invert):
    //   lifecycleMutex_ -> recoveryMutex_ (briefly) / streamMutex_
    // recoveryThreadMain() NEVER acquires lifecycleMutex_ and NEVER holds recoveryMutex_ + streamMutex_ together.
    // errorCallback() NEVER acquires lifecycleMutex_ or streamMutex_ (only atomics + recoveryMutex_).
    // dataCallback() acquires ZERO locks (strict real-time path).
    std::mutex lifecycleMutex_;
    std::mutex streamMutex_;
    AAudioStream* stream_ = nullptr;
    std::atomic<SpscAudioRingBuffer*> ring_{nullptr};
    std::atomic<std::atomic<bool>*> feedEnabledFlag_{nullptr};
    AsrcResampler resampler_;

    uint32_t usbSampleRateHz_ = 44100;
    int32_t requestedDeviceId_ = 0;
    std::atomic<uint64_t> baseUnderruns_{0};

    // Dedicated background recovery thread for AAUDIO_ERROR_DISCONNECTED
    std::mutex recoveryMutex_;
    std::condition_variable recoveryCv_;
    std::thread recoveryThread_;
    bool recoveryShutdown_ = true;
    bool reconnectPending_ = false;

    // Lock-free RT controls & telemetry
    std::atomic<float> targetGain_{1.0f};
    std::atomic<bool> active_{false};
    std::atomic<uint32_t> sampleRateHz_{0};
    std::atomic<uint64_t> underruns_{0};
    std::atomic<uint64_t> latencyMicros_{0};
};

} // namespace tonex::uac2
