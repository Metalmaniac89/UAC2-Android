package com.tonex.uac2

import androidx.annotation.Keep

@Keep
object NativeUac2Bridge {
    init {
        // Load libusb1.0.so explicitly before libuac2_driver.so for reliable DT_NEEDED
        // resolution across all Android versions and LGPL-2.1 §6(b) dynamic-relinking support.
        System.loadLibrary("usb1.0")
        System.loadLibrary("uac2_driver")
    }

    fun getLibusbVersion(): String = nativeGetLibusbVersion()

    fun probeDevice(
        fd: Int,
        vendorId: Int,
        productId: Int,
        rawDescriptors: ByteArray?,
        allowTemporaryDetachForClockQuery: Boolean = false,
    ): Uac2ProbeReport {
        val json = nativeProbeDevice(
            fd = fd,
            vid = vendorId,
            pid = productId,
            rawDescriptors = rawDescriptors,
            allowTemporaryDetachForClockQuery = allowTemporaryDetachForClockQuery,
        )
        return Uac2ProbeReport.fromJson(json)
    }

    @JvmStatic
    private external fun nativeGetLibusbVersion(): String

    @JvmStatic
    private external fun nativeProbeDevice(
        fd: Int,
        vid: Int,
        pid: Int,
        rawDescriptors: ByteArray?,
        allowTemporaryDetachForClockQuery: Boolean,
    ): String
}
