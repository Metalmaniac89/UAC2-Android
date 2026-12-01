#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace tonex::uac2 {

// UAC2 Feature Unit 1/256 dB signed fixed-point volume helpers and GET_RANGE parser.
// Pure C++17 (no libusb / JNI dependency; 100% host-testable via ctest).

constexpr int16_t kUac2VolumeSilenceRaw = static_cast<int16_t>(0x8000); // -inf dB
constexpr int16_t kUac2VolumeMinFiniteRaw = static_cast<int16_t>(0x8001); // -127.99609375 dB
constexpr int16_t kUac2VolumeMaxRaw = static_cast<int16_t>(0x7FFF);       // +127.99609375 dB

struct Uac2VolumeSubRange {
    int16_t minRaw = 0;
    int16_t maxRaw = 0;
    int16_t resRaw = 0;
};

struct Uac2FeatureUnitMixerState {
    bool available = false;
    uint8_t featureUnitId = 0;
    uint8_t channels = 0;
    bool muteReadable = false;
    bool muteWritable = false;
    bool muted = false;
    bool volumeReadable = false;
    bool volumeWritable = false;
    bool useMasterVolume = true; // true = target ch 0; false = target ch 1..channels
    bool useMasterMute = true;   // true = target ch 0; false = target ch 1..channels
    bool softwareFallback = false; // true when hardware FU ignores SET_CUR and native DSP gain/mute is active
    float minDb = 0.0f;
    float maxDb = 0.0f;
    float resDb = 0.0f;
    float currentDb = 0.0f;
    std::vector<Uac2VolumeSubRange> ranges;
};

struct Uac2HardwareMixerInfo {
    Uac2FeatureUnitMixerState capture;
    Uac2FeatureUnitMixerState playback;
};

// Converts UAC2 signed 16-bit 1/256 dB raw value to floating-point dB.
// Maps 0x8000 (-inf sentinel) to -128.0f.
float uac2VolumeRawToDb(int16_t raw) noexcept;

// Converts floating-point dB to UAC2 signed 16-bit 1/256 dB raw value (rounded to nearest).
// Non-finite / <= -128.0f clamps safely to kUac2VolumeMinFiniteRaw (0x8001); +inf clamps to 0x7FFF.
int16_t uac2VolumeDbToRaw(float db) noexcept;

// Converts mixer dB + mute state into a linear float gain factor for native software DSP fallback.
float uac2DbToLinearGain(float db, bool muted) noexcept;

// Parses a UAC2 Layout 2 RANGE response for FU_VOLUME_CONTROL:
//   uint16_t wNumSubRanges (LE)
//   followed by wNumSubRanges * { int16_t dMIN, int16_t dMAX, int16_t dRES } (6 bytes each, LE).
// Returns true if at least one valid sub-range (minRaw <= maxRaw) was parsed.
bool parseUac2VolumeRangeResponse(
    const uint8_t* data,
    size_t len,
    std::vector<Uac2VolumeSubRange>& outRanges);

// Clamps targetRaw to the union of sub-ranges and quantizes to the nearest valid step
// (min + k * res) within the nearest sub-range.
int16_t clampAndQuantizeUac2Volume(
    int16_t targetRaw,
    const std::vector<Uac2VolumeSubRange>& ranges) noexcept;

// Computes overall [minDb, maxDb, minPositiveResDb] from parsed UAC2 volume sub-ranges.
void summarizeUac2VolumeRanges(
    const std::vector<Uac2VolumeSubRange>& ranges,
    float& outMinDb,
    float& outMaxDb,
    float& outResDb) noexcept;

// Serializes Uac2HardwareMixerInfo into pure 7-bit ASCII JSON for JNI handoff.
std::string toHardwareMixerJson(const Uac2HardwareMixerInfo& info);

} // namespace tonex::uac2
