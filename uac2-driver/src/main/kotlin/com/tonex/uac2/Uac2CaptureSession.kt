package com.tonex.uac2

import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.util.Log
import java.io.Closeable
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Manages the lifetime of a live native UAC2 full-duplex (ISO IN + optional ISO OUT + Feedback)
 * session paired with its Android [UsbDeviceConnection].
 *
 * Lifetime invariant:
 * - [connection] stays open for the entire duration of native streaming.
 * - [stop] / [close] ALWAYS stops the native engine (cancelling all URB pools, joining the USB
 *   event thread, calling `libusb_close()` and `libusb_exit()`) BEFORE closing [connection].
 * - Calling [stop] / [close] multiple times or concurrently is safe and idempotent.
 */
class Uac2CaptureSession internal constructor(
    val usbDevice: UsbDevice,
    private val connection: UsbDeviceConnection,
    private val sessionHandle: Long,
    val streamInfo: Uac2CaptureStartResult,
) : Closeable {

    private val stopLock = Any()
    private val stopping = AtomicBoolean(false)
    @Volatile
    private var stopped = false

    val isOpen: Boolean
        get() = !stopping.get()

    val sampleRateHz: Int
        get() = streamInfo.sampleRateHz

    val channels: Int
        get() = streamInfo.channels

    val isPlaybackEnabled: Boolean
        get() = streamInfo.playbackEnabled

    val playbackChannels: Int
        get() = if (streamInfo.playbackEnabled) streamInfo.playbackChannels else 0

    /**
     * Pulls up to [maxFrames] interleaved float32 frames from the native capture SPSC ring buffer.
     * Returns number of frames read (>= 0), or -1 if the session has been closed.
     */
    fun readSamples(
        outInterleaved: FloatArray,
        maxFrames: Int,
        offsetFloats: Int = 0,
    ): Int {
        if (stopping.get()) return -1
        return NativeUac2Bridge.readSamples(
            sessionHandle = sessionHandle,
            outBuffer = outInterleaved,
            offsetFloats = offsetFloats,
            maxFrames = maxFrames,
        )
    }

    /**
     * Pushes up to [numFrames] interleaved float32 frames into the native playback SPSC ring buffer
     * without blocking. Returns the number of frames accepted (>= 0), or -1 if the session has
     * been closed.
     *
     * Note: callers should maintain a single active playback producer at a time (e.g., WAV player,
     * test tone generator, or monitor thru).
     */
    fun writePlaybackSamples(
        inInterleaved: FloatArray,
        numFrames: Int,
        offsetFloats: Int = 0,
    ): Int {
        if (stopping.get()) return -1
        if (!streamInfo.playbackEnabled) return 0
        return NativeUac2Bridge.writePlaybackSamples(
            sessionHandle = sessionHandle,
            floatBuffer = inInterleaved,
            offsetFloats = offsetFloats,
            numFrames = numFrames,
        )
    }

    /**
     * Signals clean end-of-playback so remaining queued frames drain smoothly into silence
     * without counting a spurious underrun event.
     */
    fun finishPlayback() {
        if (stopping.get() || !streamInfo.playbackEnabled) return
        NativeUac2Bridge.writePlaybackSamples(
            sessionHandle = sessionHandle,
            floatBuffer = EMPTY_FLOAT_ARRAY,
            offsetFloats = 0,
            numFrames = 0,
        )
    }

    /**
     * Reads a lock-free telemetry snapshot into [scratch] (length >= [Uac2CaptureStats.STATS_ARRAY_SIZE]).
     * Returns null if the session is already closed.
     */
    fun getStats(
        scratch: LongArray = LongArray(Uac2CaptureStats.STATS_ARRAY_SIZE),
    ): Uac2CaptureStats? {
        if (stopping.get()) return null
        val ok = NativeUac2Bridge.getCaptureStats(sessionHandle, scratch)
        return if (ok) Uac2CaptureStats.fromLongArray(scratch) else null
    }

    /**
     * Starts or switches pure-NDK AAudio + ASRC live monitoring onto [outputDeviceId]
     * (from [android.media.AudioDeviceInfo.getId], or `0` for AAudio default) with linear [gain].
     */
    fun startAudioMonitor(outputDeviceId: Int, gain: Float = 1.0f): Boolean {
        if (stopping.get()) return false
        return NativeUac2Bridge.startAudioMonitor(sessionHandle, outputDeviceId, gain)
    }

    /**
     * Stops pure-NDK AAudio live monitoring without interrupting USB full-duplex streaming.
     */
    fun stopAudioMonitor() {
        if (stopping.get()) return
        NativeUac2Bridge.stopAudioMonitor(sessionHandle)
    }

    /**
     * Smoothly adjusts live AAudio monitor linear gain (`0.0f` = mute, `1.0f` = 0 dB).
     */
    fun setAudioMonitorGain(gain: Float) {
        if (stopping.get()) return
        NativeUac2Bridge.setAudioMonitorGain(sessionHandle, gain)
    }

    /**
     * Returns hardware Feature Unit mixer capabilities and current dB/mute state
     * for Capture (`FU 2`) and Playback (`FU 5`).
     */
    fun getHardwareMixerInfo(): Uac2HardwareMixerInfo {
        if (stopping.get()) return Uac2HardwareMixerInfo()
        return NativeUac2Bridge.getHardwareMixerInfo(sessionHandle)
    }

    fun setCaptureMute(muted: Boolean): Boolean {
        if (stopping.get()) return false
        return NativeUac2Bridge.setCaptureMute(sessionHandle, muted)
    }

    fun setCaptureVolumeDb(volumeDb: Float): Boolean {
        if (stopping.get()) return false
        return NativeUac2Bridge.setCaptureVolumeDb(sessionHandle, volumeDb)
    }

    fun setPlaybackMute(muted: Boolean): Boolean {
        if (stopping.get()) return false
        return NativeUac2Bridge.setPlaybackMute(sessionHandle, muted)
    }

    fun setPlaybackVolumeDb(volumeDb: Float): Boolean {
        if (stopping.get()) return false
        return NativeUac2Bridge.setPlaybackVolumeDb(sessionHandle, volumeDb)
    }

    /**
     * Stops native streaming cleanly, joins the native USB event thread, tears down libusb,
     * and then closes the Android [UsbDeviceConnection]. Safe to call from any thread;
     * concurrent callers block until teardown has completed. Prefer invoking off the main
     * thread (e.g. `Dispatchers.IO`) so UI never blocks during drain.
     */
    fun stop() {
        stopping.set(true)
        synchronized(stopLock) {
            if (stopped) return
            try {
                NativeUac2Bridge.stopCapture(sessionHandle)
            } catch (t: Throwable) {
                Log.e(TAG, "Error stopping native UAC2 session $sessionHandle", t)
            } finally {
                // ONLY close the Android FD after native libusb_close() & libusb_exit() have completed.
                runCatching { connection.close() }
                    .onFailure { Log.w(TAG, "Error closing UsbDeviceConnection", it) }
                stopped = true
            }
        }
    }

    override fun close() {
        stop()
    }

    companion object {
        private const val TAG = "Uac2CaptureSession"
        private val EMPTY_FLOAT_ARRAY = FloatArray(0)
    }
}
