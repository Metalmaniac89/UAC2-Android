#include "uac2_probe.h"
#include "usb_context.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <libusb.h>
#include <string>
#include <vector>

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

uint16_t readU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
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

std::string readUsbStringSafe(libusb_device_handle* handle, uint8_t index) {
    if (!handle || index == 0) {
        return "";
    }
    unsigned char buf[256];
    std::memset(buf, 0, sizeof(buf));
    const int rc = libusb_get_string_descriptor_ascii(handle, index, buf, sizeof(buf) - 1);
    if (rc <= 0) {
        return "";
    }
    return std::string(reinterpret_cast<const char*>(buf), static_cast<size_t>(rc));
}

bool fetchRawConfigViaControlTransfer(
    libusb_device_handle* handle,
    uint8_t numConfigurations,
    uint8_t activeConfigValue,
    std::vector<uint8_t>& outBytes) {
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
        if (fullRc >= 9) {
            fullBuf.resize(static_cast<size_t>(fullRc));
            outBytes = std::move(fullBuf);
            return true;
        }
    }
    return false;
}

void queryClockSource(
    libusb_device_handle* handle,
    uint8_t acInterface,
    uint8_t clockSourceId,
    bool allowTemporaryDetach,
    Uac2ClockQueryResult& out) {
    out.attempted = true;
    out.audioControlInterface = acInterface;
    out.clockSourceId = clockSourceId;

    const int kernelActive = libusb_kernel_driver_active(handle, acInterface);
    bool detached = false;
    bool claimed = false;

    if (allowTemporaryDetach) {
        if (kernelActive == 1) {
            const int drc = libusb_detach_kernel_driver(handle, acInterface);
            if (drc == LIBUSB_SUCCESS) {
                detached = true;
                out.temporaryDetachUsed = true;
            } else {
                out.status = std::string("DETACH_FAILED: ") + libusb_error_name(drc);
                return;
            }
        }
        const int crc = libusb_claim_interface(handle, acInterface);
        if (crc == LIBUSB_SUCCESS) {
            claimed = true;
        } else {
            out.status = std::string("CLAIM_FAILED: ") + libusb_error_name(crc);
            if (detached) {
                libusb_attach_kernel_driver(handle, acInterface);
            }
            return;
        }
    }

    const uint16_t wIndex = static_cast<uint16_t>((static_cast<uint16_t>(clockSourceId) << 8) | acInterface);

    // 1. GET_CUR CS_SAM_FREQ_CONTROL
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

    if (curRc == 4) {
        out.hasCurrentSampleRate = true;
        out.currentSampleRateHz = readU32Le(curBuf);
    }

    // 2. GET_CUR CS_CLOCK_VALID_CONTROL
    uint8_t validBuf[1] = {};
    const int validRc = libusb_control_transfer(
        handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
        kUac2ReqCur,
        static_cast<uint16_t>(kUac2CsClockValidControl << 8),
        wIndex,
        validBuf,
        sizeof(validBuf),
        kControlTimeoutMs);
    if (validRc == 1) {
        out.hasClockValid = true;
        out.clockValid = (validBuf[0] != 0);
    }

    // 3. GET_RANGE CS_SAM_FREQ_CONTROL
    uint8_t rangeBuf[256] = {};
    const int rangeRc = libusb_control_transfer(
        handle,
        LIBUSB_ENDPOINT_IN | LIBUSB_REQUEST_TYPE_CLASS | LIBUSB_RECIPIENT_INTERFACE,
        kUac2ReqRange,
        static_cast<uint16_t>(kUac2CsSamFreqControl << 8),
        wIndex,
        rangeBuf,
        sizeof(rangeBuf),
        kControlTimeoutMs);
    if (rangeRc >= 2) {
        const uint16_t numSubRanges = readU16Le(rangeBuf);
        const size_t maxEntries = static_cast<size_t>((rangeRc - 2) / 12);
        const size_t count = std::min<size_t>(numSubRanges, maxEntries);
        out.supportedRanges.reserve(count);
        for (size_t i = 0; i < count; ++i) {
            const uint8_t* entry = rangeBuf + 2 + i * 12;
            Uac2ClockRangeEntry e;
            e.minHz = readU32Le(entry);
            e.maxHz = readU32Le(entry + 4);
            e.resHz = readU32Le(entry + 8);
            out.supportedRanges.push_back(e);
        }
    }

    if (claimed) {
        libusb_release_interface(handle, acInterface);
    }
    if (detached) {
        const int arc = libusb_attach_kernel_driver(handle, acInterface);
        if (arc != LIBUSB_SUCCESS) {
            UAC2_LOGW("Best-effort re-attach kernel driver on iface %u returned %s",
                      static_cast<unsigned>(acInterface),
                      libusb_error_name(arc));
        }
    }

    if (out.hasCurrentSampleRate || !out.supportedRanges.empty() || out.hasClockValid) {
        out.status = "OK";
    } else if (curRc == LIBUSB_ERROR_BUSY || (!allowTemporaryDetach && kernelActive == 1)) {
        out.status = std::string("KERNEL_DRIVER_ACTIVE (") + libusb_error_name(curRc) +
                     "; enable temporary detach or use M1 capture)";
    } else {
        out.status = std::string("CONTROL_TRANSFER_FAILED (cur=") + libusb_error_name(curRc) +
                     ", range=" + libusb_error_name(rangeRc) + ")";
    }
}

} // namespace

Uac2ProbeResult probeWrappedDevice(
    int fd,
    int expectedVid,
    int expectedPid,
    const uint8_t* fallbackRawDescriptors,
    size_t fallbackRawLen,
    bool allowTemporaryDetachForClockQuery) {
    Uac2ProbeResult result;
    result.libusbVersion = UsbContext::libusbVersionString();

    UsbContext ctx;
    std::string err;
    if (ctx.init(&err) != LIBUSB_SUCCESS) {
        result.errorMessage = err;
        UAC2_LOGE("probeWrappedDevice: %s", err.c_str());
        return result;
    }

    WrappedUsbDevice wrapped;
    if (wrapped.wrap(ctx, fd, &err) != LIBUSB_SUCCESS) {
        result.errorMessage = err;
        UAC2_LOGE("probeWrappedDevice: %s", err.c_str());
        return result;
    }

    libusb_device_handle* handle = wrapped.handle();
    libusb_device* dev = wrapped.device();

    libusb_device_descriptor devDesc = {};
    const int ddRc = libusb_get_device_descriptor(dev, &devDesc);
    if (ddRc != LIBUSB_SUCCESS) {
        result.errorMessage = std::string("libusb_get_device_descriptor failed: ") + libusb_error_name(ddRc);
        UAC2_LOGE("probeWrappedDevice: %s", result.errorMessage.c_str());
        return result;
    }

    result.vendorId = devDesc.idVendor;
    result.productId = devDesc.idProduct;
    result.bcdDevice = devDesc.bcdDevice;
    result.bcdUsb = devDesc.bcdUSB;
    result.deviceClass = devDesc.bDeviceClass;
    result.deviceSubClass = devDesc.bDeviceSubClass;
    result.deviceProtocol = devDesc.bDeviceProtocol;
    result.usbSpeed = speedToString(libusb_get_device_speed(dev));
    result.manufacturer = readUsbStringSafe(handle, devDesc.iManufacturer);
    result.product = readUsbStringSafe(handle, devDesc.iProduct);
    result.serialNumber = readUsbStringSafe(handle, devDesc.iSerialNumber);

    UAC2_LOGI("Wrapped USB device %04x:%04x (expected %04x:%04x) speed=%s product='%s'",
              result.vendorId,
              result.productId,
              expectedVid & 0xFFFF,
              expectedPid & 0xFFFF,
              result.usbSpeed.c_str(),
              result.product.c_str());

    uint8_t activeConfigValue = 0;
    libusb_config_descriptor* activeCfg = nullptr;
    if (libusb_get_active_config_descriptor(dev, &activeCfg) == LIBUSB_SUCCESS && activeCfg) {
        activeConfigValue = activeCfg->bConfigurationValue;
        libusb_free_config_descriptor(activeCfg);
        activeCfg = nullptr;
    }

    // Prefer reading the raw configuration descriptor from the device via standard GET_DESCRIPTOR
    // (does not require claiming any interface); fall back to Android UsbDeviceConnection.rawDescriptors.
    if (fetchRawConfigViaControlTransfer(handle, devDesc.bNumConfigurations, activeConfigValue, result.rawConfigBytes)) {
        result.descriptorSource = "libusb_control_transfer";
        result.config = parseRawConfigurationDescriptor(result.rawConfigBytes.data(), result.rawConfigBytes.size());
    } else if (fallbackRawDescriptors && fallbackRawLen > 0) {
        result.descriptorSource = "android_raw_descriptors";
        result.config = parseRawDeviceAndConfigDescriptors(
            fallbackRawDescriptors,
            fallbackRawLen,
            activeConfigValue,
            &result.rawConfigBytes);
    } else {
        result.errorMessage = "Failed to obtain raw USB configuration descriptor";
        UAC2_LOGE("probeWrappedDevice: %s", result.errorMessage.c_str());
        return result;
    }

    // Annotate kernel driver status per interface (read-only ioctl USBDEVFS_GETDRIVER).
    for (auto& iface : result.config.interfaces) {
        const int active = libusb_kernel_driver_active(handle, iface.interfaceNumber);
        if (active == 0 || active == 1) {
            iface.kernelDriverActive = active;
        } else {
            iface.kernelDriverActive = -1;
        }
    }

    // Optionally probe the primary capture path's Clock Source.
    if (!result.config.capturePaths.empty()) {
        const auto& primary = result.config.capturePaths.front();
        if (primary.resolvedClockSourceId != 0) {
            queryClockSource(
                handle,
                primary.audioControlInterface,
                primary.resolvedClockSourceId,
                allowTemporaryDetachForClockQuery,
                result.clockQuery);
        }
    }

    result.ok = result.config.valid;
    if (!result.ok && result.errorMessage.empty()) {
        result.errorMessage = "Configuration descriptor parsed as invalid";
    }

    UAC2_LOGI("Probe complete: ok=%d bytes=%zu interfaces=%zu capturePaths=%zu clockStatus=%s",
              result.ok ? 1 : 0,
              result.rawConfigBytes.size(),
              result.config.interfaces.size(),
              result.config.capturePaths.size(),
              result.clockQuery.status.c_str());
    return result;
}

} // namespace tonex::uac2
