#pragma once

#include "uac2_descriptors.h"

#include <cstddef>
#include <cstdint>

namespace tonex::uac2 {

// Probes a USB device via its Android UsbDeviceConnection file descriptor using libusb.
// By default this probe is non-destructive (does not detach kernel drivers).
// If allowTemporaryDetachForClockQuery is true, it may temporarily detach/re-attach
// the Audio Control interface to read CS_SAM_FREQ_CONTROL (GET_CUR/GET_RANGE) and
// CS_CLOCK_VALID_CONTROL.
Uac2ProbeResult probeWrappedDevice(
    int fd,
    int expectedVid,
    int expectedPid,
    const uint8_t* fallbackRawDescriptors,
    size_t fallbackRawLen,
    bool allowTemporaryDetachForClockQuery);

} // namespace tonex::uac2
