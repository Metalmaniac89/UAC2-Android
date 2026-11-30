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
}
