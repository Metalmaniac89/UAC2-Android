#include "uac2_capture.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <libusb.h>
#include <pthread.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/time.h>
#include <thread>

#ifdef __ANDROID__
#include <android/log.h>
#define UAC2_LOGI(...) __android_log_print(ANDROID_LOG_INFO, "Uac2Native", __VA_ARGS__)
#define UAC2_LOGW(...) __android_log_print(ANDROID_LOG_WARN, "Uac2Native", __VA_ARGS__)
#define UAC2_LOGE(...) __android_log_print(ANDROID_LOG_ERROR, "Uac2Native", __VA_ARGS__)
#else
#define UAC2_LOGI(...) ((void)0)
#define UAC2_LOGW(...) ((void)0)
#define UAC2_LOGE(...) ((void)0)
#endif

namespace tonex::uac2 {

namespace {

constexpr unsigned int kControlTimeoutMs = 1000;
constexpr unsigned int kMixerControlTimeoutMs = 500;
constexpr uint8_t kUac2ReqCur = 0x01;
constexpr uint8_t kUac2ReqRange = 0x02;
constexpr uint8_t kUac2FuMuteControl = 0x01;
constexpr uint8_t kUac2FuVolumeControl = 0x02;
constexpr size_t kMaxClockRangeBufBytes = 4096;
constexpr size_t kDecodeStackFloats = 1024;   // 4 KB stack scratch buffer in ISO IN callback
constexpr size_t kPlaybackStackFloats = 1024; // 4 KB stack scratch buffer in ISO OUT callback
constexpr size_t kMonitorRingCapacityFrames = 4096; // ~92.9 ms max capacity @ 44.1 kHz (actual latency set dynamically by ASRC targetFillFrames)
constexpr uint32_t kNumFeedbackUrbs = 4;
constexpr uint32_t kPacketsPerFeedbackUrb = 4;
constexpr int kMaxCancelDrainMs = 500;
constexpr float kSwGainSmoothAlpha = 0.01f;

inline void applySmoothedGain(
    float* interleaved,
    size_t frames,
    size_t channels,
    float& currentGain,
    float targetGain) noexcept {
    if (!interleaved || frames == 0 || channels == 0) {
        return;
    }
    const float safeTarget = std::isfinite(targetGain) ? std::clamp(targetGain, 0.0f, 4.0f) : 0.0f;
    if (!std::isfinite(currentGain)) {
        currentGain = safeTarget;
    }
    if (currentGain == 1.0f && safeTarget == 1.0f) {
        return;
    }
    if (currentGain == 0.0f && safeTarget == 0.0f) {
        std::memset(interleaved, 0, frames * channels * sizeof(float));
        return;
    }
    for (size_t f = 0; f < frames; ++f) {
        currentGain += kSwGainSmoothAlpha * (safeTarget - currentGain);
        if (std::fabs(safeTarget - currentGain) < 1e-5f) {
            currentGain = safeTarget;
        }
        const size_t base = f * channels;
        for (size_t c = 0; c < channels; ++c) {
            const float s = interleaved[base + c];
            const float scaled = std::isfinite(s) ? (s * currentGain) : 0.0f;
            interleaved[base + c] = std::clamp(scaled, -1.0f, 1.0f);
        }
    }
}

uint16_t readU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

void writeU32Le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

std::string speedToString(int speed) {
    switch (speed) {
        case LIBUSB_SPEED_LOW: return "LOW (1.5 Mbps)";
        case LIBUSB_SPEED_FULL: return "FULL (12 Mbps)";
        case LIBUSB_SPEED_HIGH: return "HIGH (480 Mbps)";
        case LIBUSB_SPEED_SUPER: return "SUPER (5 Gbps)";
        case LIBUSB_SPEED_SUPER_PLUS: return "SUPER_PLUS (10 Gbps)";
        default: return "UNKNOWN";
    }
}

// Produces pure 7-bit ASCII JSON string content (all control bytes and bytes >= 0x7F
// are escaped as \u00XX), ensuring valid JSON and Modified UTF-8 safety for JNI NewStringUTF.
std::string escapeJson(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (unsigned char c : in) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u || c >= 0x7Fu) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

int32_t transferStatusToLibusbError(libusb_transfer_status status) noexcept {
    switch (status) {
        case LIBUSB_TRANSFER_COMPLETED: return LIBUSB_SUCCESS;
        case LIBUSB_TRANSFER_ERROR: return LIBUSB_ERROR_IO;
        case LIBUSB_TRANSFER_TIMED_OUT: return LIBUSB_ERROR_TIMEOUT;
        case LIBUSB_TRANSFER_CANCELLED: return LIBUSB_ERROR_INTERRUPTED;
        case LIBUSB_TRANSFER_STALL: return LIBUSB_ERROR_PIPE;
        case LIBUSB_TRANSFER_NO_DEVICE: return LIBUSB_ERROR_NO_DEVICE;
        case LIBUSB_TRANSFER_OVERFLOW: return LIBUSB_ERROR_OVERFLOW;
        default: return LIBUSB_ERROR_OTHER;
    }
}

bool fetchRawConfigViaControlTransfer(
    libusb_device_handle* handle,
    uint8_t numConfigurations,
    uint8_t activeConfigValue,
    std::vector<uint8_t>& outCompleteBytes,
    std::vector<uint8_t>& outTruncatedFallback) {
    const uint8_t maxConfigs = std::max<uint8_t>(1, numConfigurations);
    for (uint8_t cfgIdx = 0; cfgIdx < maxConfigs; ++cfgIdx) {
        uint8_t header[9] = {};
        const int hdrRc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD | LIBUSB_RECIPIENT_DEVICE,
            LIBUSB_REQUEST_GET_DESCRIPTOR,
            static_cast<uint16_t>((LIBUSB_DT_CONFIG << 8) | cfgIdx),
            0,
            header,
            sizeof(header),
            kControlTimeoutMs);
        if (hdrRc < 9 || header[1] != LIBUSB_DT_CONFIG) {
            continue;
        }
        const uint16_t totalLength = readU16Le(header + 2);
        const uint8_t configValue = header[5];
        if (activeConfigValue != 0 && configValue != activeConfigValue && cfgIdx + 1 < maxConfigs) {
            continue;
        }
        if (totalLength < 9 || totalLength > 8192) {
            continue;
        }

        std::vector<uint8_t> fullBuf(totalLength, 0);
        const int fullRc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_STANDARD | LIBUSB_RECIPIENT_DEVICE,
            LIBUSB_REQUEST_GET_DESCRIPTOR,
            static_cast<uint16_t>((LIBUSB_DT_CONFIG << 8) | cfgIdx),
            0,
            fullBuf.data(),
            totalLength,
            kControlTimeoutMs);
        if (fullRc == static_cast<int>(totalLength)) {
            outCompleteBytes = std::move(fullBuf);
            return true;
        }
        if (fullRc >= 9 && outTruncatedFallback.empty()) {
            fullBuf.resize(static_cast<size_t>(fullRc));
            outTruncatedFallback = std::move(fullBuf);
        }
    }
    return false;
}

const Uac2CapturePath* selectBestCapturePath(const Uac2ParsedConfig& config) {
    const Uac2CapturePath* best = nullptr;
    int bestScore = -1;
    for (const auto& cp : config.capturePaths) {
        const PcmFormat fmt = detectPcmFormat(cp.subslotSize, cp.bitResolution);
        if (fmt == PcmFormat::Unknown || cp.channels == 0 || cp.channels > 8 ||
            cp.maxPacketSize == 0 || cp.endpointAddress == 0) {
            continue;
        }
        int score = 0;
        if (cp.channels == 2) score += 100;
        score += static_cast<int>(cp.bitResolution);
        if (cp.resolvedClockSourceId != 0) score += 20;
        if (score > bestScore) {
            bestScore = score;
            best = &cp;
        }
    }
    return best;
}

const Uac2PlaybackPath* selectBestPlaybackPath(
    const Uac2ParsedConfig& config,
    uint8_t requiredAcInterface,
    uint8_t captureAsInterface,
    uint8_t preferredClockSourceId) {
    const Uac2PlaybackPath* best = nullptr;
    int bestScore = -1;
    for (const auto& pp : config.playbackPaths) {
        const PcmFormat fmt = detectPcmFormat(pp.subslotSize, pp.bitResolution);
        if (fmt == PcmFormat::Unknown || pp.channels == 0 || pp.channels > 8 ||
            pp.maxPacketSize == 0 || pp.endpointAddress == 0) {
            continue;
        }
        // Full-duplex session claims a single AC interface and distinct AS IN / AS OUT interfaces.
        if (pp.audioControlInterface != requiredAcInterface ||
            pp.audioStreamingInterface == captureAsInterface) {
            continue;
        }
        const size_t frameBytes = bytesPerSample(fmt) * static_cast<size_t>(pp.channels);
        const size_t pktBytes = static_cast<size_t>(pp.maxPacketSize) *
                                static_cast<size_t>(std::max<uint8_t>(1, pp.transactionsPerMicroframe));
        if (frameBytes == 0 || pktBytes < frameBytes) {
            continue;
        }
        int score = 0;
        if (preferredClockSourceId != 0 && pp.resolvedClockSourceId == preferredClockSourceId) score += 100;
        if (pp.channels == 2) score += 50;
        if (pp.hasFeedbackEndpoint && pp.feedbackMaxPacketSize >= 3) score += 30;
        score += static_cast<int>(pp.bitResolution);
        if (score > bestScore) {
            bestScore = score;
            best = &pp;
        }
    }
    return best;
}

const Uac2FeatureUnit* findFeatureUnit(
    const Uac2ParsedConfig& config,
    uint8_t acInterface,
    uint8_t featureUnitId) {
    if (featureUnitId == 0) {
        return nullptr;
    }
    for (const auto& ac : config.audioControls) {
        if (ac.interfaceNumber != acInterface) {
            continue;
        }
        for (const auto& fu : ac.featureUnits) {
            if (fu.unitId == featureUnitId) {
                return &fu;
            }
        }
    }
    return nullptr;
}

bool isRateInRanges(uint32_t rateHz, const std::vector<Uac2ClockRangeEntry>& ranges) {
    for (const auto& r : ranges) {
        if (rateHz < r.minHz || rateHz > r.maxHz) {
            continue;
        }
        if (r.resHz == 0) {
            if (rateHz == r.minHz) {
                return true;
            }
        } else if ((rateHz - r.minHz) % r.resHz == 0) {
            return true;
        }
    }
    return false;
}

std::vector<Uac2ClockRangeEntry> queryClockSampleRateRanges(
    libusb_device_handle* handle,
    uint8_t acInterface,
    uint8_t clockSourceId) {
    std::vector<Uac2ClockRangeEntry> result;
    const uint16_t wIndex = static_cast<uint16_t>((static_cast<uint16_t>(clockSourceId) << 8) | acInterface);

    std::vector<uint8_t> rangeBuf(256, 0);
    int rangeRc = libusb_control_transfer(
        handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
        kUac2ReqRange,
        static_cast<uint16_t>(kUac2CsSamFreqControl << 8),
        wIndex,
        rangeBuf.data(),
        static_cast<uint16_t>(rangeBuf.size()),
        kControlTimeoutMs);

    if (rangeRc < 2) {
        return result;
    }

    const uint16_t numSubRanges = readU16Le(rangeBuf.data());
    const size_t neededBytes = 2u + static_cast<size_t>(numSubRanges) * 12u;
    if (static_cast<size_t>(rangeRc) == rangeBuf.size() && neededBytes > rangeBuf.size()) {
        const size_t resized = std::min(neededBytes, kMaxClockRangeBufBytes);
        std::vector<uint8_t> largerBuf(resized, 0);
        const int retryRc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqRange,
            static_cast<uint16_t>(kUac2CsSamFreqControl << 8),
            wIndex,
            largerBuf.data(),
            static_cast<uint16_t>(largerBuf.size()),
            kControlTimeoutMs);
        if (retryRc >= 2) {
            rangeBuf = std::move(largerBuf);
            rangeRc = retryRc;
        }
    }

    const uint16_t finalSubRanges = readU16Le(rangeBuf.data());
    const size_t maxEntries = static_cast<size_t>((rangeRc - 2) / 12);
    const size_t count = std::min<size_t>(finalSubRanges, maxEntries);
    result.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* entry = rangeBuf.data() + 2 + i * 12;
        Uac2ClockRangeEntry e;
        e.minHz = readU32Le(entry);
        e.maxHz = readU32Le(entry + 4);
        e.resHz = readU32Le(entry + 8);
        if (e.minHz > 0 && e.maxHz >= e.minHz) {
            result.push_back(e);
        }
    }
    return result;
}

bool detachAndClaimInterface(
    libusb_device_handle* handle,
    uint8_t iface,
    bool& outDetached,
    bool& outClaimed,
    std::string& outErr) {
    outDetached = false;
    outClaimed = false;

    const int kernelActive = libusb_kernel_driver_active(handle, iface);
    if (kernelActive == 1) {
        const int drc = libusb_detach_kernel_driver(handle, iface);
        if (drc != LIBUSB_SUCCESS) {
            outErr = "libusb_detach_kernel_driver(iface " + std::to_string(iface) +
                     ") failed: " + libusb_error_name(drc);
            return false;
        }
        outDetached = true;
    }

    const int crc = libusb_claim_interface(handle, iface);
    if (crc != LIBUSB_SUCCESS) {
        outErr = "libusb_claim_interface(iface " + std::to_string(iface) +
                 ") failed: " + libusb_error_name(crc);
        if (outDetached) {
            libusb_attach_kernel_driver(handle, iface);
            outDetached = false;
        }
        return false;
    }
    outClaimed = true;
    return true;
}

// Returns false only if the device was physically disconnected (LIBUSB_ERROR_NO_DEVICE).
bool configureFeatureUnitBestEffort(
    libusb_device_handle* handle,
    uint8_t acInterface,
    uint8_t featureUnitId,
    uint8_t channels,
    const Uac2FeatureUnit* fuDesc) {
    if (featureUnitId == 0) {
        return true;
    }
    const uint16_t wIndex = static_cast<uint16_t>((static_cast<uint16_t>(featureUnitId) << 8) | acInterface);

    auto supportsMuteRw = [&](uint8_t ch) -> bool {
        if (!fuDesc || fuDesc->channelControls.empty()) {
            return true;
        }
        if (ch >= fuDesc->channelControls.size()) {
            return false;
        }
        return (fuDesc->channelControls[ch] & 0x03u) == 0x03u;
    };

    auto supportsVolumeRw = [&](uint8_t ch) -> bool {
        if (!fuDesc || fuDesc->channelControls.empty()) {
            return ch > 0; // Default to per-channel volume if descriptor absent
        }
        if (ch >= fuDesc->channelControls.size()) {
            return false;
        }
        return ((fuDesc->channelControls[ch] >> 2) & 0x03u) == 0x03u;
    };

    // Unmute master (ch 0) and per-channel (1..channels) where writable
    for (uint8_t ch = 0; ch <= channels; ++ch) {
        if (!supportsMuteRw(ch)) {
            continue;
        }
        uint8_t unmute[1] = {0x00};
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuMuteControl << 8) | ch),
            wIndex,
            unmute,
            sizeof(unmute),
            kControlTimeoutMs);
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            return false;
        }
        if (rc != 1) {
            UAC2_LOGW("Feature Unit %u ch=%u SET_CUR MUTE returned %d (%s) [non-fatal]",
                      static_cast<unsigned>(featureUnitId),
                      static_cast<unsigned>(ch),
                      rc,
                      rc < 0 ? libusb_error_name(rc) : "short");
        }
    }

    // Set 0 dB volume (0x0000 in 1/256 dB) on channels 1..channels (and master if writable)
    for (uint8_t ch = 0; ch <= channels; ++ch) {
        if (!supportsVolumeRw(ch)) {
            continue;
        }
        uint8_t zeroDb[2] = {0x00, 0x00};
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuVolumeControl << 8) | ch),
            wIndex,
            zeroDb,
            sizeof(zeroDb),
            kControlTimeoutMs);
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            return false;
        }
        if (rc != 2) {
            UAC2_LOGW("Feature Unit %u ch=%u SET_CUR VOLUME(0 dB) returned %d (%s) [non-fatal]",
                      static_cast<unsigned>(featureUnitId),
                      static_cast<unsigned>(ch),
                      rc,
                      rc < 0 ? libusb_error_name(rc) : "short");
        }
    }
    return true;
}

void elevateAudioThreadPriority() {
    pthread_setname_np(pthread_self(), "uac2-iso-io");
    // Try Android THREAD_PRIORITY_URGENT_AUDIO (-19), falling back gently if restricted.
    const int targets[] = {-19, -16, -10, -8};
    for (int prio : targets) {
        if (setpriority(PRIO_PROCESS, 0, prio) == 0) {
            UAC2_LOGI("USB ISO I/O event thread priority set to nice=%d", prio);
            return;
        }
    }
    UAC2_LOGW("Could not elevate USB ISO I/O thread priority (continuing with default nice)");
}

} // namespace

Uac2CaptureSession::~Uac2CaptureSession() {
    stop();
}

Uac2CaptureStreamInfo Uac2CaptureSession::start(
    int fd,
    int expectedVid,
    int expectedPid,
    const uint8_t* fallbackRawDescriptors,
    size_t fallbackRawLen,
    const Uac2CaptureConfig& config) {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);

    // Ensure clean state if reused
    monitorFeedEnabled_.store(false, std::memory_order_release);
    monitor_.stop();
    if (usbThread_.joinable() || wrapped_.handle() || ctx_.get()) {
        stopRequested_.store(true, std::memory_order_release);
        if (ctx_.get()) {
            libusb_interrupt_event_handler(ctx_.get());
        }
        if (usbThread_.joinable()) {
            usbThread_.join();
        }
        teardownUsbResourcesLocked();
    }
    disconnected_.store(false, std::memory_order_relaxed);
    stopRequested_.store(false, std::memory_order_relaxed);

    Uac2CaptureStreamInfo info;
    std::string err;

    if (ctx_.init(&err) != LIBUSB_SUCCESS) {
        info.errorMessage = err;
        UAC2_LOGE("startCapture: %s", err.c_str());
        return info;
    }

    if (wrapped_.wrap(ctx_, fd, &err) != LIBUSB_SUCCESS) {
        info.errorMessage = err;
        UAC2_LOGE("startCapture: %s", err.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    libusb_device_handle* handle = wrapped_.handle();
    libusb_device* dev = wrapped_.device();

    libusb_device_descriptor devDesc = {};
    const int ddRc = libusb_get_device_descriptor(dev, &devDesc);
    if (ddRc != LIBUSB_SUCCESS) {
        info.errorMessage = std::string("libusb_get_device_descriptor failed: ") + libusb_error_name(ddRc);
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    const int usbSpeedVal = libusb_get_device_speed(dev);
    info.usbSpeed = speedToString(usbSpeedVal);

    if (expectedVid > 0 && expectedPid > 0 &&
        (devDesc.idVendor != static_cast<uint16_t>(expectedVid) ||
         devDesc.idProduct != static_cast<uint16_t>(expectedPid))) {
        UAC2_LOGW("Wrapped FD VID:PID %04x:%04x differs from expected %04x:%04x",
                  devDesc.idVendor,
                  devDesc.idProduct,
                  expectedVid & 0xFFFF,
                  expectedPid & 0xFFFF);
    }

    uint8_t activeConfigValue = 0;
    libusb_config_descriptor* activeCfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &activeCfg) == LIBUSB_SUCCESS && activeCfg) {
        activeConfigValue = activeCfg->bConfigurationValue;
        libusb_free_config_descriptor(activeCfg);
        activeCfg = nullptr;
    }

    std::vector<uint8_t> completeRawConfig;
    std::vector<uint8_t> truncatedControlFallback;
    Uac2ParsedConfig parsedConfig;

    if (fetchRawConfigViaControlTransfer(
            handle,
            devDesc.bNumConfigurations,
            activeConfigValue,
            completeRawConfig,
            truncatedControlFallback)) {
        parsedConfig = parseRawConfigurationDescriptor(completeRawConfig.data(), completeRawConfig.size());
    } else if (fallbackRawDescriptors && fallbackRawLen > 0) {
        parsedConfig = parseRawDeviceAndConfigDescriptors(
            fallbackRawDescriptors,
            fallbackRawLen,
            activeConfigValue,
            nullptr);
    } else if (!truncatedControlFallback.empty()) {
        parsedConfig = parseRawConfigurationDescriptor(
            truncatedControlFallback.data(),
            truncatedControlFallback.size());
    } else {
        info.errorMessage = "Failed to obtain raw USB configuration descriptor";
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    if (!parsedConfig.valid) {
        info.errorMessage = "Parsed USB configuration descriptor is invalid";
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    const Uac2CapturePath* path = selectBestCapturePath(parsedConfig);
    if (!path) {
        info.errorMessage = "No supported UAC2 PCM Type I capture path found in device descriptors";
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    const PcmFormat pcmFmt = detectPcmFormat(path->subslotSize, path->bitResolution);
    if (pcmFmt == PcmFormat::Unknown) {
        info.errorMessage = "Unsupported PCM format: subslot=" + std::to_string(path->subslotSize) +
                            " bits=" + std::to_string(path->bitResolution);
        teardownUsbResourcesLocked();
        return info;
    }

    acInterface_ = path->audioControlInterface;
    asInInterface_ = path->audioStreamingInterface;
    activeAltSetting_ = path->activeAltSetting;
    endpointAddress_ = path->endpointAddress;
    captureInterval_ = path->interval;
    channels_ = path->channels;
    pcmFormat_ = pcmFmt;
    packetSizeBytes_ = static_cast<uint16_t>(
        path->maxPacketSize * std::max<uint8_t>(1, path->transactionsPerMicroframe));

    // Reset playback state before resolving optional full-duplex playback path
    playbackEnabled_ = false;
    asOutInterface_ = 0;
    playbackAltSetting_ = 0;
    playbackEndpointAddress_ = 0;
    playbackInterval_ = 0;
    playbackChannels_ = 0;
    playbackSubslotSize_ = 0;
    playbackBitResolution_ = 0;
    playbackPcmFormat_ = PcmFormat::Unknown;
    playbackPacketSizeBytes_ = 0;
    playbackPacketsPerUrb_ = 0;
    hasFeedbackEndpoint_ = false;
    feedbackEndpointAddress_ = 0;
    feedbackPacketSizeBytes_ = 0;
    feedbackInterval_ = 0;
    feedbackPacketsPerUrb_ = 0;
    playbackHadAudio_ = false;
    asOutDetached_ = false;
    asOutClaimed_ = false;

    const Uac2PlaybackPath* playbackPath = config.enablePlayback
        ? selectBestPlaybackPath(parsedConfig, acInterface_, asInInterface_, path->resolvedClockSourceId)
        : nullptr;
    if (playbackPath) {
        const PcmFormat outFmt = detectPcmFormat(playbackPath->subslotSize, playbackPath->bitResolution);
        if (outFmt != PcmFormat::Unknown) {
            playbackEnabled_ = true;
            asOutInterface_ = playbackPath->audioStreamingInterface;
            playbackAltSetting_ = playbackPath->activeAltSetting;
            playbackEndpointAddress_ = playbackPath->endpointAddress;
            playbackInterval_ = playbackPath->interval;
            playbackChannels_ = playbackPath->channels;
            playbackSubslotSize_ = playbackPath->subslotSize;
            playbackBitResolution_ = playbackPath->bitResolution;
            playbackPcmFormat_ = outFmt;
            playbackPacketSizeBytes_ = static_cast<uint16_t>(
                playbackPath->maxPacketSize *
                std::max<uint8_t>(1, playbackPath->transactionsPerMicroframe));
            if (playbackPath->hasFeedbackEndpoint &&
                playbackPath->feedbackEndpointAddress != 0 &&
                playbackPath->feedbackMaxPacketSize >= 3u) {
                hasFeedbackEndpoint_ = true;
                feedbackEndpointAddress_ = playbackPath->feedbackEndpointAddress;
                feedbackPacketSizeBytes_ = playbackPath->feedbackMaxPacketSize;
                feedbackInterval_ = playbackPath->feedbackInterval;
            }
        }
    }

    UAC2_LOGI("Resolved UAC2 capture path: AC=%u AS_IN=%u alt=%u EP=0x%02x pkt=%uB %uch %s clock=%u fu=%u",
              static_cast<unsigned>(acInterface_),
              static_cast<unsigned>(asInInterface_),
              static_cast<unsigned>(activeAltSetting_),
              static_cast<unsigned>(endpointAddress_),
              static_cast<unsigned>(packetSizeBytes_),
              static_cast<unsigned>(channels_),
              pcmFormatName(pcmFormat_),
              static_cast<unsigned>(path->resolvedClockSourceId),
              static_cast<unsigned>(path->featureUnitId));
    if (playbackEnabled_ && playbackPath) {
        UAC2_LOGI("Resolved UAC2 playback path: AS_OUT=%u alt=%u EP=0x%02x pkt=%uB %uch %s(%u-bit) fb=%d(0x%02x/%uB/int=%u) clock=%u fu=%u",
                  static_cast<unsigned>(asOutInterface_),
                  static_cast<unsigned>(playbackAltSetting_),
                  static_cast<unsigned>(playbackEndpointAddress_),
                  static_cast<unsigned>(playbackPacketSizeBytes_),
                  static_cast<unsigned>(playbackChannels_),
                  pcmFormatName(playbackPcmFormat_),
                  static_cast<unsigned>(playbackBitResolution_),
                  hasFeedbackEndpoint_ ? 1 : 0,
                  static_cast<unsigned>(feedbackEndpointAddress_),
                  static_cast<unsigned>(feedbackPacketSizeBytes_),
                  static_cast<unsigned>(feedbackInterval_),
                  static_cast<unsigned>(playbackPath->resolvedClockSourceId),
                  static_cast<unsigned>(playbackPath->featureUnitId));
    }

    // Detach kernel drivers & claim ONLY AC, AS IN, and (when full-duplex) AS OUT interfaces.
    // CDC-ACM interfaces (0 & 1 on TONEX Plug) are left completely untouched.
    if (!detachAndClaimInterface(handle, acInterface_, acDetached_, acClaimed_, err)) {
        info.errorMessage = err;
        UAC2_LOGE("startCapture: %s", err.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    if (asInInterface_ != acInterface_) {
        if (!detachAndClaimInterface(handle, asInInterface_, asDetached_, asClaimed_, err)) {
            info.errorMessage = err;
            UAC2_LOGE("startCapture: %s", err.c_str());
            teardownUsbResourcesLocked();
            return info;
        }
    }

    if (playbackEnabled_ && asOutInterface_ != acInterface_ && asOutInterface_ != asInInterface_) {
        std::string outErr;
        if (!detachAndClaimInterface(handle, asOutInterface_, asOutDetached_, asOutClaimed_, outErr)) {
            UAC2_LOGW("Could not claim AS OUT iface %u (%s); continuing capture-only",
                      static_cast<unsigned>(asOutInterface_),
                      outErr.c_str());
            playbackEnabled_ = false;
            hasFeedbackEndpoint_ = false;
        }
    }

    // 1. Clean idle baseline: SET_INTERFACE(asInInterface, 0) and SET_INTERFACE(asOutInterface, 0)
    const int alt0Rc = libusb_set_interface_alt_setting(handle, asInInterface_, 0);
    if (alt0Rc == LIBUSB_ERROR_NO_DEVICE) {
        disconnected_.store(true, std::memory_order_release);
        info.errorMessage = "Device disconnected during SET_INTERFACE(AS_IN, alt=0)";
        teardownUsbResourcesLocked();
        return info;
    }
    if (alt0Rc != LIBUSB_SUCCESS) {
        UAC2_LOGW("SET_INTERFACE(iface=%u, alt=0) returned %s (continuing)",
                  static_cast<unsigned>(asInInterface_),
                  libusb_error_name(alt0Rc));
    }

    if (playbackEnabled_) {
        const int outAlt0Rc = libusb_set_interface_alt_setting(handle, asOutInterface_, 0);
        if (outAlt0Rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during SET_INTERFACE(AS_OUT, alt=0)";
            teardownUsbResourcesLocked();
            return info;
        }
        if (outAlt0Rc != LIBUSB_SUCCESS) {
            UAC2_LOGW("SET_INTERFACE(AS_OUT iface=%u, alt=0) returned %s (continuing)",
                      static_cast<unsigned>(asOutInterface_),
                      libusb_error_name(outAlt0Rc));
        }
    }

    // 2. Clock Source sample rate negotiation & verification
    uint32_t actualSampleRateHz = config.requestedSampleRateHz != 0 ? config.requestedSampleRateHz : 44100u;
    if (path->resolvedClockSourceId != 0) {
        const uint8_t clockId = path->resolvedClockSourceId;
        const uint16_t wIndex = static_cast<uint16_t>((static_cast<uint16_t>(clockId) << 8) | acInterface_);

        const auto ranges = queryClockSampleRateRanges(handle, acInterface_, clockId);
        uint32_t targetRateHz = actualSampleRateHz;
        if (!ranges.empty()) {
            if (config.requestedSampleRateHz != 0 && isRateInRanges(config.requestedSampleRateHz, ranges)) {
                targetRateHz = config.requestedSampleRateHz;
            } else if (isRateInRanges(44100u, ranges)) {
                targetRateHz = 44100u;
            } else if (isRateInRanges(48000u, ranges)) {
                targetRateHz = 48000u;
            } else {
                targetRateHz = ranges.front().minHz;
            }
        }

        if (path->clockSourceProgrammable || ranges.empty()) {
            uint8_t freqBuf[4] = {};
            writeU32Le(freqBuf, targetRateHz);
            const int setRc = libusb_control_transfer(
                handle,
                LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
                kUac2ReqCur,
                static_cast<uint16_t>(kUac2CsSamFreqControl << 8),
                wIndex,
                freqBuf,
                sizeof(freqBuf),
                kControlTimeoutMs);
            if (setRc == 4) {
                UAC2_LOGI("SET_CUR CS_SAM_FREQ_CONTROL(clock=%u) -> %u Hz OK",
                          static_cast<unsigned>(clockId),
                          targetRateHz);
            } else if (setRc == LIBUSB_ERROR_NO_DEVICE) {
                disconnected_.store(true, std::memory_order_release);
                info.errorMessage = "Device disconnected during SET_CUR sample rate";
                teardownUsbResourcesLocked();
                return info;
            } else {
                UAC2_LOGW("SET_CUR CS_SAM_FREQ_CONTROL(clock=%u, %u Hz) returned %d (%s); verifying GET_CUR",
                          static_cast<unsigned>(clockId),
                          targetRateHz,
                          setRc,
                          setRc < 0 ? libusb_error_name(setRc) : "short");
            }
        }

        // Verify GET_CUR CS_SAM_FREQ_CONTROL
        uint8_t curBuf[4] = {};
        const int curRc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>(kUac2CsSamFreqControl << 8),
            wIndex,
            curBuf,
            sizeof(curBuf),
            kControlTimeoutMs);
        if (curRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during GET_CUR sample rate";
            teardownUsbResourcesLocked();
            return info;
        }
        if (curRc == 4) {
            const uint32_t reported = readU32Le(curBuf);
            if (reported > 0) {
                actualSampleRateHz = reported;
                UAC2_LOGI("Verified GET_CUR CS_SAM_FREQ_CONTROL -> %u Hz", actualSampleRateHz);
            } else {
                actualSampleRateHz = targetRateHz;
                UAC2_LOGW("GET_CUR CS_SAM_FREQ_CONTROL reported 0 Hz; using %u Hz", actualSampleRateHz);
            }
        } else {
            actualSampleRateHz = targetRateHz;
            UAC2_LOGW("GET_CUR CS_SAM_FREQ_CONTROL returned %d; assuming %u Hz", curRc, actualSampleRateHz);
        }

        // Verify CS_CLOCK_VALID_CONTROL if advertised (poll briefly for PLL lock)
        if (path->clockSourceHasValidityControl) {
            for (int attempt = 0; attempt < 10; ++attempt) {
                uint8_t validBuf[1] = {0};
                const int validRc = libusb_control_transfer(
                    handle,
                    LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
                    kUac2ReqCur,
                    static_cast<uint16_t>(kUac2CsClockValidControl << 8),
                    wIndex,
                    validBuf,
                    sizeof(validBuf),
                    kControlTimeoutMs);
                if (validRc == LIBUSB_ERROR_NO_DEVICE) {
                    disconnected_.store(true, std::memory_order_release);
                    info.errorMessage = "Device disconnected during CS_CLOCK_VALID_CONTROL query";
                    teardownUsbResourcesLocked();
                    return info;
                }
                if (validRc == 1) {
                    info.hasClockValid = true;
                    info.clockValid = (validBuf[0] != 0);
                    if (info.clockValid) {
                        break;
                    }
                } else {
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            UAC2_LOGI("Clock Source %u validity: has=%d valid=%d",
                      static_cast<unsigned>(clockId),
                      info.hasClockValid ? 1 : 0,
                      info.clockValid ? 1 : 0);
        }
    }

    // If playback uses a distinct programmable Clock Source (not shared with capture), configure it too.
    if (playbackEnabled_ && playbackPath &&
        playbackPath->resolvedClockSourceId != 0 &&
        playbackPath->resolvedClockSourceId != path->resolvedClockSourceId &&
        playbackPath->clockSourceProgrammable) {
        const uint16_t pbClockIndex = static_cast<uint16_t>(
            (static_cast<uint16_t>(playbackPath->resolvedClockSourceId) << 8) | acInterface_);
        uint8_t freqBuf[4] = {};
        writeU32Le(freqBuf, actualSampleRateHz);
        const int pbClkRc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>(kUac2CsSamFreqControl << 8),
            pbClockIndex,
            freqBuf,
            sizeof(freqBuf),
            kControlTimeoutMs);
        if (pbClkRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during playback Clock Source SET_CUR";
            teardownUsbResourcesLocked();
            return info;
        }
    }

    sampleRateHz_ = actualSampleRateHz;

    // 3. Feature Units: best-effort unmute & 0 dB volume for capture (FU 2) and playback (FU 5),
    // then probe GET_RANGE / GET_CUR for hardware mixer UI/SDK controls.
    const Uac2FeatureUnit* captureFuDesc =
        (path->featureUnitId != 0) ? findFeatureUnit(parsedConfig, acInterface_, path->featureUnitId) : nullptr;
    if (path->featureUnitId != 0) {
        if (!configureFeatureUnitBestEffort(handle, acInterface_, path->featureUnitId, channels_, captureFuDesc)) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during capture Feature Unit configuration";
            teardownUsbResourcesLocked();
            return info;
        }
    }
    const Uac2FeatureUnit* playbackFuDesc =
        (playbackEnabled_ && playbackPath && playbackPath->featureUnitId != 0)
            ? findFeatureUnit(parsedConfig, acInterface_, playbackPath->featureUnitId)
            : nullptr;
    if (playbackEnabled_ && playbackPath &&
        playbackPath->featureUnitId != 0 &&
        playbackPath->featureUnitId != path->featureUnitId) {
        if (!configureFeatureUnitBestEffort(
                handle,
                acInterface_,
                playbackPath->featureUnitId,
                playbackChannels_,
                playbackFuDesc)) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during playback Feature Unit configuration";
            teardownUsbResourcesLocked();
            return info;
        }
    }

    captureSwGainTarget_.store(1.0f, std::memory_order_relaxed);
    playbackSwGainTarget_.store(1.0f, std::memory_order_relaxed);
    captureSwGainCurrent_ = 1.0f;
    playbackSwGainCurrent_ = 1.0f;

    {
        std::lock_guard<std::mutex> clock(controlMutex_);
        mixerInfo_ = {};
        probeFeatureUnitMixerLocked(
            handle,
            path->featureUnitId,
            channels_,
            captureFuDesc,
            /*isCapturePath=*/true,
            mixerInfo_.capture);
        if (playbackEnabled_ && playbackPath) {
            probeFeatureUnitMixerLocked(
                handle,
                playbackPath->featureUnitId,
                playbackChannels_,
                playbackFuDesc,
                /*isCapturePath=*/false,
                mixerInfo_.playback);
        }
        controlClosed_ = false;
    }

    if (disconnected_.load(std::memory_order_acquire)) {
        info.errorMessage = "Device disconnected while probing Feature Unit mixer controls";
        teardownUsbResourcesLocked();
        return info;
    }

    // 4. Activate ISO IN alt setting (e.g. iface 3, alt 1) and ISO OUT alt setting (e.g. iface 4, alt 1)
    const int altActiveRc = libusb_set_interface_alt_setting(handle, asInInterface_, activeAltSetting_);
    if (altActiveRc != LIBUSB_SUCCESS) {
        if (altActiveRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
        }
        info.errorMessage = "SET_INTERFACE(AS_IN iface=" + std::to_string(asInInterface_) +
                            ", alt=" + std::to_string(activeAltSetting_) + ") failed: " +
                            libusb_error_name(altActiveRc);
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    if (playbackEnabled_) {
        const int outAltRc = libusb_set_interface_alt_setting(handle, asOutInterface_, playbackAltSetting_);
        if (outAltRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during SET_INTERFACE(AS_OUT)";
            teardownUsbResourcesLocked();
            return info;
        }
        if (outAltRc != LIBUSB_SUCCESS) {
            UAC2_LOGW("SET_INTERFACE(AS_OUT iface=%u, alt=%u) failed (%s); continuing capture-only",
                      static_cast<unsigned>(asOutInterface_),
                      static_cast<unsigned>(playbackAltSetting_),
                      libusb_error_name(outAltRc));
            playbackEnabled_ = false;
            hasFeedbackEndpoint_ = false;
            std::lock_guard<std::mutex> clock(controlMutex_);
            mixerInfo_.playback = {};
        }
    }

    // 5. Initialize lock-free SPSC ring buffers, feedback pacer, and URB pools
    const uint32_t numUrbs = std::clamp<uint32_t>(config.numUrbs == 0 ? 12u : config.numUrbs, 4u, 32u);
    const bool isHighOrSuperSpeed =
        (usbSpeedVal == LIBUSB_SPEED_HIGH ||
         usbSpeedVal == LIBUSB_SPEED_SUPER ||
         usbSpeedVal == LIBUSB_SPEED_SUPER_PLUS);
    const uint32_t defaultPackets = isHighOrSuperSpeed ? 32u : 8u;
    packetsPerUrb_ = std::clamp<uint32_t>(
        config.packetsPerUrb == 0 ? defaultPackets : config.packetsPerUrb,
        4u,
        128u);

    const size_t requestedRingFrames = config.ringCapacityFrames == 0 ? 16384u : config.ringCapacityFrames;
    if (!ring_.init(requestedRingFrames, channels_)) {
        info.errorMessage = "Failed to initialize capture SPSC audio ring buffer";
        teardownUsbResourcesLocked();
        return info;
    }

    monitorFeedEnabled_.store(false, std::memory_order_relaxed);
    if (!monitorRing_.init(kMonitorRingCapacityFrames, 2u)) {
        info.errorMessage = "Failed to initialize live monitor SPSC audio ring buffer";
        teardownUsbResourcesLocked();
        return info;
    }

    const size_t urbBufBytes = static_cast<size_t>(packetSizeBytes_) * static_cast<size_t>(packetsPerUrb_);
    urbs_.clear();
    urbs_.resize(numUrbs);
    for (auto& slot : urbs_) {
        slot.session = this;
        slot.inFlight = false;
        slot.buffer.assign(urbBufBytes, 0);
        slot.transfer = libusb_alloc_transfer(static_cast<int>(packetsPerUrb_));
        if (!slot.transfer) {
            info.errorMessage = "libusb_alloc_transfer (ISO IN) failed";
            teardownUsbResourcesLocked();
            return info;
        }
        libusb_fill_iso_transfer(
            slot.transfer,
            handle,
            endpointAddress_,
            slot.buffer.data(),
            static_cast<int>(slot.buffer.size()),
            static_cast<int>(packetsPerUrb_),
            &Uac2CaptureSession::isoTransferCallback,
            &slot,
            0 /* no per-URB timerfd overhead; stop() cancels explicitly */);
        libusb_set_iso_packet_lengths(slot.transfer, packetSizeBytes_);
    }

    outUrbs_.clear();
    fbUrbs_.clear();
    if (playbackEnabled_ && playbackPath) {
        const size_t reqPbRingFrames =
            config.playbackRingCapacityFrames == 0 ? 16384u : config.playbackRingCapacityFrames;
        if (!playbackRing_.init(reqPbRingFrames, playbackChannels_)) {
            info.errorMessage = "Failed to initialize playback SPSC audio ring buffer";
            teardownUsbResourcesLocked();
            return info;
        }

        const size_t outFrameBytes =
            bytesPerSample(playbackPcmFormat_) * static_cast<size_t>(playbackChannels_);
        const uint32_t maxOutFramesPerPacket =
            static_cast<uint32_t>(playbackPacketSizeBytes_ / outFrameBytes);
        feedbackPacer_.init(
            actualSampleRateHz,
            isHighOrSuperSpeed,
            playbackPath->interval,
            maxOutFramesPerPacket);

        playbackPacketsPerUrb_ = packetsPerUrb_;
        const uint32_t playbackNumUrbs = config.playbackNumUrbs == 0
            ? numUrbs
            : std::clamp<uint32_t>(config.playbackNumUrbs, 4u, 32u);
        const size_t outUrbBufBytes =
            static_cast<size_t>(playbackPacketSizeBytes_) * static_cast<size_t>(playbackPacketsPerUrb_);
        outUrbs_.resize(playbackNumUrbs);
        for (auto& slot : outUrbs_) {
            slot.session = this;
            slot.inFlight = false;
            slot.buffer.assign(outUrbBufBytes, 0);
            slot.transfer = libusb_alloc_transfer(static_cast<int>(playbackPacketsPerUrb_));
            if (!slot.transfer) {
                info.errorMessage = "libusb_alloc_transfer (ISO OUT) failed";
                teardownUsbResourcesLocked();
                return info;
            }
            libusb_fill_iso_transfer(
                slot.transfer,
                handle,
                playbackEndpointAddress_,
                slot.buffer.data(),
                static_cast<int>(slot.buffer.size()),
                static_cast<int>(playbackPacketsPerUrb_),
                &Uac2CaptureSession::isoOutTransferCallback,
                &slot,
                0);
        }

        if (hasFeedbackEndpoint_) {
            feedbackPacketsPerUrb_ = kPacketsPerFeedbackUrb;
            const size_t fbUrbBufBytes =
                static_cast<size_t>(feedbackPacketSizeBytes_) * static_cast<size_t>(feedbackPacketsPerUrb_);
            fbUrbs_.resize(kNumFeedbackUrbs);
            for (auto& slot : fbUrbs_) {
                slot.session = this;
                slot.inFlight = false;
                slot.buffer.assign(fbUrbBufBytes, 0);
                slot.transfer = libusb_alloc_transfer(static_cast<int>(feedbackPacketsPerUrb_));
                if (!slot.transfer) {
                    info.errorMessage = "libusb_alloc_transfer (ISO Feedback) failed";
                    teardownUsbResourcesLocked();
                    return info;
                }
                libusb_fill_iso_transfer(
                    slot.transfer,
                    handle,
                    feedbackEndpointAddress_,
                    slot.buffer.data(),
                    static_cast<int>(slot.buffer.size()),
                    static_cast<int>(feedbackPacketsPerUrb_),
                    &Uac2CaptureSession::isoFeedbackTransferCallback,
                    &slot,
                    0);
                libusb_set_iso_packet_lengths(slot.transfer, feedbackPacketSizeBytes_);
            }
        }
    }

    // Reset atomic telemetry
    stopRequested_.store(false, std::memory_order_relaxed);
    disconnected_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    playbackProducerActive_.store(false, std::memory_order_relaxed);
    inFlightCount_.store(0, std::memory_order_relaxed);
    lastErrorCode_.store(0, std::memory_order_relaxed);
    totalFramesCaptured_.store(0, std::memory_order_relaxed);
    totalPacketsOk_.store(0, std::memory_order_relaxed);
    totalPacketsEmpty_.store(0, std::memory_order_relaxed);
    totalPacketErrors_.store(0, std::memory_order_relaxed);
    totalTransferErrors_.store(0, std::memory_order_relaxed);
    playbackFramesWritten_.store(0, std::memory_order_relaxed);
    playbackUnderruns_.store(0, std::memory_order_relaxed);
    playbackPacketsOk_.store(0, std::memory_order_relaxed);
    playbackPacketErrors_.store(0, std::memory_order_relaxed);
    feedbackPacketsOk_.store(0, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> slock(startMutex_);
        startSignaled_ = false;
        startSubmittedCount_ = 0;
        startOutSubmittedCount_ = 0;
        startFbSubmittedCount_ = 0;
        startFirstError_ = LIBUSB_SUCCESS;
    }

    // 6. Launch dedicated USB event thread and wait for initial URB pool submission
    usbThread_ = std::thread(&Uac2CaptureSession::usbThreadMain, this);

    int submittedIn = 0;
    int submittedOut = 0;
    int submittedFb = 0;
    int firstErr = LIBUSB_SUCCESS;
    {
        std::unique_lock<std::mutex> slock(startMutex_);
        startCv_.wait(slock, [this]() { return startSignaled_; });
        submittedIn = startSubmittedCount_;
        submittedOut = startOutSubmittedCount_;
        submittedFb = startFbSubmittedCount_;
        firstErr = startFirstError_;
    }

    if (submittedIn <= 0 || disconnected_.load(std::memory_order_acquire)) {
        info.errorMessage = disconnected_.load(std::memory_order_acquire)
            ? std::string("Device disconnected while submitting initial ISO URBs")
            : std::string("Failed to submit initial ISO IN URBs: ") + libusb_error_name(firstErr);
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        stopRequested_.store(true, std::memory_order_release);
        if (ctx_.get()) {
            libusb_interrupt_event_handler(ctx_.get());
        }
        if (usbThread_.joinable()) {
            usbThread_.join();
        }
        teardownUsbResourcesLocked();
        return info;
    }

    info.ok = true;
    info.sampleRateHz = actualSampleRateHz;
    info.channels = channels_;
    info.subslotSize = path->subslotSize;
    info.bitResolution = path->bitResolution;
    info.acInterface = acInterface_;
    info.asInInterface = asInInterface_;
    info.activeAltSetting = activeAltSetting_;
    info.endpointAddress = endpointAddress_;
    info.packetSizeBytes = packetSizeBytes_;
    info.numUrbs = numUrbs;
    info.packetsPerUrb = packetsPerUrb_;
    info.ringCapacityFrames = static_cast<uint32_t>(ring_.capacityFrames());
    info.pcmFormat = pcmFormatName(pcmFormat_);

    info.playbackEnabled = playbackEnabled_;
    if (playbackEnabled_) {
        info.asOutInterface = asOutInterface_;
        info.playbackAltSetting = playbackAltSetting_;
        info.playbackEndpointAddress = playbackEndpointAddress_;
        info.playbackPacketSizeBytes = playbackPacketSizeBytes_;
        info.playbackChannels = playbackChannels_;
        info.playbackSubslotSize = playbackSubslotSize_;
        info.playbackBitResolution = playbackBitResolution_;
        info.playbackRingCapacityFrames = static_cast<uint32_t>(playbackRing_.capacityFrames());
        info.playbackPcmFormat = pcmFormatName(playbackPcmFormat_);
        info.hasFeedbackEndpoint = hasFeedbackEndpoint_ && (submittedFb > 0);
        info.feedbackEndpointAddress = feedbackEndpointAddress_;
        info.feedbackPacketSizeBytes = feedbackPacketSizeBytes_;
        info.feedbackInterval = feedbackInterval_;
        info.playbackNumUrbs = static_cast<uint32_t>(outUrbs_.size());
    } else {
        std::lock_guard<std::mutex> clock(controlMutex_);
        mixerInfo_.playback = {};
    }

    UAC2_LOGI("Stream started (%s): %u Hz %uch %s, IN=%d/%u OUT=%d/%zu FB=%d/%zu URBs x %u pkts",
              playbackEnabled_ ? "FULL-DUPLEX" : "CAPTURE-ONLY",
              info.sampleRateHz,
              static_cast<unsigned>(info.channels),
              info.pcmFormat.c_str(),
              submittedIn,
              numUrbs,
              submittedOut,
              outUrbs_.size(),
              submittedFb,
              fbUrbs_.size(),
              packetsPerUrb_);
    return info;
}

void Uac2CaptureSession::fillPlaybackTransfer(UrbSlot& slot, libusb_transfer* transfer) noexcept {
    // STRICT REAL-TIME PATH: ZERO heap allocations, ZERO mutex locks, ZERO JNI, ZERO logging!
    const size_t ch = static_cast<size_t>(playbackChannels_);
    const size_t frameBytes = bytesPerSample(playbackPcmFormat_) * ch;
    const size_t maxChunkFrames = (ch > 0) ? (kPlaybackStackFloats / ch) : 0u;
    if (frameBytes == 0 || maxChunkFrames == 0 || !transfer) {
        return;
    }

    const int numPackets = transfer->num_iso_packets;
    size_t totalFrames = 0;
    size_t totalBytes = 0;
    const size_t bufCapacity = slot.buffer.size();

    for (int i = 0; i < numPackets; ++i) {
        uint32_t pktFrames = feedbackPacer_.nextPacketFrames();
        size_t pktBytes = static_cast<size_t>(pktFrames) * frameBytes;
        if (pktBytes > static_cast<size_t>(playbackPacketSizeBytes_)) {
            pktFrames = static_cast<uint32_t>(playbackPacketSizeBytes_ / frameBytes);
            pktBytes = static_cast<size_t>(pktFrames) * frameBytes;
        }
        if (totalBytes + pktBytes > bufCapacity) {
            pktFrames = static_cast<uint32_t>((bufCapacity - totalBytes) / frameBytes);
            pktBytes = static_cast<size_t>(pktFrames) * frameBytes;
        }
        transfer->iso_packet_desc[i].length = static_cast<unsigned int>(pktBytes);
        totalFrames += pktFrames;
        totalBytes += pktBytes;
    }
    transfer->length = static_cast<int>(totalBytes);

    float scratch[kPlaybackStackFloats];
    uint8_t* dst = slot.buffer.data();
    size_t framesLeft = totalFrames;
    bool ranShort = false;

    while (framesLeft > 0) {
        const size_t want = std::min(framesLeft, maxChunkFrames);
        const size_t got = playbackRing_.readFrames(scratch, want);
        if (got > 0) {
            applySmoothedGain(
                scratch,
                got,
                ch,
                playbackSwGainCurrent_,
                playbackSwGainTarget_.load(std::memory_order_relaxed));
            const size_t dstBytes = got * frameBytes;
            encodeFloatToPcm(
                scratch,
                got,
                playbackPcmFormat_,
                playbackChannels_,
                playbackBitResolution_,
                dst,
                dstBytes);
            dst += dstBytes;
            framesLeft -= got;
            playbackHadAudio_ = true;
        }
        if (got < want) {
            // Playback ring is now empty; zero-fill all remaining frames in this URB cleanly.
            std::memset(dst, 0, framesLeft * frameBytes);
            framesLeft = 0;
            ranShort = true;
        }
    }

    if (ranShort && playbackHadAudio_) {
        if (playbackProducerActive_.load(std::memory_order_acquire)) {
            playbackUnderruns_.fetch_add(1u, std::memory_order_relaxed);
        }
        playbackHadAudio_ = false;
    }
}

void Uac2CaptureSession::usbThreadMain() {
    elevateAudioThreadPriority();

    // Submit all URB pools from the USB event thread so every libusb transfer
    // submit/cancel/callback runs single-threaded on usbThread_.
    int submittedIn = 0;
    int submittedOut = 0;
    int submittedFb = 0;
    int firstError = LIBUSB_SUCCESS;
    int fbFirstError = LIBUSB_SUCCESS;
    int outFirstError = LIBUSB_SUCCESS;

    // 1. Submit ISO IN capture URB pool
    for (auto& slot : urbs_) {
        libusb_set_iso_packet_lengths(slot.transfer, packetSizeBytes_);
        slot.inFlight = true;
        inFlightCount_.fetch_add(1u, std::memory_order_acq_rel);
        const int rc = libusb_submit_transfer(slot.transfer);
        if (rc == LIBUSB_SUCCESS) {
            ++submittedIn;
        } else {
            slot.inFlight = false;
            inFlightCount_.fetch_sub(1u, std::memory_order_acq_rel);
            if (firstError == LIBUSB_SUCCESS) {
                firstError = rc;
            }
            if (rc == LIBUSB_ERROR_NO_DEVICE) {
                disconnected_.store(true, std::memory_order_release);
                stopRequested_.store(true, std::memory_order_release);
                break;
            }
        }
    }

    // 2. Submit ISO Feedback IN URB pool (if present & capture submission did not disconnect)
    if (submittedIn > 0 && !stopRequested_.load(std::memory_order_acquire) &&
        playbackEnabled_ && hasFeedbackEndpoint_) {
        for (auto& slot : fbUrbs_) {
            libusb_set_iso_packet_lengths(slot.transfer, feedbackPacketSizeBytes_);
            slot.inFlight = true;
            inFlightCount_.fetch_add(1u, std::memory_order_acq_rel);
            const int rc = libusb_submit_transfer(slot.transfer);
            if (rc == LIBUSB_SUCCESS) {
                ++submittedFb;
            } else {
                slot.inFlight = false;
                inFlightCount_.fetch_sub(1u, std::memory_order_acq_rel);
                if (fbFirstError == LIBUSB_SUCCESS) {
                    fbFirstError = rc;
                }
                if (rc == LIBUSB_ERROR_NO_DEVICE) {
                    disconnected_.store(true, std::memory_order_release);
                    stopRequested_.store(true, std::memory_order_release);
                    break;
                }
            }
        }
    }

    // 3. Submit ISO OUT playback URB pool (pre-filled with paced silence)
    if (submittedIn > 0 && !stopRequested_.load(std::memory_order_acquire) && playbackEnabled_) {
        for (auto& slot : outUrbs_) {
            fillPlaybackTransfer(slot, slot.transfer);
            slot.inFlight = true;
            inFlightCount_.fetch_add(1u, std::memory_order_acq_rel);
            const int rc = libusb_submit_transfer(slot.transfer);
            if (rc == LIBUSB_SUCCESS) {
                ++submittedOut;
            } else {
                slot.inFlight = false;
                inFlightCount_.fetch_sub(1u, std::memory_order_acq_rel);
                if (outFirstError == LIBUSB_SUCCESS) {
                    outFirstError = rc;
                }
                if (rc == LIBUSB_ERROR_NO_DEVICE) {
                    disconnected_.store(true, std::memory_order_release);
                    stopRequested_.store(true, std::memory_order_release);
                    break;
                }
            }
        }
    }

    if (submittedIn > 0 && !stopRequested_.load(std::memory_order_acquire) && playbackEnabled_) {
        if (submittedOut <= 0) {
            UAC2_LOGW("No ISO OUT URBs could be submitted (%s); continuing capture-only",
                      libusb_error_name(outFirstError));
            playbackEnabled_ = false;
            hasFeedbackEndpoint_ = false;
            for (auto& slot : fbUrbs_) {
                if (slot.inFlight && slot.transfer) {
                    libusb_cancel_transfer(slot.transfer);
                }
            }
        } else if (hasFeedbackEndpoint_ && submittedFb <= 0) {
            UAC2_LOGW("No ISO Feedback URBs could be submitted (%s); using nominal/IN-locked pacing",
                      libusb_error_name(fbFirstError));
            hasFeedbackEndpoint_ = false;
        }
    }

    {
        std::lock_guard<std::mutex> slock(startMutex_);
        startSubmittedCount_ = submittedIn;
        startOutSubmittedCount_ = submittedOut;
        startFbSubmittedCount_ = submittedFb;
        startFirstError_ = firstError;
        startSignaled_ = true;
    }
    startCv_.notify_one();

    if (inFlightCount_.load(std::memory_order_acquire) == 0) {
        running_.store(false, std::memory_order_release);
        return;
    }

    bool cancelIssued = false;
    auto cancelStartTime = std::chrono::steady_clock::now();

    auto cancelPool = [this](std::vector<UrbSlot>& pool) {
        for (auto& slot : pool) {
            if (slot.inFlight && slot.transfer) {
                const int crc = libusb_cancel_transfer(slot.transfer);
                if (crc != LIBUSB_SUCCESS && crc != LIBUSB_ERROR_NOT_FOUND) {
                    lastErrorCode_.store(crc, std::memory_order_relaxed);
                }
            }
        }
    };

    while (inFlightCount_.load(std::memory_order_acquire) > 0) {
        if (stopRequested_.load(std::memory_order_acquire) && !cancelIssued) {
            cancelPool(urbs_);
            cancelPool(outUrbs_);
            cancelPool(fbUrbs_);
            cancelIssued = true;
            cancelStartTime = std::chrono::steady_clock::now();
        }

        struct timeval tv;
        tv.tv_sec = 0;
        tv.tv_usec = 20000; // 20 ms bounded wake interval
        int completed = 0;
        eventCompletedPtr_ = &completed;
        const int rc = libusb_handle_events_timeout_completed(ctx_.get(), &tv, &completed);
        eventCompletedPtr_ = nullptr;

        if (rc != LIBUSB_SUCCESS && rc != LIBUSB_ERROR_INTERRUPTED) {
            lastErrorCode_.store(rc, std::memory_order_relaxed);
            if (rc == LIBUSB_ERROR_NO_DEVICE) {
                disconnected_.store(true, std::memory_order_release);
                stopRequested_.store(true, std::memory_order_release);
            }
        }

        if (cancelIssued) {
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - cancelStartTime).count();
            if (elapsedMs >= kMaxCancelDrainMs) {
                UAC2_LOGW("Timed out draining %u cancelled URBs after %lld ms",
                          inFlightCount_.load(std::memory_order_acquire),
                          static_cast<long long>(elapsedMs));
                break;
            }
        }
    }

    running_.store(false, std::memory_order_release);
}

void Uac2CaptureSession::isoTransferCallback(libusb_transfer* transfer) noexcept {
    if (!transfer || !transfer->user_data) {
        return;
    }
    auto* slot = static_cast<UrbSlot*>(transfer->user_data);
    if (slot->session) {
        slot->session->handleIsoCompletion(*slot, transfer);
    }
}

void Uac2CaptureSession::isoOutTransferCallback(libusb_transfer* transfer) noexcept {
    if (!transfer || !transfer->user_data) {
        return;
    }
    auto* slot = static_cast<UrbSlot*>(transfer->user_data);
    if (slot->session) {
        slot->session->handleIsoOutCompletion(*slot, transfer);
    }
}

void Uac2CaptureSession::isoFeedbackTransferCallback(libusb_transfer* transfer) noexcept {
    if (!transfer || !transfer->user_data) {
        return;
    }
    auto* slot = static_cast<UrbSlot*>(transfer->user_data);
    if (slot->session) {
        slot->session->handleIsoFeedbackCompletion(*slot, transfer);
    }
}

void Uac2CaptureSession::handleIsoCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept {
    // STRICT REAL-TIME PATH: ZERO heap allocations, ZERO mutex locks, ZERO JNI, ZERO logging!
    slot.inFlight = false;

    const libusb_transfer_status status = transfer->status;
    if (status == LIBUSB_TRANSFER_COMPLETED) {
        float decodeBuf[kDecodeStackFloats];
        const size_t ch = static_cast<size_t>(channels_);
        const size_t maxChunkFrames = (ch > 0) ? (kDecodeStackFloats / ch) : 0u;
        const size_t frameBytes = bytesPerSample(pcmFormat_) * ch;

        uint64_t framesBatch = 0;
        uint64_t pktsOkBatch = 0;
        uint64_t pktsEmptyBatch = 0;
        uint64_t pktsErrBatch = 0;

        const bool useInFallbackPacing =
            playbackEnabled_ && !hasFeedbackEndpoint_ && frameBytes > 0 &&
            captureInterval_ == playbackInterval_;

        const int numPackets = transfer->num_iso_packets;
        for (int i = 0; i < numPackets; ++i) {
            const libusb_iso_packet_descriptor& pkt = transfer->iso_packet_desc[i];
            if (pkt.status != LIBUSB_TRANSFER_COMPLETED) {
                ++pktsErrBatch;
                continue;
            }
            const unsigned int clampedLen = std::min(pkt.actual_length, pkt.length);
            if (clampedLen == 0) {
                ++pktsEmptyBatch;
                continue;
            }
            ++pktsOkBatch;

            const uint8_t* pktData = libusb_get_iso_packet_buffer_simple(
                transfer,
                static_cast<unsigned int>(i));
            if (!pktData || frameBytes == 0 || maxChunkFrames == 0) {
                continue;
            }

            if (useInFallbackPacing) {
                const uint32_t pktFrames = static_cast<uint32_t>(clampedLen / frameBytes);
                if (pktFrames > 0) {
                    feedbackPacer_.updateFromCaptureFallback(pktFrames);
                }
            }

            size_t remainingBytes = static_cast<size_t>(clampedLen);
            const uint8_t* cursor = pktData;
            while (remainingBytes >= frameBytes) {
                const size_t decoded = decodePcmToFloat(
                    cursor,
                    remainingBytes,
                    pcmFormat_,
                    channels_,
                    decodeBuf,
                    maxChunkFrames);
                if (decoded == 0) {
                    break;
                }
                applySmoothedGain(
                    decodeBuf,
                    decoded,
                    ch,
                    captureSwGainCurrent_,
                    captureSwGainTarget_.load(std::memory_order_relaxed));
                ring_.writeFrames(decodeBuf, decoded);
                if (monitorFeedEnabled_.load(std::memory_order_acquire)) {
                    if (ch == 2u) {
                        monitorRing_.writeFrames(decodeBuf, decoded);
                    } else {
                        float monStereo[kDecodeStackFloats];
                        constexpr size_t kMonChunkFrames = kDecodeStackFloats / 2u;
                        size_t offset = 0;
                        while (offset < decoded) {
                            const size_t n = std::min(decoded - offset, kMonChunkFrames);
                            for (size_t f = 0; f < n; ++f) {
                                const size_t srcBase = (offset + f) * ch;
                                const float l = decodeBuf[srcBase];
                                const float r = (ch >= 2u) ? decodeBuf[srcBase + 1u] : l;
                                monStereo[f * 2u + 0u] = l;
                                monStereo[f * 2u + 1u] = r;
                            }
                            monitorRing_.writeFrames(monStereo, n);
                            offset += n;
                        }
                    }
                }
                framesBatch += decoded;
                const size_t consumedBytes = decoded * frameBytes;
                cursor += consumedBytes;
                remainingBytes -= consumedBytes;
            }
        }

        if (framesBatch > 0) {
            totalFramesCaptured_.fetch_add(framesBatch, std::memory_order_relaxed);
        }
        if (pktsOkBatch > 0) {
            totalPacketsOk_.fetch_add(pktsOkBatch, std::memory_order_relaxed);
        }
        if (pktsEmptyBatch > 0) {
            totalPacketsEmpty_.fetch_add(pktsEmptyBatch, std::memory_order_relaxed);
        }
        if (pktsErrBatch > 0) {
            totalPacketErrors_.fetch_add(pktsErrBatch, std::memory_order_relaxed);
        }
    } else if (status == LIBUSB_TRANSFER_NO_DEVICE) {
        disconnected_.store(true, std::memory_order_release);
        stopRequested_.store(true, std::memory_order_release);
        lastErrorCode_.store(LIBUSB_ERROR_NO_DEVICE, std::memory_order_relaxed);
        if (eventCompletedPtr_) {
            *eventCompletedPtr_ = 1;
        }
    } else if (status != LIBUSB_TRANSFER_CANCELLED) {
        totalTransferErrors_.fetch_add(1u, std::memory_order_relaxed);
        lastErrorCode_.store(transferStatusToLibusbError(status), std::memory_order_relaxed);
    }

    // Resubmit URB immediately unless stopping or disconnected
    if (!stopRequested_.load(std::memory_order_acquire) &&
        !disconnected_.load(std::memory_order_acquire)) {
        libusb_set_iso_packet_lengths(transfer, packetSizeBytes_);
        const int subRc = libusb_submit_transfer(transfer);
        if (subRc == LIBUSB_SUCCESS) {
            slot.inFlight = true;
            return;
        }
        lastErrorCode_.store(subRc, std::memory_order_relaxed);
        totalTransferErrors_.fetch_add(1u, std::memory_order_relaxed);
        if (subRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            stopRequested_.store(true, std::memory_order_release);
            if (eventCompletedPtr_) {
                *eventCompletedPtr_ = 1;
            }
        }
    }

    // Transfer retired
    const uint32_t prev = inFlightCount_.fetch_sub(1u, std::memory_order_acq_rel);
    if (prev <= 1u) {
        running_.store(false, std::memory_order_release);
        if (eventCompletedPtr_) {
            *eventCompletedPtr_ = 1;
        }
    }
}

void Uac2CaptureSession::handleIsoOutCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept {
    // STRICT REAL-TIME PATH: ZERO heap allocations, ZERO mutex locks, ZERO JNI, ZERO logging!
    slot.inFlight = false;

    const libusb_transfer_status status = transfer->status;
    if (status == LIBUSB_TRANSFER_COMPLETED) {
        const size_t outFrameBytes =
            bytesPerSample(playbackPcmFormat_) * static_cast<size_t>(playbackChannels_);
        uint64_t framesSentBatch = 0;
        uint64_t pktsOkBatch = 0;
        uint64_t pktsErrBatch = 0;

        const int numPackets = transfer->num_iso_packets;
        for (int i = 0; i < numPackets; ++i) {
            const libusb_iso_packet_descriptor& pkt = transfer->iso_packet_desc[i];
            if (pkt.status == LIBUSB_TRANSFER_COMPLETED) {
                ++pktsOkBatch;
                if (outFrameBytes > 0) {
                    framesSentBatch += static_cast<uint64_t>(pkt.length / outFrameBytes);
                }
            } else {
                ++pktsErrBatch;
            }
        }

        if (framesSentBatch > 0) {
            playbackFramesWritten_.fetch_add(framesSentBatch, std::memory_order_relaxed);
        }
        if (pktsOkBatch > 0) {
            playbackPacketsOk_.fetch_add(pktsOkBatch, std::memory_order_relaxed);
        }
        if (pktsErrBatch > 0) {
            playbackPacketErrors_.fetch_add(pktsErrBatch, std::memory_order_relaxed);
        }
    } else if (status == LIBUSB_TRANSFER_NO_DEVICE) {
        disconnected_.store(true, std::memory_order_release);
        stopRequested_.store(true, std::memory_order_release);
        lastErrorCode_.store(LIBUSB_ERROR_NO_DEVICE, std::memory_order_relaxed);
        if (eventCompletedPtr_) {
            *eventCompletedPtr_ = 1;
        }
    } else if (status != LIBUSB_TRANSFER_CANCELLED) {
        totalTransferErrors_.fetch_add(1u, std::memory_order_relaxed);
        lastErrorCode_.store(transferStatusToLibusbError(status), std::memory_order_relaxed);
    }

    // Refill & resubmit immediately unless stopping or disconnected
    if (!stopRequested_.load(std::memory_order_acquire) &&
        !disconnected_.load(std::memory_order_acquire)) {
        fillPlaybackTransfer(slot, transfer);
        const int subRc = libusb_submit_transfer(transfer);
        if (subRc == LIBUSB_SUCCESS) {
            slot.inFlight = true;
            return;
        }
        lastErrorCode_.store(subRc, std::memory_order_relaxed);
        totalTransferErrors_.fetch_add(1u, std::memory_order_relaxed);
        if (subRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            stopRequested_.store(true, std::memory_order_release);
            if (eventCompletedPtr_) {
                *eventCompletedPtr_ = 1;
            }
        }
    }

    // Transfer retired
    const uint32_t prev = inFlightCount_.fetch_sub(1u, std::memory_order_acq_rel);
    if (prev <= 1u) {
        running_.store(false, std::memory_order_release);
        if (eventCompletedPtr_) {
            *eventCompletedPtr_ = 1;
        }
    }
}

void Uac2CaptureSession::handleIsoFeedbackCompletion(UrbSlot& slot, libusb_transfer* transfer) noexcept {
    // STRICT REAL-TIME PATH: ZERO heap allocations, ZERO mutex locks, ZERO JNI, ZERO logging!
    slot.inFlight = false;

    const libusb_transfer_status status = transfer->status;
    if (status == LIBUSB_TRANSFER_COMPLETED) {
        uint64_t fbOkBatch = 0;
        const int numPackets = transfer->num_iso_packets;
        for (int i = 0; i < numPackets; ++i) {
            const libusb_iso_packet_descriptor& pkt = transfer->iso_packet_desc[i];
            if (pkt.status != LIBUSB_TRANSFER_COMPLETED) {
                continue;
            }
            const unsigned int clampedLen = std::min(pkt.actual_length, pkt.length);
            if (clampedLen < 3u) {
                continue;
            }
            const uint8_t* pktData = libusb_get_iso_packet_buffer_simple(
                transfer,
                static_cast<unsigned int>(i));
            if (pktData && feedbackPacer_.updateFromFeedbackPacket(pktData, clampedLen)) {
                ++fbOkBatch;
            }
        }
        if (fbOkBatch > 0) {
            feedbackPacketsOk_.fetch_add(fbOkBatch, std::memory_order_relaxed);
        }
    } else if (status == LIBUSB_TRANSFER_NO_DEVICE) {
        disconnected_.store(true, std::memory_order_release);
        stopRequested_.store(true, std::memory_order_release);
        lastErrorCode_.store(LIBUSB_ERROR_NO_DEVICE, std::memory_order_relaxed);
        if (eventCompletedPtr_) {
            *eventCompletedPtr_ = 1;
        }
    } else if (status != LIBUSB_TRANSFER_CANCELLED) {
        totalTransferErrors_.fetch_add(1u, std::memory_order_relaxed);
        lastErrorCode_.store(transferStatusToLibusbError(status), std::memory_order_relaxed);
    }

    // Resubmit feedback URB immediately unless disabled, stopping, or disconnected
    if (hasFeedbackEndpoint_ &&
        !stopRequested_.load(std::memory_order_acquire) &&
        !disconnected_.load(std::memory_order_acquire)) {
        libusb_set_iso_packet_lengths(transfer, feedbackPacketSizeBytes_);
        const int subRc = libusb_submit_transfer(transfer);
        if (subRc == LIBUSB_SUCCESS) {
            slot.inFlight = true;
            return;
        }
        lastErrorCode_.store(subRc, std::memory_order_relaxed);
        totalTransferErrors_.fetch_add(1u, std::memory_order_relaxed);
        if (subRc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            stopRequested_.store(true, std::memory_order_release);
            if (eventCompletedPtr_) {
                *eventCompletedPtr_ = 1;
            }
        }
    }

    // Transfer retired
    const uint32_t prev = inFlightCount_.fetch_sub(1u, std::memory_order_acq_rel);
    if (prev <= 1u) {
        running_.store(false, std::memory_order_release);
        if (eventCompletedPtr_) {
            *eventCompletedPtr_ = 1;
        }
    }
}

void Uac2CaptureSession::stop() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);

    // 1. Stop live AAudio monitor before draining USB so AAudio callback exits cleanly
    monitorFeedEnabled_.store(false, std::memory_order_release);
    monitor_.stop();

    stopRequested_.store(true, std::memory_order_release);
    playbackProducerActive_.store(false, std::memory_order_release);
    if (ctx_.get()) {
        libusb_interrupt_event_handler(ctx_.get());
    }
    if (usbThread_.joinable()) {
        usbThread_.join();
    }

    teardownUsbResourcesLocked();
    running_.store(false, std::memory_order_release);
}

void Uac2CaptureSession::teardownUsbResourcesLocked() {
    // Synchronize with any concurrent hardware mixer control transfers before touching wrapped_.handle()
    {
        std::lock_guard<std::mutex> clock(controlMutex_);
        controlClosed_ = true;
        mixerInfo_ = {};
    }

    const bool hadResources =
        !urbs_.empty() || !outUrbs_.empty() || !fbUrbs_.empty() ||
        wrapped_.handle() != nullptr || ctx_.get() != nullptr;
    if (!hadResources) {
        return;
    }

    // Free all cleanly retired transfers before closing the handle.
    // Keep any timed-out in-flight transfers and their backing buffers alive until
    // libusb_close() removes them from ctx->flying_transfers.
    auto freeRetiredPool = [](std::vector<UrbSlot>& pool) {
        for (auto& slot : pool) {
            if (slot.transfer && !slot.inFlight) {
                libusb_free_transfer(slot.transfer);
                slot.transfer = nullptr;
            }
        }
    };
    freeRetiredPool(urbs_);
    freeRetiredPool(outUrbs_);
    freeRetiredPool(fbUrbs_);

    libusb_device_handle* handle = wrapped_.handle();
    const bool isDisconnected = disconnected_.load(std::memory_order_acquire);

    if (handle) {
        // Best-effort return to alt 0 on both AS OUT and AS IN when still connected
        if (!isDisconnected && asOutClaimed_) {
            const int outAlt0Rc = libusb_set_interface_alt_setting(handle, asOutInterface_, 0);
            if (outAlt0Rc != LIBUSB_SUCCESS && outAlt0Rc != LIBUSB_ERROR_NO_DEVICE) {
                UAC2_LOGW("Teardown SET_INTERFACE(AS_OUT iface=%u, alt=0) returned %s",
                          static_cast<unsigned>(asOutInterface_),
                          libusb_error_name(outAlt0Rc));
            }
        }

        const bool asInterfaceOwned = asClaimed_ || (asInInterface_ == acInterface_ && acClaimed_);
        if (!isDisconnected && asInterfaceOwned) {
            const int alt0Rc = libusb_set_interface_alt_setting(handle, asInInterface_, 0);
            if (alt0Rc != LIBUSB_SUCCESS && alt0Rc != LIBUSB_ERROR_NO_DEVICE) {
                UAC2_LOGW("Teardown SET_INTERFACE(AS_IN iface=%u, alt=0) returned %s",
                          static_cast<unsigned>(asInInterface_),
                          libusb_error_name(alt0Rc));
            }
        }

        if (asOutClaimed_) {
            libusb_release_interface(handle, asOutInterface_);
            asOutClaimed_ = false;
        }
        if (asClaimed_) {
            libusb_release_interface(handle, asInInterface_);
            asClaimed_ = false;
        }
        if (acClaimed_) {
            libusb_release_interface(handle, acInterface_);
            acClaimed_ = false;
        }

        if (!isDisconnected) {
            // Re-attach AC interface first: Linux snd-usb-audio binds via the Audio Control
            // interface and automatically claims its sibling Audio Streaming interfaces (3 & 4).
            if (acDetached_) {
                const int arc = libusb_attach_kernel_driver(handle, acInterface_);
                if (arc != LIBUSB_SUCCESS) {
                    UAC2_LOGW("Best-effort re-attach AC iface %u returned %s",
                              static_cast<unsigned>(acInterface_),
                              libusb_error_name(arc));
                }
            }
            if (asDetached_ && asInInterface_ != acInterface_) {
                if (libusb_kernel_driver_active(handle, asInInterface_) == 0) {
                    const int arc = libusb_attach_kernel_driver(handle, asInInterface_);
                    if (arc != LIBUSB_SUCCESS && arc != LIBUSB_ERROR_BUSY) {
                        UAC2_LOGW("Best-effort re-attach AS IN iface %u returned %s",
                                  static_cast<unsigned>(asInInterface_),
                                  libusb_error_name(arc));
                    }
                }
            }
            if (asOutDetached_ && asOutInterface_ != acInterface_ && asOutInterface_ != asInInterface_) {
                if (libusb_kernel_driver_active(handle, asOutInterface_) == 0) {
                    const int arc = libusb_attach_kernel_driver(handle, asOutInterface_);
                    if (arc != LIBUSB_SUCCESS && arc != LIBUSB_ERROR_BUSY) {
                        UAC2_LOGW("Best-effort re-attach AS OUT iface %u returned %s",
                                  static_cast<unsigned>(asOutInterface_),
                                  libusb_error_name(arc));
                    }
                }
            }
        }
        asOutDetached_ = false;
        asDetached_ = false;
        acDetached_ = false;
    }

    // Strict ordering: libusb_close() BEFORE freeing any timed-out transfers and BEFORE libusb_exit().
    // libusb_close() detaches remaining flying transfers from ctx->flying_transfers while keeping
    // itransfer->dev valid so libusb_free_transfer() cleanly releases device refcounts prior to libusb_exit().
    // Note: wrapped_.close() preserves the Android FD (hpriv->fd_keep = 1);
    // Kotlin closes UsbDeviceConnection ONLY after stop() returns.
    wrapped_.close();

    auto freeAllPool = [](std::vector<UrbSlot>& pool) {
        for (auto& slot : pool) {
            if (slot.transfer) {
                libusb_free_transfer(slot.transfer);
                slot.transfer = nullptr;
            }
        }
        pool.clear();
    };
    freeAllPool(urbs_);
    freeAllPool(outUrbs_);
    freeAllPool(fbUrbs_);
    inFlightCount_.store(0, std::memory_order_release);

    ctx_.reset();

    UAC2_LOGI("Session torn down (disc=%d, inFrames=%llu, inErr=%llu, xruns=%llu, outFrames=%llu, outUnderruns=%llu, fbPkts=%llu)",
              isDisconnected ? 1 : 0,
              static_cast<unsigned long long>(totalFramesCaptured_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(totalPacketErrors_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(ring_.overrunEvents()),
              static_cast<unsigned long long>(playbackFramesWritten_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(playbackUnderruns_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(feedbackPacketsOk_.load(std::memory_order_relaxed)));
}

size_t Uac2CaptureSession::readSamples(float* outInterleaved, size_t maxFrames) noexcept {
    return ring_.readFrames(outInterleaved, maxFrames);
}

size_t Uac2CaptureSession::writePlaybackSamples(const float* interleaved, size_t numFrames) noexcept {
    if (!playbackEnabled_ ||
        stopRequested_.load(std::memory_order_acquire) ||
        disconnected_.load(std::memory_order_acquire)) {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(playbackWriteMutex_);
    if (numFrames == 0u) {
        playbackProducerActive_.store(false, std::memory_order_release);
        return 0u;
    }
    if (!interleaved) {
        return 0u;
    }

    const size_t free = playbackRing_.freeFrames();
    const size_t toWrite = std::min(numFrames, free);
    if (toWrite == 0u) {
        return 0u;
    }
    const size_t written = playbackRing_.writeFrames(interleaved, toWrite);
    if (written > 0u) {
        playbackProducerActive_.store(true, std::memory_order_release);
    }
    return written;
}

bool Uac2CaptureSession::startAudioMonitor(int32_t outputDeviceId, float gain) {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    if (isStoppedOrDisconnected() || sampleRateHz_ == 0) {
        return false;
    }
    return monitor_.start(
        &monitorRing_,
        &monitorFeedEnabled_,
        sampleRateHz_,
        outputDeviceId,
        gain);
}

void Uac2CaptureSession::stopAudioMonitor() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    monitor_.stop();
}

void Uac2CaptureSession::setAudioMonitorGain(float gain) noexcept {
    monitor_.setGain(gain);
}

void Uac2CaptureSession::probeFeatureUnitMixerLocked(
    libusb_device_handle* handle,
    uint8_t featureUnitId,
    uint8_t channels,
    const Uac2FeatureUnit* fuDesc,
    bool isCapturePath,
    Uac2FeatureUnitMixerState& outState) {
    outState = {};
    if (!handle || channels == 0) {
        return;
    }

    auto engageSoftwareFallback = [&](const char* reason, bool volOk, bool muteOk) {
        outState.softwareFallback = true;
        outState.available = true;
        outState.featureUnitId = featureUnitId;
        outState.channels = channels;
        outState.volumeReadable = true;
        outState.volumeWritable = true;
        outState.muteReadable = true;
        outState.muteWritable = true;
        outState.muted = false;
        outState.currentDb = 0.0f;
        const float maxSwDb = isCapturePath ? 6.0f : 0.0f;
        outState.ranges = {
            Uac2VolumeSubRange{
                uac2VolumeDbToRaw(-60.0f),
                uac2VolumeDbToRaw(maxSwDb),
                uac2VolumeDbToRaw(0.5f),
            }
        };
        summarizeUac2VolumeRanges(outState.ranges, outState.minDb, outState.maxDb, outState.resDb);
        UAC2_LOGI("FU %u %s (volOk=%d muteOk=%d) — engaging native lock-free SW DSP mixer [%.1f..%.1f dB step %.1f]",
                  static_cast<unsigned>(featureUnitId),
                  reason,
                  volOk ? 1 : 0,
                  muteOk ? 1 : 0,
                  static_cast<double>(outState.minDb),
                  static_cast<double>(outState.maxDb),
                  static_cast<double>(outState.resDb));
    };

    if (featureUnitId == 0) {
        engageSoftwareFallback("absent in descriptors", false, false);
        return;
    }

    outState.available = true;
    outState.featureUnitId = featureUnitId;
    outState.channels = channels;

    auto muteBits = [&](uint8_t ch) -> uint8_t {
        if (!fuDesc || fuDesc->channelControls.empty()) return 0x03u;
        if (ch >= fuDesc->channelControls.size()) return 0x00u;
        return static_cast<uint8_t>(fuDesc->channelControls[ch] & 0x03u);
    };
    auto volBits = [&](uint8_t ch) -> uint8_t {
        if (!fuDesc || fuDesc->channelControls.empty()) return (ch > 0) ? 0x03u : 0x00u;
        if (ch >= fuDesc->channelControls.size()) return 0x00u;
        return static_cast<uint8_t>((fuDesc->channelControls[ch] >> 2) & 0x03u);
    };

    const bool masterVolCapable = (volBits(0) == 0x01u || volBits(0) == 0x03u);
    const bool ch1VolCapable = (channels >= 1 && (volBits(1) == 0x01u || volBits(1) == 0x03u));
    const bool masterMuteCapable = (muteBits(0) == 0x01u || muteBits(0) == 0x03u);
    const bool ch1MuteCapable = (channels >= 1 && (muteBits(1) == 0x01u || muteBits(1) == 0x03u));

    const uint16_t wIndex = static_cast<uint16_t>((static_cast<uint16_t>(featureUnitId) << 8) | acInterface_);

    auto queryRangeOnChannel = [&](uint8_t ch, std::vector<Uac2VolumeSubRange>& ranges) -> bool {
        uint8_t buf[256] = {};
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqRange,
            static_cast<uint16_t>((kUac2FuVolumeControl << 8) | ch),
            wIndex,
            buf,
            sizeof(buf),
            kMixerControlTimeoutMs);
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            return false;
        }
        if (rc < 8) {
            return false;
        }
        return parseUac2VolumeRangeResponse(buf, static_cast<size_t>(rc), ranges);
    };

    auto getVolRaw = [&](uint8_t ch, int16_t& outRaw) -> int {
        uint8_t curVol[2] = {};
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuVolumeControl << 8) | ch),
            wIndex,
            curVol,
            sizeof(curVol),
            kMixerControlTimeoutMs);
        if (rc == 2) {
            outRaw = static_cast<int16_t>(
                static_cast<uint16_t>(curVol[0]) | (static_cast<uint16_t>(curVol[1]) << 8));
        } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
        }
        return rc;
    };

    auto setVolRaw = [&](uint8_t ch, int16_t raw) -> int {
        const uint16_t u16 = static_cast<uint16_t>(raw);
        uint8_t payload[2] = {
            static_cast<uint8_t>(u16 & 0xFFu),
            static_cast<uint8_t>((u16 >> 8) & 0xFFu),
        };
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuVolumeControl << 8) | ch),
            wIndex,
            payload,
            sizeof(payload),
            kMixerControlTimeoutMs);
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
        }
        return rc;
    };

    auto queryMute = [&](uint8_t ch, bool& outMuted) -> int {
        uint8_t curMute[1] = {};
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuMuteControl << 8) | ch),
            wIndex,
            curMute,
            sizeof(curMute),
            kMixerControlTimeoutMs);
        if (rc == 1) {
            outMuted = (curMute[0] != 0);
        } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
        }
        return rc;
    };

    auto setMuteVal = [&](uint8_t ch, bool muted) -> int {
        uint8_t val[1] = { static_cast<uint8_t>(muted ? 0x01 : 0x00) };
        const int rc = libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuMuteControl << 8) | ch),
            wIndex,
            val,
            sizeof(val),
            kMixerControlTimeoutMs);
        if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
        }
        return rc;
    };

    // Probe Volume: master channel 0 first; fall back to channel 1 if master stalls or is unsupported.
    uint8_t targetVolCh = masterVolCapable ? 0u : (ch1VolCapable ? 1u : 0u);
    bool gotRange = false;
    if (masterVolCapable) {
        gotRange = queryRangeOnChannel(0, outState.ranges);
        if (gotRange) {
            targetVolCh = 0u;
        }
    }
    if (!gotRange && ch1VolCapable && !disconnected_.load(std::memory_order_acquire)) {
        gotRange = queryRangeOnChannel(1, outState.ranges);
        if (gotRange) {
            targetVolCh = 1u;
        }
    }

    outState.useMasterVolume = (targetVolCh == 0u);
    const uint8_t activeVolBits = volBits(targetVolCh);
    outState.volumeReadable = gotRange || (activeVolBits == 0x01u || activeVolBits == 0x03u);
    outState.volumeWritable = gotRange && (activeVolBits == 0x03u);

    if (gotRange) {
        summarizeUac2VolumeRanges(outState.ranges, outState.minDb, outState.maxDb, outState.resDb);
    }

    int16_t verifiedZeroRaw = 0;

    // Verify hardware SET_CUR -> GET_CUR responsiveness (catches stubbed UAC2 FUs like TONEX Plug).
    auto verifyVolumeChannel = [&](uint8_t ch) -> bool {
        if (disconnected_.load(std::memory_order_acquire) || outState.ranges.empty()) {
            return false;
        }
        const int16_t zeroRaw = clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(0.0f), outState.ranges);
        verifiedZeroRaw = zeroRaw;
        // Pick a test value distinct from zeroRaw (handles cut-only, boost-only, and narrow ranges)
        const int16_t candidates[] = {
            clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(-6.0f), outState.ranges),
            clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(-12.0f), outState.ranges),
            clampAndQuantizeUac2Volume(uac2VolumeDbToRaw(+6.0f), outState.ranges),
            outState.ranges.front().minRaw,
            outState.ranges.back().maxRaw,
        };
        int16_t testRaw = zeroRaw;
        for (int16_t c : candidates) {
            if (c != zeroRaw && c != kUac2VolumeSilenceRaw) {
                testRaw = c;
                break;
            }
        }
        if (testRaw == zeroRaw) {
            return false;
        }
        if (setVolRaw(ch, testRaw) != 2) {
            return false;
        }
        int16_t readBack = 0;
        const int getRc = getVolRaw(ch, readBack);
        // Restore 0 dB (nearest valid step) immediately regardless of read-back result
        if (!disconnected_.load(std::memory_order_acquire)) {
            setVolRaw(ch, zeroRaw);
        }
        if (getRc != 2) {
            return false;
        }
        // Tolerance must be strictly smaller than half the step from zeroRaw so a stubbed FU
        // returning zeroRaw can never falsely pass even on coarse-resolution ranges (e.g. 6 dB step).
        const int32_t distFromZero = std::abs(static_cast<int32_t>(testRaw) - static_cast<int32_t>(zeroRaw));
        const int32_t maxNonAmbiguousTol = std::max<int32_t>(0, (distFromZero - 1) / 2);
        const int32_t tol = std::min<int32_t>(
            std::max<int32_t>(64, static_cast<int32_t>(outState.resDb * 128.0f)),
            maxNonAmbiguousTol);
        return std::abs(static_cast<int32_t>(readBack) - static_cast<int32_t>(testRaw)) <= tol;
    };

    bool hwVolumeVerified = false;
    if (outState.volumeWritable && !disconnected_.load(std::memory_order_acquire)) {
        if (verifyVolumeChannel(targetVolCh)) {
            hwVolumeVerified = true;
        } else if (targetVolCh == 0u && ch1VolCapable && (volBits(1) == 0x03u) &&
                   !disconnected_.load(std::memory_order_acquire)) {
            std::vector<Uac2VolumeSubRange> ch1Ranges;
            if (queryRangeOnChannel(1, ch1Ranges) && !ch1Ranges.empty()) {
                outState.ranges = std::move(ch1Ranges);
                summarizeUac2VolumeRanges(outState.ranges, outState.minDb, outState.maxDb, outState.resDb);
            }
            if (verifyVolumeChannel(1u)) {
                targetVolCh = 1u;
                outState.useMasterVolume = false;
                hwVolumeVerified = true;
            }
        }
        // Keep sibling channels aligned at verifiedZeroRaw when using per-channel volume
        if (hwVolumeVerified && !outState.useMasterVolume && !disconnected_.load(std::memory_order_acquire)) {
            for (uint8_t ch = 2; ch <= channels; ++ch) {
                if (volBits(ch) == 0x03u) {
                    setVolRaw(ch, verifiedZeroRaw);
                }
            }
        }
    }

    // Query final GET_CUR Volume
    if (outState.volumeReadable && !disconnected_.load(std::memory_order_acquire)) {
        int16_t raw = 0;
        if (getVolRaw(targetVolCh, raw) == 2) {
            outState.currentDb = uac2VolumeRawToDb(raw);
        }
    }

    // Probe Mute independently via a true round-trip toggle (SET_CUR(1)->GET_CUR==1, then SET_CUR(0)->GET_CUR==0).
    // Safe because ISO streaming alt settings have not been activated yet.
    outState.muteReadable = masterMuteCapable || ch1MuteCapable;
    outState.useMasterMute = masterMuteCapable;
    bool hwMuteVerified = false;
    if (outState.muteReadable && !disconnected_.load(std::memory_order_acquire)) {
        auto verifyMuteChannel = [&](uint8_t ch) -> bool {
            if (setMuteVal(ch, true) != 1) {
                return false;
            }
            bool mutedRead = false;
            const int rc1 = queryMute(ch, mutedRead);
            // Always restore unmuted immediately regardless of read-back result
            int restoreRc = -1;
            if (!disconnected_.load(std::memory_order_acquire)) {
                restoreRc = setMuteVal(ch, false);
            }
            if (rc1 != 1 || !mutedRead || restoreRc != 1) {
                return false;
            }
            bool unmutedRead = true;
            if (queryMute(ch, unmutedRead) != 1) {
                return false;
            }
            return !unmutedRead;
        };

        if (masterMuteCapable && muteBits(0) == 0x03u && verifyMuteChannel(0u)) {
            outState.useMasterMute = true;
            outState.muted = false;
            hwMuteVerified = true;
        } else if (ch1MuteCapable && muteBits(1) == 0x03u && verifyMuteChannel(1u)) {
            outState.useMasterMute = false;
            outState.muted = false;
            hwMuteVerified = true;
            for (uint8_t ch = 2; ch <= channels; ++ch) {
                if (muteBits(ch) == 0x03u && !disconnected_.load(std::memory_order_acquire)) {
                    setMuteVal(ch, false);
                }
            }
        } else {
            bool m = false;
            if (queryMute(masterMuteCapable ? 0u : 1u, m) == 1) {
                outState.muted = m;
            }
        }
    }

    outState.muteWritable = outState.useMasterMute
        ? (muteBits(0) == 0x03u || (channels >= 1 && muteBits(1) == 0x03u))
        : (channels >= 1 && muteBits(1) == 0x03u);

    // If hardware FU ignored SET_CUR on read-back (or is read-only / partially stubbed),
    // automatically engage native lock-free C++ DSP gain & mute so mixer controls remain functional.
    if (!disconnected_.load(std::memory_order_acquire) && (!hwVolumeVerified || !hwMuteVerified)) {
        // Ensure a partially working hardware FU is never left muted or attenuated behind SW DSP.
        if (hwMuteVerified || hwVolumeVerified) {
            for (uint8_t ch = 0; ch <= channels; ++ch) {
                if (disconnected_.load(std::memory_order_acquire)) {
                    break;
                }
                if (muteBits(ch) == 0x03u) {
                    setMuteVal(ch, false);
                }
                if (volBits(ch) == 0x03u) {
                    setVolRaw(ch, verifiedZeroRaw);
                }
            }
        }
        engageSoftwareFallback("hardware read-back failed", hwVolumeVerified, hwMuteVerified);
    }

    UAC2_LOGI("Probed FU %u mixer (ch=%u, mode=%s, masterVol=%d, masterMute=%d): volRW=%d [%.2f..%.2f dB step %.2f, cur=%.2f] muteRW=%d muted=%d",
              static_cast<unsigned>(featureUnitId),
              static_cast<unsigned>(channels),
              outState.softwareFallback ? "SW_DSP" : "HW_FU",
              outState.useMasterVolume ? 1 : 0,
              outState.useMasterMute ? 1 : 0,
              outState.volumeWritable ? 1 : 0,
              static_cast<double>(outState.minDb),
              static_cast<double>(outState.maxDb),
              static_cast<double>(outState.resDb),
              static_cast<double>(outState.currentDb),
              outState.muteWritable ? 1 : 0,
              outState.muted ? 1 : 0);
}

bool Uac2CaptureSession::setFeatureUnitMuteLocked(
    Uac2FeatureUnitMixerState& state,
    bool muted,
    std::atomic<float>& swGainTarget) {
    if (controlClosed_ || !state.available || !state.muteWritable ||
        stopRequested_.load(std::memory_order_acquire) ||
        disconnected_.load(std::memory_order_acquire)) {
        return false;
    }

    if (state.softwareFallback) {
        state.muted = muted;
        swGainTarget.store(uac2DbToLinearGain(state.currentDb, state.muted), std::memory_order_release);
        return true;
    }

    libusb_device_handle* handle = wrapped_.handle();
    if (!handle) {
        return false;
    }

    const uint16_t wIndex = static_cast<uint16_t>(
        (static_cast<uint16_t>(state.featureUnitId) << 8) | acInterface_);
    uint8_t val[1] = { static_cast<uint8_t>(muted ? 0x01 : 0x00) };

    auto sendMute = [&](uint8_t ch) -> int {
        return libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuMuteControl << 8) | ch),
            wIndex,
            val,
            sizeof(val),
            kMixerControlTimeoutMs);
    };

    bool anyOk = false;
    bool masterFailed = false;
    if (state.useMasterMute) {
        const int rc = sendMute(0);
        if (rc == 1) {
            anyOk = true;
        } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            return false;
        } else {
            masterFailed = true;
            UAC2_LOGW("FU %u ch=0 SET_CUR MUTE(%d) failed: %d (%s); falling back to per-channel",
                      static_cast<unsigned>(state.featureUnitId),
                      muted ? 1 : 0,
                      rc,
                      rc < 0 ? libusb_error_name(rc) : "short");
        }
    }

    if (!anyOk) {
        for (uint8_t ch = 1; ch <= state.channels; ++ch) {
            const int rc = sendMute(ch);
            if (rc == 1) {
                anyOk = true;
            } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
                disconnected_.store(true, std::memory_order_release);
                return false;
            }
        }
        if (anyOk && masterFailed) {
            state.useMasterMute = false;
        }
    }

    if (anyOk) {
        state.muted = muted;
    }
    return anyOk;
}

bool Uac2CaptureSession::setFeatureUnitVolumeLocked(
    Uac2FeatureUnitMixerState& state,
    float volumeDb,
    std::atomic<float>& swGainTarget) {
    if (controlClosed_ || !state.available || !state.volumeWritable || state.ranges.empty() ||
        stopRequested_.load(std::memory_order_acquire) ||
        disconnected_.load(std::memory_order_acquire)) {
        return false;
    }

    const int16_t rawRequested = uac2VolumeDbToRaw(volumeDb);
    const int16_t quantizedRaw = clampAndQuantizeUac2Volume(rawRequested, state.ranges);

    if (state.softwareFallback) {
        state.currentDb = uac2VolumeRawToDb(quantizedRaw);
        swGainTarget.store(uac2DbToLinearGain(state.currentDb, state.muted), std::memory_order_release);
        return true;
    }

    libusb_device_handle* handle = wrapped_.handle();
    if (!handle) {
        return false;
    }

    const uint16_t u16 = static_cast<uint16_t>(quantizedRaw);
    uint8_t payload[2] = {
        static_cast<uint8_t>(u16 & 0xFFu),
        static_cast<uint8_t>((u16 >> 8) & 0xFFu),
    };

    const uint16_t wIndex = static_cast<uint16_t>(
        (static_cast<uint16_t>(state.featureUnitId) << 8) | acInterface_);

    auto sendVol = [&](uint8_t ch) -> int {
        return libusb_control_transfer(
            handle,
            LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
            kUac2ReqCur,
            static_cast<uint16_t>((kUac2FuVolumeControl << 8) | ch),
            wIndex,
            payload,
            sizeof(payload),
            kMixerControlTimeoutMs);
    };

    bool anyOk = false;
    bool masterFailed = false;
    if (state.useMasterVolume) {
        const int rc = sendVol(0);
        if (rc == 2) {
            anyOk = true;
        } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
            disconnected_.store(true, std::memory_order_release);
            return false;
        } else {
            masterFailed = true;
            UAC2_LOGW("FU %u ch=0 SET_CUR VOLUME(%.2f dB) failed: %d (%s); falling back to per-channel",
                      static_cast<unsigned>(state.featureUnitId),
                      static_cast<double>(uac2VolumeRawToDb(quantizedRaw)),
                      rc,
                      rc < 0 ? libusb_error_name(rc) : "short");
        }
    }

    if (!anyOk) {
        for (uint8_t ch = 1; ch <= state.channels; ++ch) {
            const int rc = sendVol(ch);
            if (rc == 2) {
                anyOk = true;
            } else if (rc == LIBUSB_ERROR_NO_DEVICE) {
                disconnected_.store(true, std::memory_order_release);
                return false;
            }
        }
        if (anyOk && masterFailed) {
            state.useMasterVolume = false;
        }
    }

    if (anyOk) {
        state.currentDb = uac2VolumeRawToDb(quantizedRaw);
    }
    return anyOk;
}

Uac2HardwareMixerInfo Uac2CaptureSession::getHardwareMixerInfo() {
    std::lock_guard<std::mutex> lock(controlMutex_);
    return mixerInfo_;
}

bool Uac2CaptureSession::setCaptureMute(bool muted) {
    std::lock_guard<std::mutex> lock(controlMutex_);
    return setFeatureUnitMuteLocked(mixerInfo_.capture, muted, captureSwGainTarget_);
}

bool Uac2CaptureSession::setCaptureVolumeDb(float volumeDb) {
    std::lock_guard<std::mutex> lock(controlMutex_);
    return setFeatureUnitVolumeLocked(mixerInfo_.capture, volumeDb, captureSwGainTarget_);
}

bool Uac2CaptureSession::setPlaybackMute(bool muted) {
    std::lock_guard<std::mutex> lock(controlMutex_);
    return setFeatureUnitMuteLocked(mixerInfo_.playback, muted, playbackSwGainTarget_);
}

bool Uac2CaptureSession::setPlaybackVolumeDb(float volumeDb) {
    std::lock_guard<std::mutex> lock(controlMutex_);
    return setFeatureUnitVolumeLocked(mixerInfo_.playback, volumeDb, playbackSwGainTarget_);
}

Uac2CaptureStats Uac2CaptureSession::getStats() const noexcept {
    Uac2CaptureStats s;
    s.totalFramesCaptured = totalFramesCaptured_.load(std::memory_order_relaxed);
    s.totalPacketsOk = totalPacketsOk_.load(std::memory_order_relaxed);
    s.totalPacketsEmpty = totalPacketsEmpty_.load(std::memory_order_relaxed);
    s.totalPacketErrors = totalPacketErrors_.load(std::memory_order_relaxed);
    s.totalTransferErrors = totalTransferErrors_.load(std::memory_order_relaxed);
    s.ringOverruns = ring_.overrunEvents();
    s.ringDroppedFrames = ring_.droppedFrames();
    s.ringAvailableFrames = static_cast<uint32_t>(ring_.availableFrames());
    s.inFlightUrbs = inFlightCount_.load(std::memory_order_acquire);
    s.running = running_.load(std::memory_order_acquire);
    s.disconnected = disconnected_.load(std::memory_order_acquire);
    s.lastErrorCode = lastErrorCode_.load(std::memory_order_relaxed);

    s.playbackEnabled = playbackEnabled_;
    s.playbackFramesWritten = playbackFramesWritten_.load(std::memory_order_relaxed);
    s.playbackUnderruns = playbackUnderruns_.load(std::memory_order_relaxed);
    s.playbackRingAvailableFrames = playbackEnabled_
        ? static_cast<uint32_t>(playbackRing_.availableFrames())
        : 0u;
    s.feedbackRateMilliHz = playbackEnabled_ ? feedbackPacer_.currentRateMilliHz() : 0u;
    s.playbackPacketsOk = playbackPacketsOk_.load(std::memory_order_relaxed);
    s.playbackPacketErrors = playbackPacketErrors_.load(std::memory_order_relaxed);
    s.feedbackPacketsOk = feedbackPacketsOk_.load(std::memory_order_relaxed);

    const AaudioMonitorStats ms = monitor_.getStats();
    s.monitorActive = ms.active;
    s.monitorSampleRateHz = ms.sampleRateHz;
    s.monitorUnderruns = ms.underruns;
    s.monitorLatencyMicros = ms.latencyMicros;
    return s;
}

std::string toCaptureStartJson(const Uac2CaptureStreamInfo& info, int64_t sessionHandle) {
    char epBuf[16];
    std::snprintf(epBuf, sizeof(epBuf), "0x%02x", static_cast<unsigned>(info.endpointAddress));
    char pbEpBuf[16];
    std::snprintf(pbEpBuf, sizeof(pbEpBuf), "0x%02x", static_cast<unsigned>(info.playbackEndpointAddress));
    char fbEpBuf[16];
    std::snprintf(fbEpBuf, sizeof(fbEpBuf), "0x%02x", static_cast<unsigned>(info.feedbackEndpointAddress));

    std::ostringstream os;
    os << "{"
       << "\"ok\":" << (info.ok ? "true" : "false") << ","
       << "\"errorMessage\":\"" << escapeJson(info.errorMessage) << "\","
       << "\"sessionHandle\":" << sessionHandle << ","
       << "\"sampleRateHz\":" << info.sampleRateHz << ","
       << "\"channels\":" << static_cast<unsigned>(info.channels) << ","
       << "\"subslotSize\":" << static_cast<unsigned>(info.subslotSize) << ","
       << "\"bitResolution\":" << static_cast<unsigned>(info.bitResolution) << ","
       << "\"acInterface\":" << static_cast<unsigned>(info.acInterface) << ","
       << "\"asInInterface\":" << static_cast<unsigned>(info.asInInterface) << ","
       << "\"activeAltSetting\":" << static_cast<unsigned>(info.activeAltSetting) << ","
       << "\"endpointAddress\":\"" << epBuf << "\","
       << "\"packetSizeBytes\":" << info.packetSizeBytes << ","
       << "\"numUrbs\":" << info.numUrbs << ","
       << "\"packetsPerUrb\":" << info.packetsPerUrb << ","
       << "\"ringCapacityFrames\":" << info.ringCapacityFrames << ","
       << "\"hasClockValid\":" << (info.hasClockValid ? "true" : "false") << ","
       << "\"clockValid\":" << (info.clockValid ? "true" : "false") << ","
       << "\"pcmFormat\":\"" << escapeJson(info.pcmFormat) << "\","
       << "\"usbSpeed\":\"" << escapeJson(info.usbSpeed) << "\","
       << "\"playbackEnabled\":" << (info.playbackEnabled ? "true" : "false") << ","
       << "\"asOutInterface\":" << static_cast<unsigned>(info.asOutInterface) << ","
       << "\"playbackAltSetting\":" << static_cast<unsigned>(info.playbackAltSetting) << ","
       << "\"playbackEndpointAddress\":\"" << pbEpBuf << "\","
       << "\"playbackPacketSizeBytes\":" << info.playbackPacketSizeBytes << ","
       << "\"playbackChannels\":" << static_cast<unsigned>(info.playbackChannels) << ","
       << "\"playbackSubslotSize\":" << static_cast<unsigned>(info.playbackSubslotSize) << ","
       << "\"playbackBitResolution\":" << static_cast<unsigned>(info.playbackBitResolution) << ","
       << "\"playbackRingCapacityFrames\":" << info.playbackRingCapacityFrames << ","
       << "\"playbackPcmFormat\":\"" << escapeJson(info.playbackPcmFormat) << "\","
       << "\"hasFeedbackEndpoint\":" << (info.hasFeedbackEndpoint ? "true" : "false") << ","
       << "\"feedbackEndpointAddress\":\"" << fbEpBuf << "\","
       << "\"feedbackPacketSizeBytes\":" << info.feedbackPacketSizeBytes << ","
       << "\"feedbackInterval\":" << static_cast<unsigned>(info.feedbackInterval) << ","
       << "\"playbackNumUrbs\":" << info.playbackNumUrbs
       << "}";
    return os.str();
}

} // namespace tonex::uac2
