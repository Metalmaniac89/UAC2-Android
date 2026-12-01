package com.tonex.uac2

import org.junit.Assert.assertEquals
import org.junit.Assert.assertTrue
import org.junit.Test

class Uac2ProbeReportTest {

    @Test
    fun parsesTonexPlugProbeJsonAndFormatsSummary() {
        val sampleJson = """
            {
              "ok": true,
              "errorMessage": "",
              "libusbVersion": "1.0.30.0",
              "descriptorSource": "libusb_control_transfer",
              "device": {
                "vendorId": 6499,
                "productId": 213,
                "vidPid": "1963:00d5",
                "bcdDevice": "0x0114",
                "bcdUsb": "0x0200",
                "deviceClass": 239,
                "deviceSubClass": 2,
                "deviceProtocol": 1,
                "usbSpeed": "HIGH (480 Mbps)",
                "manufacturer": "IK Multimedia",
                "product": "ToneX Plug",
                "serialNumber": "SN1234"
              },
              "config": {
                "valid": true,
                "configValue": 1,
                "declaredTotalLength": 327,
                "declaredNumInterfaces": 5,
                "parsedBytes": 327,
                "interfaces": [
                  {"interfaceNumber": 2, "altSetting": 0, "numEndpoints": 1, "interfaceClass": 1, "interfaceSubClass": 1, "interfaceProtocol": 32, "kernelDriverActive": 1},
                  {"interfaceNumber": 3, "altSetting": 1, "numEndpoints": 1, "interfaceClass": 1, "interfaceSubClass": 2, "interfaceProtocol": 32, "kernelDriverActive": 1}
                ],
                "capturePaths": [
                  {
                    "audioControlInterface": 2,
                    "audioStreamingInterface": 3,
                    "activeAltSetting": 1,
                    "endpointAddress": "0x84",
                    "maxPacketSize": 56,
                    "transactionsPerMicroframe": 1,
                    "interval": 1,
                    "syncType": "Asynchronous",
                    "channels": 2,
                    "subslotSize": 4,
                    "bitResolution": 24,
                    "formats": "0x00000001",
                    "outputTerminalId": 3,
                    "inputTerminalId": 1,
                    "featureUnitId": 2,
                    "clockEntityId": 7,
                    "resolvedClockSourceId": 7,
                    "clockSourceProgrammable": true,
                    "clockSourceHasValidityControl": true,
                    "warnings": []
                  }
                ],
                "warnings": []
              },
              "clockQuery": {
                "attempted": true,
                "temporaryDetachUsed": false,
                "audioControlInterface": 2,
                "clockSourceId": 7,
                "status": "OK",
                "hasCurrentSampleRate": true,
                "currentSampleRateHz": 44100,
                "hasClockValid": true,
                "clockValid": true,
                "supportedRanges": [
                  {"minHz": 44100, "maxHz": 44100, "resHz": 0}
                ]
              },
              "rawConfigHex": "09024701"
            }
        """.trimIndent()

        val report = Uac2ProbeReport.fromJson(sampleJson)
        assertTrue(report.ok)
        assertEquals("1963:00d5", report.vidPid)
        assertEquals("1.0.30.0", report.libusbVersion)
        assertEquals(1, report.capturePaths.size)

        val cp = report.capturePaths.first()
        assertEquals(2, cp.audioControlInterface)
        assertEquals(3, cp.audioStreamingInterface)
        assertEquals(1, cp.activeAltSetting)
        assertEquals("0x84", cp.endpointAddress)
        assertEquals(56, cp.maxPacketSize)
        assertEquals(7, cp.resolvedClockSourceId)
        assertEquals(2, cp.featureUnitId)
        assertTrue(cp.clockSourceHasValidityControl)

        assertEquals(44100L, report.clockQuery.currentSampleRateHz)
        assertTrue(report.clockQuery.clockValid)

        val summary = report.toHumanReadableSummary()
        assertTrue(summary.contains("ToneX Plug"))
        assertTrue(summary.contains("0x84"))
        assertTrue(summary.contains("44100 Hz"))
    }

    @Test
    fun parsesTabS10PlusMediaTekHardwareProbeReport() {
        // Hardware-verified Milestone 0 probe profile from Samsung Galaxy Tab S10+
        // (MediaTek Dimensity 9300+) + IK Multimedia TONEX Plug (1963:00d5, bcdDevice=0x0104).
        val realRawConfigHex =
            "09024701050100c032080b000202020006090400000102020000052400100105" +
                "240101010424020605240600010705860310000709040100020a000000070587" +
                "0240000007050702000200080b02030100200009040200010101200209240100" +
                "02086f000008240a070307000b11240201010200070200000000000000001224" +
                "0602010f0000000f0000000f000000000c240303010100020700000a11240204" +
                "0101000702000000000000000912240605040f0000000f0000000f000000000c" +
                "2403060103000507000000070582030800070904030000010220040904030101" +
                "010220041024010300010100000002000000000c062402010418070584053800" +
                "0108250100000200000904040000010220050904040102010220051024010400" +
                "010100000002000000000e062402010418070503053800010825010000020000" +
                "07058311040004"

        val tabS10PlusJson = """
            {
              "ok": true,
              "errorMessage": "",
              "libusbVersion": "1.0.30.12037",
              "descriptorSource": "libusb_control_transfer",
              "device": {
                "vendorId": 6499,
                "productId": 213,
                "vidPid": "1963:00d5",
                "bcdDevice": "0x0104",
                "bcdUsb": "0x0200",
                "deviceClass": 239,
                "deviceSubClass": 2,
                "deviceProtocol": 1,
                "usbSpeed": "HIGH (480 Mbps)",
                "manufacturer": "IK Multimedia",
                "product": "TONEX Plug",
                "serialNumber": ""
              },
              "config": {
                "valid": true,
                "configValue": 1,
                "declaredTotalLength": 327,
                "declaredNumInterfaces": 5,
                "parsedBytes": 327,
                "interfaces": [
                  {"interfaceNumber": 0, "altSetting": 0, "numEndpoints": 1, "interfaceClass": 2, "interfaceSubClass": 2, "interfaceProtocol": 0, "kernelDriverActive": 1},
                  {"interfaceNumber": 1, "altSetting": 0, "numEndpoints": 2, "interfaceClass": 10, "interfaceSubClass": 0, "interfaceProtocol": 0, "kernelDriverActive": 1},
                  {"interfaceNumber": 2, "altSetting": 0, "numEndpoints": 1, "interfaceClass": 1, "interfaceSubClass": 1, "interfaceProtocol": 32, "kernelDriverActive": 1},
                  {"interfaceNumber": 3, "altSetting": 0, "numEndpoints": 0, "interfaceClass": 1, "interfaceSubClass": 2, "interfaceProtocol": 32, "kernelDriverActive": 1},
                  {"interfaceNumber": 3, "altSetting": 1, "numEndpoints": 1, "interfaceClass": 1, "interfaceSubClass": 2, "interfaceProtocol": 32, "kernelDriverActive": 1},
                  {"interfaceNumber": 4, "altSetting": 0, "numEndpoints": 0, "interfaceClass": 1, "interfaceSubClass": 2, "interfaceProtocol": 32, "kernelDriverActive": 1},
                  {"interfaceNumber": 4, "altSetting": 1, "numEndpoints": 2, "interfaceClass": 1, "interfaceSubClass": 2, "interfaceProtocol": 32, "kernelDriverActive": 1}
                ],
                "capturePaths": [
                  {
                    "audioControlInterface": 2,
                    "audioStreamingInterface": 3,
                    "activeAltSetting": 1,
                    "endpointAddress": "0x84",
                    "maxPacketSize": 56,
                    "transactionsPerMicroframe": 1,
                    "interval": 1,
                    "syncType": "Asynchronous",
                    "channels": 2,
                    "subslotSize": 4,
                    "bitResolution": 24,
                    "formats": "0x00000001",
                    "outputTerminalId": 3,
                    "inputTerminalId": 1,
                    "featureUnitId": 2,
                    "clockEntityId": 7,
                    "resolvedClockSourceId": 7,
                    "clockSourceProgrammable": true,
                    "clockSourceHasValidityControl": true,
                    "warnings": []
                  }
                ],
                "playbackPaths": [
                  {
                    "audioControlInterface": 2,
                    "audioStreamingInterface": 4,
                    "activeAltSetting": 1,
                    "endpointAddress": "0x03",
                    "maxPacketSize": 56,
                    "transactionsPerMicroframe": 1,
                    "interval": 1,
                    "syncType": "Asynchronous",
                    "hasFeedbackEndpoint": true,
                    "feedbackEndpointAddress": "0x83",
                    "feedbackMaxPacketSize": 4,
                    "feedbackInterval": 4,
                    "channels": 2,
                    "subslotSize": 4,
                    "bitResolution": 24,
                    "formats": "0x00000001",
                    "inputTerminalId": 4,
                    "outputTerminalId": 6,
                    "featureUnitId": 5,
                    "clockEntityId": 7,
                    "resolvedClockSourceId": 7,
                    "clockSourceProgrammable": true,
                    "clockSourceHasValidityControl": true,
                    "warnings": []
                  }
                ],
                "warnings": []
              },
              "clockQuery": {
                "attempted": true,
                "temporaryDetachUsed": true,
                "audioControlInterface": 2,
                "clockSourceId": 7,
                "status": "OK",
                "hasCurrentSampleRate": true,
                "currentSampleRateHz": 44100,
                "hasClockValid": true,
                "clockValid": true,
                "supportedRanges": [
                  {"minHz": 44100, "maxHz": 44100, "resHz": 0}
                ]
              },
              "rawConfigHex": "$realRawConfigHex"
            }
        """.trimIndent()

        val report = Uac2ProbeReport.fromJson(tabS10PlusJson)
        assertTrue(report.ok)
        assertEquals("1.0.30.12037", report.libusbVersion)
        assertEquals("libusb_control_transfer", report.descriptorSource)
        assertEquals("1963:00d5", report.vidPid)
        assertEquals("0x0104", report.bcdDevice)
        assertEquals("HIGH (480 Mbps)", report.usbSpeed)
        assertEquals(327, report.declaredTotalLength)
        assertEquals(327, report.parsedBytes)
        assertEquals(5, report.declaredNumInterfaces)
        assertEquals(7, report.interfaces.size)
        assertTrue(report.interfaces.all { it.kernelDriverActive == 1 })
        assertTrue(report.warnings.isEmpty())
        assertEquals(327 * 2, report.rawConfigHex.length)

        assertEquals(1, report.capturePaths.size)
        val cp = report.capturePaths.single()
        assertEquals(2, cp.audioControlInterface)
        assertEquals(3, cp.audioStreamingInterface)
        assertEquals(1, cp.activeAltSetting)
        assertEquals("0x84", cp.endpointAddress)
        assertEquals(56, cp.maxPacketSize)
        assertEquals(1, cp.transactionsPerMicroframe)
        assertEquals(1, cp.interval)
        assertEquals(2, cp.channels)
        assertEquals(4, cp.subslotSize)
        assertEquals(24, cp.bitResolution)
        assertEquals(2, cp.featureUnitId)
        assertEquals(7, cp.resolvedClockSourceId)

        assertEquals(1, report.playbackPaths.size)
        val pp = report.playbackPaths.single()
        assertEquals(2, pp.audioControlInterface)
        assertEquals(4, pp.audioStreamingInterface)
        assertEquals(1, pp.activeAltSetting)
        assertEquals("0x03", pp.endpointAddress)
        assertEquals(56, pp.maxPacketSize)
        assertTrue(pp.hasFeedbackEndpoint)
        assertEquals("0x83", pp.feedbackEndpointAddress)
        assertEquals(4, pp.feedbackMaxPacketSize)
        assertEquals(4, pp.feedbackInterval)
        assertEquals(2, pp.channels)
        assertEquals(4, pp.subslotSize)
        assertEquals(24, pp.bitResolution)
        assertEquals(4, pp.inputTerminalId)
        assertEquals(5, pp.featureUnitId)
        assertEquals(6, pp.outputTerminalId)
        assertEquals(7, pp.resolvedClockSourceId)

        assertTrue(report.clockQuery.attempted)
        assertTrue(report.clockQuery.temporaryDetachUsed)
        assertEquals("OK", report.clockQuery.status)
        assertEquals(44100L, report.clockQuery.currentSampleRateHz)
        assertTrue(report.clockQuery.clockValid)
        assertEquals(1, report.clockQuery.supportedRanges.size)
        assertEquals(44100L, report.clockQuery.supportedRanges.single().minHz)
        assertEquals(44100L, report.clockQuery.supportedRanges.single().maxHz)
        assertEquals(0L, report.clockQuery.supportedRanges.single().resHz)

        val summary = report.toHumanReadableSummary()
        assertTrue(summary.contains("327 / 327 bytes"))
        assertTrue(summary.contains("tempDetach=true"))
        assertTrue(summary.contains("Clock Valid      : true"))
        assertTrue(summary.contains("Playback Path #1"))
        assertTrue(summary.contains("0x03"))
        assertTrue(summary.contains("0x83"))
    }
}
