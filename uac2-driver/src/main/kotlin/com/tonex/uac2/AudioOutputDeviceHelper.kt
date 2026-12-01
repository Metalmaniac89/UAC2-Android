package com.tonex.uac2

import android.content.Context
import android.media.AudioDeviceInfo
import android.media.AudioManager
import android.os.Build

/**
 * Categorized Android audio output target suitable for cross-clock ASRC + AAudio live monitoring.
 *
 * USB audio outputs are intentionally excluded so live monitoring never accidentally routes back
 * into the detached TONEX Plug USB interface.
 */
data class MonitorOutputDevice(
    /** Android [AudioDeviceInfo.getId], or [OFF_DEVICE_ID] (`-1`) when live monitoring is off. */
    val deviceId: Int,
    val label: String,
    val category: Category,
    val deviceType: Int = 0,
) {
    enum class Category {
        OFF,
        SPEAKER,
        BLUETOOTH,
        WIRED_HEADSET,
        OTHER,
    }

    val isOff: Boolean
        get() = deviceId == OFF_DEVICE_ID || category == Category.OFF

    override fun toString(): String = label

    companion object {
        const val OFF_DEVICE_ID = -1
        val OFF = MonitorOutputDevice(
            deviceId = OFF_DEVICE_ID,
            label = "Off (No Live Monitor)",
            category = Category.OFF,
        )
    }
}

object AudioOutputDeviceHelper {

    /**
     * Lists safe non-USB audio output targets starting with [MonitorOutputDevice.OFF], followed by
     * Phone/Tablet Built-in Speaker, Bluetooth A2DP/BLE headsets, and Wired 3.5mm/line outputs.
     */
    fun listMonitorOutputs(context: Context): List<MonitorOutputDevice> {
        val result = mutableListOf(MonitorOutputDevice.OFF)
        val audioManager = context.applicationContext.getSystemService(AudioManager::class.java)
            ?: return result

        val rawOutputs = audioManager.getDevices(AudioManager.GET_DEVICES_OUTPUTS)
        val mapped = mutableListOf<MonitorOutputDevice>()
        val seenIds = HashSet<Int>()

        for (info in rawOutputs) {
            if (!seenIds.add(info.id)) continue
            if (isUsbDeviceType(info.type)) continue

            val category = classifyDeviceType(info.type) ?: continue
            val label = formatLabel(info, category)
            mapped.add(
                MonitorOutputDevice(
                    deviceId = info.id,
                    label = label,
                    category = category,
                    deviceType = info.type,
                )
            )
        }

        mapped.sortWith(
            compareBy<MonitorOutputDevice> { sortRank(it) }
                .thenBy { it.label }
        )
        result.addAll(mapped)
        return result
    }

    internal fun isUsbDeviceType(type: Int): Boolean {
        if (type == AudioDeviceInfo.TYPE_USB_DEVICE ||
            type == AudioDeviceInfo.TYPE_USB_ACCESSORY ||
            type == AudioDeviceInfo.TYPE_USB_HEADSET
        ) {
            return true
        }
        return false
    }

    internal fun classifyDeviceType(type: Int): MonitorOutputDevice.Category? {
        if (type == AudioDeviceInfo.TYPE_BUILTIN_SPEAKER) {
            return MonitorOutputDevice.Category.SPEAKER
        }
        if (type == AudioDeviceInfo.TYPE_BLUETOOTH_A2DP ||
            type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO
        ) {
            return MonitorOutputDevice.Category.BLUETOOTH
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            if (type == AudioDeviceInfo.TYPE_BLE_HEADSET ||
                type == AudioDeviceInfo.TYPE_BLE_SPEAKER
            ) {
                return MonitorOutputDevice.Category.BLUETOOTH
            }
        }
        if (type == AudioDeviceInfo.TYPE_WIRED_HEADSET ||
            type == AudioDeviceInfo.TYPE_WIRED_HEADPHONES ||
            type == AudioDeviceInfo.TYPE_LINE_ANALOG ||
            type == AudioDeviceInfo.TYPE_LINE_DIGITAL
        ) {
            return MonitorOutputDevice.Category.WIRED_HEADSET
        }
        if (type == AudioDeviceInfo.TYPE_HDMI || type == AudioDeviceInfo.TYPE_AUX_LINE) {
            return MonitorOutputDevice.Category.OTHER
        }
        return null
    }

    private fun sortRank(device: MonitorOutputDevice): Int = when (device.category) {
        MonitorOutputDevice.Category.OFF -> 0
        MonitorOutputDevice.Category.SPEAKER -> 1
        MonitorOutputDevice.Category.BLUETOOTH ->
            if (device.deviceType == AudioDeviceInfo.TYPE_BLUETOOTH_SCO) 3 else 2
        MonitorOutputDevice.Category.WIRED_HEADSET -> 4
        MonitorOutputDevice.Category.OTHER -> 5
    }

    private fun formatLabel(info: AudioDeviceInfo, category: MonitorOutputDevice.Category): String {
        val rawName = info.productName?.toString()?.trim().orEmpty()
        val prefix = when {
            category == MonitorOutputDevice.Category.SPEAKER -> "Phone/Tablet Speaker"
            category == MonitorOutputDevice.Category.BLUETOOTH &&
                info.type == AudioDeviceInfo.TYPE_BLUETOOTH_SCO -> "Bluetooth SCO"
            category == MonitorOutputDevice.Category.BLUETOOTH &&
                Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
                (info.type == AudioDeviceInfo.TYPE_BLE_HEADSET ||
                    info.type == AudioDeviceInfo.TYPE_BLE_SPEAKER) -> "Bluetooth LE"
            category == MonitorOutputDevice.Category.BLUETOOTH -> "Bluetooth A2DP"
            category == MonitorOutputDevice.Category.WIRED_HEADSET -> "Wired Headset"
            category == MonitorOutputDevice.Category.OTHER -> "Audio Output"
            else -> "Off"
        }
        return if (rawName.isNotEmpty() &&
            !rawName.equals(Build.MODEL, ignoreCase = true) &&
            category != MonitorOutputDevice.Category.SPEAKER
        ) {
            "$prefix ($rawName)"
        } else {
            "$prefix [#${info.id}]"
        }
    }
}
