package com.tonex.uac2

import org.json.JSONObject

/**
 * Tuning parameters for native pipelined async UAC2 ISO IN/OUT full-duplex streaming.
 */
data class Uac2CaptureConfig(
    /** Desired sample rate in Hz (0 = auto-negotiate from device GET_RANGE / GET_CUR). */
    val requestedSampleRateHz: Int = 44100,
    /** Number of concurrent in-flight libusb ISO transfers per direction (clamped natively to 4..32). */
    val numUrbs: Int = 12,
    /** ISO microframes/frames per URB (0 = auto: 32 for High/Super-Speed = 4 ms/URB, 8 for Full-Speed). */
    val packetsPerUrb: Int = 0,
    /** Capture SPSC float32 ring buffer capacity in frames (rounded natively to power of two; 16384 ≈ 371 ms @ 44.1 kHz). */
    val ringCapacityFrames: Int = 16384,
    /** Enable full-duplex ISO OUT + explicit feedback playback when the device exposes a playback path. */
    val enablePlayback: Boolean = true,
    /** Playback SPSC float32 ring buffer capacity in frames (rounded natively to power of two; 16384 ≈ 371 ms @ 44.1 kHz). */
    val playbackRingCapacityFrames: Int = 16384,
    /** Number of concurrent in-flight libusb ISO OUT playback transfers (0 = match [numUrbs], clamped natively to 4..32). */
    val playbackNumUrbs: Int = 0,
)

/**
 * Negotiated UAC2 full-duplex stream metadata returned by native capture/duplex startup.
 */
data class Uac2CaptureStartResult(
    val ok: Boolean,
    val errorMessage: String,
    val sessionHandle: Long,
    val sampleRateHz: Int,
    val channels: Int,
    val subslotSize: Int,
    val bitResolution: Int,
    val acInterface: Int,
    val asInInterface: Int,
    val activeAltSetting: Int,
    val endpointAddress: String,
    val packetSizeBytes: Int,
    val numUrbs: Int,
    val packetsPerUrb: Int,
    val ringCapacityFrames: Int,
    val hasClockValid: Boolean,
    val clockValid: Boolean,
    val pcmFormat: String,
    val usbSpeed: String,
    val playbackEnabled: Boolean = false,
    val asOutInterface: Int = 0,
    val playbackAltSetting: Int = 0,
    val playbackEndpointAddress: String = "0x00",
    val playbackPacketSizeBytes: Int = 0,
    val playbackChannels: Int = 0,
    val playbackSubslotSize: Int = 0,
    val playbackBitResolution: Int = 0,
    val playbackRingCapacityFrames: Int = 0,
    val playbackPcmFormat: String = "UNKNOWN",
    val hasFeedbackEndpoint: Boolean = false,
    val feedbackEndpointAddress: String = "0x00",
    val feedbackPacketSizeBytes: Int = 0,
    val feedbackInterval: Int = 0,
    val playbackNumUrbs: Int = 0,
) {
    fun formatSummary(): String = buildString {
        append("$sampleRateHz Hz • ${channels}ch • $pcmFormat (${bitResolution}-in-${subslotSize * 8}) • ")
        append("IN $endpointAddress ($packetSizeBytes B)")
        if (playbackEnabled) {
            append(" + OUT $playbackEndpointAddress ($playbackPacketSizeBytes B")
            if (hasFeedbackEndpoint) {
                append(", FB $feedbackEndpointAddress")
            }
            append(")")
        }
        if (playbackEnabled && playbackNumUrbs > 0 && playbackNumUrbs != numUrbs) {
            append(" • IN ${numUrbs}×${packetsPerUrb} / OUT ${playbackNumUrbs}×${packetsPerUrb} URBs")
        } else {
            append(" • ${numUrbs}×${packetsPerUrb} URBs")
        }
    }

    companion object {
        fun fromJson(rawJson: String): Uac2CaptureStartResult {
            val root = JSONObject(rawJson)
            return Uac2CaptureStartResult(
                ok = root.optBoolean("ok", false),
                errorMessage = root.optString("errorMessage", ""),
                sessionHandle = root.optLong("sessionHandle", 0L),
                sampleRateHz = root.optInt("sampleRateHz", 0),
                channels = root.optInt("channels", 0),
                subslotSize = root.optInt("subslotSize", 0),
                bitResolution = root.optInt("bitResolution", 0),
                acInterface = root.optInt("acInterface", 0),
                asInInterface = root.optInt("asInInterface", 0),
                activeAltSetting = root.optInt("activeAltSetting", 0),
                endpointAddress = root.optString("endpointAddress", "0x00"),
                packetSizeBytes = root.optInt("packetSizeBytes", 0),
                numUrbs = root.optInt("numUrbs", 0),
                packetsPerUrb = root.optInt("packetsPerUrb", 0),
                ringCapacityFrames = root.optInt("ringCapacityFrames", 0),
                hasClockValid = root.optBoolean("hasClockValid", false),
                clockValid = root.optBoolean("clockValid", false),
                pcmFormat = root.optString("pcmFormat", "UNKNOWN"),
                usbSpeed = root.optString("usbSpeed", "UNKNOWN"),
                playbackEnabled = root.optBoolean("playbackEnabled", false),
                asOutInterface = root.optInt("asOutInterface", 0),
                playbackAltSetting = root.optInt("playbackAltSetting", 0),
                playbackEndpointAddress = root.optString("playbackEndpointAddress", "0x00"),
                playbackPacketSizeBytes = root.optInt("playbackPacketSizeBytes", 0),
                playbackChannels = root.optInt("playbackChannels", 0),
                playbackSubslotSize = root.optInt("playbackSubslotSize", 0),
                playbackBitResolution = root.optInt("playbackBitResolution", 0),
                playbackRingCapacityFrames = root.optInt("playbackRingCapacityFrames", 0),
                playbackPcmFormat = root.optString("playbackPcmFormat", "UNKNOWN"),
                hasFeedbackEndpoint = root.optBoolean("hasFeedbackEndpoint", false),
                feedbackEndpointAddress = root.optString("feedbackEndpointAddress", "0x00"),
                feedbackPacketSizeBytes = root.optInt("feedbackPacketSizeBytes", 0),
                feedbackInterval = root.optInt("feedbackInterval", 0),
                playbackNumUrbs = root.optInt("playbackNumUrbs", 0),
            )
        }
    }
}

/**
 * Lock-free atomic telemetry snapshot from an active [Uac2CaptureSession].
 */
data class Uac2CaptureStats(
    val totalFramesCaptured: Long,
    val totalPacketsOk: Long,
    val totalPacketsEmpty: Long,
    val totalPacketErrors: Long,
    val totalTransferErrors: Long,
    val ringOverruns: Long,
    val ringDroppedFrames: Long,
    val ringAvailableFrames: Int,
    val inFlightUrbs: Int,
    val running: Boolean,
    val disconnected: Boolean,
    val lastErrorCode: Int,
    val playbackEnabled: Boolean = false,
    val playbackFramesWritten: Long = 0L,
    val playbackUnderruns: Long = 0L,
    val playbackRingAvailable: Int = 0,
    val feedbackRateHz: Double = 0.0,
    val playbackPacketsOk: Long = 0L,
    val playbackPacketErrors: Long = 0L,
    val feedbackPacketsOk: Long = 0L,
    val monitorActive: Boolean = false,
    val monitorSampleRateHz: Int = 0,
    val monitorUnderruns: Long = 0L,
    val monitorLatencyMs: Double = 0.0,
) {
    companion object {
        const val LEGACY_STATS_ARRAY_SIZE = 12
        const val FULL_DUPLEX_STATS_ARRAY_SIZE = 20
        const val STATS_ARRAY_SIZE = 24

        val EMPTY = Uac2CaptureStats(
            totalFramesCaptured = 0L,
            totalPacketsOk = 0L,
            totalPacketsEmpty = 0L,
            totalPacketErrors = 0L,
            totalTransferErrors = 0L,
            ringOverruns = 0L,
            ringDroppedFrames = 0L,
            ringAvailableFrames = 0,
            inFlightUrbs = 0,
            running = false,
            disconnected = false,
            lastErrorCode = 0,
        )

        fun fromLongArray(raw: LongArray): Uac2CaptureStats {
            require(raw.size >= LEGACY_STATS_ARRAY_SIZE) {
                "Expected stats array of length >= $LEGACY_STATS_ARRAY_SIZE, got ${raw.size}"
            }
            val hasFullDuplex = raw.size >= FULL_DUPLEX_STATS_ARRAY_SIZE
            val hasMonitor = raw.size >= STATS_ARRAY_SIZE
            return Uac2CaptureStats(
                totalFramesCaptured = raw[0],
                totalPacketsOk = raw[1],
                totalPacketsEmpty = raw[2],
                totalPacketErrors = raw[3],
                totalTransferErrors = raw[4],
                ringOverruns = raw[5],
                ringDroppedFrames = raw[6],
                ringAvailableFrames = raw[7].toInt(),
                inFlightUrbs = raw[8].toInt(),
                running = raw[9] != 0L,
                disconnected = raw[10] != 0L,
                lastErrorCode = raw[11].toInt(),
                playbackEnabled = if (hasFullDuplex) raw[12] != 0L else false,
                playbackFramesWritten = if (hasFullDuplex) raw[13] else 0L,
                playbackUnderruns = if (hasFullDuplex) raw[14] else 0L,
                playbackRingAvailable = if (hasFullDuplex) raw[15].toInt() else 0,
                feedbackRateHz = if (hasFullDuplex) raw[16].toDouble() / 1000.0 else 0.0,
                playbackPacketsOk = if (hasFullDuplex) raw[17] else 0L,
                playbackPacketErrors = if (hasFullDuplex) raw[18] else 0L,
                feedbackPacketsOk = if (hasFullDuplex) raw[19] else 0L,
                monitorActive = if (hasMonitor) raw[20] != 0L else false,
                monitorSampleRateHz = if (hasMonitor) raw[21].toInt() else 0,
                monitorUnderruns = if (hasMonitor) raw[22] else 0L,
                monitorLatencyMs = if (hasMonitor) raw[23].toDouble() / 1000.0 else 0.0,
            )
        }
    }
}
