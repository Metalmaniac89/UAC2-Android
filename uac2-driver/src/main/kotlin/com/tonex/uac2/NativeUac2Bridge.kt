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

    fun startCapture(
        fd: Int,
        vendorId: Int,
        productId: Int,
        rawDescriptors: ByteArray?,
        config: Uac2CaptureConfig = Uac2CaptureConfig(),
    ): Uac2CaptureStartResult {
        val json = nativeStartCapture(
            fd = fd,
            vid = vendorId,
            pid = productId,
            rawDescriptors = rawDescriptors,
            requestedSampleRateHz = config.requestedSampleRateHz,
            numUrbs = config.numUrbs,
            packetsPerUrb = config.packetsPerUrb,
            ringCapacityFrames = config.ringCapacityFrames,
            enablePlayback = config.enablePlayback,
            playbackRingCapacityFrames = config.playbackRingCapacityFrames,
        )
        return Uac2CaptureStartResult.fromJson(json)
    }

    fun readSamples(
        sessionHandle: Long,
        outBuffer: FloatArray,
        offsetFloats: Int = 0,
        maxFrames: Int,
    ): Int = nativeReadSamples(sessionHandle, outBuffer, offsetFloats, maxFrames)

    fun writePlaybackSamples(
        sessionHandle: Long,
        floatBuffer: FloatArray,
        offsetFloats: Int = 0,
        numFrames: Int,
    ): Int = nativeWritePlaybackSamples(sessionHandle, floatBuffer, offsetFloats, numFrames)

    fun getCaptureStats(
        sessionHandle: Long,
        outStats: LongArray,
    ): Boolean = nativeGetCaptureStats(sessionHandle, outStats)

    fun stopCapture(sessionHandle: Long) {
        if (sessionHandle > 0L) {
            nativeStopCapture(sessionHandle)
        }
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

    @JvmStatic
    private external fun nativeStartCapture(
        fd: Int,
        vid: Int,
        pid: Int,
        rawDescriptors: ByteArray?,
        requestedSampleRateHz: Int,
        numUrbs: Int,
        packetsPerUrb: Int,
        ringCapacityFrames: Int,
        enablePlayback: Boolean,
        playbackRingCapacityFrames: Int,
    ): String

    @JvmStatic
    private external fun nativeReadSamples(
        sessionHandle: Long,
        outBuffer: FloatArray,
        offsetFloats: Int,
        maxFrames: Int,
    ): Int

    @JvmStatic
    private external fun nativeWritePlaybackSamples(
        sessionHandle: Long,
        floatBuffer: FloatArray,
        offsetFloats: Int,
        numFrames: Int,
    ): Int

    @JvmStatic
    private external fun nativeGetCaptureStats(
        sessionHandle: Long,
        outStats: LongArray,
    ): Boolean

    @JvmStatic
    private external fun nativeStopCapture(sessionHandle: Long)
}
