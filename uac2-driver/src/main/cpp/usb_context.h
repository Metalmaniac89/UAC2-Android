#pragma once

#include <cstdint>
#include <string>

struct libusb_context;
struct libusb_device;
struct libusb_device_handle;

namespace tonex::uac2 {

// RAII wrapper for a libusb_context configured with LIBUSB_OPTION_NO_DEVICE_DISCOVERY
// for unrooted Android USB Host usage.
class UsbContext {
public:
    UsbContext() = default;
    ~UsbContext();

    UsbContext(const UsbContext&) = delete;
    UsbContext& operator=(const UsbContext&) = delete;

    // Initializes libusb_context without device discovery. Returns libusb error code (0 on success).
    int init(std::string* outError = nullptr);
    void reset();

    libusb_context* get() const { return ctx_; }
    static std::string libusbVersionString();

private:
    libusb_context* ctx_ = nullptr;
};

// RAII wrapper for libusb_wrap_sys_device() around an Android UsbDeviceConnection file descriptor.
// Per libusb documentation, libusb_close() does NOT close the underlying system fd;
// ownership of the fd stays with Android's UsbDeviceConnection.close().
class WrappedUsbDevice {
public:
    WrappedUsbDevice() = default;
    ~WrappedUsbDevice();

    WrappedUsbDevice(const WrappedUsbDevice&) = delete;
    WrappedUsbDevice& operator=(const WrappedUsbDevice&) = delete;

    int wrap(UsbContext& context, int fd, std::string* outError = nullptr);
    void close();

    libusb_device_handle* handle() const { return handle_; }
    libusb_device* device() const;

private:
    libusb_device_handle* handle_ = nullptr;
};

} // namespace tonex::uac2
