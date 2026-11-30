package com.tonex.uac2

import android.hardware.usb.UsbDevice

data class Uac2DeviceInfo(
    val usbDevice: UsbDevice,
    val deviceId: Int,
    val deviceName: String,
    val vendorId: Int,
    val productId: Int,
    val manufacturerName: String?,
    val productName: String?,
    val isTonexPlug: Boolean,
    val hasUac2Interface: Boolean,
    val hasAudioInterface: Boolean,
    /** Number of distinct USB interface numbers (bInterfaceNumber). */
    val uniqueInterfaceCount: Int,
    /** Total number of (interface, altSetting) descriptors reported by Android UsbDevice. */
    val altInterfaceCount: Int,
    val hasPermission: Boolean,
) {
    val vidPid: String
        get() = "%04x:%04x".format(vendorId, productId)

    val displayName: String
        get() = buildString {
            val label = productName?.takeIf { it.isNotBlank() }
                ?: manufacturerName?.takeIf { it.isNotBlank() }
                ?: "USB Audio Device"
            append(label)
            append(" [").append(vidPid).append("]")
            if (isTonexPlug) {
                append(" ★ TONEX Plug")
            }
        }

    companion object {
        fun fromUsbDevice(device: UsbDevice, hasPermission: Boolean): Uac2DeviceInfo {
            var hasAudio = device.deviceClass == Uac2Constants.USB_CLASS_AUDIO
            var hasUac2 = false
            val uniqueIds = HashSet<Int>(device.interfaceCount)
            for (i in 0 until device.interfaceCount) {
                val iface = device.getInterface(i)
                uniqueIds.add(iface.id)
                if (iface.interfaceClass == Uac2Constants.USB_CLASS_AUDIO) {
                    hasAudio = true
                    if (iface.interfaceProtocol == Uac2Constants.USB_PROTOCOL_UAC2) {
                        hasUac2 = true
                    }
                }
            }
            val isTonex = device.vendorId == Uac2Constants.TONEX_PLUG_VENDOR_ID &&
                device.productId == Uac2Constants.TONEX_PLUG_PRODUCT_ID

            return Uac2DeviceInfo(
                usbDevice = device,
                deviceId = device.deviceId,
                deviceName = device.deviceName,
                vendorId = device.vendorId,
                productId = device.productId,
                manufacturerName = device.manufacturerName,
                productName = device.productName,
                isTonexPlug = isTonex,
                hasUac2Interface = hasUac2,
                hasAudioInterface = hasAudio,
                uniqueInterfaceCount = uniqueIds.size,
                altInterfaceCount = device.interfaceCount,
                hasPermission = hasPermission,
            )
        }
    }
}
