#include "uac2_capture.h"

#include <algorithm>
#include <chrono>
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
constexpr uint8_t kUac2ReqCur = 0x01;
constexpr uint8_t kUac2ReqRange = 0x02;
constexpr uint8_t kUac2FuMuteControl = 0x01;
constexpr uint8_t kUac2FuVolumeControl = 0x02;
constexpr size_t kMaxClockRangeBufBytes = 4096;
constexpr size_t kDecodeStackFloats = 1024; // 4 KB stack scratch buffer in ISO callback
constexpr int kMaxCancelDrainMs = 500;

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
    pthread_setname_np(pthread_self(), "uac2-iso-in");
    // Try Android THREAD_PRIORITY_URGENT_AUDIO (-19), falling back gently if restricted.
    const int targets[] = {-19, -16, -10, -8};
    for (int prio : targets) {
        if (setpriority(PRIO_PROCESS, 0, prio) == 0) {
            UAC2_LOGI("USB ISO IN event thread priority set to nice=%d", prio);
            return;
        }
    }
    UAC2_LOGW("Could not elevate USB ISO IN thread priority (continuing with default nice)");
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
    channels_ = path->channels;
    pcmFormat_ = pcmFmt;
    packetSizeBytes_ = static_cast<uint16_t>(
        path->maxPacketSize * std::max<uint8_t>(1, path->transactionsPerMicroframe));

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

    // Detach kernel drivers & claim ONLY AC and AS IN interfaces (leave CDC-ACM & Playback untouched).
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

    // 1. Clean idle baseline: SET_INTERFACE(asInInterface, 0)
    const int alt0Rc = libusb_set_interface_alt_setting(handle, asInInterface_, 0);
    if (alt0Rc == LIBUSB_ERROR_NO_DEVICE) {
        disconnected_.store(true, std::memory_order_release);
        info.errorMessage = "Device disconnected during SET_INTERFACE(alt=0)";
        teardownUsbResourcesLocked();
        return info;
    }
    if (alt0Rc != LIBUSB_SUCCESS) {
        UAC2_LOGW("SET_INTERFACE(iface=%u, alt=0) returned %s (continuing)",
                  static_cast<unsigned>(asInInterface_),
                  libusb_error_name(alt0Rc));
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

    // 3. Feature Unit: best-effort unmute & 0 dB volume
    if (path->featureUnitId != 0) {
        const Uac2FeatureUnit* fuDesc = findFeatureUnit(parsedConfig, acInterface_, path->featureUnitId);
        if (!configureFeatureUnitBestEffort(handle, acInterface_, path->featureUnitId, channels_, fuDesc)) {
            disconnected_.store(true, std::memory_order_release);
            info.errorMessage = "Device disconnected during Feature Unit configuration";
            teardownUsbResourcesLocked();
            return info;
        }
    }

    // 4. Activate ISO IN alt setting (e.g. alt 1)
    const int altActiveRc = libusb_set_interface_alt_setting(handle, asInInterface_, activeAltSetting_);
    if (altActiveRc != LIBUSB_SUCCESS) {
        info.errorMessage = "SET_INTERFACE(iface=" + std::to_string(asInInterface_) +
                            ", alt=" + std::to_string(activeAltSetting_) + ") failed: " +
                            libusb_error_name(altActiveRc);
        UAC2_LOGE("startCapture: %s", info.errorMessage.c_str());
        teardownUsbResourcesLocked();
        return info;
    }

    // 5. Initialize lock-free SPSC ring buffer & URB pool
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
        info.errorMessage = "Failed to initialize SPSC audio ring buffer";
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
            info.errorMessage = "libusb_alloc_transfer failed";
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

    // Reset atomic telemetry
    stopRequested_.store(false, std::memory_order_relaxed);
    disconnected_.store(false, std::memory_order_relaxed);
    running_.store(true, std::memory_order_relaxed);
    inFlightCount_.store(0, std::memory_order_relaxed);
    lastErrorCode_.store(0, std::memory_order_relaxed);
    totalFramesCaptured_.store(0, std::memory_order_relaxed);
    totalPacketsOk_.store(0, std::memory_order_relaxed);
    totalPacketsEmpty_.store(0, std::memory_order_relaxed);
    totalPacketErrors_.store(0, std::memory_order_relaxed);
    totalTransferErrors_.store(0, std::memory_order_relaxed);

    {
        std::lock_guard<std::mutex> slock(startMutex_);
        startSignaled_ = false;
        startSubmittedCount_ = 0;
        startFirstError_ = LIBUSB_SUCCESS;
    }

    // 6. Launch dedicated USB event thread and wait for initial URB pool submission
    usbThread_ = std::thread(&Uac2CaptureSession::usbThreadMain, this);

    int submitted = 0;
    int firstErr = LIBUSB_SUCCESS;
    {
        std::unique_lock<std::mutex> slock(startMutex_);
        startCv_.wait(slock, [this]() { return startSignaled_; });
        submitted = startSubmittedCount_;
        firstErr = startFirstError_;
    }

    if (submitted <= 0 || disconnected_.load(std::memory_order_acquire)) {
        info.errorMessage = disconnected_.load(std::memory_order_acquire)
            ? std::string("Device disconnected while submitting initial ISO IN URBs")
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

    UAC2_LOGI("Capture started: %u Hz %uch %s, %d/%u URBs x %u pkts (%u B/pkt), ring=%u frames",
              info.sampleRateHz,
              static_cast<unsigned>(info.channels),
              info.pcmFormat.c_str(),
              submitted,
              numUrbs,
              packetsPerUrb_,
              static_cast<unsigned>(packetSizeBytes_),
              info.ringCapacityFrames);
    return info;
}

void Uac2CaptureSession::usbThreadMain() {
    elevateAudioThreadPriority();

    // Submit the entire URB pipeline from the USB event thread so every libusb transfer
    // submit/cancel/callback runs single-threaded on usbThread_.
    int submitted = 0;
    int firstError = LIBUSB_SUCCESS;
    for (auto& slot : urbs_) {
        libusb_set_iso_packet_lengths(slot.transfer, packetSizeBytes_);
        slot.inFlight = true;
        inFlightCount_.fetch_add(1u, std::memory_order_acq_rel);
        const int rc = libusb_submit_transfer(slot.transfer);
        if (rc == LIBUSB_SUCCESS) {
            ++submitted;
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

    {
        std::lock_guard<std::mutex> slock(startMutex_);
        startSubmittedCount_ = submitted;
        startFirstError_ = firstError;
        startSignaled_ = true;
    }
    startCv_.notify_one();

    if (submitted == 0) {
        running_.store(false, std::memory_order_release);
        return;
    }

    bool cancelIssued = false;
    auto cancelStartTime = std::chrono::steady_clock::now();

    while (inFlightCount_.load(std::memory_order_acquire) > 0) {
        if (stopRequested_.load(std::memory_order_acquire) && !cancelIssued) {
            for (auto& slot : urbs_) {
                if (slot.inFlight && slot.transfer) {
                    const int crc = libusb_cancel_transfer(slot.transfer);
                    if (crc != LIBUSB_SUCCESS && crc != LIBUSB_ERROR_NOT_FOUND) {
                        lastErrorCode_.store(crc, std::memory_order_relaxed);
                    }
                }
            }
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
                ring_.writeFrames(decodeBuf, decoded);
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

void Uac2CaptureSession::stop() {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);

    stopRequested_.store(true, std::memory_order_release);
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
    const bool hadResources =
        !urbs_.empty() || wrapped_.handle() != nullptr || ctx_.get() != nullptr;
    if (!hadResources) {
        return;
    }

    // Free all cleanly retired transfers before closing the handle.
    // Keep any timed-out in-flight transfers and their backing buffers alive until
    // libusb_close() removes them from ctx->flying_transfers.
    for (auto& slot : urbs_) {
        if (slot.transfer && !slot.inFlight) {
            libusb_free_transfer(slot.transfer);
            slot.transfer = nullptr;
        }
    }

    libusb_device_handle* handle = wrapped_.handle();
    const bool isDisconnected = disconnected_.load(std::memory_order_acquire);

    if (handle) {
        // Best-effort return to alt 0 when still connected
        const bool asInterfaceOwned = asClaimed_ || (asInInterface_ == acInterface_ && acClaimed_);
        if (!isDisconnected && asInterfaceOwned) {
            const int alt0Rc = libusb_set_interface_alt_setting(handle, asInInterface_, 0);
            if (alt0Rc != LIBUSB_SUCCESS && alt0Rc != LIBUSB_ERROR_NO_DEVICE) {
                UAC2_LOGW("Teardown SET_INTERFACE(iface=%u, alt=0) returned %s",
                          static_cast<unsigned>(asInInterface_),
                          libusb_error_name(alt0Rc));
            }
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
            // interface and automatically claims its sibling Audio Streaming interfaces.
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
        }
        asDetached_ = false;
        acDetached_ = false;
    }

    // Strict ordering: libusb_close() BEFORE freeing any timed-out transfers and BEFORE libusb_exit().
    // libusb_close() detaches remaining flying transfers from ctx->flying_transfers while keeping
    // itransfer->dev valid so libusb_free_transfer() cleanly releases device refcounts prior to libusb_exit().
    // Note: wrapped_.close() preserves the Android FD (hpriv->fd_keep = 1);
    // Kotlin closes UsbDeviceConnection ONLY after stop() returns.
    wrapped_.close();

    for (auto& slot : urbs_) {
        if (slot.transfer) {
            libusb_free_transfer(slot.transfer);
            slot.transfer = nullptr;
        }
    }
    urbs_.clear();
    inFlightCount_.store(0, std::memory_order_release);

    ctx_.reset();

    UAC2_LOGI("Capture session torn down (disconnected=%d, frames=%llu, pktsOk=%llu, pktErr=%llu, xruns=%llu)",
              isDisconnected ? 1 : 0,
              static_cast<unsigned long long>(totalFramesCaptured_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(totalPacketsOk_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(totalPacketErrors_.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(ring_.overrunEvents()));
}

size_t Uac2CaptureSession::readSamples(float* outInterleaved, size_t maxFrames) noexcept {
    return ring_.readFrames(outInterleaved, maxFrames);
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
    return s;
}

std::string toCaptureStartJson(const Uac2CaptureStreamInfo& info, int64_t sessionHandle) {
    char epBuf[16];
    std::snprintf(epBuf, sizeof(epBuf), "0x%02x", static_cast<unsigned>(info.endpointAddress));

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
       << "\"usbSpeed\":\"" << escapeJson(info.usbSpeed) << "\""
       << "}";
    return os.str();
}

} // namespace tonex::uac2
