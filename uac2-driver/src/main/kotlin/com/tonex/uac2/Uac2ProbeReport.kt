package com.tonex.uac2

import org.json.JSONArray
import org.json.JSONObject

data class Uac2CapturePathReport(
    val audioControlInterface: Int,
    val audioStreamingInterface: Int,
    val activeAltSetting: Int,
    val endpointAddress: String,
    val maxPacketSize: Int,
    val transactionsPerMicroframe: Int,
    val interval: Int,
    val syncType: String,
    val channels: Int,
    val subslotSize: Int,
    val bitResolution: Int,
    val formats: String,
    val outputTerminalId: Int,
    val inputTerminalId: Int,
    val featureUnitId: Int,
    val clockEntityId: Int,
    val resolvedClockSourceId: Int,
    val clockSourceProgrammable: Boolean,
    val clockSourceHasValidityControl: Boolean,
    val warnings: List<String>,
)

data class Uac2PlaybackPathReport(
    val audioControlInterface: Int,
    val audioStreamingInterface: Int,
    val activeAltSetting: Int,
    val endpointAddress: String,
    val maxPacketSize: Int,
    val transactionsPerMicroframe: Int,
    val interval: Int,
    val syncType: String,
    val hasFeedbackEndpoint: Boolean,
    val feedbackEndpointAddress: String,
    val feedbackMaxPacketSize: Int,
    val feedbackInterval: Int,
    val channels: Int,
    val subslotSize: Int,
    val bitResolution: Int,
    val formats: String,
    val inputTerminalId: Int,
    val outputTerminalId: Int,
    val featureUnitId: Int,
    val clockEntityId: Int,
    val resolvedClockSourceId: Int,
    val clockSourceProgrammable: Boolean,
    val clockSourceHasValidityControl: Boolean,
    val warnings: List<String>,
)

data class Uac2InterfaceReport(
    val interfaceNumber: Int,
    val altSetting: Int,
    val numEndpoints: Int,
    val interfaceClass: Int,
    val interfaceSubClass: Int,
    val interfaceProtocol: Int,
    val kernelDriverActive: Int,
)

data class Uac2ClockRangeReport(
    val minHz: Long,
    val maxHz: Long,
    val resHz: Long,
)

data class Uac2ClockQueryReport(
    val attempted: Boolean,
    val temporaryDetachUsed: Boolean,
    val audioControlInterface: Int,
    val clockSourceId: Int,
    val status: String,
    val hasCurrentSampleRate: Boolean,
    val currentSampleRateHz: Long,
    val hasClockValid: Boolean,
    val clockValid: Boolean,
    val supportedRanges: List<Uac2ClockRangeReport>,
)

data class Uac2ProbeReport(
    val ok: Boolean,
    val errorMessage: String,
    val libusbVersion: String,
    val descriptorSource: String,
    val vidPid: String,
    val bcdUsb: String,
    val bcdDevice: String,
    val usbSpeed: String,
    val manufacturer: String,
    val product: String,
    val serialNumber: String,
    val configValue: Int,
    val declaredTotalLength: Int,
    val declaredNumInterfaces: Int,
    val parsedBytes: Int,
    val interfaces: List<Uac2InterfaceReport>,
    val capturePaths: List<Uac2CapturePathReport>,
    val playbackPaths: List<Uac2PlaybackPathReport> = emptyList(),
    val warnings: List<String>,
    val clockQuery: Uac2ClockQueryReport,
    val rawConfigHex: String,
    val rawJson: String,
) {
    val prettyJson: String
        get() = runCatching { JSONObject(rawJson).toString(2) }.getOrDefault(rawJson)

    fun toHumanReadableSummary(): String = buildString {
        appendLine("=== UAC2 Native Probe Summary ===")
        appendLine("Status         : ${if (ok) "OK" else "FAILED ($errorMessage)"}")
        appendLine("libusb Version : $libusbVersion")
        appendLine("Descriptor Src : $descriptorSource")
        appendLine("Device         : $product ($manufacturer) [$vidPid]")
        appendLine("USB Speed      : $usbSpeed (bcdUSB=$bcdUsb, bcdDevice=$bcdDevice)")
        if (serialNumber.isNotBlank()) {
            appendLine("Serial         : $serialNumber")
        }
        appendLine("Config #$configValue      : $parsedBytes / $declaredTotalLength bytes, $declaredNumInterfaces interfaces")
        appendLine()

        if (capturePaths.isEmpty()) {
            appendLine("Capture Paths  : NONE FOUND")
        } else {
            capturePaths.forEachIndexed { idx, cp ->
                appendLine("--- Capture Path #${idx + 1} ---")
                appendLine("  AC Interface     : ${cp.audioControlInterface}")
                appendLine("  AS IN Interface  : ${cp.audioStreamingInterface} (alt ${cp.activeAltSetting})")
                appendLine("  ISO IN Endpoint  : ${cp.endpointAddress} (${cp.syncType})")
                appendLine("  Packet Geometry  : wMaxPacketSize=${cp.maxPacketSize} x${cp.transactionsPerMicroframe}, bInterval=${cp.interval}")
                appendLine("  PCM Format       : ${cp.channels} ch, subslot=${cp.subslotSize} B, ${cp.bitResolution}-bit (bmFormats=${cp.formats})")
                appendLine("  Topology         : IT ${cp.inputTerminalId} -> FU ${cp.featureUnitId} -> OT ${cp.outputTerminalId}")
                appendLine("  Clock Source     : entity=${cp.clockEntityId} -> clockId=${cp.resolvedClockSourceId} (programmable=${cp.clockSourceProgrammable})")
                if (cp.warnings.isNotEmpty()) {
                    appendLine("  Warnings         : ${cp.warnings.joinToString("; ")}")
                }
            }
        }
        appendLine()

        if (playbackPaths.isEmpty()) {
            appendLine("Playback Paths : NONE FOUND")
        } else {
            playbackPaths.forEachIndexed { idx, pp ->
                appendLine("--- Playback Path #${idx + 1} ---")
                appendLine("  AC Interface     : ${pp.audioControlInterface}")
                appendLine("  AS OUT Interface : ${pp.audioStreamingInterface} (alt ${pp.activeAltSetting})")
                appendLine("  ISO OUT Endpoint : ${pp.endpointAddress} (${pp.syncType})")
                appendLine("  Packet Geometry  : wMaxPacketSize=${pp.maxPacketSize} x${pp.transactionsPerMicroframe}, bInterval=${pp.interval}")
                if (pp.hasFeedbackEndpoint) {
                    appendLine("  Feedback EP      : ${pp.feedbackEndpointAddress} (wMaxPacketSize=${pp.feedbackMaxPacketSize}, bInterval=${pp.feedbackInterval})")
                } else {
                    appendLine("  Feedback EP      : NONE (nominal / IN-locked fallback)")
                }
                appendLine("  PCM Format       : ${pp.channels} ch, subslot=${pp.subslotSize} B, ${pp.bitResolution}-bit (bmFormats=${pp.formats})")
                appendLine("  Topology         : IT ${pp.inputTerminalId} -> FU ${pp.featureUnitId} -> OT ${pp.outputTerminalId}")
                appendLine("  Clock Source     : entity=${pp.clockEntityId} -> clockId=${pp.resolvedClockSourceId} (programmable=${pp.clockSourceProgrammable})")
                if (pp.warnings.isNotEmpty()) {
                    appendLine("  Warnings         : ${pp.warnings.joinToString("; ")}")
                }
            }
        }
        appendLine()

        appendLine("--- Clock Query ---")
        if (!clockQuery.attempted) {
            appendLine("  Not attempted (no clock source resolved)")
        } else {
            appendLine("  Target           : AC iface ${clockQuery.audioControlInterface}, Clock ID ${clockQuery.clockSourceId} (tempDetach=${clockQuery.temporaryDetachUsed})")
            appendLine("  Status           : ${clockQuery.status}")
            if (clockQuery.hasCurrentSampleRate) {
                appendLine("  Current Rate     : ${clockQuery.currentSampleRateHz} Hz")
            }
            if (clockQuery.hasClockValid) {
                appendLine("  Clock Valid      : ${clockQuery.clockValid}")
            }
            if (clockQuery.supportedRanges.isNotEmpty()) {
                val rangesStr = clockQuery.supportedRanges.joinToString(", ") { r ->
                    if (r.minHz == r.maxHz) "${r.minHz} Hz"
                    else "${r.minHz}..${r.maxHz} Hz (step ${r.resHz})"
                }
                appendLine("  Supported Rates  : $rangesStr")
            }
        }
        appendLine()

        appendLine("--- Interfaces & Kernel Driver Status ---")
        interfaces
            .distinctBy { it.interfaceNumber to it.altSetting }
            .forEach { iface ->
                val drv = when (iface.kernelDriverActive) {
                    1 -> "ACTIVE (kernel bound)"
                    0 -> "INACTIVE"
                    else -> "UNKNOWN"
                }
                appendLine(
                    "  iface=${iface.interfaceNumber} alt=${iface.altSetting} " +
                        "cls=${iface.interfaceClass}/${iface.interfaceSubClass}/proto=${iface.interfaceProtocol} " +
                        "eps=${iface.numEndpoints} kernelDrv=$drv"
                )
            }

        if (warnings.isNotEmpty()) {
            appendLine()
            appendLine("--- Parser Warnings ---")
            warnings.forEach { appendLine("  ! $it") }
        }
    }

    companion object {
        fun fromJson(rawJson: String): Uac2ProbeReport {
            val root = JSONObject(rawJson)
            val device = root.optJSONObject("device") ?: JSONObject()
            val config = root.optJSONObject("config") ?: JSONObject()
            val clock = root.optJSONObject("clockQuery") ?: JSONObject()

            val interfaces = parseInterfaces(config.optJSONArray("interfaces"))
            val capturePaths = parseCapturePaths(config.optJSONArray("capturePaths"))
            val playbackPaths = parsePlaybackPaths(config.optJSONArray("playbackPaths"))
            val warnings = parseStringList(config.optJSONArray("warnings"))
            val ranges = parseClockRanges(clock.optJSONArray("supportedRanges"))

            return Uac2ProbeReport(
                ok = root.optBoolean("ok", false),
                errorMessage = root.optString("errorMessage", ""),
                libusbVersion = root.optString("libusbVersion", ""),
                descriptorSource = root.optString("descriptorSource", ""),
                vidPid = device.optString("vidPid", "0000:0000"),
                bcdUsb = device.optString("bcdUsb", ""),
                bcdDevice = device.optString("bcdDevice", ""),
                usbSpeed = device.optString("usbSpeed", "UNKNOWN"),
                manufacturer = device.optString("manufacturer", ""),
                product = device.optString("product", ""),
                serialNumber = device.optString("serialNumber", ""),
                configValue = config.optInt("configValue", 0),
                declaredTotalLength = config.optInt("declaredTotalLength", 0),
                declaredNumInterfaces = config.optInt("declaredNumInterfaces", 0),
                parsedBytes = config.optInt("parsedBytes", 0),
                interfaces = interfaces,
                capturePaths = capturePaths,
                playbackPaths = playbackPaths,
                warnings = warnings,
                clockQuery = Uac2ClockQueryReport(
                    attempted = clock.optBoolean("attempted", false),
                    temporaryDetachUsed = clock.optBoolean("temporaryDetachUsed", false),
                    audioControlInterface = clock.optInt("audioControlInterface", 0),
                    clockSourceId = clock.optInt("clockSourceId", 0),
                    status = clock.optString("status", ""),
                    hasCurrentSampleRate = clock.optBoolean("hasCurrentSampleRate", false),
                    currentSampleRateHz = clock.optLong("currentSampleRateHz", 0L),
                    hasClockValid = clock.optBoolean("hasClockValid", false),
                    clockValid = clock.optBoolean("clockValid", false),
                    supportedRanges = ranges,
                ),
                rawConfigHex = root.optString("rawConfigHex", ""),
                rawJson = rawJson,
            )
        }

        private fun parseStringList(arr: JSONArray?): List<String> {
            if (arr == null) return emptyList()
            return List(arr.length()) { arr.optString(it, "") }
        }

        private fun parseInterfaces(arr: JSONArray?): List<Uac2InterfaceReport> {
            if (arr == null) return emptyList()
            return List(arr.length()) { idx ->
                val obj = arr.getJSONObject(idx)
                Uac2InterfaceReport(
                    interfaceNumber = obj.optInt("interfaceNumber"),
                    altSetting = obj.optInt("altSetting"),
                    numEndpoints = obj.optInt("numEndpoints"),
                    interfaceClass = obj.optInt("interfaceClass"),
                    interfaceSubClass = obj.optInt("interfaceSubClass"),
                    interfaceProtocol = obj.optInt("interfaceProtocol"),
                    kernelDriverActive = obj.optInt("kernelDriverActive", -1),
                )
            }
        }

        private fun parseCapturePaths(arr: JSONArray?): List<Uac2CapturePathReport> {
            if (arr == null) return emptyList()
            return List(arr.length()) { idx ->
                val obj = arr.getJSONObject(idx)
                Uac2CapturePathReport(
                    audioControlInterface = obj.optInt("audioControlInterface"),
                    audioStreamingInterface = obj.optInt("audioStreamingInterface"),
                    activeAltSetting = obj.optInt("activeAltSetting"),
                    endpointAddress = obj.optString("endpointAddress"),
                    maxPacketSize = obj.optInt("maxPacketSize"),
                    transactionsPerMicroframe = obj.optInt("transactionsPerMicroframe", 1),
                    interval = obj.optInt("interval"),
                    syncType = obj.optString("syncType"),
                    channels = obj.optInt("channels"),
                    subslotSize = obj.optInt("subslotSize"),
                    bitResolution = obj.optInt("bitResolution"),
                    formats = obj.optString("formats"),
                    outputTerminalId = obj.optInt("outputTerminalId"),
                    inputTerminalId = obj.optInt("inputTerminalId"),
                    featureUnitId = obj.optInt("featureUnitId"),
                    clockEntityId = obj.optInt("clockEntityId"),
                    resolvedClockSourceId = obj.optInt("resolvedClockSourceId"),
                    clockSourceProgrammable = obj.optBoolean("clockSourceProgrammable"),
                    clockSourceHasValidityControl = obj.optBoolean("clockSourceHasValidityControl"),
                    warnings = parseStringList(obj.optJSONArray("warnings")),
                )
            }
        }

        private fun parsePlaybackPaths(arr: JSONArray?): List<Uac2PlaybackPathReport> {
            if (arr == null) return emptyList()
            return List(arr.length()) { idx ->
                val obj = arr.getJSONObject(idx)
                Uac2PlaybackPathReport(
                    audioControlInterface = obj.optInt("audioControlInterface"),
                    audioStreamingInterface = obj.optInt("audioStreamingInterface"),
                    activeAltSetting = obj.optInt("activeAltSetting"),
                    endpointAddress = obj.optString("endpointAddress"),
                    maxPacketSize = obj.optInt("maxPacketSize"),
                    transactionsPerMicroframe = obj.optInt("transactionsPerMicroframe", 1),
                    interval = obj.optInt("interval"),
                    syncType = obj.optString("syncType"),
                    hasFeedbackEndpoint = obj.optBoolean("hasFeedbackEndpoint", false),
                    feedbackEndpointAddress = obj.optString("feedbackEndpointAddress", "0x00"),
                    feedbackMaxPacketSize = obj.optInt("feedbackMaxPacketSize", 0),
                    feedbackInterval = obj.optInt("feedbackInterval", 0),
                    channels = obj.optInt("channels"),
                    subslotSize = obj.optInt("subslotSize"),
                    bitResolution = obj.optInt("bitResolution"),
                    formats = obj.optString("formats"),
                    inputTerminalId = obj.optInt("inputTerminalId"),
                    outputTerminalId = obj.optInt("outputTerminalId"),
                    featureUnitId = obj.optInt("featureUnitId"),
                    clockEntityId = obj.optInt("clockEntityId"),
                    resolvedClockSourceId = obj.optInt("resolvedClockSourceId"),
                    clockSourceProgrammable = obj.optBoolean("clockSourceProgrammable"),
                    clockSourceHasValidityControl = obj.optBoolean("clockSourceHasValidityControl"),
                    warnings = parseStringList(obj.optJSONArray("warnings")),
                )
            }
        }

        private fun parseClockRanges(arr: JSONArray?): List<Uac2ClockRangeReport> {
            if (arr == null) return emptyList()
            return List(arr.length()) { idx ->
                val obj = arr.getJSONObject(idx)
                Uac2ClockRangeReport(
                    minHz = obj.optLong("minHz"),
                    maxHz = obj.optLong("maxHz"),
                    resHz = obj.optLong("resHz"),
                )
            }
        }
    }
}
