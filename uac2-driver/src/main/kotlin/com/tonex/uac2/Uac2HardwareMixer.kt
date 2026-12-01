package com.tonex.uac2

import org.json.JSONObject
import kotlin.math.round

/**
 * Hardware Feature Unit mixer capabilities and live state for a single UAC2 audio path
 * (Capture FU 2 or Playback FU 5 on the IK Multimedia TONEX Plug).
 */
data class Uac2MixerChannelInfo(
    val available: Boolean = false,
    val featureUnitId: Int = 0,
    val channels: Int = 0,
    val muteReadable: Boolean = false,
    val muteWritable: Boolean = false,
    val muted: Boolean = false,
    val volumeReadable: Boolean = false,
    val volumeWritable: Boolean = false,
    val softwareFallback: Boolean = false,
    val minDb: Float = 0.0f,
    val maxDb: Float = 0.0f,
    val resDb: Float = 0.0f,
    val currentDb: Float = 0.0f,
) {
    val hasValidRange: Boolean
        get() = available && volumeWritable && maxDb > minDb

    /**
     * Clamps [requestedDb] to hardware `[minDb, maxDb]` and rounds to the nearest hardware
     * resolution step [resDb] when `resDb > 0`.
     */
    fun clampVolumeDb(requestedDb: Float): Float =
        clampAndQuantizeDb(requestedDb, minDb, maxDb, resDb)

    companion object {
        fun clampAndQuantizeDb(
            requestedDb: Float,
            minDb: Float,
            maxDb: Float,
            resDb: Float,
        ): Float {
            if (!minDb.isFinite() || !maxDb.isFinite()) return 0.0f
            if (maxDb <= minDb) return minDb
            if (!requestedDb.isFinite()) {
                return if (requestedDb.isNaN()) {
                    0.0f.coerceIn(minDb, maxDb)
                } else if (requestedDb < 0f) {
                    minDb
                } else {
                    maxDb
                }
            }
            val clamped = requestedDb.coerceIn(minDb, maxDb)
            if (!resDb.isFinite() || resDb <= 0.0f) return clamped
            val steps = round(((clamped - minDb) / resDb).toDouble())
            val quantized = (minDb.toDouble() + steps * resDb.toDouble()).toFloat()
            return quantized.coerceIn(minDb, maxDb)
        }

        fun fromJson(obj: JSONObject?): Uac2MixerChannelInfo {
            if (obj == null) return Uac2MixerChannelInfo()
            return Uac2MixerChannelInfo(
                available = obj.optBoolean("available", false),
                featureUnitId = obj.optInt("featureUnitId", 0),
                channels = obj.optInt("channels", 0),
                muteReadable = obj.optBoolean("muteReadable", false),
                muteWritable = obj.optBoolean("muteWritable", false),
                muted = obj.optBoolean("muted", false),
                volumeReadable = obj.optBoolean("volumeReadable", false),
                volumeWritable = obj.optBoolean("volumeWritable", false),
                softwareFallback = obj.optBoolean("softwareFallback", false),
                minDb = obj.optDouble("minDb", 0.0).toFloat(),
                maxDb = obj.optDouble("maxDb", 0.0).toFloat(),
                resDb = obj.optDouble("resDb", 0.0).toFloat(),
                currentDb = obj.optDouble("currentDb", 0.0).toFloat(),
            )
        }
    }
}

/**
 * Snapshot of hardware mixer capabilities and current gain/mute values for Capture & Playback.
 */
data class Uac2HardwareMixerInfo(
    val capture: Uac2MixerChannelInfo = Uac2MixerChannelInfo(),
    val playback: Uac2MixerChannelInfo = Uac2MixerChannelInfo(),
) {
    companion object {
        fun fromJson(rawJson: String): Uac2HardwareMixerInfo {
            if (rawJson.isBlank()) return Uac2HardwareMixerInfo()
            val root = JSONObject(rawJson)
            return Uac2HardwareMixerInfo(
                capture = Uac2MixerChannelInfo.fromJson(root.optJSONObject("capture")),
                playback = Uac2MixerChannelInfo.fromJson(root.optJSONObject("playback")),
            )
        }
    }
}
