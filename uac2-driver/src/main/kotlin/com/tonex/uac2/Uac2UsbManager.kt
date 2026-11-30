package com.tonex.uac2

import android.app.PendingIntent
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.hardware.usb.UsbDevice
import android.hardware.usb.UsbManager
import android.os.Build
import android.util.Log
import androidx.core.content.ContextCompat
import androidx.core.content.IntentCompat
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.isActive
import kotlinx.coroutines.withContext
import java.io.Closeable

/**
 * Manages Android USB Host enumeration, runtime permission requests, attach/detach
 * lifecycle broadcasts, and safe UsbDeviceConnection FD handoff to the native libusb layer.
 */
class Uac2UsbManager(context: Context) : Closeable {

    interface Listener {
        fun onDeviceAttached(device: Uac2DeviceInfo) {}
        fun onDeviceDetached(device: UsbDevice) {}
        fun onPermissionResult(device: Uac2DeviceInfo?, granted: Boolean) {}
    }

    private val appContext = context.applicationContext
    private val usbManager: UsbManager = requireNotNull(
        appContext.getSystemService(UsbManager::class.java)
    ) { "Android UsbManager system service is unavailable on this device" }
    private val permissionAction = "${appContext.packageName}.action.UAC2_USB_PERMISSION"

    @Volatile
    private var listener: Listener? = null

    @Volatile
    private var registered = false

    private val receiver = object : BroadcastReceiver() {
        override fun onReceive(context: Context, intent: Intent) {
            val device = IntentCompat.getParcelableExtra(
                intent,
                UsbManager.EXTRA_DEVICE,
                UsbDevice::class.java,
            )
            when (intent.action) {
                permissionAction -> {
                    val extraGranted = intent.getBooleanExtra(UsbManager.EXTRA_PERMISSION_GRANTED, false)
                    if (device == null) {
                        Log.w(TAG, "USB permission broadcast missing EXTRA_DEVICE")
                        listener?.onPermissionResult(null, false)
                        return
                    }
                    // Verify directly with UsbManager so a forged broadcast cannot spoof permission.
                    val actuallyGranted = extraGranted && usbManager.hasPermission(device)
                    Log.i(
                        TAG,
                        "USB permission result: extraGranted=$extraGranted verified=$actuallyGranted device=${device.deviceName}"
                    )
                    listener?.onPermissionResult(
                        Uac2DeviceInfo.fromUsbDevice(device, actuallyGranted),
                        actuallyGranted,
                    )
                }
                UsbManager.ACTION_USB_DEVICE_ATTACHED -> {
                    Log.i(TAG, "USB device attached: ${device?.deviceName}")
                    if (device != null) {
                        listener?.onDeviceAttached(
                            Uac2DeviceInfo.fromUsbDevice(device, usbManager.hasPermission(device))
                        )
                    }
                }
                UsbManager.ACTION_USB_DEVICE_DETACHED -> {
                    Log.i(TAG, "USB device detached: ${device?.deviceName}")
                    if (device != null) {
                        listener?.onDeviceDetached(device)
                    }
                }
            }
        }
    }

    fun register(listener: Listener) {
        this.listener = listener
        if (registered) return

        val filter = IntentFilter().apply {
            addAction(permissionAction)
            addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED)
            addAction(UsbManager.ACTION_USB_DEVICE_DETACHED)
        }
        // RECEIVER_EXPORTED ensures system USB attach/detach/permission broadcasts from
        // system_server & SystemUI are delivered reliably across Android 13–15 (including One UI);
        // permission grants are always re-verified via usbManager.hasPermission(device).
        ContextCompat.registerReceiver(
            appContext,
            receiver,
            filter,
            ContextCompat.RECEIVER_EXPORTED,
        )
        registered = true
    }

    fun unregister() {
        listener = null
        if (!registered) return
        runCatching { appContext.unregisterReceiver(receiver) }
        registered = false
    }

    override fun close() {
        unregister()
    }

    /**
     * Lists attached USB audio devices (or all USB devices if [includeNonAudio] is true),
     * prioritizing TONEX Plug (1963:00d5), then UAC2 devices, then generic USB audio devices.
     */
    fun listDevices(includeNonAudio: Boolean = false): List<Uac2DeviceInfo> {
        return usbManager.deviceList.values
            .map { Uac2DeviceInfo.fromUsbDevice(it, usbManager.hasPermission(it)) }
            .filter { includeNonAudio || it.isTonexPlug || it.hasAudioInterface }
            .sortedWith(
                compareByDescending<Uac2DeviceInfo> { it.isTonexPlug }
                    .thenByDescending { it.hasUac2Interface }
                    .thenByDescending { it.hasAudioInterface }
                    .thenBy { it.vidPid }
            )
    }

    fun hasPermission(device: UsbDevice): Boolean = usbManager.hasPermission(device)

    /**
     * Requests runtime USB permission from Android. Uses an explicit package-scoped Intent
     * with FLAG_MUTABLE so Android 14+ (targetSdk 34+) allows UsbManager to populate
     * EXTRA_DEVICE and EXTRA_PERMISSION_GRANTED without throwing IllegalArgumentException.
     */
    fun requestPermission(device: UsbDevice) {
        val intent = Intent(permissionAction).apply {
            setPackage(appContext.packageName)
        }
        val flags = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            PendingIntent.FLAG_UPDATE_CURRENT or PendingIntent.FLAG_MUTABLE
        } else {
            PendingIntent.FLAG_UPDATE_CURRENT
        }
        val pendingIntent = PendingIntent.getBroadcast(
            appContext,
            device.deviceId,
            intent,
            flags,
        )
        usbManager.requestPermission(device, pendingIntent)
    }

    /**
     * Opens a UsbDeviceConnection, hands its file descriptor to native libusb_wrap_sys_device()
     * on Dispatchers.IO, and cleanly closes the UsbDeviceConnection afterwards (libusb_close()
     * does not close the system FD).
     */
    suspend fun probeDevice(
        device: UsbDevice,
        allowTemporaryDetachForClockQuery: Boolean = false,
    ): Result<Uac2ProbeReport> = withContext(Dispatchers.IO) {
        if (!usbManager.hasPermission(device)) {
            return@withContext Result.failure(
                SecurityException("USB permission not granted for ${device.deviceName}")
            )
        }

        val connection = usbManager.openDevice(device)
            ?: return@withContext Result.failure(
                IllegalStateException("UsbManager.openDevice() returned null for ${device.deviceName}")
            )

        try {
            val fd = connection.fileDescriptor
            if (fd < 0) {
                return@withContext Result.failure(
                    IllegalStateException("Invalid USB file descriptor ($fd) for ${device.deviceName}")
                )
            }
            val rawDescriptors = runCatching { connection.rawDescriptors }.getOrNull()
            val report = NativeUac2Bridge.probeDevice(
                fd = fd,
                vendorId = device.vendorId,
                productId = device.productId,
                rawDescriptors = rawDescriptors,
                allowTemporaryDetachForClockQuery = allowTemporaryDetachForClockQuery,
            )
            Result.success(report)
        } catch (ce: CancellationException) {
            throw ce
        } catch (t: Throwable) {
            Log.e(TAG, "Native probe failed for ${device.deviceName}", t)
            Result.failure(t)
        } finally {
            runCatching { connection.close() }
        }
    }

    /**
     * Opens a [UsbDeviceConnection] and starts a real-time native UAC2 ISO IN capture session.
     *
     * On success, ownership of the open [UsbDeviceConnection] transfers to the returned
     * [Uac2CaptureSession], which guarantees `NativeUac2Bridge.stopCapture()` finishes
     * before `connection.close()` is called. On failure, [UsbDeviceConnection] is closed
     * immediately before returning.
     */
    suspend fun openCaptureSession(
        device: UsbDevice,
        config: Uac2CaptureConfig = Uac2CaptureConfig(),
    ): Result<Uac2CaptureSession> {
        val callerContext = currentCoroutineContext()
        return withContext(Dispatchers.IO + NonCancellable) {
            if (!callerContext.isActive) {
                throw CancellationException("Capture startup cancelled")
            }
            if (!usbManager.hasPermission(device)) {
                return@withContext Result.failure(
                    SecurityException("USB permission not granted for ${device.deviceName}")
                )
            }

            val connection = usbManager.openDevice(device)
                ?: return@withContext Result.failure(
                    IllegalStateException("UsbManager.openDevice() returned null for ${device.deviceName}")
                )

            var startedSessionHandle = 0L
            var handoffSucceeded = false
            try {
                val fd = connection.fileDescriptor
                if (fd < 0) {
                    return@withContext Result.failure(
                        IllegalStateException("Invalid USB file descriptor ($fd) for ${device.deviceName}")
                    )
                }
                val rawDescriptors = runCatching { connection.rawDescriptors }.getOrNull()
                val startResult = NativeUac2Bridge.startCapture(
                    fd = fd,
                    vendorId = device.vendorId,
                    productId = device.productId,
                    rawDescriptors = rawDescriptors,
                    config = config,
                )
                if (!startResult.ok || startResult.sessionHandle <= 0L) {
                    val msg = startResult.errorMessage.ifBlank { "Native capture failed to start" }
                    return@withContext Result.failure(IllegalStateException(msg))
                }
                startedSessionHandle = startResult.sessionHandle

                val session = Uac2CaptureSession(
                    usbDevice = device,
                    connection = connection,
                    sessionHandle = startResult.sessionHandle,
                    streamInfo = startResult,
                )
                handoffSucceeded = true

                // If caller coroutine was cancelled while native startup was in flight,
                // tear down immediately so neither native threads nor the Android FD leak.
                if (!callerContext.isActive) {
                    session.stop()
                    throw CancellationException("Capture startup cancelled")
                }

                Result.success(session)
            } catch (ce: CancellationException) {
                throw ce
            } catch (t: Throwable) {
                Log.e(TAG, "Failed to start UAC2 capture for ${device.deviceName}", t)
                Result.failure(t)
            } finally {
                if (!handoffSucceeded) {
                    if (startedSessionHandle > 0L) {
                        runCatching { NativeUac2Bridge.stopCapture(startedSessionHandle) }
                            .onFailure { Log.w(TAG, "Error stopping aborted capture session", it) }
                    }
                    runCatching { connection.close() }
                }
            }
        }
    }

    companion object {
        private const val TAG = "Uac2UsbManager"
    }
}
