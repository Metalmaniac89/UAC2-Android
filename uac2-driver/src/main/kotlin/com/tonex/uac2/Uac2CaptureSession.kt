package com.tonex.uac2

import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbDeviceConnection
import android.util.Log
import java.io.Closeable
import java.util.concurrent.atomic.AtomicBoolean

/**
 * Manages the lifetime of a live native UAC2 ISO IN capture session paired with its
 * Android [UsbDeviceConnection].
 *
 * Lifetime invariant:
 * - [connection] stays open for the entire duration of native streaming.
 * - [stop] / [close] ALWAYS stops the native engine (cancelling URBs, joining the USB event
 *   thread, calling `libusb_close()` and `libusb_exit()`) BEFORE closing [connection].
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

    /**
     * Pulls up to [maxFrames] interleaved float32 frames from the native lock-free SPSC ring buffer.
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
     * Stops native capture cleanly, joins the native USB event thread, tears down libusb,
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
                Log.e(TAG, "Error stopping native UAC2 capture session $sessionHandle", t)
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
    }
}
