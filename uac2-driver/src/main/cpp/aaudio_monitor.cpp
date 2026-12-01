#include "aaudio_monitor.h"

#include <aaudio/AAudio.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <dlfcn.h>

#ifdef __ANDROID__
#include <android/log.h>
#define MON_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "Uac2AaudioMon", __VA_ARGS__)
#define MON_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "Uac2AaudioMon", __VA_ARGS__)
#define MON_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "Uac2AaudioMon", __VA_ARGS__)
#else
#define MON_LOGI(...) ((void)0)
#define MON_LOGW(...) ((void)0)
#define MON_LOGE(...) ((void)0)
#endif

namespace tonex::uac2 {

namespace {

constexpr uint8_t kMonitorChannels = 2;
constexpr size_t kDrainChunkFrames = 256;
constexpr int kMaxReconnectAttempts = 4;
constexpr int32_t kAaudioUsageGame = 14; // AAUDIO_USAGE_GAME (API 28+)

void setUsageGameIfSupported(AAudioStreamBuilder* builder) {
    using SetUsageFn = void (*)(AAudioStreamBuilder*, int32_t);
    static SetUsageFn fn = reinterpret_cast<SetUsageFn>(
        dlsym(RTLD_DEFAULT, "AAudioStreamBuilder_setUsage"));
    if (fn && builder) {
        // Signals low-latency / gaming audio path on API 28+ (including Samsung Buds / BLE LC3).
        fn(builder, kAaudioUsageGame);
    }
}

aaudio_result_t tryOpenOutputStream(
    int32_t deviceId,
    aaudio_performance_mode_t perfMode,
    AAudioStream_dataCallback dataCb,
    AAudioStream_errorCallback errCb,
    void* userData,
    AAudioStream** outStream) {
    AAudioStreamBuilder* builder = nullptr;
    aaudio_result_t rc = AAudio_createStreamBuilder(&builder);
    if (rc != AAUDIO_OK || !builder) {
        return rc != AAUDIO_OK ? rc : AAUDIO_ERROR_INTERNAL;
    }

    AAudioStreamBuilder_setDirection(builder, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setFormat(builder, AAUDIO_FORMAT_PCM_FLOAT);
    AAudioStreamBuilder_setChannelCount(builder, kMonitorChannels);
    AAudioStreamBuilder_setPerformanceMode(builder, perfMode);
    AAudioStreamBuilder_setSharingMode(builder, AAUDIO_SHARING_MODE_SHARED);
    setUsageGameIfSupported(builder);
    if (deviceId > 0) {
        AAudioStreamBuilder_setDeviceId(builder, deviceId);
    }
    AAudioStreamBuilder_setDataCallback(builder, dataCb, userData);
    AAudioStreamBuilder_setErrorCallback(builder, errCb, userData);

    rc = AAudioStreamBuilder_openStream(builder, outStream);
    AAudioStreamBuilder_delete(builder);
    return rc;
}

} // namespace

AaudioLiveMonitor::~AaudioLiveMonitor() {
    stop();
}

bool AaudioLiveMonitor::start(
    SpscAudioRingBuffer* monitorRing,
    std::atomic<bool>* feedEnabledFlag,
    uint32_t usbSampleRateHz,
    int32_t outputDeviceId,
    float gain) {
    if (!monitorRing || !feedEnabledFlag || usbSampleRateHz == 0 ||
        monitorRing->channels() != kMonitorChannels || monitorRing->capacityFrames() < 128u) {
        return false;
    }

    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);

    // Stop any previous monitor stream and recovery thread cleanly before reconfiguring
    stopLocked();

    setGain(gain);

    // Arm recovery state BEFORE opening/starting the AAudio stream so an immediate
    // AAUDIO_ERROR_DISCONNECTED callback during requestStart() is never lost or overwritten.
    {
        std::lock_guard<std::mutex> rlock(recoveryMutex_);
        recoveryShutdown_ = false;
        reconnectPending_ = false;
    }

    bool started = false;
    {
        std::lock_guard<std::mutex> lock(streamMutex_);
        ring_.store(monitorRing, std::memory_order_release);
        feedEnabledFlag_.store(feedEnabledFlag, std::memory_order_release);
        usbSampleRateHz_ = usbSampleRateHz;
        requestedDeviceId_ = outputDeviceId;
        baseUnderruns_.store(0, std::memory_order_relaxed);
        underruns_.store(0, std::memory_order_relaxed);
        sampleRateHz_.store(0, std::memory_order_relaxed);
        latencyMicros_.store(0, std::memory_order_relaxed);
        started = openAndStartStreamLocked(/*isRecovery=*/false);
    }

    if (!started) {
        // Attempt 1 closed its stream synchronously before returning; wipe any stale
        // AAUDIO_ERROR_DISCONNECTED callback it may have queued so recoveryThread_ never
        // immediately tears down a healthy stream opened on the retry.
        {
            std::lock_guard<std::mutex> rlock(recoveryMutex_);
            reconnectPending_ = false;
        }
        // One UI AudioFlinger occasionally returns transient AAUDIO_ERROR_DISCONNECTED
        // right after USB route changes; perform a single clean retry after 120 ms
        // without holding streamMutex_.
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        std::lock_guard<std::mutex> lock(streamMutex_);
        started = openAndStartStreamLocked(/*isRecovery=*/false);
    }

    if (!started) {
        {
            std::lock_guard<std::mutex> lock(streamMutex_);
            ring_.store(nullptr, std::memory_order_release);
            feedEnabledFlag_.store(nullptr, std::memory_order_release);
        }
        {
            std::lock_guard<std::mutex> rlock(recoveryMutex_);
            recoveryShutdown_ = true;
            reconnectPending_ = false;
        }
        return false;
    }

    recoveryThread_ = std::thread(&AaudioLiveMonitor::recoveryThreadMain, this);
    return true;
}

void AaudioLiveMonitor::stop() {
    std::lock_guard<std::mutex> lifecycleLock(lifecycleMutex_);
    stopLocked();
}

void AaudioLiveMonitor::stopLocked() {
    // 1. Stop USB producer from feeding the monitor ring first
    if (auto* feedFlag = feedEnabledFlag_.load(std::memory_order_acquire)) {
        feedFlag->store(false, std::memory_order_release);
    }
    active_.store(false, std::memory_order_release);

    // 2. Shut down recovery thread so it cannot race with stream teardown
    {
        std::lock_guard<std::mutex> rlock(recoveryMutex_);
        recoveryShutdown_ = true;
        reconnectPending_ = false;
    }
    recoveryCv_.notify_all();
    if (recoveryThread_.joinable()) {
        recoveryThread_.join();
    }

    // 3. Close active AAudio stream (blocks until all AAudio callbacks exit)
    std::lock_guard<std::mutex> lock(streamMutex_);
    closeStreamLocked();
    ring_.store(nullptr, std::memory_order_release);
    feedEnabledFlag_.store(nullptr, std::memory_order_release);
    sampleRateHz_.store(0, std::memory_order_relaxed);
    latencyMicros_.store(0, std::memory_order_relaxed);
}

void AaudioLiveMonitor::setGain(float gain) noexcept {
    const float clamped = std::isfinite(gain) ? std::clamp(gain, 0.0f, 2.0f) : 0.0f;
    targetGain_.store(clamped, std::memory_order_relaxed);
}

AaudioMonitorStats AaudioLiveMonitor::getStats() const noexcept {
    AaudioMonitorStats s;
    s.active = active_.load(std::memory_order_acquire);
    s.sampleRateHz = sampleRateHz_.load(std::memory_order_relaxed);
    s.underruns = underruns_.load(std::memory_order_relaxed);
    s.latencyMicros = latencyMicros_.load(std::memory_order_relaxed);
    return s;
}

void AaudioLiveMonitor::drainRingWhileStopped(SpscAudioRingBuffer* ring) {
    if (!ring) {
        return;
    }
    float discard[kDrainChunkFrames * kMonitorChannels];
    // Bounded drain loop: at most (capacity / chunk) + 2 iterations
    const size_t maxIters = (ring->capacityFrames() / kDrainChunkFrames) + 2u;
    for (size_t i = 0; i < maxIters; ++i) {
        if (ring->readFrames(discard, kDrainChunkFrames) == 0) {
            break;
        }
    }
}

bool AaudioLiveMonitor::openAndStartStreamLocked(bool isRecovery) {
    closeStreamLocked();
    SpscAudioRingBuffer* ring = ring_.load(std::memory_order_acquire);
    std::atomic<bool>* feedFlag = feedEnabledFlag_.load(std::memory_order_acquire);
    if (!ring || !feedFlag) {
        return false;
    }

    feedFlag->store(false, std::memory_order_release);

    AAudioStream* stream = nullptr;
    aaudio_result_t rc = tryOpenOutputStream(
        requestedDeviceId_,
        AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
        &AaudioLiveMonitor::dataCallback,
        &AaudioLiveMonitor::errorCallback,
        this,
        &stream);

    if (rc == AAUDIO_OK && stream && requestedDeviceId_ > 0) {
        const int32_t lowLatDevId = AAudioStream_getDeviceId(stream);
        if (lowLatDevId > 0 && lowLatDevId != requestedDeviceId_) {
            MON_LOGW("AAudio LOW_LATENCY routed to devId=%d instead of requested devId=%d; retrying PERFORMANCE_MODE_NONE",
                     lowLatDevId,
                     requestedDeviceId_);
            AAudioStream_close(stream);
            stream = nullptr;
            rc = AAUDIO_ERROR_UNAVAILABLE;
        }
    }

    if (rc != AAUDIO_OK || !stream) {
        MON_LOGW("AAudio LOW_LATENCY open failed (devId=%d, rc=%d: %s); retrying with PERFORMANCE_MODE_NONE",
                 requestedDeviceId_,
                 rc,
                 AAudio_convertResultToText(rc));
        stream = nullptr;
        rc = tryOpenOutputStream(
            requestedDeviceId_,
            AAUDIO_PERFORMANCE_MODE_NONE,
            &AaudioLiveMonitor::dataCallback,
            &AaudioLiveMonitor::errorCallback,
            this,
            &stream);
    }

    if (rc != AAUDIO_OK || !stream) {
        MON_LOGE("AAudio stream open failed (devId=%d, rc=%d: %s)",
                 requestedDeviceId_,
                 rc,
                 AAudio_convertResultToText(rc));
        return false;
    }

    const int32_t actualDeviceId = AAudioStream_getDeviceId(stream);
    if (isRecovery && requestedDeviceId_ > 0 && actualDeviceId > 0 && actualDeviceId != requestedDeviceId_) {
        MON_LOGW("AAudio recovery refused silent fallback from requested devId=%d to devId=%d",
                 requestedDeviceId_,
                 actualDeviceId);
        AAudioStream_close(stream);
        return false;
    }

    const int32_t actualRate = AAudioStream_getSampleRate(stream);
    const int32_t actualChannels = AAudioStream_getChannelCount(stream);
    const aaudio_format_t actualFmt = AAudioStream_getFormat(stream);
    if (actualRate <= 0 || actualChannels != kMonitorChannels || actualFmt != AAUDIO_FORMAT_PCM_FLOAT) {
        MON_LOGE("Unexpected AAudio stream geometry: rate=%d ch=%d fmt=%d",
                 actualRate,
                 actualChannels,
                 static_cast<int>(actualFmt));
        AAudioStream_close(stream);
        return false;
    }

    // Tune buffer size to 2 bursts (balanced low latency & glitch resistance)
    const int32_t framesPerBurst = AAudioStream_getFramesPerBurst(stream);
    const int32_t capacityFrames = AAudioStream_getBufferCapacityInFrames(stream);
    int32_t bufferSizeFrames = AAudioStream_getBufferSizeInFrames(stream);
    if (framesPerBurst > 0 && capacityFrames >= framesPerBurst) {
        const int32_t desired = std::clamp(framesPerBurst * 2, framesPerBurst, capacityFrames);
        const aaudio_result_t setRc = AAudioStream_setBufferSizeInFrames(stream, desired);
        if (setRc > 0) {
            bufferSizeFrames = setRc;
        }
    }

    // Compute burst-adaptive ASRC target fill:
    // - Low-latency paths (burst = 96..192 @ 48 kHz) target ~393..481 frames (~9..11 ms).
    // - Large-burst BT A2DP HALs (burst = 480..1920 @ 48 kHz) scale up automatically so a single
    //   AAudio callback never exceeds the buffered cushion and enters an underrun loop.
    const size_t maxSafeTarget = std::max<size_t>(64u, ring->capacityFrames() / 2u);
    size_t dynamicTargetFill = 512u;
    if (framesPerBurst > 0) {
        const size_t burstInFrames = static_cast<size_t>(std::ceil(
            static_cast<double>(framesPerBurst) *
            static_cast<double>(usbSampleRateHz_) / static_cast<double>(actualRate)));
        const size_t usbUrbFrames = static_cast<size_t>(std::ceil(
            static_cast<double>(usbSampleRateHz_) * 0.004)); // ~4 ms HS USB URB (~176f @ 44.1 kHz)
        dynamicTargetFill = burstInFrames + usbUrbFrames + 128u;
    }
    const size_t targetFillFrames = std::clamp<size_t>(
        dynamicTargetFill,
        std::min<size_t>(384u, maxSafeTarget),
        maxSafeTarget);

    AsrcResampler::Config asrcCfg;
    asrcCfg.nominalSrcRateHz = static_cast<double>(usbSampleRateHz_);
    asrcCfg.nominalDstRateHz = static_cast<double>(actualRate);
    asrcCfg.channels = kMonitorChannels;
    asrcCfg.targetFillFrames = targetFillFrames;
    asrcCfg.maxTrimRatio = 0.01; // +/-1% max trim; steady-state < 0.005%
    if (!resampler_.init(asrcCfg)) {
        MON_LOGE("Failed to initialize AsrcResampler (%u Hz -> %d Hz)",
                 usbSampleRateHz_,
                 actualRate);
        AAudioStream_close(stream);
        return false;
    }

    // Drain any stale frames while stream is stopped (we are the sole consumer)
    drainRingWhileStopped(ring);

    stream_ = stream;
    sampleRateHz_.store(static_cast<uint32_t>(actualRate), std::memory_order_relaxed);

    const double ringLatencySec =
        static_cast<double>(asrcCfg.targetFillFrames) / static_cast<double>(usbSampleRateHz_);
    const double aaudioLatencySec =
        static_cast<double>(std::max(bufferSizeFrames, framesPerBurst)) / static_cast<double>(actualRate);
    const uint64_t estMicros = static_cast<uint64_t>(std::llround((ringLatencySec + aaudioLatencySec) * 1e6));
    latencyMicros_.store(estMicros, std::memory_order_relaxed);

    rc = AAudioStream_requestStart(stream_);
    if (rc != AAUDIO_OK) {
        MON_LOGE("AAudioStream_requestStart failed: %d (%s)", rc, AAudio_convertResultToText(rc));
        AAudioStream_close(stream_);
        stream_ = nullptr;
        sampleRateHz_.store(0, std::memory_order_relaxed);
        latencyMicros_.store(0, std::memory_order_relaxed);
        return false;
    }

    active_.store(true, std::memory_order_release);
    feedFlag->store(true, std::memory_order_release);

    MON_LOGI("AAudio live monitor started: usb=%u Hz -> aaudio=%d Hz, devId=%d (actual=%d), burst=%d, buf=%d, targetFill=%zu, estLat=%.1f ms",
             usbSampleRateHz_,
             actualRate,
             requestedDeviceId_,
             actualDeviceId,
             framesPerBurst,
             bufferSizeFrames,
             asrcCfg.targetFillFrames,
             static_cast<double>(estMicros) / 1000.0);
    return true;
}

void AaudioLiveMonitor::closeStreamLocked() {
    if (auto* feedFlag = feedEnabledFlag_.load(std::memory_order_acquire)) {
        feedFlag->store(false, std::memory_order_release);
    }
    active_.store(false, std::memory_order_release);

    if (stream_) {
        AAudioStream_requestStop(stream_);
        AAudioStream_close(stream_);
        stream_ = nullptr;
    }
}

void AaudioLiveMonitor::recoveryThreadMain() {
    for (;;) {
        {
            std::unique_lock<std::mutex> rlock(recoveryMutex_);
            recoveryCv_.wait(rlock, [this]() {
                return recoveryShutdown_ || reconnectPending_;
            });
            if (recoveryShutdown_) {
                return;
            }
            reconnectPending_ = false;
        }

        // Close broken stream FIRST under streamMutex_ so dataCallback() has fully exited
        // before snapshotting baseUnderruns_ (eliminates dataCallback vs recoveryThread race).
        int32_t devId = 0;
        {
            std::lock_guard<std::mutex> lock(streamMutex_);
            devId = requestedDeviceId_;
            closeStreamLocked();
            baseUnderruns_.store(underruns_.load(std::memory_order_relaxed), std::memory_order_relaxed);
        }

        MON_LOGW("AAudio monitor disconnected — starting automatic recovery (devId=%d)", devId);

        bool recovered = false;
        for (int attempt = 1; attempt <= kMaxReconnectAttempts; ++attempt) {
            {
                std::unique_lock<std::mutex> rlock(recoveryMutex_);
                recoveryCv_.wait_for(
                    rlock,
                    std::chrono::milliseconds(250 * attempt),
                    [this]() { return recoveryShutdown_; });
                if (recoveryShutdown_) {
                    return;
                }
            }

            std::lock_guard<std::mutex> lock(streamMutex_);
            if (openAndStartStreamLocked(/*isRecovery=*/true)) {
                MON_LOGI("AAudio monitor recovered on attempt %d (devId=%d)", attempt, devId);
                recovered = true;
                break;
            }
        }

        if (!recovered) {
            MON_LOGW("AAudio monitor could not reopen devId=%d after %d attempts; staying off",
                     devId,
                     kMaxReconnectAttempts);
        }
    }
}

int32_t AaudioLiveMonitor::dataCallback(
    AAudioStream* stream,
    void* userData,
    void* audioData,
    int32_t numFrames) noexcept {
    // STRICT REAL-TIME PATH: ZERO locks, ZERO heap allocations, ZERO JNI, ZERO logging!
    if (!userData || !audioData || numFrames <= 0) {
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    auto* self = static_cast<AaudioLiveMonitor*>(userData);
    SpscAudioRingBuffer* ring = self->ring_.load(std::memory_order_acquire);
    if (!ring) {
        std::memset(audioData, 0, static_cast<size_t>(numFrames) * kMonitorChannels * sizeof(float));
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    const float gain = self->targetGain_.load(std::memory_order_relaxed);
    self->resampler_.processFromRing(
        *ring,
        static_cast<float*>(audioData),
        static_cast<size_t>(numFrames),
        gain);

    const int32_t aaudioXruns = stream ? std::max<int32_t>(0, AAudioStream_getXRunCount(stream)) : 0;
    const uint64_t totalUnderruns =
        self->baseUnderruns_.load(std::memory_order_relaxed) +
        self->resampler_.underrunCount() +
        static_cast<uint64_t>(aaudioXruns);
    self->underruns_.store(totalUnderruns, std::memory_order_relaxed);

    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AaudioLiveMonitor::errorCallback(
    AAudioStream* /*stream*/,
    void* userData,
    int32_t error) noexcept {
    if (!userData) {
        return;
    }
    auto* self = static_cast<AaudioLiveMonitor*>(userData);
    MON_LOGW("AAudio errorCallback: %d (%s)", error, AAudio_convertResultToText(error));
    if (auto* feedFlag = self->feedEnabledFlag_.load(std::memory_order_acquire)) {
        feedFlag->store(false, std::memory_order_release);
    }
    self->active_.store(false, std::memory_order_release);
    if (error == AAUDIO_ERROR_DISCONNECTED) {
        {
            std::lock_guard<std::mutex> rlock(self->recoveryMutex_);
            if (!self->recoveryShutdown_) {
                self->reconnectPending_ = true;
            }
        }
        self->recoveryCv_.notify_one();
    }
}

} // namespace tonex::uac2
