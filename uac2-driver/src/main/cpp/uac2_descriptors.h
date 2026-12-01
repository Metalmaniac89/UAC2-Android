#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tonex::uac2 {

constexpr uint8_t kUsbDtDevice = 0x01;
constexpr uint8_t kUsbDtConfig = 0x02;
constexpr uint8_t kUsbDtInterface = 0x04;
constexpr uint8_t kUsbDtEndpoint = 0x05;
constexpr uint8_t kUsbDtInterfaceAssociation = 0x0B;
constexpr uint8_t kUsbDtCsInterface = 0x24;
constexpr uint8_t kUsbDtCsEndpoint = 0x25;

constexpr uint8_t kUsbClassAudio = 0x01;
constexpr uint8_t kUsbSubClassAudioControl = 0x01;
constexpr uint8_t kUsbSubClassAudioStreaming = 0x02;
constexpr uint8_t kUsbProtocolUac2 = 0x20;

// UAC2 Audio Control CS_INTERFACE subtypes
constexpr uint8_t kUac2AcHeader = 0x01;
constexpr uint8_t kUac2AcInputTerminal = 0x02;
constexpr uint8_t kUac2AcOutputTerminal = 0x03;
constexpr uint8_t kUac2AcFeatureUnit = 0x06;
constexpr uint8_t kUac2AcClockSource = 0x0A;
constexpr uint8_t kUac2AcClockSelector = 0x0B;
constexpr uint8_t kUac2AcClockMultiplier = 0x0C;

// UAC2 Audio Streaming CS_INTERFACE subtypes
constexpr uint8_t kUac2AsGeneral = 0x01;
constexpr uint8_t kUac2AsFormatType = 0x02;

// UAC2 Format Type & PCM format bit
constexpr uint8_t kUac2FormatTypeI = 0x01;
constexpr uint32_t kUac2FormatTypeIPcm = 0x00000001u;

// UAC2 Control selectors
constexpr uint8_t kUac2CsSamFreqControl = 0x01;
constexpr uint8_t kUac2CsClockValidControl = 0x02;

struct Uac2Iad {
    uint8_t firstInterface = 0;
    uint8_t interfaceCount = 0;
    uint8_t functionClass = 0;
    uint8_t functionSubClass = 0;
    uint8_t functionProtocol = 0;
    uint8_t iFunction = 0;
};

struct Uac2InterfaceSummary {
    uint8_t interfaceNumber = 0;
    uint8_t altSetting = 0;
    uint8_t numEndpoints = 0;
    uint8_t interfaceClass = 0;
    uint8_t interfaceSubClass = 0;
    uint8_t interfaceProtocol = 0;
    uint8_t iInterface = 0;
    int kernelDriverActive = -1; // -1 unknown/not queried, 0 inactive, 1 active
};

struct Uac2ClockSource {
    uint8_t clockId = 0;
    uint8_t attributes = 0;
    uint8_t controls = 0;
    uint8_t assocTerminal = 0;
    uint8_t iClockSource = 0;

    bool isFrequencyReadable() const { return (controls & 0x03u) != 0u; }
    bool isFrequencyProgrammable() const { return (controls & 0x03u) == 0x03u; }
    bool hasValidityControl() const { return ((controls >> 2) & 0x03u) != 0u; }
};

struct Uac2ClockSelector {
    uint8_t clockId = 0;
    std::vector<uint8_t> clockInputIds;
    uint8_t controls = 0;
    uint8_t iClockSelector = 0;
};

struct Uac2ClockMultiplier {
    uint8_t clockId = 0;
    uint8_t clockSourceId = 0;
    uint8_t controls = 0;
    uint8_t iClockMultiplier = 0;
};

struct Uac2InputTerminal {
    uint8_t terminalId = 0;
    uint16_t terminalType = 0;
    uint8_t assocTerminal = 0;
    uint8_t clockSourceId = 0;
    uint8_t nrChannels = 0;
    uint32_t channelConfig = 0;
    uint8_t iChannelNames = 0;
    uint16_t controls = 0;
    uint8_t iTerminal = 0;
};

struct Uac2OutputTerminal {
    uint8_t terminalId = 0;
    uint16_t terminalType = 0;
    uint8_t assocTerminal = 0;
    uint8_t sourceId = 0;
    uint8_t clockSourceId = 0;
    uint16_t controls = 0;
    uint8_t iTerminal = 0;
};

struct Uac2FeatureUnit {
    uint8_t unitId = 0;
    uint8_t sourceId = 0;
    std::vector<uint32_t> channelControls;
    uint8_t iFeature = 0;
};

struct Uac2Endpoint {
    uint8_t address = 0;
    uint8_t attributes = 0;
    uint16_t rawMaxPacketSize = 0;
    uint16_t maxPacketSize = 0;
    uint8_t transactionsPerMicroframe = 1;
    uint8_t interval = 0;

    bool hasCsGeneral = false;
    uint8_t csAttributes = 0;
    uint8_t csControls = 0;
    uint8_t csLockDelayUnits = 0;
    uint16_t csLockDelay = 0;

    bool isIn() const { return (address & 0x80u) != 0u; }
    bool isOut() const { return !isIn(); }
    uint8_t transferType() const { return attributes & 0x03u; }
    uint8_t syncType() const { return (attributes >> 2) & 0x03u; }
    uint8_t usageType() const { return (attributes >> 4) & 0x03u; }
    bool isIsochronous() const { return transferType() == 0x01u; }
    bool isDataEndpoint() const { return usageType() == 0x00u || usageType() == 0x02u; }
    bool isFeedbackEndpoint() const { return usageType() == 0x01u; }
};

struct Uac2AudioControl {
    uint8_t interfaceNumber = 0;
    uint8_t altSetting = 0;
    uint8_t protocol = 0;
    uint8_t iInterface = 0;
    bool hasHeader = false;
    uint16_t bcdAdc = 0;
    uint8_t category = 0;
    uint16_t headerTotalLength = 0;
    uint8_t controls = 0;

    std::vector<Uac2ClockSource> clockSources;
    std::vector<Uac2ClockSelector> clockSelectors;
    std::vector<Uac2ClockMultiplier> clockMultipliers;
    std::vector<Uac2InputTerminal> inputTerminals;
    std::vector<Uac2OutputTerminal> outputTerminals;
    std::vector<Uac2FeatureUnit> featureUnits;
    std::vector<Uac2Endpoint> endpoints;
};

struct Uac2AudioStreamingAlt {
    uint8_t interfaceNumber = 0;
    uint8_t altSetting = 0;
    uint8_t protocol = 0;
    uint8_t iInterface = 0;

    bool hasAsGeneral = false;
    uint8_t terminalLink = 0;
    uint8_t asControls = 0;
    uint8_t formatType = 0;
    uint32_t formats = 0;
    uint8_t nrChannels = 0;
    uint32_t channelConfig = 0;
    uint8_t iChannelNames = 0;

    bool hasFormatTypeI = false;
    uint8_t subslotSize = 0;
    uint8_t bitResolution = 0;

    std::vector<Uac2Endpoint> endpoints;
};

struct Uac2CapturePath {
    uint8_t audioControlInterface = 0;
    uint8_t audioStreamingInterface = 0;
    uint8_t activeAltSetting = 0;

    uint8_t endpointAddress = 0;
    uint16_t maxPacketSize = 0;
    uint8_t transactionsPerMicroframe = 1;
    uint8_t interval = 0;
    uint8_t syncType = 0; // 0=none, 1=async, 2=adaptive, 3=sync

    uint8_t channels = 0;
    uint8_t subslotSize = 0;
    uint8_t bitResolution = 0;
    uint32_t formats = 0;

    uint8_t outputTerminalId = 0;
    uint8_t inputTerminalId = 0;
    uint8_t featureUnitId = 0;
    uint8_t clockEntityId = 0;
    uint8_t resolvedClockSourceId = 0;
    bool clockSourceProgrammable = false;
    bool clockSourceHasValidityControl = false;

    std::vector<std::string> warnings;
};

struct Uac2PlaybackPath {
    uint8_t audioControlInterface = 0;
    uint8_t audioStreamingInterface = 0;
    uint8_t activeAltSetting = 0;

    uint8_t endpointAddress = 0;
    uint16_t maxPacketSize = 0;
    uint8_t transactionsPerMicroframe = 1;
    uint8_t interval = 0;
    uint8_t syncType = 0; // 0=none, 1=async, 2=adaptive, 3=sync

    bool hasFeedbackEndpoint = false;
    uint8_t feedbackEndpointAddress = 0;
    uint16_t feedbackMaxPacketSize = 0;
    uint8_t feedbackInterval = 0;

    uint8_t channels = 0;
    uint8_t subslotSize = 0;
    uint8_t bitResolution = 0;
    uint32_t formats = 0;

    uint8_t inputTerminalId = 0;
    uint8_t outputTerminalId = 0;
    uint8_t featureUnitId = 0;
    uint8_t clockEntityId = 0;
    uint8_t resolvedClockSourceId = 0;
    bool clockSourceProgrammable = false;
    bool clockSourceHasValidityControl = false;

    std::vector<std::string> warnings;
};

struct Uac2ParsedConfig {
    bool valid = false;
    uint8_t configValue = 0;
    uint16_t declaredTotalLength = 0;
    uint8_t declaredNumInterfaces = 0;
    size_t parsedBytes = 0;

    std::vector<Uac2Iad> iads;
    std::vector<Uac2InterfaceSummary> interfaces;
    std::vector<Uac2AudioControl> audioControls;
    std::vector<Uac2AudioStreamingAlt> audioStreamingAlts;
    std::vector<Uac2CapturePath> capturePaths;
    std::vector<Uac2PlaybackPath> playbackPaths;
    std::vector<std::string> warnings;
};

struct Uac2ClockRangeEntry {
    uint32_t minHz = 0;
    uint32_t maxHz = 0;
    uint32_t resHz = 0;
};

struct Uac2ClockQueryResult {
    bool attempted = false;
    bool temporaryDetachUsed = false;
    uint8_t audioControlInterface = 0;
    uint8_t clockSourceId = 0;
    std::string status; // e.g. "OK", "KERNEL_DRIVER_ACTIVE", "ERROR: ..."
    bool hasCurrentSampleRate = false;
    uint32_t currentSampleRateHz = 0;
    bool hasClockValid = false;
    bool clockValid = false;
    std::vector<Uac2ClockRangeEntry> supportedRanges;
};

struct Uac2ProbeResult {
    bool ok = false;
    std::string errorMessage;
    std::string libusbVersion;
    std::string descriptorSource; // "libusb_control_transfer" or "android_raw_descriptors"

    uint16_t vendorId = 0;
    uint16_t productId = 0;
    uint16_t bcdDevice = 0;
    uint16_t bcdUsb = 0;
    uint8_t deviceClass = 0;
    uint8_t deviceSubClass = 0;
    uint8_t deviceProtocol = 0;
    std::string usbSpeed;
    std::string manufacturer;
    std::string product;
    std::string serialNumber;

    std::vector<uint8_t> rawConfigBytes;
    Uac2ParsedConfig config;
    Uac2ClockQueryResult clockQuery;
};

Uac2ParsedConfig parseRawConfigurationDescriptor(const uint8_t* data, size_t len);

// Extracts the active (or first) configuration descriptor from a concatenated
// device + configuration descriptor blob (such as Android UsbDeviceConnection.getRawDescriptors()).
Uac2ParsedConfig parseRawDeviceAndConfigDescriptors(
    const uint8_t* data,
    size_t len,
    uint8_t preferredConfigValue = 0,
    std::vector<uint8_t>* outExtractedConfig = nullptr);

std::string formatSyncType(uint8_t syncType);
std::string formatUsageType(uint8_t usageType);
std::string formatTerminalType(uint16_t terminalType);
std::string toJson(const Uac2ProbeResult& result);

} // namespace tonex::uac2
