#include "uac2_descriptors.h"

#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

using namespace tonex::uac2;

int gFailures = 0;

void expectTrue(bool cond, const char* expr, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": expected true: " << expr << "\n";
        ++gFailures;
    }
}

template <typename A, typename B>
void expectEq(const A& actual, const B& expected, const char* exprA, const char* exprB, int line) {
    if (!(actual == expected)) {
        std::cerr << "[FAIL] line " << line << ": " << exprA << " (" << actual
                  << ") != " << exprB << " (" << expected << ")\n";
        ++gFailures;
    }
}

#define EXPECT_TRUE(x) expectTrue((x), #x, __LINE__)
#define EXPECT_EQ(a, b) expectEq((a), (b), #a, #b, __LINE__)

void appendU16(std::vector<uint8_t>& buf, uint16_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
}

void appendU32(std::vector<uint8_t>& buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFu));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFu));
}

void patchU16(std::vector<uint8_t>& buf, size_t offset, uint16_t v) {
    buf[offset] = static_cast<uint8_t>(v & 0xFFu);
    buf[offset + 1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

// Constructs a UAC2 configuration descriptor matching the verified TONEX Plug (1963:00d5)
// topology from Section 3 of the specification:
//  - Interfaces 0 & 1: CDC-ACM (non-audio)
//  - IAD for Interfaces 2, 3, 4 (UAC2 Audio)
//  - Interface 2 (alt 0): AC (Clock Source 7, Capture IT 1 -> FU 2 -> OT 3,
//                         Playback IT 4 -> FU 5 -> OT 6, Interrupt EP 0x82)
//  - Interface 3 (alt 0 / alt 1): AS IN (Terminal 3, 2ch, subslot 4, 24-bit,
//                         EP 0x84 Async, wMaxPacketSize 56, bInterval 1)
//  - Interface 4 (alt 0 / alt 1): AS OUT (Terminal 4, EP 0x03 OUT + EP 0x83 IN feedback)
std::vector<uint8_t> buildTonexPlugConfigDescriptor() {
    std::vector<uint8_t> d;

    // Configuration descriptor (9 bytes) - wTotalLength patched at end
    d.insert(d.end(), {9, kUsbDtConfig, 0, 0, 5, 1, 0, 0x80, 250});

    // IAD: CDC-ACM (interfaces 0..1)
    d.insert(d.end(), {8, kUsbDtInterfaceAssociation, 0, 2, 0x02, 0x02, 0x01, 0});
    // Interface 0: CDC Control
    d.insert(d.end(), {9, kUsbDtInterface, 0, 0, 1, 0x02, 0x02, 0x01, 0});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x81, 0x03, 16, 0, 16});
    // Interface 1: CDC Data
    d.insert(d.end(), {9, kUsbDtInterface, 1, 0, 2, 0x0A, 0x00, 0x00, 0});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x01, 0x02, 0x00, 0x02, 0});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x85, 0x02, 0x00, 0x02, 0});

    // IAD: UAC2 Audio (interfaces 2, 3, 4)
    d.insert(d.end(), {8, kUsbDtInterfaceAssociation, 2, 3, kUsbClassAudio, 0x00, kUsbProtocolUac2, 4});

    // Interface 2 alt 0: Audio Control (1 interrupt EP)
    d.insert(d.end(), {9, kUsbDtInterface, 2, 0, 1, kUsbClassAudio, kUsbSubClassAudioControl, kUsbProtocolUac2, 4});

    const size_t acHeaderOffset = d.size();
    // AC Header (9 bytes): bcdADC=0x0200, category=0x08 (I/O Box), wTotalLength patched later
    d.insert(d.end(), {9, kUsbDtCsInterface, kUac2AcHeader, 0x00, 0x02, 0x08, 0, 0, 0x00});

    // Clock Source ID 7: bmAttributes=0x03 (internal programmable), bmControls=0x07 (freq R/W, valid RO)
    d.insert(d.end(), {8, kUsbDtCsInterface, kUac2AcClockSource, 7, 0x03, 0x07, 0, 0});

    // Capture Input Terminal 1: Mic (0x0201), clock=7, 2ch
    d.push_back(17);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcInputTerminal);
    d.push_back(1); // bTerminalID
    appendU16(d, 0x0201);
    d.push_back(0); // bAssocTerminal
    d.push_back(7); // bCSourceID
    d.push_back(2); // bNrChannels
    appendU32(d, 0x00000003u); // L+R
    d.push_back(0); // iChannelNames
    appendU16(d, 0x0000);
    d.push_back(0); // iTerminal

    // Capture Feature Unit 2: source=1, 3 channel control entries (ch 0, 1, 2) => 6 + 12 = 18 bytes
    d.push_back(18);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcFeatureUnit);
    d.push_back(2); // bUnitID
    d.push_back(1); // bSourceID
    appendU32(d, 0x0000000Fu); // ch 0: mute + vol R/W
    appendU32(d, 0x0000000Fu); // ch 1
    appendU32(d, 0x0000000Fu); // ch 2
    d.push_back(0); // iFeature

    // Capture Output Terminal 3: USB Streaming (0x0101), source=2, clock=7
    d.push_back(12);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcOutputTerminal);
    d.push_back(3); // bTerminalID
    appendU16(d, 0x0101);
    d.push_back(0); // bAssocTerminal
    d.push_back(2); // bSourceID (Feature Unit 2)
    d.push_back(7); // bCSourceID
    appendU16(d, 0x0000);
    d.push_back(0); // iTerminal

    // Playback Input Terminal 4: USB Streaming (0x0101), clock=7, 2ch
    d.push_back(17);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcInputTerminal);
    d.push_back(4);
    appendU16(d, 0x0101);
    d.push_back(0);
    d.push_back(7);
    d.push_back(2);
    appendU32(d, 0x00000003u);
    d.push_back(0);
    appendU16(d, 0x0000);
    d.push_back(0);

    // Playback Feature Unit 5: source=4
    d.push_back(18);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcFeatureUnit);
    d.push_back(5);
    d.push_back(4);
    appendU32(d, 0x0000000Fu);
    appendU32(d, 0x0000000Fu);
    appendU32(d, 0x0000000Fu);
    d.push_back(0);

    // Playback Output Terminal 6: Speaker (0x0301), source=5, clock=7
    d.push_back(12);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcOutputTerminal);
    d.push_back(6);
    appendU16(d, 0x0301);
    d.push_back(0);
    d.push_back(5);
    d.push_back(7);
    appendU16(d, 0x0000);
    d.push_back(0);

    const uint16_t acTotalLen = static_cast<uint16_t>(d.size() - acHeaderOffset);
    patchU16(d, acHeaderOffset + 6, acTotalLen);

    // AC Interrupt IN EP 0x82: wMaxPacketSize=8, bInterval=7
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x82, 0x03, 8, 0, 7});

    // Interface 3 alt 0: Audio Streaming IN (0 EPs)
    d.insert(d.end(), {9, kUsbDtInterface, 3, 0, 0, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 5});

    // Interface 3 alt 1: Audio Streaming IN (1 EP)
    d.insert(d.end(), {9, kUsbDtInterface, 3, 1, 1, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 5});
    // AS_GENERAL (16 bytes): terminalLink=3, formatType=1, formats=PCM(1), 2ch
    d.push_back(16);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AsGeneral);
    d.push_back(3); // bTerminalLink
    d.push_back(0); // bmControls
    d.push_back(kUac2FormatTypeI);
    appendU32(d, kUac2FormatTypeIPcm);
    d.push_back(2); // bNrChannels
    appendU32(d, 0x00000003u);
    d.push_back(0); // iChannelNames
    // FORMAT_TYPE_I (6 bytes): subslotSize=4, bitResolution=24
    d.insert(d.end(), {6, kUsbDtCsInterface, kUac2AsFormatType, kUac2FormatTypeI, 4, 24});
    // Endpoint 0x84: ISO Async IN (0x05), wMaxPacketSize=56, bInterval=1
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x84, 0x05, 56, 0, 1});
    // CS_ENDPOINT General (8 bytes)
    d.insert(d.end(), {8, kUsbDtCsEndpoint, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00});

    // Interface 4 alt 0: Audio Streaming OUT (0 EPs)
    d.insert(d.end(), {9, kUsbDtInterface, 4, 0, 0, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 6});
    // Interface 4 alt 1: Audio Streaming OUT (2 EPs: 0x03 OUT + 0x83 feedback IN)
    d.insert(d.end(), {9, kUsbDtInterface, 4, 1, 2, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 6});
    d.push_back(16);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AsGeneral);
    d.push_back(4);
    d.push_back(0);
    d.push_back(kUac2FormatTypeI);
    appendU32(d, kUac2FormatTypeIPcm);
    d.push_back(2);
    appendU32(d, 0x00000003u);
    d.push_back(0);
    d.insert(d.end(), {6, kUsbDtCsInterface, kUac2AsFormatType, kUac2FormatTypeI, 4, 24});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x03, 0x05, 56, 0, 1});
    d.insert(d.end(), {8, kUsbDtCsEndpoint, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00});
    // Explicit feedback endpoint 0x83 (bmAttributes = 0x11 -> ISO, None sync, Feedback usage=01)
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x83, 0x11, 4, 0, 4});

    patchU16(d, 2, static_cast<uint16_t>(d.size()));
    return d;
}

void testTonexPlugTopology() {
    const auto raw = buildTonexPlugConfigDescriptor();
    const Uac2ParsedConfig cfg = parseRawConfigurationDescriptor(raw.data(), raw.size());

    EXPECT_TRUE(cfg.valid);
    EXPECT_TRUE(cfg.warnings.empty());
    EXPECT_EQ(cfg.configValue, 1);
    EXPECT_EQ(cfg.declaredNumInterfaces, 5);
    EXPECT_EQ(cfg.iads.size(), 2u);
    EXPECT_EQ(cfg.audioControls.size(), 1u);
    EXPECT_EQ(cfg.audioStreamingAlts.size(), 4u);

    const auto& ac = cfg.audioControls.front();
    EXPECT_EQ(ac.interfaceNumber, 2);
    EXPECT_EQ(ac.bcdAdc, 0x0200);
    EXPECT_EQ(ac.clockSources.size(), 1u);
    EXPECT_EQ(ac.clockSources.front().clockId, 7);
    EXPECT_TRUE(ac.clockSources.front().isFrequencyProgrammable());
    EXPECT_TRUE(ac.clockSources.front().hasValidityControl());
    EXPECT_EQ(ac.inputTerminals.size(), 2u);
    EXPECT_EQ(ac.outputTerminals.size(), 2u);
    EXPECT_EQ(ac.featureUnits.size(), 2u);
    EXPECT_EQ(ac.featureUnits.front().unitId, 2);
    EXPECT_EQ(ac.featureUnits.front().channelControls.size(), 3u);

    // Ensure ONLY the real capture data endpoint (Interface 3, EP 0x84) is selected,
    // and the playback explicit feedback IN endpoint (Interface 4, EP 0x83, usage=Feedback) is NOT mistaken for capture!
    EXPECT_EQ(cfg.capturePaths.size(), 1u);
    const auto& cp = cfg.capturePaths.front();
    EXPECT_EQ(cp.audioControlInterface, 2);
    EXPECT_EQ(cp.audioStreamingInterface, 3);
    EXPECT_EQ(cp.activeAltSetting, 1);
    EXPECT_EQ(cp.endpointAddress, 0x84);
    EXPECT_EQ(cp.maxPacketSize, 56);
    EXPECT_EQ(cp.transactionsPerMicroframe, 1);
    EXPECT_EQ(cp.interval, 1);
    EXPECT_EQ(cp.syncType, 1); // Asynchronous
    EXPECT_EQ(cp.channels, 2);
    EXPECT_EQ(cp.subslotSize, 4);
    EXPECT_EQ(cp.bitResolution, 24);
    EXPECT_EQ(cp.outputTerminalId, 3);
    EXPECT_EQ(cp.inputTerminalId, 1);
    EXPECT_EQ(cp.featureUnitId, 2);
    EXPECT_EQ(cp.resolvedClockSourceId, 7);
    EXPECT_TRUE(cp.clockSourceProgrammable);
    EXPECT_TRUE(cp.warnings.empty());
}

void testClockSelectorAndS24_3LE() {
    std::vector<uint8_t> d;
    d.insert(d.end(), {9, kUsbDtConfig, 0, 0, 2, 1, 0, 0x80, 100});
    d.insert(d.end(), {9, kUsbDtInterface, 0, 0, 0, kUsbClassAudio, kUsbSubClassAudioControl, kUsbProtocolUac2, 0});
    d.insert(d.end(), {9, kUsbDtCsInterface, kUac2AcHeader, 0x00, 0x02, 0x01, 61, 0, 0});
    // Clock Source 10 (programmable)
    d.insert(d.end(), {8, kUsbDtCsInterface, kUac2AcClockSource, 10, 0x03, 0x03, 0, 0});
    // Clock Selector 11 selecting Clock Source 10
    d.insert(d.end(), {8, kUsbDtCsInterface, kUac2AcClockSelector, 11, 1, 10, 0x03, 0});
    // Input Terminal 1 -> Clock Selector 11
    d.insert(d.end(), {17, kUsbDtCsInterface, kUac2AcInputTerminal, 1, 0x01, 0x02, 0, 11, 2, 3, 0, 0, 0, 0, 0, 0, 0});
    // Output Terminal 2 -> source=1, clock=11
    d.insert(d.end(), {12, kUsbDtCsInterface, kUac2AcOutputTerminal, 2, 0x01, 0x01, 0, 1, 11, 0, 0, 0});
    // Interface 1 alt 1: AS IN S24_3LE (subslot=3, bitResolution=24)
    d.insert(d.end(), {9, kUsbDtInterface, 1, 1, 1, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 0});
    d.insert(d.end(), {16, kUsbDtCsInterface, kUac2AsGeneral, 2, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0});
    d.insert(d.end(), {6, kUsbDtCsInterface, kUac2AsFormatType, 1, 3, 24});
    // High-speed 2 transactions/microframe test: wMaxPacketSize = (1 << 11) | 48 = 0x0830
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x81, 0x05, 0x30, 0x08, 1});
    patchU16(d, 2, static_cast<uint16_t>(d.size()));

    const auto cfg = parseRawConfigurationDescriptor(d.data(), d.size());
    EXPECT_TRUE(cfg.valid);
    EXPECT_EQ(cfg.capturePaths.size(), 1u);
    const auto& cp = cfg.capturePaths.front();
    EXPECT_EQ(cp.clockEntityId, 11);
    EXPECT_EQ(cp.resolvedClockSourceId, 10);
    EXPECT_EQ(cp.subslotSize, 3);
    EXPECT_EQ(cp.bitResolution, 24);
    EXPECT_EQ(cp.maxPacketSize, 48);
    EXPECT_EQ(cp.transactionsPerMicroframe, 2);
}

void testConcatenatedAndroidRawDescriptors() {
    std::vector<uint8_t> blob;
    // 18-byte USB Device Descriptor (TONEX Plug 1963:00d5)
    blob.insert(blob.end(), {
        18, kUsbDtDevice, 0x00, 0x02, 0xEF, 0x02, 0x01, 64,
        0x63, 0x19, 0xD5, 0x00, 0x14, 0x01, 1, 2, 3, 1
    });
    const auto cfgBytes = buildTonexPlugConfigDescriptor();
    blob.insert(blob.end(), cfgBytes.begin(), cfgBytes.end());

    std::vector<uint8_t> extracted;
    const auto parsed = parseRawDeviceAndConfigDescriptors(blob.data(), blob.size(), 1, &extracted);
    EXPECT_TRUE(parsed.valid);
    EXPECT_EQ(extracted.size(), cfgBytes.size());
    EXPECT_EQ(parsed.capturePaths.size(), 1u);
    EXPECT_EQ(parsed.capturePaths.front().endpointAddress, 0x84);
}

void testMalformedDescriptorsDoNotCrash() {
    // Empty / null
    EXPECT_TRUE(!parseRawConfigurationDescriptor(nullptr, 0).valid);
    // Zero-length inner descriptor (infinite-loop trap if unchecked)
    std::vector<uint8_t> zeroLen = {9, kUsbDtConfig, 14, 0, 1, 1, 0, 0x80, 50, 0, kUsbDtInterface, 0, 0, 0};
    const auto r1 = parseRawConfigurationDescriptor(zeroLen.data(), zeroLen.size());
    EXPECT_TRUE(r1.valid);
    EXPECT_TRUE(!r1.warnings.empty());

    // Truncated descriptor exceeding buffer
    std::vector<uint8_t> truncated = {9, kUsbDtConfig, 100, 0, 1, 1, 0, 0x80, 50, 9, kUsbDtInterface, 0};
    const auto r2 = parseRawConfigurationDescriptor(truncated.data(), truncated.size());
    EXPECT_TRUE(r2.valid);
    EXPECT_TRUE(r2.warnings.size() >= 2u);
}

void testJsonSerialization() {
    Uac2ProbeResult probe;
    probe.ok = true;
    probe.libusbVersion = "1.0.30.0";
    probe.descriptorSource = "libusb_control_transfer";
    probe.vendorId = 0x1963;
    probe.productId = 0x00D5;
    probe.manufacturer = "IK Multimedia";
    probe.product = "ToneX \"Plug\"";
    probe.rawConfigBytes = buildTonexPlugConfigDescriptor();
    probe.config = parseRawConfigurationDescriptor(probe.rawConfigBytes.data(), probe.rawConfigBytes.size());

    const std::string json = toJson(probe);
    EXPECT_TRUE(json.find("\"vidPid\":\"1963:00d5\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"product\":\"ToneX \\\"Plug\\\"\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"endpointAddress\":\"0x84\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"resolvedClockSourceId\":7") != std::string::npos);
}

} // namespace

int main() {
    testTonexPlugTopology();
    testClockSelectorAndS24_3LE();
    testConcatenatedAndroidRawDescriptors();
    testMalformedDescriptorsDoNotCrash();
    testJsonSerialization();

    if (gFailures > 0) {
        std::cerr << "FAILED: " << gFailures << " assertion(s) failed.\n";
        return EXIT_FAILURE;
    }
    std::cout << "ALL UAC2 DESCRIPTOR TESTS PASSED!\n";
    return EXIT_SUCCESS;
}
