package com.tonex.uac2

import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow

/**
 * Lifecycle state of a [TonexUac2Client] USB audio session.
 */
sealed class Uac2SessionState {
    data object Idle : Uac2SessionState()
    data class PermissionPending(val deviceName: String, val deviceId: Int) : Uac2SessionState()
    data class Starting(val deviceName: String, val deviceId: Int) : Uac2SessionState()
    data class Streaming(
        val streamInfo: Uac2CaptureStartResult,
        val deviceName: String = "",
        val deviceId: Int = -1,
    ) : Uac2SessionState()
    data class Error(val reason: String, val cause: Throwable? = null) : Uac2SessionState()
}

/**
 * Snapshot of an interleaved float32 audio chunk emitted on [TonexUac2Client.capturedAudio].
 */
data class AudioChunk(
    val samples: FloatArray,
    val frameCount: Int,
    val channels: Int,
    val sampleRateHz: Int,
    val timestampNanos: Long,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is AudioChunk) return false
        return frameCount == other.frameCount &&
            channels == other.channels &&
            sampleRateHz == other.sampleRateHz &&
            timestampNanos == other.timestampNanos &&
            samples.contentEquals(other.samples)
    }

    override fun hashCode(): Int {
        var result = samples.contentHashCode()
        result = 31 * result + frameCount
        result = 31 * result + channels
        result = 31 * result + sampleRateHz
        result = 31 * result + timestampNanos.hashCode()
        return result
    }
}

/**
 * Zero-copy high-throughput listener invoked on the IO consumer loop with a reusable scratch buffer.
 * Implementations MUST NOT retain a reference to [samples] after returning.
 */
fun interface AudioChunkListener {
    fun onAudioChunk(
        samples: FloatArray,
        frameCount: Int,
        channels: Int,
        sampleRateHz: Int,
    )
}

/**
 * Pure Kotlin state machine backing [TonexUac2Client.sessionState].
 * Decoupled from Android framework types so all lifecycle transitions are directly unit-testable.
 */
class Uac2SessionStateMachine(initialState: Uac2SessionState = Uac2SessionState.Idle) {
    private val _state = MutableStateFlow(initialState)
    val state: StateFlow<Uac2SessionState> = _state.asStateFlow()

    val current: Uac2SessionState
        get() = _state.value

    val isActiveOrBusy: Boolean
        get() = when (_state.value) {
            is Uac2SessionState.PermissionPending,
            is Uac2SessionState.Starting,
            is Uac2SessionState.Streaming,
            -> true
            is Uac2SessionState.Idle,
            is Uac2SessionState.Error,
            -> false
        }

    fun onRequestPermission(deviceName: String, deviceId: Int): Boolean {
        if (isActiveOrBusy) return false
        _state.value = Uac2SessionState.PermissionPending(deviceName, deviceId)
        return true
    }

    fun onStartRequested(deviceName: String, deviceId: Int): Boolean {
        val cur = _state.value
        val allowed = cur is Uac2SessionState.Idle ||
            cur is Uac2SessionState.Error ||
            (cur is Uac2SessionState.PermissionPending && cur.deviceId == deviceId)
        if (!allowed) return false
        _state.value = Uac2SessionState.Starting(deviceName, deviceId)
        return true
    }

    fun onStreamStarted(streamInfo: Uac2CaptureStartResult, deviceName: String, deviceId: Int): Boolean {
        val cur = _state.value
        if (cur !is Uac2SessionState.Starting) return false
        _state.value = Uac2SessionState.Streaming(streamInfo, deviceName, deviceId)
        return true
    }

    fun onError(reason: String, cause: Throwable? = null) {
        _state.value = Uac2SessionState.Error(reason, cause)
    }

    fun onStopped() {
        _state.value = Uac2SessionState.Idle
    }
}
