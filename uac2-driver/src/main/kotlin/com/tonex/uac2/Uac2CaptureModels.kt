package com.tonex.uac2

import org.json.JSONObject

/**
 * Tuning parameters for native pipelined async UAC2 ISO IN capture.
 */
data class Uac2CaptureConfig(
    /** Desired sample rate in Hz (0 = auto-negotiate from device GET_RANGE / GET_CUR). */
    val requestedSampleRateHz: Int = 44100,
    /** Number of concurrent in-flight libusb ISO transfers (clamped natively to 4..32). */
    val numUrbs: Int = 12,
    /** ISO microframes/frames per URB (0 = auto: 32 for High/Super-Speed = 4 ms/URB, 8 for Full-Speed). */
    val packetsPerUrb: Int = 0,
    /** SPSC float32 ring buffer capacity in frames (rounded natively to power of two; 16384 ≈ 371 ms @ 44.1 kHz). */
    val ringCapacityFrames: Int = 16384,
)

/**
 * Negotiated UAC2 capture stream metadata returned by native capture startup.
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
) {
    fun formatSummary(): String =
        "$sampleRateHz Hz • ${channels}ch • $pcmFormat (${bitResolution}-in-${subslotSize * 8}) • " +
            "EP $endpointAddress ($packetSizeBytes B) • ${numUrbs}×${packetsPerUrb} URBs"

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
) {
    companion object {
        const val STATS_ARRAY_SIZE = 12

        fun fromLongArray(raw: LongArray): Uac2CaptureStats {
            require(raw.size >= STATS_ARRAY_SIZE) {
                "Expected stats array of length >= $STATS_ARRAY_SIZE, got ${raw.size}"
            }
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
            )
        }
    }
}
