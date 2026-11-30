#include "usb_context.h"

#include <cstdio>
#include <libusb.h>

namespace tonex::uac2 {

UsbContext::~UsbContext() {
    reset();
}

int UsbContext::init(std::string* outError) {
    reset();

    libusb_init_option options[2] = {};
    options[0].option = LIBUSB_OPTION_NO_DEVICE_DISCOVERY;
    options[0].value.ival = 0;
    options[1].option = LIBUSB_OPTION_LOG_LEVEL;
    options[1].value.ival = LIBUSB_LOG_LEVEL_WARNING;

    const int rc = libusb_init_context(&ctx_, options, 2);
    if (rc != LIBUSB_SUCCESS) {
        ctx_ = nullptr;
        if (outError) {
            *outError = std::string("libusb_init_context failed: ") + libusb_error_name(rc);
        }
    }
    return rc;
}

void UsbContext::reset() {
    if (ctx_) {
        libusb_exit(ctx_);
        ctx_ = nullptr;
    }
}

std::string UsbContext::libusbVersionString() {
    const libusb_version* v = libusb_get_version();
    if (!v) {
        return "unknown";
    }
    char buf[64];
    std::snprintf(
        buf,
        sizeof(buf),
        "%u.%u.%u.%u%s",
        static_cast<unsigned>(v->major),
        static_cast<unsigned>(v->minor),
        static_cast<unsigned>(v->micro),
        static_cast<unsigned>(v->nano),
        v->rc ? v->rc : "");
    return buf;
}

WrappedUsbDevice::~WrappedUsbDevice() {
    close();
}

int WrappedUsbDevice::wrap(UsbContext& context, int fd, std::string* outError) {
    close();
    if (!context.get()) {
        if (outError) {
            *outError = "UsbContext is not initialized";
        }
        return LIBUSB_ERROR_INVALID_PARAM;
    }
    if (fd < 0) {
        if (outError) {
            *outError = "Invalid USB file descriptor (< 0)";
        }
        return LIBUSB_ERROR_INVALID_PARAM;
    }

    const int rc = libusb_wrap_sys_device(context.get(), static_cast<intptr_t>(fd), &handle_);
    if (rc != LIBUSB_SUCCESS) {
        handle_ = nullptr;
        if (outError) {
            *outError = std::string("libusb_wrap_sys_device failed: ") + libusb_error_name(rc);
        }
    }
    return rc;
}

void WrappedUsbDevice::close() {
    if (handle_) {
        libusb_close(handle_);
        handle_ = nullptr;
    }
}

libusb_device* WrappedUsbDevice::device() const {
    return handle_ ? libusb_get_device(handle_) : nullptr;
}

} // namespace tonex::uac2
