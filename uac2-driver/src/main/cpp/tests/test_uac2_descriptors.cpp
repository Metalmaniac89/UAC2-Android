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

std::vector<uint8_t> buildTonexPlugConfigDescriptor() {
    std::vector<uint8_t> d;

    // Configuration descriptor (9 bytes) - wTotalLength patched at end
    d.insert(d.end(), {9, kUsbDtConfig, 0, 0, 5, 1, 0, 0x80, 250});

    // IAD: CDC-ACM (interfaces 0..1)
    d.insert(d.end(), {8, kUsbDtInterfaceAssociation, 0, 2, 0x02, 0x02, 0x01, 0});
    d.insert(d.end(), {9, kUsbDtInterface, 0, 0, 1, 0x02, 0x02, 0x01, 0});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x81, 0x03, 16, 0, 16});
    d.insert(d.end(), {9, kUsbDtInterface, 1, 0, 2, 0x0A, 0x00, 0x00, 0});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x01, 0x02, 0x00, 0x02, 0});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x85, 0x02, 0x00, 0x02, 0});

    // IAD: UAC2 Audio (interfaces 2, 3, 4)
    d.insert(d.end(), {8, kUsbDtInterfaceAssociation, 2, 3, kUsbClassAudio, 0x00, kUsbProtocolUac2, 4});

    // Interface 2 alt 0: Audio Control (1 interrupt EP)
    d.insert(d.end(), {9, kUsbDtInterface, 2, 0, 1, kUsbClassAudio, kUsbSubClassAudioControl, kUsbProtocolUac2, 4});

    const size_t acHeaderOffset = d.size();
    d.insert(d.end(), {9, kUsbDtCsInterface, kUac2AcHeader, 0x00, 0x02, 0x08, 0, 0, 0x00});

    // Clock Source ID 7: internal programmable, frequency R/W + validity RO
    d.insert(d.end(), {8, kUsbDtCsInterface, kUac2AcClockSource, 7, 0x03, 0x07, 0, 0});

    // Capture Input Terminal 1 -> Feature Unit 2 -> Output Terminal 3
    d.push_back(17);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcInputTerminal);
    d.push_back(1);
    appendU16(d, 0x0201);
    d.push_back(0);
    d.push_back(7);
    d.push_back(2);
    appendU32(d, 0x00000003u);
    d.push_back(0);
    appendU16(d, 0x0000);
    d.push_back(0);

    d.push_back(18);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcFeatureUnit);
    d.push_back(2);
    d.push_back(1);
    appendU32(d, 0x0000000Fu);
    appendU32(d, 0x0000000Fu);
    appendU32(d, 0x0000000Fu);
    d.push_back(0);

    d.push_back(12);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcOutputTerminal);
    d.push_back(3);
    appendU16(d, 0x0101);
    d.push_back(0);
    d.push_back(2);
    d.push_back(7);
    appendU16(d, 0x0000);
    d.push_back(0);

    // Playback Input Terminal 4 -> Feature Unit 5 -> Output Terminal 6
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

    d.push_back(18);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AcFeatureUnit);
    d.push_back(5);
    d.push_back(4);
    appendU32(d, 0x0000000Fu);
    appendU32(d, 0x0000000Fu);
    appendU32(d, 0x0000000Fu);
    d.push_back(0);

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

    // AC Interrupt IN EP 0x82
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x82, 0x03, 8, 0, 7});

    // Interface 3 alt 0 / alt 1: AS IN
    d.insert(d.end(), {9, kUsbDtInterface, 3, 0, 0, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 5});
    d.insert(d.end(), {9, kUsbDtInterface, 3, 1, 1, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 5});
    d.push_back(16);
    d.push_back(kUsbDtCsInterface);
    d.push_back(kUac2AsGeneral);
    d.push_back(3);
    d.push_back(0);
    d.push_back(kUac2FormatTypeI);
    appendU32(d, kUac2FormatTypeIPcm);
    d.push_back(2);
    appendU32(d, 0x00000003u);
    d.push_back(0);
    d.insert(d.end(), {6, kUsbDtCsInterface, kUac2AsFormatType, kUac2FormatTypeI, 4, 24});
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x84, 0x05, 56, 0, 1});
    d.insert(d.end(), {8, kUsbDtCsEndpoint, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00});

    // Interface 4 alt 0 / alt 1: AS OUT + explicit feedback EP 0x83
    d.insert(d.end(), {9, kUsbDtInterface, 4, 0, 0, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 6});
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
    EXPECT_EQ(ac.endpoints.size(), 1u);
    EXPECT_EQ(ac.endpoints.front().address, 0x82);

    EXPECT_EQ(cfg.capturePaths.size(), 1u);
    const auto& cp = cfg.capturePaths.front();
    EXPECT_EQ(cp.audioControlInterface, 2);
    EXPECT_EQ(cp.audioStreamingInterface, 3);
    EXPECT_EQ(cp.activeAltSetting, 1);
    EXPECT_EQ(cp.endpointAddress, 0x84);
    EXPECT_EQ(cp.maxPacketSize, 56);
    EXPECT_EQ(cp.transactionsPerMicroframe, 1);
    EXPECT_EQ(cp.interval, 1);
    EXPECT_EQ(cp.syncType, 1);
    EXPECT_EQ(cp.channels, 2);
    EXPECT_EQ(cp.subslotSize, 4);
    EXPECT_EQ(cp.bitResolution, 24);
    EXPECT_EQ(cp.outputTerminalId, 3);
    EXPECT_EQ(cp.inputTerminalId, 1);
    EXPECT_EQ(cp.featureUnitId, 2);
    EXPECT_EQ(cp.resolvedClockSourceId, 7);
    EXPECT_TRUE(cp.clockSourceProgrammable);
    EXPECT_TRUE(cp.clockSourceHasValidityControl);
    EXPECT_TRUE(cp.warnings.empty());

    EXPECT_EQ(cfg.playbackPaths.size(), 1u);
    const auto& pp = cfg.playbackPaths.front();
    EXPECT_EQ(pp.audioControlInterface, 2);
    EXPECT_EQ(pp.audioStreamingInterface, 4);
    EXPECT_EQ(pp.activeAltSetting, 1);
    EXPECT_EQ(pp.endpointAddress, 0x03);
    EXPECT_EQ(pp.maxPacketSize, 56);
    EXPECT_EQ(pp.transactionsPerMicroframe, 1);
    EXPECT_EQ(pp.interval, 1);
    EXPECT_EQ(pp.syncType, 1);
    EXPECT_TRUE(pp.hasFeedbackEndpoint);
    EXPECT_EQ(pp.feedbackEndpointAddress, 0x83);
    EXPECT_EQ(pp.feedbackMaxPacketSize, 4);
    EXPECT_EQ(pp.feedbackInterval, 4);
    EXPECT_EQ(pp.channels, 2);
    EXPECT_EQ(pp.subslotSize, 4);
    EXPECT_EQ(pp.bitResolution, 24);
    EXPECT_EQ(pp.inputTerminalId, 4);
    EXPECT_EQ(pp.featureUnitId, 5);
    EXPECT_EQ(pp.outputTerminalId, 6);
    EXPECT_EQ(pp.resolvedClockSourceId, 7);
    EXPECT_TRUE(pp.clockSourceProgrammable);
    EXPECT_TRUE(pp.clockSourceHasValidityControl);
    EXPECT_TRUE(pp.warnings.empty());
}

void testMislabeledPlaybackFeedbackEndpointIgnored() {
    auto raw = buildTonexPlugConfigDescriptor();
    // Corrupt EP 0x83 bmAttributes from 0x11 (Feedback) to 0x01 (Data).
    // Terminal-link cross-check (terminalLink=4 is an InputTerminal) must still exclude it!
    for (size_t i = 0; i + 3 < raw.size(); ++i) {
        if (raw[i] == 7 && raw[i + 1] == kUsbDtEndpoint && raw[i + 2] == 0x83 && raw[i + 3] == 0x11) {
            raw[i + 3] = 0x01;
            break;
        }
    }
    const auto cfg = parseRawConfigurationDescriptor(raw.data(), raw.size());
    EXPECT_EQ(cfg.capturePaths.size(), 1u);
    EXPECT_EQ(cfg.capturePaths.front().audioStreamingInterface, 3);
    EXPECT_EQ(cfg.capturePaths.front().endpointAddress, 0x84);
}

void testClockSelectorS24_3LEAndReservedTransactions() {
    std::vector<uint8_t> d;
    d.insert(d.end(), {9, kUsbDtConfig, 0, 0, 2, 1, 0, 0x80, 100});
    d.insert(d.end(), {9, kUsbDtInterface, 0, 0, 0, kUsbClassAudio, kUsbSubClassAudioControl, kUsbProtocolUac2, 0});
    d.insert(d.end(), {9, kUsbDtCsInterface, kUac2AcHeader, 0x00, 0x02, 0x01, 61, 0, 0});
    d.insert(d.end(), {8, kUsbDtCsInterface, kUac2AcClockSource, 10, 0x03, 0x03, 0, 0});
    d.insert(d.end(), {8, kUsbDtCsInterface, kUac2AcClockSelector, 11, 1, 10, 0x03, 0});
    d.insert(d.end(), {17, kUsbDtCsInterface, kUac2AcInputTerminal, 1, 0x01, 0x02, 0, 11, 2, 3, 0, 0, 0, 0, 0, 0, 0});
    d.insert(d.end(), {12, kUsbDtCsInterface, kUac2AcOutputTerminal, 2, 0x01, 0x01, 0, 1, 11, 0, 0, 0});
    // Alt 0 with endpoint (non-zero-bandwidth single-alt device)
    d.insert(d.end(), {9, kUsbDtInterface, 1, 0, 1, kUsbClassAudio, kUsbSubClassAudioStreaming, kUsbProtocolUac2, 0});
    d.insert(d.end(), {16, kUsbDtCsInterface, kUac2AsGeneral, 2, 0, 1, 1, 0, 0, 0, 2, 3, 0, 0, 0, 0});
    d.insert(d.end(), {6, kUsbDtCsInterface, kUac2AsFormatType, 1, 3, 24});
    // Reserved additional-transactions field = 3 (0x1830): must clamp to 1 and emit warning
    d.insert(d.end(), {7, kUsbDtEndpoint, 0x81, 0x05, 0x30, 0x18, 1});
    patchU16(d, 2, static_cast<uint16_t>(d.size()));

    const auto cfg = parseRawConfigurationDescriptor(d.data(), d.size());
    EXPECT_TRUE(cfg.valid);
    EXPECT_TRUE(!cfg.warnings.empty());
    EXPECT_EQ(cfg.capturePaths.size(), 1u);
    const auto& cp = cfg.capturePaths.front();
    EXPECT_EQ(cp.clockEntityId, 11);
    EXPECT_EQ(cp.resolvedClockSourceId, 10);
    EXPECT_TRUE(!cp.clockSourceHasValidityControl);
    EXPECT_EQ(cp.subslotSize, 3);
    EXPECT_EQ(cp.bitResolution, 24);
    EXPECT_EQ(cp.maxPacketSize, 48);
    EXPECT_EQ(cp.transactionsPerMicroframe, 1);
}

void testConcatenatedAndroidRawDescriptors() {
    std::vector<uint8_t> blob;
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
    EXPECT_TRUE(!parseRawConfigurationDescriptor(nullptr, 0).valid);

    // Zero-length inner descriptor
    std::vector<uint8_t> zeroLen = {9, kUsbDtConfig, 14, 0, 1, 1, 0, 0x80, 50, 0, kUsbDtInterface, 0, 0, 0};
    const auto r1 = parseRawConfigurationDescriptor(zeroLen.data(), zeroLen.size());
    EXPECT_TRUE(r1.valid);
    EXPECT_TRUE(!r1.warnings.empty());

    // Truncated descriptor exceeding buffer
    std::vector<uint8_t> truncated = {9, kUsbDtConfig, 100, 0, 1, 1, 0, 0x80, 50, 9, kUsbDtInterface, 0};
    const auto r2 = parseRawConfigurationDescriptor(truncated.data(), truncated.size());
    EXPECT_TRUE(r2.valid);
    EXPECT_TRUE(r2.warnings.size() >= 2u);

    // Direct malformed config descriptor with bLength < 9
    std::vector<uint8_t> shortCfgHdr = {5, kUsbDtConfig, 5, 0, 1, 1, 0, 0x80, 50};
    std::vector<uint8_t> extracted;
    const auto r3 = parseRawDeviceAndConfigDescriptors(shortCfgHdr.data(), shortCfgHdr.size(), 0, &extracted);
    EXPECT_TRUE(!r3.valid);
    EXPECT_TRUE(extracted.empty());
}

void testJsonAsciiSafetyAndRicherFields() {
    Uac2ProbeResult probe;
    probe.ok = true;
    probe.libusbVersion = "1.0.30.0";
    probe.descriptorSource = "libusb_control_transfer";
    probe.vendorId = 0x1963;
    probe.productId = 0x00D5;
    probe.manufacturer = "IK Multimedia";
    // Include quotes, non-ASCII high bytes (>= 0x80), and control bytes
    probe.product = std::string("ToneX \"Plug\" \xC3\xA9\xFF\x01");
    probe.rawConfigBytes = buildTonexPlugConfigDescriptor();
    probe.config = parseRawConfigurationDescriptor(probe.rawConfigBytes.data(), probe.rawConfigBytes.size());

    const std::string json = toJson(probe);
    EXPECT_TRUE(json.find("\"vidPid\":\"1963:00d5\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"usageType\":\"Feedback\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"csGeneral\":") != std::string::npos);
    EXPECT_TRUE(json.find("\"address\":\"0x82\"") != std::string::npos);
    EXPECT_TRUE(json.find("\"playbackPaths\":[") != std::string::npos);
    EXPECT_TRUE(json.find("\"feedbackEndpointAddress\":\"0x83\"") != std::string::npos);
    EXPECT_TRUE(json.find("\\u00ff\\u0001") != std::string::npos);

    // Verify output is 100% pure 7-bit ASCII (safe for JNI NewStringUTF Modified UTF-8)
    for (unsigned char ch : json) {
        EXPECT_TRUE(ch >= 0x20u && ch < 0x7Fu);
    }
}

std::vector<uint8_t> hexToBytes(const char* hex) {
    std::vector<uint8_t> out;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
        if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
        return -1;
    };
    for (size_t i = 0; hex[i] && hex[i + 1]; i += 2) {
        const int hi = nibble(hex[i]);
        const int lo = nibble(hex[i + 1]);
        if (hi >= 0 && lo >= 0) {
            out.push_back(static_cast<uint8_t>((hi << 4) | lo));
        }
    }
    return out;
}

void testRealTonexPlugHardwareDescriptor327Bytes() {
    // Exact 327-byte active Configuration Descriptor captured byte-for-byte identically from
    // IK Multimedia TONEX Plug (1963:00d5, bcdDevice=0x0104) on both:
    //   - Samsung Galaxy S23 Ultra (SM-S918B, Qualcomm Snapdragon 8 Gen 2)
    //   - Samsung Galaxy Tab S10+ (MediaTek Dimensity 9300+)
    static const char* kRealRawConfigHex =
        "09024701050100c032080b000202020006090400000102020000052400100105"
        "240101010424020605240600010705860310000709040100020a000000070587"
        "0240000007050702000200080b02030100200009040200010101200209240100"
        "02086f000008240a070307000b11240201010200070200000000000000001224"
        "0602010f0000000f0000000f000000000c240303010100020700000a11240204"
        "0101000702000000000000000912240605040f0000000f0000000f000000000c"
        "2403060103000507000000070582030800070904030000010220040904030101"
        "010220041024010300010100000002000000000c062402010418070584053800"
        "0108250100000200000904040000010220050904040102010220051024010400"
        "010100000002000000000e062402010418070503053800010825010000020000"
        "07058311040004";

    const auto bytes = hexToBytes(kRealRawConfigHex);
    EXPECT_EQ(bytes.size(), 327u);

    const auto cfg = parseRawConfigurationDescriptor(bytes.data(), bytes.size());
    EXPECT_TRUE(cfg.valid);
    EXPECT_TRUE(cfg.warnings.empty());
    EXPECT_EQ(cfg.declaredTotalLength, 327);
    EXPECT_EQ(cfg.parsedBytes, 327u);
    EXPECT_EQ(cfg.declaredNumInterfaces, 5);
    EXPECT_EQ(cfg.interfaces.size(), 7u);
    EXPECT_EQ(cfg.capturePaths.size(), 1u);

    const auto& cp = cfg.capturePaths.front();
    EXPECT_EQ(cp.audioControlInterface, 2);
    EXPECT_EQ(cp.audioStreamingInterface, 3);
    EXPECT_EQ(cp.activeAltSetting, 1);
    EXPECT_EQ(cp.endpointAddress, 0x84);
    EXPECT_EQ(cp.maxPacketSize, 56);
    EXPECT_EQ(cp.transactionsPerMicroframe, 1);
    EXPECT_EQ(cp.interval, 1);
    EXPECT_EQ(cp.syncType, 1);
    EXPECT_EQ(cp.channels, 2);
    EXPECT_EQ(cp.subslotSize, 4);
    EXPECT_EQ(cp.bitResolution, 24);
    EXPECT_EQ(cp.outputTerminalId, 3);
    EXPECT_EQ(cp.inputTerminalId, 1);
    EXPECT_EQ(cp.featureUnitId, 2);
    EXPECT_EQ(cp.resolvedClockSourceId, 7);
    EXPECT_TRUE(cp.clockSourceProgrammable);
    EXPECT_TRUE(cp.clockSourceHasValidityControl);
    EXPECT_TRUE(cp.warnings.empty());

    // Milestone 2: verify exact playback path resolved from the 327-byte S23 Ultra / Tab S10+ fixture
    EXPECT_EQ(cfg.playbackPaths.size(), 1u);
    const auto& pp = cfg.playbackPaths.front();
    EXPECT_EQ(pp.audioControlInterface, 2);
    EXPECT_EQ(pp.audioStreamingInterface, 4);
    EXPECT_EQ(pp.activeAltSetting, 1);
    EXPECT_EQ(pp.endpointAddress, 0x03);
    EXPECT_EQ(pp.maxPacketSize, 56);
    EXPECT_EQ(pp.transactionsPerMicroframe, 1);
    EXPECT_EQ(pp.interval, 1);
    EXPECT_EQ(pp.syncType, 1);
    EXPECT_TRUE(pp.hasFeedbackEndpoint);
    EXPECT_EQ(pp.feedbackEndpointAddress, 0x83);
    EXPECT_EQ(pp.feedbackMaxPacketSize, 4);
    EXPECT_EQ(pp.feedbackInterval, 4);
    EXPECT_EQ(pp.channels, 2);
    EXPECT_EQ(pp.subslotSize, 4);
    EXPECT_EQ(pp.bitResolution, 24);
    EXPECT_EQ(pp.inputTerminalId, 4);
    EXPECT_EQ(pp.featureUnitId, 5);
    EXPECT_EQ(pp.outputTerminalId, 6);
    EXPECT_EQ(pp.resolvedClockSourceId, 7);
    EXPECT_TRUE(pp.clockSourceProgrammable);
    EXPECT_TRUE(pp.clockSourceHasValidityControl);
    EXPECT_TRUE(pp.warnings.empty());

    // Regression: verify exact AC topology (Clock Source 7, Feature Unit 2, & Feature Unit 5 controls)
    // used by Milestone 1/2 startup on S23 Ultra & Tab S10+.
    EXPECT_EQ(cfg.audioControls.size(), 1u);
    const auto& ac = cfg.audioControls.front();
    EXPECT_EQ(ac.interfaceNumber, 2);
    EXPECT_EQ(ac.clockSources.size(), 1u);
    EXPECT_EQ(ac.clockSources.front().clockId, 7);
    EXPECT_EQ(ac.clockSources.front().attributes, 0x03);
    EXPECT_EQ(ac.clockSources.front().controls, 0x07);
    EXPECT_TRUE(ac.clockSources.front().isFrequencyProgrammable());
    EXPECT_TRUE(ac.clockSources.front().hasValidityControl());

    bool foundFu2 = false;
    bool foundFu5 = false;
    for (const auto& fu : ac.featureUnits) {
        if (fu.unitId == 2) {
            foundFu2 = true;
            EXPECT_EQ(fu.sourceId, 1);
            EXPECT_EQ(fu.channelControls.size(), 3u);
            EXPECT_EQ(fu.channelControls[0], 0x0000000Fu); // Master Mute + Volume R/W
            EXPECT_EQ(fu.channelControls[1], 0x0000000Fu); // Ch1 Mute + Volume R/W
            EXPECT_EQ(fu.channelControls[2], 0x0000000Fu); // Ch2 Mute + Volume R/W
        } else if (fu.unitId == 5) {
            foundFu5 = true;
            EXPECT_EQ(fu.sourceId, 4);
            EXPECT_EQ(fu.channelControls.size(), 3u);
            EXPECT_EQ(fu.channelControls[0], 0x0000000Fu); // Master Mute + Volume R/W
            EXPECT_EQ(fu.channelControls[1], 0x0000000Fu); // Ch1 Mute + Volume R/W
            EXPECT_EQ(fu.channelControls[2], 0x0000000Fu); // Ch2 Mute + Volume R/W
        }
    }
    EXPECT_TRUE(foundFu2);
    EXPECT_TRUE(foundFu5);

    // Regression: verify concatenated Android UsbDeviceConnection.getRawDescriptors() fallback
    // (18-byte device descriptor with bcdDevice=0x0104 + exact 327-byte Tab S10+/S23U config)
    // yields the identical parsed configuration, capture path, and playback path.
    std::vector<uint8_t> androidBlob = {
        18, kUsbDtDevice, 0x00, 0x02, 0xEF, 0x02, 0x01, 64,
        0x63, 0x19, 0xD5, 0x00, 0x04, 0x01, 1, 2, 3, 1
    };
    androidBlob.insert(androidBlob.end(), bytes.begin(), bytes.end());
    std::vector<uint8_t> extracted;
    const auto fallbackCfg = parseRawDeviceAndConfigDescriptors(
        androidBlob.data(),
        androidBlob.size(),
        1,
        &extracted);
    EXPECT_TRUE(fallbackCfg.valid);
    EXPECT_TRUE(fallbackCfg.warnings.empty());
    EXPECT_EQ(extracted.size(), 327u);
    EXPECT_TRUE(extracted == bytes);
    EXPECT_EQ(fallbackCfg.capturePaths.size(), 1u);
    EXPECT_EQ(fallbackCfg.capturePaths.front().endpointAddress, 0x84);
    EXPECT_EQ(fallbackCfg.capturePaths.front().featureUnitId, 2);
    EXPECT_EQ(fallbackCfg.capturePaths.front().resolvedClockSourceId, 7);
    EXPECT_EQ(fallbackCfg.playbackPaths.size(), 1u);
    EXPECT_EQ(fallbackCfg.playbackPaths.front().endpointAddress, 0x03);
    EXPECT_TRUE(fallbackCfg.playbackPaths.front().hasFeedbackEndpoint);
    EXPECT_EQ(fallbackCfg.playbackPaths.front().feedbackEndpointAddress, 0x83);
    EXPECT_EQ(fallbackCfg.playbackPaths.front().featureUnitId, 5);
    EXPECT_EQ(fallbackCfg.playbackPaths.front().resolvedClockSourceId, 7);
}

} // namespace

int main() {
    testTonexPlugTopology();
    testRealTonexPlugHardwareDescriptor327Bytes();
    testMislabeledPlaybackFeedbackEndpointIgnored();
    testClockSelectorS24_3LEAndReservedTransactions();
    testConcatenatedAndroidRawDescriptors();
    testMalformedDescriptorsDoNotCrash();
    testJsonAsciiSafetyAndRicherFields();

    if (gFailures > 0) {
        std::cerr << "FAILED: " << gFailures << " assertion(s) failed.\n";
        return EXIT_FAILURE;
    }
    std::cout << "ALL UAC2 DESCRIPTOR TESTS PASSED!\n";
    return EXIT_SUCCESS;
}
