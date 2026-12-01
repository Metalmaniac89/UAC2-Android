#include "uac2_descriptors.h"

#include <algorithm>
#include <cstdio>
#include <set>
#include <sstream>

namespace tonex::uac2 {

namespace {

uint16_t readU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

std::string hexU8(uint8_t v) {
    char buf[8];
    std::snprintf(buf, sizeof(buf), "0x%02x", static_cast<unsigned>(v));
    return buf;
}

std::string hexU16(uint16_t v) {
    char buf[10];
    std::snprintf(buf, sizeof(buf), "0x%04x", static_cast<unsigned>(v));
    return buf;
}

std::string hexU32(uint32_t v) {
    char buf[14];
    std::snprintf(buf, sizeof(buf), "0x%08x", static_cast<unsigned>(v));
    return buf;
}

// Produces pure 7-bit ASCII JSON string content (all control bytes and bytes >= 0x80
// are escaped as \u00XX), ensuring both valid JSON and Modified UTF-8 safety for JNI NewStringUTF.
std::string escapeJson(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20u || c >= 0x7Fu) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string bytesToHex(const std::vector<uint8_t>& bytes) {
    static const char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(bytes.size() * 2);
    for (uint8_t b : bytes) {
        out.push_back(kHex[(b >> 4) & 0x0Fu]);
        out.push_back(kHex[b & 0x0Fu]);
    }
    return out;
}

const Uac2AudioControl* findAudioControlForStreaming(
    const Uac2ParsedConfig& cfg,
    uint8_t streamingIface) {
    // Prefer a UAC2 IAD that groups streamingIface with a UAC2 Audio Control interface.
    for (const auto& iad : cfg.iads) {
        if (iad.functionClass == kUsbClassAudio &&
            iad.functionProtocol == kUsbProtocolUac2 &&
            streamingIface >= iad.firstInterface &&
            streamingIface < static_cast<uint16_t>(iad.firstInterface) + iad.interfaceCount) {
            for (const auto& ac : cfg.audioControls) {
                if (ac.protocol == kUsbProtocolUac2 &&
                    ac.hasHeader &&
                    ac.interfaceNumber >= iad.firstInterface &&
                    ac.interfaceNumber < static_cast<uint16_t>(iad.firstInterface) + iad.interfaceCount) {
                    return &ac;
                }
            }
        }
    }
    // Fallback: any UAC2 Audio Control interface with a valid AC Header.
    for (const auto& ac : cfg.audioControls) {
        if (ac.protocol == kUsbProtocolUac2 && ac.hasHeader) {
            return &ac;
        }
    }
    for (const auto& ac : cfg.audioControls) {
        if (ac.protocol == kUsbProtocolUac2) {
            return &ac;
        }
    }
    return nullptr;
}

const Uac2ClockSource* findClockSourceById(const Uac2AudioControl& ac, uint8_t id) {
    for (const auto& cs : ac.clockSources) {
        if (cs.clockId == id) {
            return &cs;
        }
    }
    return nullptr;
}

const Uac2ClockSource* resolveClockSource(
    const Uac2AudioControl& ac,
    uint8_t clockEntityId,
    std::vector<std::string>& warnings) {
    std::set<uint8_t> visited;
    uint8_t current = clockEntityId;
    while (current != 0 && visited.insert(current).second) {
        if (const auto* cs = findClockSourceById(ac, current)) {
            return cs;
        }
        bool advanced = false;
        for (const auto& sel : ac.clockSelectors) {
            if (sel.clockId == current) {
                if (sel.clockInputIds.empty()) {
                    warnings.push_back("Clock selector " + std::to_string(current) + " has no input pins");
                    return nullptr;
                }
                if (sel.clockInputIds.size() > 1) {
                    warnings.push_back(
                        "Clock selector " + std::to_string(current) +
                        " has multiple inputs; defaulting to pin 0 (clock ID " +
                        std::to_string(sel.clockInputIds.front()) + ")");
                }
                current = sel.clockInputIds.front();
                advanced = true;
                break;
            }
        }
        if (advanced) {
            continue;
        }
        for (const auto& mul : ac.clockMultipliers) {
            if (mul.clockId == current) {
                current = mul.clockSourceId;
                advanced = true;
                break;
            }
        }
        if (!advanced) {
            break;
        }
    }
    return nullptr;
}

bool isInputTerminalId(const Uac2AudioControl& ac, uint8_t id) {
    if (id == 0) return false;
    for (const auto& it : ac.inputTerminals) {
        if (it.terminalId == id) {
            return true;
        }
    }
    return false;
}

void resolveCapturePaths(Uac2ParsedConfig& cfg) {
    for (const auto& asAlt : cfg.audioStreamingAlts) {
        if (asAlt.protocol != kUsbProtocolUac2) {
            continue;
        }
        if (asAlt.endpoints.empty()) {
            continue;
        }

        const Uac2Endpoint* isoInDataEp = nullptr;
        for (const auto& ep : asAlt.endpoints) {
            if (ep.isIn() && ep.isIsochronous() && ep.isDataEndpoint()) {
                isoInDataEp = &ep;
                break;
            }
        }
        if (!isoInDataEp) {
            continue;
        }

        const Uac2AudioControl* ac = findAudioControlForStreaming(cfg, asAlt.interfaceNumber);
        // Cross-check terminal direction: a capture stream links to an AC Output Terminal.
        // If bTerminalLink matches an AC Input Terminal, this interface is a playback stream
        // whose IN endpoint is feedback (even if a buggy device marked its usage as Data).
        if (ac && asAlt.hasAsGeneral && isInputTerminalId(*ac, asAlt.terminalLink)) {
            continue;
        }

        Uac2CapturePath path;
        path.audioStreamingInterface = asAlt.interfaceNumber;
        path.activeAltSetting = asAlt.altSetting;
        path.endpointAddress = isoInDataEp->address;
        path.maxPacketSize = isoInDataEp->maxPacketSize;
        path.transactionsPerMicroframe = isoInDataEp->transactionsPerMicroframe;
        path.interval = isoInDataEp->interval;
        path.syncType = isoInDataEp->syncType();
        path.channels = asAlt.nrChannels;
        path.subslotSize = asAlt.subslotSize;
        path.bitResolution = asAlt.bitResolution;
        path.formats = asAlt.formats;

        if (!asAlt.hasAsGeneral) {
            path.warnings.push_back("Missing AS_GENERAL descriptor on capture alt-setting");
        }
        if (!asAlt.hasFormatTypeI) {
            path.warnings.push_back("Missing FORMAT_TYPE_I descriptor on capture alt-setting");
        } else if ((asAlt.formats & kUac2FormatTypeIPcm) == 0u) {
            path.warnings.push_back("Capture alt-setting is not PCM (" + hexU32(asAlt.formats) + ")");
        }

        if (!ac) {
            path.warnings.push_back("No UAC2 Audio Control interface found for capture path");
            cfg.capturePaths.push_back(std::move(path));
            continue;
        }

        path.audioControlInterface = ac->interfaceNumber;
        path.outputTerminalId = asAlt.terminalLink;

        // Trace Output Terminal -> (optional Feature Unit) -> Input Terminal
        const Uac2OutputTerminal* ot = nullptr;
        for (const auto& candidate : ac->outputTerminals) {
            if (candidate.terminalId == asAlt.terminalLink) {
                ot = &candidate;
                break;
            }
        }

        uint8_t clockEntityId = 0;
        if (ot) {
            clockEntityId = ot->clockSourceId;
            uint8_t upstreamId = ot->sourceId;
            std::set<uint8_t> visited;
            while (upstreamId != 0 && visited.insert(upstreamId).second) {
                bool found = false;
                for (const auto& fu : ac->featureUnits) {
                    if (fu.unitId == upstreamId) {
                        if (path.featureUnitId == 0) {
                            path.featureUnitId = fu.unitId;
                        }
                        upstreamId = fu.sourceId;
                        found = true;
                        break;
                    }
                }
                if (found) {
                    continue;
                }
                for (const auto& it : ac->inputTerminals) {
                    if (it.terminalId == upstreamId) {
                        path.inputTerminalId = it.terminalId;
                        if (clockEntityId == 0) {
                            clockEntityId = it.clockSourceId;
                        }
                        if (path.channels == 0) {
                            path.channels = it.nrChannels;
                        }
                        found = true;
                        break;
                    }
                }
                break;
            }
        } else if (asAlt.terminalLink != 0) {
            path.warnings.push_back(
                "AS_GENERAL bTerminalLink=" + std::to_string(asAlt.terminalLink) +
                " not found in AC Output Terminals");
        }

        if (clockEntityId == 0 && !ac->clockSources.empty()) {
            clockEntityId = ac->clockSources.front().clockId;
            path.warnings.push_back(
                "No bCSourceID on capture terminals; falling back to first clock source " +
                std::to_string(clockEntityId));
        }

        path.clockEntityId = clockEntityId;
        if (const auto* cs = resolveClockSource(*ac, clockEntityId, path.warnings)) {
            path.resolvedClockSourceId = cs->clockId;
            path.clockSourceProgrammable = cs->isFrequencyProgrammable();
            path.clockSourceHasValidityControl = cs->hasValidityControl();
        } else if (clockEntityId != 0) {
            path.warnings.push_back(
                "Could not resolve clock entity " + std::to_string(clockEntityId) + " to a Clock Source");
        }

        cfg.capturePaths.push_back(std::move(path));
    }
}

bool isOutputTerminalId(const Uac2AudioControl& ac, uint8_t id) {
    if (id == 0) return false;
    for (const auto& ot : ac.outputTerminals) {
        if (ot.terminalId == id) {
            return true;
        }
    }
    return false;
}

void resolvePlaybackPaths(Uac2ParsedConfig& cfg) {
    for (const auto& asAlt : cfg.audioStreamingAlts) {
        if (asAlt.protocol != kUsbProtocolUac2) {
            continue;
        }
        if (asAlt.endpoints.empty()) {
            continue;
        }

        const Uac2Endpoint* isoOutDataEp = nullptr;
        const Uac2Endpoint* isoInFeedbackEp = nullptr;
        for (const auto& ep : asAlt.endpoints) {
            if (!isoOutDataEp && ep.isOut() && ep.isIsochronous() && ep.isDataEndpoint()) {
                isoOutDataEp = &ep;
            } else if (!isoInFeedbackEp && ep.isIn() && ep.isIsochronous() && ep.isFeedbackEndpoint()) {
                isoInFeedbackEp = &ep;
            }
        }
        if (!isoOutDataEp) {
            continue;
        }

        const Uac2AudioControl* ac = findAudioControlForStreaming(cfg, asAlt.interfaceNumber);
        // Cross-check terminal direction: a playback stream links to an AC Input Terminal
        // (e.g., USB Streaming 0x0101). Skip if bTerminalLink points to an Output Terminal.
        if (ac && asAlt.hasAsGeneral &&
            !isInputTerminalId(*ac, asAlt.terminalLink) &&
            isOutputTerminalId(*ac, asAlt.terminalLink)) {
            continue;
        }

        Uac2PlaybackPath path;
        path.audioStreamingInterface = asAlt.interfaceNumber;
        path.activeAltSetting = asAlt.altSetting;
        path.endpointAddress = isoOutDataEp->address;
        path.maxPacketSize = isoOutDataEp->maxPacketSize;
        path.transactionsPerMicroframe = isoOutDataEp->transactionsPerMicroframe;
        path.interval = isoOutDataEp->interval;
        path.syncType = isoOutDataEp->syncType();

        if (isoInFeedbackEp) {
            path.hasFeedbackEndpoint = true;
            path.feedbackEndpointAddress = isoInFeedbackEp->address;
            path.feedbackMaxPacketSize = isoInFeedbackEp->maxPacketSize;
            path.feedbackInterval = isoInFeedbackEp->interval;
        }

        path.channels = asAlt.nrChannels;
        path.subslotSize = asAlt.subslotSize;
        path.bitResolution = asAlt.bitResolution;
        path.formats = asAlt.formats;

        if (!asAlt.hasAsGeneral) {
            path.warnings.push_back("Missing AS_GENERAL descriptor on playback alt-setting");
        }
        if (!asAlt.hasFormatTypeI) {
            path.warnings.push_back("Missing FORMAT_TYPE_I descriptor on playback alt-setting");
        } else if ((asAlt.formats & kUac2FormatTypeIPcm) == 0u) {
            path.warnings.push_back("Playback alt-setting is not PCM (" + hexU32(asAlt.formats) + ")");
        }

        if (!ac) {
            path.warnings.push_back("No UAC2 Audio Control interface found for playback path");
            cfg.playbackPaths.push_back(std::move(path));
            continue;
        }

        path.audioControlInterface = ac->interfaceNumber;
        path.inputTerminalId = asAlt.terminalLink;

        const Uac2InputTerminal* it = nullptr;
        for (const auto& candidate : ac->inputTerminals) {
            if (candidate.terminalId == asAlt.terminalLink) {
                it = &candidate;
                break;
            }
        }

        uint8_t clockEntityId = 0;
        if (it) {
            clockEntityId = it->clockSourceId;
            if (path.channels == 0) {
                path.channels = it->nrChannels;
            }

            // Trace Input Terminal -> (optional Feature Unit) -> Output Terminal by walking
            // each Output Terminal's upstream sourceId chain until it reaches it->terminalId.
            for (const auto& ot : ac->outputTerminals) {
                uint8_t upstreamId = ot.sourceId;
                uint8_t foundFuId = 0;
                bool reachesIt = false;
                std::set<uint8_t> visited;
                while (upstreamId != 0 && visited.insert(upstreamId).second) {
                    if (upstreamId == it->terminalId) {
                        reachesIt = true;
                        break;
                    }
                    bool stepped = false;
                    for (const auto& fu : ac->featureUnits) {
                        if (fu.unitId == upstreamId) {
                            if (foundFuId == 0) {
                                foundFuId = fu.unitId;
                            }
                            upstreamId = fu.sourceId;
                            stepped = true;
                            break;
                        }
                    }
                    if (!stepped) {
                        break;
                    }
                }
                if (reachesIt) {
                    path.outputTerminalId = ot.terminalId;
                    path.featureUnitId = foundFuId;
                    if (clockEntityId == 0) {
                        clockEntityId = ot.clockSourceId;
                    }
                    break;
                }
            }
        } else if (asAlt.terminalLink != 0) {
            path.warnings.push_back(
                "AS_GENERAL bTerminalLink=" + std::to_string(asAlt.terminalLink) +
                " not found in AC Input Terminals");
        }

        if (clockEntityId == 0 && !ac->clockSources.empty()) {
            clockEntityId = ac->clockSources.front().clockId;
            path.warnings.push_back(
                "No bCSourceID on playback terminals; falling back to first clock source " +
                std::to_string(clockEntityId));
        }

        path.clockEntityId = clockEntityId;
        if (const auto* cs = resolveClockSource(*ac, clockEntityId, path.warnings)) {
            path.resolvedClockSourceId = cs->clockId;
            path.clockSourceProgrammable = cs->isFrequencyProgrammable();
            path.clockSourceHasValidityControl = cs->hasValidityControl();
        } else if (clockEntityId != 0) {
            path.warnings.push_back(
                "Could not resolve clock entity " + std::to_string(clockEntityId) + " to a Clock Source");
        }

        cfg.playbackPaths.push_back(std::move(path));
    }
}

void writeEndpointJson(std::ostringstream& os, const Uac2Endpoint& ep) {
    os << "{\"address\":\"" << hexU8(ep.address) << "\""
       << ",\"direction\":\"" << (ep.isIn() ? "IN" : "OUT") << "\""
       << ",\"attributes\":\"" << hexU8(ep.attributes) << "\""
       << ",\"syncType\":\"" << formatSyncType(ep.syncType()) << "\""
       << ",\"usageType\":\"" << formatUsageType(ep.usageType()) << "\""
       << ",\"maxPacketSize\":" << ep.maxPacketSize
       << ",\"transactionsPerMicroframe\":" << static_cast<int>(ep.transactionsPerMicroframe)
       << ",\"interval\":" << static_cast<int>(ep.interval);
    if (ep.hasCsGeneral) {
        os << ",\"csGeneral\":{"
           << "\"attributes\":\"" << hexU8(ep.csAttributes) << "\""
           << ",\"controls\":\"" << hexU8(ep.csControls) << "\""
           << ",\"lockDelayUnits\":" << static_cast<int>(ep.csLockDelayUnits)
           << ",\"lockDelay\":" << ep.csLockDelay
           << "}";
    }
    os << "}";
}

} // namespace

std::string formatSyncType(uint8_t syncType) {
    switch (syncType & 0x03u) {
        case 0: return "None";
        case 1: return "Asynchronous";
        case 2: return "Adaptive";
        case 3: return "Synchronous";
        default: return "Unknown";
    }
}

std::string formatUsageType(uint8_t usageType) {
    switch (usageType & 0x03u) {
        case 0: return "Data";
        case 1: return "Feedback";
        case 2: return "ImplicitFeedback";
        case 3: return "Reserved";
        default: return "Unknown";
    }
}

std::string formatTerminalType(uint16_t terminalType) {
    switch (terminalType) {
        case 0x0100: return "USB Undefined";
        case 0x0101: return "USB Streaming";
        case 0x0200: return "Input Undefined";
        case 0x0201: return "Microphone";
        case 0x0202: return "Desktop Microphone";
        case 0x0203: return "Personal Microphone";
        case 0x0300: return "Output Undefined";
        case 0x0301: return "Speaker";
        case 0x0302: return "Headphones";
        case 0x0603: return "Line Connector";
        case 0x0605: return "SPDIF Interface";
        default: return hexU16(terminalType);
    }
}

Uac2ParsedConfig parseRawConfigurationDescriptor(const uint8_t* data, size_t len) {
    Uac2ParsedConfig cfg;
    if (!data || len < 9) {
        cfg.warnings.push_back("Configuration descriptor buffer is null or shorter than 9 bytes");
        return cfg;
    }

    if (data[0] < 9 || data[1] != kUsbDtConfig) {
        cfg.warnings.push_back("Buffer does not start with a valid USB Configuration descriptor (0x02)");
        return cfg;
    }

    cfg.declaredTotalLength = readU16Le(data + 2);
    cfg.declaredNumInterfaces = data[4];
    cfg.configValue = data[5];

    size_t limit = len;
    if (cfg.declaredTotalLength < 9) {
        cfg.warnings.push_back("Configuration wTotalLength < 9");
        return cfg;
    }
    if (cfg.declaredTotalLength > len) {
        cfg.warnings.push_back(
            "Truncated configuration descriptor: declared wTotalLength=" +
            std::to_string(cfg.declaredTotalLength) + ", actual=" + std::to_string(len));
    } else {
        limit = cfg.declaredTotalLength;
    }

    cfg.valid = true;

    enum class CurrentSection { None, AudioControl, AudioStreaming, Other };
    CurrentSection section = CurrentSection::None;
    uint8_t currentProto = 0;

    size_t offset = data[0];
    if (offset > limit) {
        cfg.warnings.push_back("Configuration header bLength exceeds buffer limit");
        cfg.parsedBytes = limit;
        return cfg;
    }

    while (offset < limit) {
        if (offset + 2 > limit) {
            cfg.warnings.push_back("Trailing single byte at offset " + std::to_string(offset));
            break;
        }
        const uint8_t bLength = data[offset];
        const uint8_t bDescriptorType = data[offset + 1];
        if (bLength < 2) {
            cfg.warnings.push_back(
                "Invalid descriptor bLength=" + std::to_string(bLength) +
                " at offset " + std::to_string(offset));
            break;
        }
        if (offset + bLength > limit) {
            cfg.warnings.push_back(
                "Truncated descriptor type " + hexU8(bDescriptorType) +
                " (bLength=" + std::to_string(bLength) + ") at offset " + std::to_string(offset));
            break;
        }

        const uint8_t* desc = data + offset;

        if (bDescriptorType == kUsbDtInterfaceAssociation) {
            if (bLength >= 8) {
                Uac2Iad iad;
                iad.firstInterface = desc[2];
                iad.interfaceCount = desc[3];
                iad.functionClass = desc[4];
                iad.functionSubClass = desc[5];
                iad.functionProtocol = desc[6];
                iad.iFunction = desc[7];
                cfg.iads.push_back(iad);
            } else {
                cfg.warnings.push_back("Short IAD descriptor at offset " + std::to_string(offset));
            }
        } else if (bDescriptorType == kUsbDtInterface) {
            if (bLength >= 9) {
                Uac2InterfaceSummary iface;
                iface.interfaceNumber = desc[2];
                iface.altSetting = desc[3];
                iface.numEndpoints = desc[4];
                iface.interfaceClass = desc[5];
                iface.interfaceSubClass = desc[6];
                iface.interfaceProtocol = desc[7];
                iface.iInterface = desc[8];
                cfg.interfaces.push_back(iface);

                currentProto = iface.interfaceProtocol;
                if (iface.interfaceClass == kUsbClassAudio &&
                    iface.interfaceSubClass == kUsbSubClassAudioControl) {
                    section = CurrentSection::AudioControl;
                    Uac2AudioControl ac;
                    ac.interfaceNumber = iface.interfaceNumber;
                    ac.altSetting = iface.altSetting;
                    ac.protocol = iface.interfaceProtocol;
                    ac.iInterface = iface.iInterface;
                    cfg.audioControls.push_back(std::move(ac));
                } else if (iface.interfaceClass == kUsbClassAudio &&
                           iface.interfaceSubClass == kUsbSubClassAudioStreaming) {
                    section = CurrentSection::AudioStreaming;
                    Uac2AudioStreamingAlt asAlt;
                    asAlt.interfaceNumber = iface.interfaceNumber;
                    asAlt.altSetting = iface.altSetting;
                    asAlt.protocol = iface.interfaceProtocol;
                    asAlt.iInterface = iface.iInterface;
                    cfg.audioStreamingAlts.push_back(std::move(asAlt));
                } else {
                    section = CurrentSection::Other;
                }
            } else {
                cfg.warnings.push_back("Short Interface descriptor at offset " + std::to_string(offset));
                section = CurrentSection::Other;
            }
        } else if (bDescriptorType == kUsbDtCsInterface && bLength >= 3) {
            const uint8_t subtype = desc[2];
            if (section == CurrentSection::AudioControl &&
                currentProto == kUsbProtocolUac2 &&
                !cfg.audioControls.empty()) {
                auto& ac = cfg.audioControls.back();
                switch (subtype) {
                    case kUac2AcHeader:
                        if (bLength >= 9) {
                            ac.hasHeader = true;
                            ac.bcdAdc = readU16Le(desc + 3);
                            ac.category = desc[5];
                            ac.headerTotalLength = readU16Le(desc + 6);
                            ac.controls = desc[8];
                        } else {
                            cfg.warnings.push_back("Short UAC2 AC Header descriptor");
                        }
                        break;
                    case kUac2AcClockSource:
                        if (bLength >= 8) {
                            Uac2ClockSource cs;
                            cs.clockId = desc[3];
                            cs.attributes = desc[4];
                            cs.controls = desc[5];
                            cs.assocTerminal = desc[6];
                            cs.iClockSource = desc[7];
                            ac.clockSources.push_back(cs);
                        } else {
                            cfg.warnings.push_back("Short UAC2 Clock Source descriptor");
                        }
                        break;
                    case kUac2AcClockSelector:
                        if (bLength >= 7) {
                            const uint8_t nrInPins = desc[4];
                            if (bLength >= static_cast<size_t>(7 + nrInPins)) {
                                Uac2ClockSelector sel;
                                sel.clockId = desc[3];
                                sel.clockInputIds.assign(desc + 5, desc + 5 + nrInPins);
                                sel.controls = desc[5 + nrInPins];
                                sel.iClockSelector = desc[6 + nrInPins];
                                ac.clockSelectors.push_back(std::move(sel));
                            } else {
                                cfg.warnings.push_back("Truncated UAC2 Clock Selector descriptor");
                            }
                        } else {
                            cfg.warnings.push_back("Short UAC2 Clock Selector descriptor");
                        }
                        break;
                    case kUac2AcClockMultiplier:
                        if (bLength >= 7) {
                            Uac2ClockMultiplier mul;
                            mul.clockId = desc[3];
                            mul.clockSourceId = desc[4];
                            mul.controls = desc[5];
                            mul.iClockMultiplier = desc[6];
                            ac.clockMultipliers.push_back(mul);
                        } else {
                            cfg.warnings.push_back("Short UAC2 Clock Multiplier descriptor");
                        }
                        break;
                    case kUac2AcInputTerminal:
                        if (bLength >= 17) {
                            Uac2InputTerminal it;
                            it.terminalId = desc[3];
                            it.terminalType = readU16Le(desc + 4);
                            it.assocTerminal = desc[6];
                            it.clockSourceId = desc[7];
                            it.nrChannels = desc[8];
                            it.channelConfig = readU32Le(desc + 9);
                            it.iChannelNames = desc[13];
                            it.controls = readU16Le(desc + 14);
                            it.iTerminal = desc[16];
                            ac.inputTerminals.push_back(it);
                        } else {
                            cfg.warnings.push_back("Short UAC2 Input Terminal descriptor");
                        }
                        break;
                    case kUac2AcOutputTerminal:
                        if (bLength >= 12) {
                            Uac2OutputTerminal ot;
                            ot.terminalId = desc[3];
                            ot.terminalType = readU16Le(desc + 4);
                            ot.assocTerminal = desc[6];
                            ot.sourceId = desc[7];
                            ot.clockSourceId = desc[8];
                            ot.controls = readU16Le(desc + 9);
                            ot.iTerminal = desc[11];
                            ac.outputTerminals.push_back(ot);
                        } else {
                            cfg.warnings.push_back("Short UAC2 Output Terminal descriptor");
                        }
                        break;
                    case kUac2AcFeatureUnit:
                        if (bLength >= 10 && ((bLength - 6) % 4) == 0) {
                            Uac2FeatureUnit fu;
                            fu.unitId = desc[3];
                            fu.sourceId = desc[4];
                            const size_t numEntries = (bLength - 6) / 4;
                            fu.channelControls.reserve(numEntries);
                            for (size_t i = 0; i < numEntries; ++i) {
                                fu.channelControls.push_back(readU32Le(desc + 5 + i * 4));
                            }
                            fu.iFeature = desc[bLength - 1];
                            ac.featureUnits.push_back(std::move(fu));
                        } else {
                            cfg.warnings.push_back("Malformed UAC2 Feature Unit descriptor");
                        }
                        break;
                    default:
                        break;
                }
            } else if (section == CurrentSection::AudioStreaming &&
                       currentProto == kUsbProtocolUac2 &&
                       !cfg.audioStreamingAlts.empty()) {
                auto& asAlt = cfg.audioStreamingAlts.back();
                switch (subtype) {
                    case kUac2AsGeneral:
                        if (bLength >= 16) {
                            asAlt.hasAsGeneral = true;
                            asAlt.terminalLink = desc[3];
                            asAlt.asControls = desc[4];
                            asAlt.formatType = desc[5];
                            asAlt.formats = readU32Le(desc + 6);
                            asAlt.nrChannels = desc[10];
                            asAlt.channelConfig = readU32Le(desc + 11);
                            asAlt.iChannelNames = desc[15];
                        } else {
                            cfg.warnings.push_back("Short UAC2 AS_GENERAL descriptor");
                        }
                        break;
                    case kUac2AsFormatType:
                        if (bLength >= 6 && desc[3] == kUac2FormatTypeI) {
                            asAlt.hasFormatTypeI = true;
                            asAlt.formatType = desc[3];
                            asAlt.subslotSize = desc[4];
                            asAlt.bitResolution = desc[5];
                        } else if (bLength < 6) {
                            cfg.warnings.push_back("Short UAC2 FORMAT_TYPE descriptor");
                        }
                        break;
                    default:
                        break;
                }
            }
        } else if (bDescriptorType == kUsbDtEndpoint && bLength >= 7) {
            Uac2Endpoint ep;
            ep.address = desc[2];
            ep.attributes = desc[3];
            ep.rawMaxPacketSize = readU16Le(desc + 4);
            ep.maxPacketSize = ep.rawMaxPacketSize & 0x07FFu;
            const uint8_t addlTx = static_cast<uint8_t>((ep.rawMaxPacketSize >> 11) & 0x03u);
            if (addlTx == 3u) {
                cfg.warnings.push_back(
                    "Endpoint " + hexU8(ep.address) +
                    " has reserved wMaxPacketSize additional-transactions field (3); clamping to 1");
                ep.transactionsPerMicroframe = 1u;
            } else {
                ep.transactionsPerMicroframe = static_cast<uint8_t>(1u + addlTx);
            }
            ep.interval = desc[6];

            if (section == CurrentSection::AudioControl && !cfg.audioControls.empty()) {
                cfg.audioControls.back().endpoints.push_back(ep);
            } else if (section == CurrentSection::AudioStreaming && !cfg.audioStreamingAlts.empty()) {
                cfg.audioStreamingAlts.back().endpoints.push_back(ep);
            }
        } else if (bDescriptorType == kUsbDtCsEndpoint && bLength >= 8) {
            if (section == CurrentSection::AudioStreaming &&
                currentProto == kUsbProtocolUac2 &&
                !cfg.audioStreamingAlts.empty() &&
                !cfg.audioStreamingAlts.back().endpoints.empty() &&
                desc[2] == 0x01u) {
                auto& ep = cfg.audioStreamingAlts.back().endpoints.back();
                ep.hasCsGeneral = true;
                ep.csAttributes = desc[3];
                ep.csControls = desc[4];
                ep.csLockDelayUnits = desc[5];
                ep.csLockDelay = readU16Le(desc + 6);
            }
        }

        offset += bLength;
    }

    cfg.parsedBytes = offset;
    resolveCapturePaths(cfg);
    resolvePlaybackPaths(cfg);
    return cfg;
}

Uac2ParsedConfig parseRawDeviceAndConfigDescriptors(
    const uint8_t* data,
    size_t len,
    uint8_t preferredConfigValue,
    std::vector<uint8_t>* outExtractedConfig) {
    Uac2ParsedConfig empty;
    if (!data || len < 9) {
        empty.warnings.push_back("Raw descriptor blob is empty or too short");
        return empty;
    }

    // If caller already passed a Configuration descriptor directly, validate & parse it.
    if (data[1] == kUsbDtConfig) {
        if (data[0] < 9) {
            empty.warnings.push_back("Configuration descriptor header bLength < 9");
            return empty;
        }
        const uint16_t wTotalLength = readU16Le(data + 2);
        const size_t cfgSliceLen = (wTotalLength >= 9 && wTotalLength <= len) ? wTotalLength : len;
        if (outExtractedConfig) {
            outExtractedConfig->assign(data, data + cfgSliceLen);
        }
        return parseRawConfigurationDescriptor(data, cfgSliceLen);
    }

    // Walk concatenated Device + Configuration descriptors (Android getRawDescriptors layout).
    size_t offset = 0;
    const uint8_t* firstConfigPtr = nullptr;
    size_t firstConfigLen = 0;

    while (offset + 2 <= len) {
        const uint8_t bLength = data[offset];
        const uint8_t bType = data[offset + 1];
        if (bLength < 2 || offset + bLength > len) {
            break;
        }
        if (bType == kUsbDtConfig && bLength >= 9) {
            const uint16_t wTotalLength = readU16Le(data + offset + 2);
            const uint8_t configVal = data[offset + 5];
            const size_t avail = len - offset;
            const size_t cfgSliceLen = (wTotalLength >= 9 && wTotalLength <= avail) ? wTotalLength : avail;

            if (!firstConfigPtr) {
                firstConfigPtr = data + offset;
                firstConfigLen = cfgSliceLen;
            }
            if (preferredConfigValue == 0 || configVal == preferredConfigValue) {
                if (outExtractedConfig) {
                    outExtractedConfig->assign(data + offset, data + offset + cfgSliceLen);
                }
                return parseRawConfigurationDescriptor(data + offset, cfgSliceLen);
            }
            offset += (wTotalLength >= bLength) ? wTotalLength : bLength;
            continue;
        }
        offset += bLength;
    }

    if (firstConfigPtr) {
        if (outExtractedConfig) {
            outExtractedConfig->assign(firstConfigPtr, firstConfigPtr + firstConfigLen);
        }
        return parseRawConfigurationDescriptor(firstConfigPtr, firstConfigLen);
    }

    empty.warnings.push_back("No Configuration descriptor (0x02) found in raw descriptor blob");
    return empty;
}

std::string toJson(const Uac2ProbeResult& r) {
    std::ostringstream os;
    os << "{";
    os << "\"ok\":" << (r.ok ? "true" : "false") << ",";
    os << "\"errorMessage\":\"" << escapeJson(r.errorMessage) << "\",";
    os << "\"libusbVersion\":\"" << escapeJson(r.libusbVersion) << "\",";
    os << "\"descriptorSource\":\"" << escapeJson(r.descriptorSource) << "\",";

    os << "\"device\":{";
    os << "\"vendorId\":" << r.vendorId << ",";
    os << "\"productId\":" << r.productId << ",";
    os << "\"vidPid\":\"" << hexU16(r.vendorId).substr(2) << ":" << hexU16(r.productId).substr(2) << "\",";
    os << "\"bcdDevice\":\"" << hexU16(r.bcdDevice) << "\",";
    os << "\"bcdUsb\":\"" << hexU16(r.bcdUsb) << "\",";
    os << "\"deviceClass\":" << static_cast<int>(r.deviceClass) << ",";
    os << "\"deviceSubClass\":" << static_cast<int>(r.deviceSubClass) << ",";
    os << "\"deviceProtocol\":" << static_cast<int>(r.deviceProtocol) << ",";
    os << "\"usbSpeed\":\"" << escapeJson(r.usbSpeed) << "\",";
    os << "\"manufacturer\":\"" << escapeJson(r.manufacturer) << "\",";
    os << "\"product\":\"" << escapeJson(r.product) << "\",";
    os << "\"serialNumber\":\"" << escapeJson(r.serialNumber) << "\"";
    os << "},";

    os << "\"config\":{";
    os << "\"valid\":" << (r.config.valid ? "true" : "false") << ",";
    os << "\"configValue\":" << static_cast<int>(r.config.configValue) << ",";
    os << "\"declaredTotalLength\":" << r.config.declaredTotalLength << ",";
    os << "\"declaredNumInterfaces\":" << static_cast<int>(r.config.declaredNumInterfaces) << ",";
    os << "\"parsedBytes\":" << r.config.parsedBytes << ",";

    os << "\"iads\":[";
    for (size_t i = 0; i < r.config.iads.size(); ++i) {
        const auto& iad = r.config.iads[i];
        if (i > 0) os << ",";
        os << "{\"firstInterface\":" << static_cast<int>(iad.firstInterface)
           << ",\"interfaceCount\":" << static_cast<int>(iad.interfaceCount)
           << ",\"functionClass\":" << static_cast<int>(iad.functionClass)
           << ",\"functionSubClass\":" << static_cast<int>(iad.functionSubClass)
           << ",\"functionProtocol\":" << static_cast<int>(iad.functionProtocol) << "}";
    }
    os << "],";

    os << "\"interfaces\":[";
    for (size_t i = 0; i < r.config.interfaces.size(); ++i) {
        const auto& iface = r.config.interfaces[i];
        if (i > 0) os << ",";
        os << "{\"interfaceNumber\":" << static_cast<int>(iface.interfaceNumber)
           << ",\"altSetting\":" << static_cast<int>(iface.altSetting)
           << ",\"numEndpoints\":" << static_cast<int>(iface.numEndpoints)
           << ",\"interfaceClass\":" << static_cast<int>(iface.interfaceClass)
           << ",\"interfaceSubClass\":" << static_cast<int>(iface.interfaceSubClass)
           << ",\"interfaceProtocol\":" << static_cast<int>(iface.interfaceProtocol)
           << ",\"kernelDriverActive\":" << iface.kernelDriverActive << "}";
    }
    os << "],";

    os << "\"audioControls\":[";
    for (size_t i = 0; i < r.config.audioControls.size(); ++i) {
        const auto& ac = r.config.audioControls[i];
        if (i > 0) os << ",";
        os << "{\"interfaceNumber\":" << static_cast<int>(ac.interfaceNumber)
           << ",\"protocol\":" << static_cast<int>(ac.protocol)
           << ",\"bcdAdc\":\"" << hexU16(ac.bcdAdc) << "\""
           << ",\"category\":" << static_cast<int>(ac.category)
           << ",\"headerTotalLength\":" << ac.headerTotalLength
           << ",\"clockSources\":[";
        for (size_t j = 0; j < ac.clockSources.size(); ++j) {
            const auto& cs = ac.clockSources[j];
            if (j > 0) os << ",";
            os << "{\"clockId\":" << static_cast<int>(cs.clockId)
               << ",\"attributes\":\"" << hexU8(cs.attributes) << "\""
               << ",\"controls\":\"" << hexU8(cs.controls) << "\""
               << ",\"frequencyProgrammable\":" << (cs.isFrequencyProgrammable() ? "true" : "false")
               << ",\"hasValidityControl\":" << (cs.hasValidityControl() ? "true" : "false") << "}";
        }
        os << "],\"clockSelectors\":[";
        for (size_t j = 0; j < ac.clockSelectors.size(); ++j) {
            const auto& sel = ac.clockSelectors[j];
            if (j > 0) os << ",";
            os << "{\"clockId\":" << static_cast<int>(sel.clockId) << ",\"inputs\":[";
            for (size_t k = 0; k < sel.clockInputIds.size(); ++k) {
                if (k > 0) os << ",";
                os << static_cast<int>(sel.clockInputIds[k]);
            }
            os << "]}";
        }
        os << "],\"clockMultipliers\":[";
        for (size_t j = 0; j < ac.clockMultipliers.size(); ++j) {
            const auto& mul = ac.clockMultipliers[j];
            if (j > 0) os << ",";
            os << "{\"clockId\":" << static_cast<int>(mul.clockId)
               << ",\"clockSourceId\":" << static_cast<int>(mul.clockSourceId)
               << ",\"controls\":\"" << hexU8(mul.controls) << "\"}";
        }
        os << "],\"inputTerminals\":[";
        for (size_t j = 0; j < ac.inputTerminals.size(); ++j) {
            const auto& it = ac.inputTerminals[j];
            if (j > 0) os << ",";
            os << "{\"terminalId\":" << static_cast<int>(it.terminalId)
               << ",\"terminalType\":\"" << hexU16(it.terminalType) << "\""
               << ",\"terminalTypeName\":\"" << escapeJson(formatTerminalType(it.terminalType)) << "\""
               << ",\"clockSourceId\":" << static_cast<int>(it.clockSourceId)
               << ",\"channels\":" << static_cast<int>(it.nrChannels) << "}";
        }
        os << "],\"outputTerminals\":[";
        for (size_t j = 0; j < ac.outputTerminals.size(); ++j) {
            const auto& ot = ac.outputTerminals[j];
            if (j > 0) os << ",";
            os << "{\"terminalId\":" << static_cast<int>(ot.terminalId)
               << ",\"terminalType\":\"" << hexU16(ot.terminalType) << "\""
               << ",\"terminalTypeName\":\"" << escapeJson(formatTerminalType(ot.terminalType)) << "\""
               << ",\"sourceId\":" << static_cast<int>(ot.sourceId)
               << ",\"clockSourceId\":" << static_cast<int>(ot.clockSourceId) << "}";
        }
        os << "],\"featureUnits\":[";
        for (size_t j = 0; j < ac.featureUnits.size(); ++j) {
            const auto& fu = ac.featureUnits[j];
            if (j > 0) os << ",";
            os << "{\"unitId\":" << static_cast<int>(fu.unitId)
               << ",\"sourceId\":" << static_cast<int>(fu.sourceId)
               << ",\"channelControls\":[";
            for (size_t k = 0; k < fu.channelControls.size(); ++k) {
                if (k > 0) os << ",";
                os << "\"" << hexU32(fu.channelControls[k]) << "\"";
            }
            os << "]}";
        }
        os << "],\"endpoints\":[";
        for (size_t j = 0; j < ac.endpoints.size(); ++j) {
            if (j > 0) os << ",";
            writeEndpointJson(os, ac.endpoints[j]);
        }
        os << "]}";
    }
    os << "],";

    os << "\"audioStreamingAlts\":[";
    for (size_t i = 0; i < r.config.audioStreamingAlts.size(); ++i) {
        const auto& asAlt = r.config.audioStreamingAlts[i];
        if (i > 0) os << ",";
        os << "{\"interfaceNumber\":" << static_cast<int>(asAlt.interfaceNumber)
           << ",\"altSetting\":" << static_cast<int>(asAlt.altSetting)
           << ",\"protocol\":" << static_cast<int>(asAlt.protocol)
           << ",\"terminalLink\":" << static_cast<int>(asAlt.terminalLink)
           << ",\"formatType\":" << static_cast<int>(asAlt.formatType)
           << ",\"formats\":\"" << hexU32(asAlt.formats) << "\""
           << ",\"channels\":" << static_cast<int>(asAlt.nrChannels)
           << ",\"subslotSize\":" << static_cast<int>(asAlt.subslotSize)
           << ",\"bitResolution\":" << static_cast<int>(asAlt.bitResolution)
           << ",\"endpoints\":[";
        for (size_t j = 0; j < asAlt.endpoints.size(); ++j) {
            if (j > 0) os << ",";
            writeEndpointJson(os, asAlt.endpoints[j]);
        }
        os << "]}";
    }
    os << "],";

    os << "\"capturePaths\":[";
    for (size_t i = 0; i < r.config.capturePaths.size(); ++i) {
        const auto& cp = r.config.capturePaths[i];
        if (i > 0) os << ",";
        os << "{\"audioControlInterface\":" << static_cast<int>(cp.audioControlInterface)
           << ",\"audioStreamingInterface\":" << static_cast<int>(cp.audioStreamingInterface)
           << ",\"activeAltSetting\":" << static_cast<int>(cp.activeAltSetting)
           << ",\"endpointAddress\":\"" << hexU8(cp.endpointAddress) << "\""
           << ",\"maxPacketSize\":" << cp.maxPacketSize
           << ",\"transactionsPerMicroframe\":" << static_cast<int>(cp.transactionsPerMicroframe)
           << ",\"interval\":" << static_cast<int>(cp.interval)
           << ",\"syncType\":\"" << formatSyncType(cp.syncType) << "\""
           << ",\"channels\":" << static_cast<int>(cp.channels)
           << ",\"subslotSize\":" << static_cast<int>(cp.subslotSize)
           << ",\"bitResolution\":" << static_cast<int>(cp.bitResolution)
           << ",\"formats\":\"" << hexU32(cp.formats) << "\""
           << ",\"outputTerminalId\":" << static_cast<int>(cp.outputTerminalId)
           << ",\"inputTerminalId\":" << static_cast<int>(cp.inputTerminalId)
           << ",\"featureUnitId\":" << static_cast<int>(cp.featureUnitId)
           << ",\"clockEntityId\":" << static_cast<int>(cp.clockEntityId)
           << ",\"resolvedClockSourceId\":" << static_cast<int>(cp.resolvedClockSourceId)
           << ",\"clockSourceProgrammable\":" << (cp.clockSourceProgrammable ? "true" : "false")
           << ",\"clockSourceHasValidityControl\":" << (cp.clockSourceHasValidityControl ? "true" : "false")
           << ",\"warnings\":[";
        for (size_t w = 0; w < cp.warnings.size(); ++w) {
            if (w > 0) os << ",";
            os << "\"" << escapeJson(cp.warnings[w]) << "\"";
        }
        os << "]}";
    }
    os << "],";

    os << "\"playbackPaths\":[";
    for (size_t i = 0; i < r.config.playbackPaths.size(); ++i) {
        const auto& pp = r.config.playbackPaths[i];
        if (i > 0) os << ",";
        os << "{\"audioControlInterface\":" << static_cast<int>(pp.audioControlInterface)
           << ",\"audioStreamingInterface\":" << static_cast<int>(pp.audioStreamingInterface)
           << ",\"activeAltSetting\":" << static_cast<int>(pp.activeAltSetting)
           << ",\"endpointAddress\":\"" << hexU8(pp.endpointAddress) << "\""
           << ",\"maxPacketSize\":" << pp.maxPacketSize
           << ",\"transactionsPerMicroframe\":" << static_cast<int>(pp.transactionsPerMicroframe)
           << ",\"interval\":" << static_cast<int>(pp.interval)
           << ",\"syncType\":\"" << formatSyncType(pp.syncType) << "\""
           << ",\"hasFeedbackEndpoint\":" << (pp.hasFeedbackEndpoint ? "true" : "false")
           << ",\"feedbackEndpointAddress\":\"" << hexU8(pp.feedbackEndpointAddress) << "\""
           << ",\"feedbackMaxPacketSize\":" << pp.feedbackMaxPacketSize
           << ",\"feedbackInterval\":" << static_cast<int>(pp.feedbackInterval)
           << ",\"channels\":" << static_cast<int>(pp.channels)
           << ",\"subslotSize\":" << static_cast<int>(pp.subslotSize)
           << ",\"bitResolution\":" << static_cast<int>(pp.bitResolution)
           << ",\"formats\":\"" << hexU32(pp.formats) << "\""
           << ",\"inputTerminalId\":" << static_cast<int>(pp.inputTerminalId)
           << ",\"outputTerminalId\":" << static_cast<int>(pp.outputTerminalId)
           << ",\"featureUnitId\":" << static_cast<int>(pp.featureUnitId)
           << ",\"clockEntityId\":" << static_cast<int>(pp.clockEntityId)
           << ",\"resolvedClockSourceId\":" << static_cast<int>(pp.resolvedClockSourceId)
           << ",\"clockSourceProgrammable\":" << (pp.clockSourceProgrammable ? "true" : "false")
           << ",\"clockSourceHasValidityControl\":" << (pp.clockSourceHasValidityControl ? "true" : "false")
           << ",\"warnings\":[";
        for (size_t w = 0; w < pp.warnings.size(); ++w) {
            if (w > 0) os << ",";
            os << "\"" << escapeJson(pp.warnings[w]) << "\"";
        }
        os << "]}";
    }
    os << "],";

    os << "\"warnings\":[";
    for (size_t i = 0; i < r.config.warnings.size(); ++i) {
        if (i > 0) os << ",";
        os << "\"" << escapeJson(r.config.warnings[i]) << "\"";
    }
    os << "]";
    os << "},";

    os << "\"clockQuery\":{";
    os << "\"attempted\":" << (r.clockQuery.attempted ? "true" : "false") << ",";
    os << "\"temporaryDetachUsed\":" << (r.clockQuery.temporaryDetachUsed ? "true" : "false") << ",";
    os << "\"audioControlInterface\":" << static_cast<int>(r.clockQuery.audioControlInterface) << ",";
    os << "\"clockSourceId\":" << static_cast<int>(r.clockQuery.clockSourceId) << ",";
    os << "\"status\":\"" << escapeJson(r.clockQuery.status) << "\",";
    os << "\"hasCurrentSampleRate\":" << (r.clockQuery.hasCurrentSampleRate ? "true" : "false") << ",";
    os << "\"currentSampleRateHz\":" << r.clockQuery.currentSampleRateHz << ",";
    os << "\"hasClockValid\":" << (r.clockQuery.hasClockValid ? "true" : "false") << ",";
    os << "\"clockValid\":" << (r.clockQuery.clockValid ? "true" : "false") << ",";
    os << "\"supportedRanges\":[";
    for (size_t i = 0; i < r.clockQuery.supportedRanges.size(); ++i) {
        const auto& e = r.clockQuery.supportedRanges[i];
        if (i > 0) os << ",";
        os << "{\"minHz\":" << e.minHz << ",\"maxHz\":" << e.maxHz << ",\"resHz\":" << e.resHz << "}";
    }
    os << "]";
    os << "},";

    os << "\"rawConfigHex\":\"" << bytesToHex(r.rawConfigBytes) << "\"";
    os << "}";
    return os.str();
}

} // namespace tonex::uac2
