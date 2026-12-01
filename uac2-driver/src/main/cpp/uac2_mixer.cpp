#include "uac2_mixer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <sstream>

namespace tonex::uac2 {

namespace {

uint16_t readU16Le(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

int16_t readS16Le(const uint8_t* p) noexcept {
    return static_cast<int16_t>(readU16Le(p));
}

std::string formatFloat(float v) {
    if (!std::isfinite(v)) {
        return "0.0";
    }
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.4f", static_cast<double>(v));
    return std::string(buf);
}

void writeChannelJson(std::ostringstream& os, const Uac2FeatureUnitMixerState& st) {
    os << "{"
       << "\"available\":" << (st.available ? "true" : "false") << ","
       << "\"featureUnitId\":" << static_cast<unsigned>(st.featureUnitId) << ","
       << "\"channels\":" << static_cast<unsigned>(st.channels) << ","
       << "\"muteReadable\":" << (st.muteReadable ? "true" : "false") << ","
       << "\"muteWritable\":" << (st.muteWritable ? "true" : "false") << ","
       << "\"muted\":" << (st.muted ? "true" : "false") << ","
       << "\"volumeReadable\":" << (st.volumeReadable ? "true" : "false") << ","
       << "\"volumeWritable\":" << (st.volumeWritable ? "true" : "false") << ","
       << "\"softwareFallback\":" << (st.softwareFallback ? "true" : "false") << ","
       << "\"minDb\":" << formatFloat(st.minDb) << ","
       << "\"maxDb\":" << formatFloat(st.maxDb) << ","
       << "\"resDb\":" << formatFloat(st.resDb) << ","
       << "\"currentDb\":" << formatFloat(st.currentDb)
       << "}";
}

} // namespace

float uac2VolumeRawToDb(int16_t raw) noexcept {
    if (raw == kUac2VolumeSilenceRaw) {
        return -128.0f;
    }
    return static_cast<float>(raw) / 256.0f;
}

int16_t uac2VolumeDbToRaw(float db) noexcept {
    if (!std::isfinite(db)) {
        if (std::isnan(db)) {
            return 0;
        }
        return (db < 0.0f) ? kUac2VolumeMinFiniteRaw : kUac2VolumeMaxRaw;
    }
    const double scaled = std::round(static_cast<double>(db) * 256.0);
    const double clamped = std::clamp(
        scaled,
        static_cast<double>(kUac2VolumeMinFiniteRaw),
        static_cast<double>(kUac2VolumeMaxRaw));
    return static_cast<int16_t>(clamped);
}

float uac2DbToLinearGain(float db, bool muted) noexcept {
    if (muted || !std::isfinite(db) || db <= -96.0f) {
        return 0.0f;
    }
    const float clampedDb = std::clamp(db, -96.0f, 12.0f);
    return std::clamp(std::pow(10.0f, clampedDb / 20.0f), 0.0f, 4.0f);
}

bool parseUac2VolumeRangeResponse(
    const uint8_t* data,
    size_t len,
    std::vector<Uac2VolumeSubRange>& outRanges) {
    outRanges.clear();
    if (!data || len < 8u) {
        return false;
    }

    const uint16_t declaredCount = readU16Le(data);
    const size_t maxFit = (len - 2u) / 6u;
    const size_t count = std::min<size_t>(declaredCount, maxFit);
    if (count == 0u) {
        return false;
    }

    outRanges.reserve(count);
    for (size_t i = 0; i < count; ++i) {
        const uint8_t* entry = data + 2u + i * 6u;
        Uac2VolumeSubRange sub;
        sub.minRaw = readS16Le(entry);
        sub.maxRaw = readS16Le(entry + 2u);
        sub.resRaw = readS16Le(entry + 4u);
        if (sub.minRaw <= sub.maxRaw) {
            if (sub.resRaw < 0) {
                sub.resRaw = 0;
            }
            outRanges.push_back(sub);
        }
    }

    return !outRanges.empty();
}

int16_t clampAndQuantizeUac2Volume(
    int16_t targetRaw,
    const std::vector<Uac2VolumeSubRange>& ranges) noexcept {
    if (ranges.empty()) {
        return targetRaw;
    }

    int32_t bestCandidate = ranges.front().minRaw;
    int64_t bestDist = std::numeric_limits<int64_t>::max();
    const int32_t target = static_cast<int32_t>(targetRaw);

    for (const auto& r : ranges) {
        const int32_t rMin = static_cast<int32_t>(r.minRaw);
        const int32_t rMax = static_cast<int32_t>(r.maxRaw);
        const int32_t rRes = static_cast<int32_t>(r.resRaw);

        int32_t candidate = std::clamp(target, rMin, rMax);
        if (rRes > 0 && rMax > rMin) {
            const int32_t offset = candidate - rMin;
            // Round to nearest multiple of rRes
            const int32_t steps = (offset + rRes / 2) / rRes;
            candidate = rMin + steps * rRes;
            if (candidate > rMax) {
                const int32_t maxSteps = (rMax - rMin) / rRes;
                candidate = rMin + maxSteps * rRes;
            }
            if (candidate < rMin) {
                candidate = rMin;
            }
        }

        const int64_t dist = std::llabs(static_cast<int64_t>(candidate) - static_cast<int64_t>(target));
        if (dist < bestDist) {
            bestDist = dist;
            bestCandidate = candidate;
        }
    }

    return static_cast<int16_t>(std::clamp<int32_t>(bestCandidate, -32768, 32767));
}

void summarizeUac2VolumeRanges(
    const std::vector<Uac2VolumeSubRange>& ranges,
    float& outMinDb,
    float& outMaxDb,
    float& outResDb) noexcept {
    if (ranges.empty()) {
        outMinDb = 0.0f;
        outMaxDb = 0.0f;
        outResDb = 0.0f;
        return;
    }

    bool hasFiniteRange = false;
    for (const auto& r : ranges) {
        if (r.minRaw != kUac2VolumeSilenceRaw || r.maxRaw != kUac2VolumeSilenceRaw) {
            hasFiniteRange = true;
            break;
        }
    }

    bool initialized = false;
    int16_t minRaw = 0;
    int16_t maxRaw = 0;
    int16_t minPosRes = 0;

    for (const auto& r : ranges) {
        if (hasFiniteRange && r.minRaw == kUac2VolumeSilenceRaw && r.maxRaw == kUac2VolumeSilenceRaw) {
            continue;
        }
        const int16_t effectiveMin = (hasFiniteRange && r.minRaw == kUac2VolumeSilenceRaw && r.maxRaw > kUac2VolumeSilenceRaw)
            ? kUac2VolumeMinFiniteRaw
            : r.minRaw;
        if (!initialized) {
            minRaw = effectiveMin;
            maxRaw = r.maxRaw;
            initialized = true;
        } else {
            if (effectiveMin < minRaw) minRaw = effectiveMin;
            if (r.maxRaw > maxRaw) maxRaw = r.maxRaw;
        }
        if (r.resRaw > 0 && (minPosRes == 0 || r.resRaw < minPosRes)) {
            minPosRes = r.resRaw;
        }
    }

    outMinDb = uac2VolumeRawToDb(minRaw);
    outMaxDb = uac2VolumeRawToDb(maxRaw);
    outResDb = (minPosRes > 0) ? (static_cast<float>(minPosRes) / 256.0f) : 0.0f;
}

std::string toHardwareMixerJson(const Uac2HardwareMixerInfo& info) {
    std::ostringstream os;
    os << "{\"capture\":";
    writeChannelJson(os, info.capture);
    os << ",\"playback\":";
    writeChannelJson(os, info.playback);
    os << "}";
    return os.str();
}

} // namespace tonex::uac2
