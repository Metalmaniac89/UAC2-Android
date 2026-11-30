package com.tonex.uac2

object Uac2Constants {
    /** IK Multimedia USB Vendor ID (decimal 6499). */
    const val TONEX_PLUG_VENDOR_ID = 0x1963

    /** IK Multimedia TONEX Plug (IK202) USB Product ID (decimal 213). */
    const val TONEX_PLUG_PRODUCT_ID = 0x00D5

    /** USB Audio Device Class (0x01). */
    const val USB_CLASS_AUDIO = 1

    /** USB Audio Control Subclass (0x01). */
    const val USB_SUBCLASS_AUDIO_CONTROL = 1

    /** USB Audio Streaming Subclass (0x02). */
    const val USB_SUBCLASS_AUDIO_STREAMING = 2

    /** USB Audio Class 2.0 Interface Protocol (0x20 / decimal 32). */
    const val USB_PROTOCOL_UAC2 = 0x20

    /** USB Miscellaneous Class (0xEF / decimal 239) used by Composite IAD devices. */
    const val USB_CLASS_MISC = 0xEF
}
