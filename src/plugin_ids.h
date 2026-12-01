#pragma once

#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/vst/vsttypes.h"
#include "pluginterfaces/base/ibstream.h"
#include "velocity_curve.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace SuperSimpleSF2 {

// Unique 128-bit class IDs for Processor and Controller
static const Steinberg::FUID kProcessorUID(0x8F4A2C10, 0x9E3D4B7A, 0xA1B2C3D4, 0xE5F60101);
static const Steinberg::FUID kControllerUID(0x8F4A2C10, 0x9E3D4B7A, 0xA1B2C3D4, 0xE5F60102);

// Multi-part constants
constexpr int kNumParts = 16;
constexpr int kNumInsertBuses = 4;
constexpr Steinberg::Vst::ParamID kParamStride = 100;
constexpr int kParamsPerPart = 24;

// Local parameter IDs (Channel 1 uses 0..23, Channel N uses (N-1)*100 + localId)
enum ParamIDs : Steinberg::Vst::ParamID {
    kParamVolume = 0,
    kParamPitchBend = 1,
    kParamSustain = 2,
    kParamModWheel = 3,
    kParamAdsrEnabled = 4,
    kParamAttack = 5,
    kParamDecay = 6,
    kParamSustainLevel = 7,
    kParamRelease = 8,
    kParamCoarseTune = 9,
    kParamFineTune = 10,
    kParamPortamentoEnabled = 11,
    kParamPortamentoMode = 12, // 0 = Retrigger, 1 = Legato
    kParamGlideTime = 13,
    kParamVelP1X = 14,
    kParamVelP1Y = 15,
    kParamVelP2X = 16,
    kParamVelP2Y = 17,
    kParamMute = 18,
    kParamSolo = 19,
    kParamReverbSend = 20,
    kParamChorusSend = 21,
    kParamInsertBus = 22, // 0 = Main Out, 1..4 = Insert 1..4 (Pre-Volume)
    kParamPan = 23,
};

inline constexpr Steinberg::Vst::ParamID makePartParamId(int channel, Steinberg::Vst::ParamID localId) {
    return static_cast<Steinberg::Vst::ParamID>(channel) * kParamStride + localId;
}

inline constexpr int paramChannel(Steinberg::Vst::ParamID id) {
    return static_cast<int>(id / kParamStride);
}

inline constexpr Steinberg::Vst::ParamID paramLocalId(Steinberg::Vst::ParamID id) {
    return id % kParamStride;
}

inline constexpr bool isValidPartParamId(Steinberg::Vst::ParamID id) {
    return paramChannel(id) >= 0 && paramChannel(id) < kNumParts &&
           paramLocalId(id) < static_cast<Steinberg::Vst::ParamID>(kParamsPerPart);
}

// Default normalized values
constexpr double kDefaultVolumeNorm = 0.8;
constexpr double kDefaultPitchBendNorm = 0.5;
constexpr double kDefaultSustainNorm = 0.0;
constexpr double kDefaultModWheelNorm = 0.0;
constexpr double kDefaultAdsrEnabledNorm = 0.0; // ADSR disabled by default (use SF2 native)
constexpr double kDefaultAttackNorm = 0.0;
constexpr double kDefaultDecayNorm = 0.35;
constexpr double kDefaultSustainLevelNorm = 0.8;
constexpr double kDefaultReleaseNorm = 0.22;
constexpr double kDefaultCoarseTuneNorm = 0.5; // 0 semitones (-24..+24)
constexpr double kDefaultFineTuneNorm = 0.5;   // 0 cents (-100..+100)
constexpr double kDefaultPortamentoEnabledNorm = 0.0;
constexpr double kDefaultPortamentoModeNorm = 0.0; // Retrigger
constexpr double kDefaultGlideTimeNorm = 0.35;     // ~90 ms
constexpr double kDefaultVelP1X = 0.33;
constexpr double kDefaultVelP1Y = 0.33;
constexpr double kDefaultVelP2X = 0.67;
constexpr double kDefaultVelP2Y = 0.67;
constexpr double kDefaultMuteNorm = 0.0;
constexpr double kDefaultSoloNorm = 0.0;
constexpr double kDefaultReverbSendNorm = 0.0;
constexpr double kDefaultChorusSendNorm = 0.0;
constexpr double kDefaultInsertBusNorm = 0.0;
constexpr double kDefaultPanNorm = 0.5;

inline int insertBusFromNorm(double norm) {
    return std::clamp(static_cast<int>(std::lround(std::clamp(norm, 0.0, 1.0) * kNumInsertBuses)), 0, kNumInsertBuses);
}

inline double insertBusToNorm(int bus) {
    return static_cast<double>(std::clamp(bus, 0, kNumInsertBuses)) / static_cast<double>(kNumInsertBuses);
}

// Inter-component message IDs and attribute keys
constexpr const char* kMsgLoadSf2 = "LoadSF2";
constexpr const char* kMsgSelectPreset = "SelectPreset";
constexpr const char* kMsgSf2Status = "SF2Status";
constexpr const char* kAttrPath = "path";
constexpr const char* kAttrLoaded = "loaded";
constexpr const char* kAttrPresetCount = "presetCount";
constexpr const char* kAttrPresetIndex = "presetIndex";
constexpr const char* kAttrChannel = "channel";
constexpr const char* kAttrFirstPreset = "firstPreset";
constexpr const char* kAttrPresetBlob = "presetBlob";
constexpr const char* kAttrPartPresetsBlob = "partPresetsBlob";
constexpr const char* kAttrPartWarningsBlob = "partWarningsBlob";
constexpr const char* kAttrError = "error";
constexpr const char* kAttrWarning = "warning";

// Versioned binary state header
constexpr uint32_t kStateMagic = 0x53534632; // "SSF2"
constexpr uint32_t kStateVersion1 = 1;
constexpr uint32_t kStateVersion2 = 2;
constexpr uint32_t kStateVersion3 = 3;
constexpr uint32_t kStateVersion4 = 4;
constexpr uint32_t kStateVersion5 = 5;
constexpr uint32_t kStateVersion6 = 6;
constexpr uint32_t kStateVersion7 = 7;
constexpr uint32_t kStateVersion8 = 8;
constexpr uint32_t kStateVersion9 = 9;
constexpr uint32_t kStateVersion10 = 10;
constexpr uint32_t kStateVersion = kStateVersion10;

struct PresetEntry {
    int32_t index = 0;
    int32_t bank = 0;
    int32_t program = 0;
    std::string name;
};

struct ExpectedPresetInfo {
    bool active = false;
    int32_t index = 0;
    int32_t bank = -1;
    int32_t program = -1;
    std::string name;
    int32_t sf2PresetCount = -1;
    uint64_t sf2PresetHash = 0;
};

inline uint64_t computePresetListHash(const std::vector<PresetEntry>& presets) {
    if (presets.empty()) return 0;
    uint64_t h = 14695981039346656037ULL; // FNV-1a 64-bit offset basis
    auto mixBytes = [&h](const void* data, size_t len) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            h ^= bytes[i];
            h *= 1099511628211ULL;
        }
    };
    const uint64_t count = static_cast<uint64_t>(presets.size());
    mixBytes(&count, sizeof(count));
    for (const auto& p : presets) {
        mixBytes(&p.bank, sizeof(p.bank));
        mixBytes(&p.program, sizeof(p.program));
        const uint32_t nameLen = static_cast<uint32_t>(p.name.size());
        mixBytes(&nameLen, sizeof(nameLen));
        if (nameLen > 0) {
            mixBytes(p.name.data(), nameLen);
        }
    }
    return (h == 0) ? 1ULL : h;
}

struct AdsrSettings {
    bool enabled = false;
    double attackNorm = kDefaultAttackNorm;
    double decayNorm = kDefaultDecayNorm;
    double sustainNorm = kDefaultSustainLevelNorm;
    double releaseNorm = kDefaultReleaseNorm;
};

struct PortamentoSettings {
    bool enabled = false;
    bool legato = false;
    double glideNorm = kDefaultGlideTimeNorm;
};

// Parameter curve helpers
inline float volumeNormToGain(double norm) {
    norm = std::clamp(norm, 0.0, 1.0);
    const float f = static_cast<float>(norm);
    return f * f;
}

inline float attackNormToSec(double norm) {
    const double t = std::clamp(norm, 0.0, 1.0);
    return static_cast<float>(0.002 + 2.998 * (t * t * t)); // 2 ms .. 3000 ms
}

inline float decayNormToSec(double norm) {
    const double t = std::clamp(norm, 0.0, 1.0);
    return static_cast<float>(0.010 + 4.990 * (t * t * t)); // 10 ms .. 5000 ms
}

inline float releaseNormToSec(double norm) {
    const double t = std::clamp(norm, 0.0, 1.0);
    return static_cast<float>(0.012 + 4.988 * (t * t * t)); // 12 ms .. 5000 ms (anti-click floor)
}

inline float sustainNormToLevel(double norm) {
    return static_cast<float>(std::clamp(norm, 0.0, 1.0));
}

inline int coarseNormToSemitones(double norm) {
    const double clamped = std::clamp(norm, 0.0, 1.0);
    return static_cast<int>(std::lround(clamped * 48.0)) - 24;
}

inline float fineNormToCents(double norm) {
    const double clamped = std::clamp(norm, 0.0, 1.0);
    return static_cast<float>(clamped * 200.0 - 100.0);
}

inline float tuningSemitonesTotal(double coarseNorm, double fineNorm) {
    return static_cast<float>(coarseNormToSemitones(coarseNorm)) + (fineNormToCents(fineNorm) / 100.0f);
}

inline float glideNormToSec(double norm) {
    const double t = std::clamp(norm, 0.0, 1.0);
    return static_cast<float>(0.005 + 1.995 * (t * t * t)); // 5 ms .. 2000 ms
}

// Serialize/deserialize preset list for IMessage transfer
inline std::vector<uint8_t> serializePresetList(const std::vector<PresetEntry>& presets) {
    std::vector<uint8_t> buf;
    auto appendBytes = [&buf](const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        buf.insert(buf.end(), b, b + n);
    };
    const uint32_t count = static_cast<uint32_t>(presets.size());
    appendBytes(&count, sizeof(count));
    for (const auto& p : presets) {
        appendBytes(&p.index, sizeof(p.index));
        appendBytes(&p.bank, sizeof(p.bank));
        appendBytes(&p.program, sizeof(p.program));
        const uint16_t len = static_cast<uint16_t>(std::min<size_t>(p.name.size(), 255));
        appendBytes(&len, sizeof(len));
        if (len > 0) appendBytes(p.name.data(), len);
    }
    return buf;
}

inline std::vector<PresetEntry> deserializePresetList(const void* data, uint32_t sizeBytes) {
    std::vector<PresetEntry> out;
    if (!data || sizeBytes < sizeof(uint32_t)) return out;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t pos = 0;
    auto readBytes = [&](void* dst, size_t n) -> bool {
        if (pos + n > sizeBytes) return false;
        std::memcpy(dst, p + pos, n);
        pos += n;
        return true;
    };
    uint32_t count = 0;
    if (!readBytes(&count, sizeof(count)) || count > 65536) return out;
    out.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        PresetEntry entry;
        uint16_t len = 0;
        if (!readBytes(&entry.index, sizeof(entry.index))) break;
        if (!readBytes(&entry.bank, sizeof(entry.bank))) break;
        if (!readBytes(&entry.program, sizeof(entry.program))) break;
        if (!readBytes(&len, sizeof(len))) break;
        if (pos + len > sizeBytes) break;
        entry.name.assign(reinterpret_cast<const char*>(p + pos), len);
        pos += len;
        out.push_back(std::move(entry));
    }
    return out;
}

// Serialize/deserialize per-part preset indices (16 x int32_t)
inline std::vector<uint8_t> serializePartPresets(const std::array<int32_t, kNumParts>& indices) {
    std::vector<uint8_t> buf(sizeof(int32_t) * kNumParts);
    std::memcpy(buf.data(), indices.data(), buf.size());
    return buf;
}

inline std::array<int32_t, kNumParts> deserializePartPresets(const void* data, uint32_t sizeBytes) {
    std::array<int32_t, kNumParts> out{};
    if (!data || sizeBytes < sizeof(int32_t) * kNumParts) return out;
    std::memcpy(out.data(), data, sizeof(int32_t) * kNumParts);
    return out;
}

// Serialize/deserialize per-part warnings
inline std::vector<uint8_t> serializePartWarnings(const std::array<std::string, kNumParts>& warnings) {
    std::vector<uint8_t> buf;
    for (int i = 0; i < kNumParts; ++i) {
        const uint16_t len = static_cast<uint16_t>(std::min<size_t>(warnings[static_cast<size_t>(i)].size(), 1024));
        const auto* lenBytes = reinterpret_cast<const uint8_t*>(&len);
        buf.insert(buf.end(), lenBytes, lenBytes + sizeof(len));
        if (len > 0) {
            const auto* sBytes = reinterpret_cast<const uint8_t*>(warnings[static_cast<size_t>(i)].data());
            buf.insert(buf.end(), sBytes, sBytes + len);
        }
    }
    return buf;
}

inline std::array<std::string, kNumParts> deserializePartWarnings(const void* data, uint32_t sizeBytes) {
    std::array<std::string, kNumParts> out;
    if (!data) return out;
    const auto* p = static_cast<const uint8_t*>(data);
    size_t pos = 0;
    for (int i = 0; i < kNumParts; ++i) {
        if (pos + sizeof(uint16_t) > sizeBytes) break;
        uint16_t len = 0;
        std::memcpy(&len, p + pos, sizeof(len));
        pos += sizeof(len);
        if (pos + len > sizeBytes) break;
        out[static_cast<size_t>(i)].assign(reinterpret_cast<const char*>(p + pos), len);
        pos += len;
    }
    return out;
}

// Helper: read/write exact bytes from IBStream
inline bool writeStreamBytes(Steinberg::IBStream* s, const void* data, int32_t size) {
    if (!s || size < 0) return false;
    int32_t written = 0;
    const auto res = s->write(const_cast<void*>(data), size, &written);
    return res == Steinberg::kResultOk && written == size;
}

inline bool readStreamBytes(Steinberg::IBStream* s, void* data, int32_t size) {
    if (!s || size < 0) return false;
    int32_t readBytes = 0;
    const auto res = s->read(data, size, &readBytes);
    return res == Steinberg::kResultOk && readBytes == size;
}

struct PartStateData {
    double volumeNorm = kDefaultVolumeNorm;
    double modWheelNorm = kDefaultModWheelNorm;
    AdsrSettings adsr;
    int32_t selectedPresetIndex = 0;
    double coarseTuneNorm = kDefaultCoarseTuneNorm;
    double fineTuneNorm = kDefaultFineTuneNorm;
    PortamentoSettings portamento;
    VelocityCurve velocityCurve;
    bool muted = false;
    bool soloed = false;
    double reverbSendNorm = kDefaultReverbSendNorm;
    double chorusSendNorm = kDefaultChorusSendNorm;
    int32_t insertBus = 0;
    double panNorm = kDefaultPanNorm;
    int32_t selectedPresetBank = -1;
    int32_t selectedPresetProgram = -1;
    std::string selectedPresetName;

    bool writeToStream(Steinberg::IBStream* stream) const {
        const uint8_t adsrFlag = adsr.enabled ? 1 : 0;
        const uint8_t portaFlag = portamento.enabled ? 1 : 0;
        const uint8_t legatoFlag = portamento.legato ? 1 : 0;
        const uint8_t muteFlag = muted ? 1 : 0;
        const uint8_t soloFlag = soloed ? 1 : 0;
        const uint32_t presetNameLen = static_cast<uint32_t>(selectedPresetName.size());

        if (!writeStreamBytes(stream, &volumeNorm, sizeof(volumeNorm))) return false;
        if (!writeStreamBytes(stream, &modWheelNorm, sizeof(modWheelNorm))) return false;
        if (!writeStreamBytes(stream, &adsrFlag, sizeof(adsrFlag))) return false;
        if (!writeStreamBytes(stream, &adsr.attackNorm, sizeof(adsr.attackNorm))) return false;
        if (!writeStreamBytes(stream, &adsr.decayNorm, sizeof(adsr.decayNorm))) return false;
        if (!writeStreamBytes(stream, &adsr.sustainNorm, sizeof(adsr.sustainNorm))) return false;
        if (!writeStreamBytes(stream, &adsr.releaseNorm, sizeof(adsr.releaseNorm))) return false;
        if (!writeStreamBytes(stream, &selectedPresetIndex, sizeof(selectedPresetIndex))) return false;
        if (!writeStreamBytes(stream, &coarseTuneNorm, sizeof(coarseTuneNorm))) return false;
        if (!writeStreamBytes(stream, &fineTuneNorm, sizeof(fineTuneNorm))) return false;
        if (!writeStreamBytes(stream, &portaFlag, sizeof(portaFlag))) return false;
        if (!writeStreamBytes(stream, &legatoFlag, sizeof(legatoFlag))) return false;
        if (!writeStreamBytes(stream, &portamento.glideNorm, sizeof(portamento.glideNorm))) return false;
        if (!writeStreamBytes(stream, &velocityCurve.p1x, sizeof(velocityCurve.p1x))) return false;
        if (!writeStreamBytes(stream, &velocityCurve.p1y, sizeof(velocityCurve.p1y))) return false;
        if (!writeStreamBytes(stream, &velocityCurve.p2x, sizeof(velocityCurve.p2x))) return false;
        if (!writeStreamBytes(stream, &velocityCurve.p2y, sizeof(velocityCurve.p2y))) return false;
        if (!writeStreamBytes(stream, &muteFlag, sizeof(muteFlag))) return false;
        if (!writeStreamBytes(stream, &soloFlag, sizeof(soloFlag))) return false;
        if (!writeStreamBytes(stream, &reverbSendNorm, sizeof(reverbSendNorm))) return false;
        if (!writeStreamBytes(stream, &chorusSendNorm, sizeof(chorusSendNorm))) return false;
        if (!writeStreamBytes(stream, &insertBus, sizeof(insertBus))) return false;
        if (!writeStreamBytes(stream, &panNorm, sizeof(panNorm))) return false;
        if (!writeStreamBytes(stream, &selectedPresetBank, sizeof(selectedPresetBank))) return false;
        if (!writeStreamBytes(stream, &selectedPresetProgram, sizeof(selectedPresetProgram))) return false;
        if (!writeStreamBytes(stream, &presetNameLen, sizeof(presetNameLen))) return false;
        if (presetNameLen > 0) {
            if (!writeStreamBytes(stream, selectedPresetName.data(), static_cast<int32_t>(presetNameLen))) return false;
        }
        return true;
    }

    bool readFromStream(Steinberg::IBStream* stream, uint32_t stateVersion) {
        uint8_t adsrFlag = 1;
        uint8_t portaFlag = 0;
        uint8_t legatoFlag = 0;
        uint8_t muteFlag = 0;
        uint8_t soloFlag = 0;
        uint32_t presetNameLen = 0;

        if (!readStreamBytes(stream, &volumeNorm, sizeof(volumeNorm))) return false;
        if (!readStreamBytes(stream, &modWheelNorm, sizeof(modWheelNorm))) return false;
        if (!readStreamBytes(stream, &adsrFlag, sizeof(adsrFlag))) return false;
        if (!readStreamBytes(stream, &adsr.attackNorm, sizeof(adsr.attackNorm))) return false;
        if (!readStreamBytes(stream, &adsr.decayNorm, sizeof(adsr.decayNorm))) return false;
        if (!readStreamBytes(stream, &adsr.sustainNorm, sizeof(adsr.sustainNorm))) return false;
        if (!readStreamBytes(stream, &adsr.releaseNorm, sizeof(adsr.releaseNorm))) return false;
        if (!readStreamBytes(stream, &selectedPresetIndex, sizeof(selectedPresetIndex))) return false;
        if (!readStreamBytes(stream, &coarseTuneNorm, sizeof(coarseTuneNorm))) return false;
        if (!readStreamBytes(stream, &fineTuneNorm, sizeof(fineTuneNorm))) return false;
        if (!readStreamBytes(stream, &portaFlag, sizeof(portaFlag))) return false;
        if (!readStreamBytes(stream, &legatoFlag, sizeof(legatoFlag))) return false;
        if (!readStreamBytes(stream, &portamento.glideNorm, sizeof(portamento.glideNorm))) return false;
        if (!readStreamBytes(stream, &velocityCurve.p1x, sizeof(velocityCurve.p1x))) return false;
        if (!readStreamBytes(stream, &velocityCurve.p1y, sizeof(velocityCurve.p1y))) return false;
        if (!readStreamBytes(stream, &velocityCurve.p2x, sizeof(velocityCurve.p2x))) return false;
        if (!readStreamBytes(stream, &velocityCurve.p2y, sizeof(velocityCurve.p2y))) return false;
        if (!readStreamBytes(stream, &muteFlag, sizeof(muteFlag))) return false;
        if (!readStreamBytes(stream, &soloFlag, sizeof(soloFlag))) return false;
        if (stateVersion >= kStateVersion8) {
            if (!readStreamBytes(stream, &reverbSendNorm, sizeof(reverbSendNorm))) return false;
            if (!readStreamBytes(stream, &chorusSendNorm, sizeof(chorusSendNorm))) return false;
        }
        if (stateVersion >= kStateVersion9) {
            if (!readStreamBytes(stream, &insertBus, sizeof(insertBus))) return false;
        }
        if (stateVersion >= kStateVersion10) {
            if (!readStreamBytes(stream, &panNorm, sizeof(panNorm))) return false;
        }
        if (!readStreamBytes(stream, &selectedPresetBank, sizeof(selectedPresetBank))) return false;
        if (!readStreamBytes(stream, &selectedPresetProgram, sizeof(selectedPresetProgram))) return false;
        if (!readStreamBytes(stream, &presetNameLen, sizeof(presetNameLen))) return false;
        if (presetNameLen > 4096) return false;
        selectedPresetName.clear();
        if (presetNameLen > 0) {
            selectedPresetName.resize(presetNameLen);
            if (!readStreamBytes(stream, &selectedPresetName[0], static_cast<int32_t>(presetNameLen))) return false;
        }

        volumeNorm = std::clamp(volumeNorm, 0.0, 1.0);
        modWheelNorm = std::clamp(modWheelNorm, 0.0, 1.0);
        adsr.enabled = (adsrFlag != 0);
        adsr.attackNorm = std::clamp(adsr.attackNorm, 0.0, 1.0);
        adsr.decayNorm = std::clamp(adsr.decayNorm, 0.0, 1.0);
        adsr.sustainNorm = std::clamp(adsr.sustainNorm, 0.0, 1.0);
        adsr.releaseNorm = std::clamp(adsr.releaseNorm, 0.0, 1.0);
        selectedPresetIndex = std::max<int32_t>(0, selectedPresetIndex);
        coarseTuneNorm = std::clamp(coarseTuneNorm, 0.0, 1.0);
        fineTuneNorm = std::clamp(fineTuneNorm, 0.0, 1.0);
        portamento.enabled = (portaFlag != 0);
        portamento.legato = (legatoFlag != 0);
        portamento.glideNorm = std::clamp(portamento.glideNorm, 0.0, 1.0);
        velocityCurve.p1x = std::clamp(velocityCurve.p1x, 0.0, 1.0);
        velocityCurve.p1y = std::clamp(velocityCurve.p1y, 0.0, 1.0);
        velocityCurve.p2x = std::clamp(velocityCurve.p2x, 0.0, 1.0);
        velocityCurve.p2y = std::clamp(velocityCurve.p2y, 0.0, 1.0);
        muted = (muteFlag != 0);
        soloed = (soloFlag != 0);
        reverbSendNorm = std::clamp(reverbSendNorm, 0.0, 1.0);
        chorusSendNorm = std::clamp(chorusSendNorm, 0.0, 1.0);
        insertBus = std::clamp<int32_t>(insertBus, 0, kNumInsertBuses);
        panNorm = std::clamp(panNorm, 0.0, 1.0);
        return true;
    }
};

struct PluginStateData {
    std::string sf2Path;
    int32_t sf2PresetCount = -1;
    uint64_t sf2PresetHash = 0;
    std::array<PartStateData, kNumParts> parts;

    bool writeToStream(Steinberg::IBStream* stream) const {
        if (!stream) return false;
        const uint32_t magic = kStateMagic;
        const uint32_t version = kStateVersion;
        const uint32_t pathLen = static_cast<uint32_t>(sf2Path.size());
        const uint32_t numParts = static_cast<uint32_t>(kNumParts);

        if (!writeStreamBytes(stream, &magic, sizeof(magic))) return false;
        if (!writeStreamBytes(stream, &version, sizeof(version))) return false;
        if (!writeStreamBytes(stream, &pathLen, sizeof(pathLen))) return false;
        if (pathLen > 0) {
            if (!writeStreamBytes(stream, sf2Path.data(), static_cast<int32_t>(pathLen))) return false;
        }
        if (!writeStreamBytes(stream, &sf2PresetCount, sizeof(sf2PresetCount))) return false;
        if (!writeStreamBytes(stream, &sf2PresetHash, sizeof(sf2PresetHash))) return false;
        if (!writeStreamBytes(stream, &numParts, sizeof(numParts))) return false;
        for (int i = 0; i < kNumParts; ++i) {
            if (!parts[static_cast<size_t>(i)].writeToStream(stream)) return false;
        }
        return true;
    }

    bool readFromStream(Steinberg::IBStream* stream) {
        if (!stream) return false;
        uint32_t magic = 0;
        uint32_t version = 0;
        if (!readStreamBytes(stream, &magic, sizeof(magic)) || magic != kStateMagic) return false;
        if (!readStreamBytes(stream, &version, sizeof(version))) return false;
        if (version < kStateVersion1 || version > kStateVersion) return false;

        if (version >= kStateVersion7) {
            uint32_t pathLen = 0;
            if (!readStreamBytes(stream, &pathLen, sizeof(pathLen))) return false;
            if (pathLen > 65536) return false;
            sf2Path.clear();
            if (pathLen > 0) {
                sf2Path.resize(pathLen);
                if (!readStreamBytes(stream, &sf2Path[0], static_cast<int32_t>(pathLen))) return false;
            }
            if (!readStreamBytes(stream, &sf2PresetCount, sizeof(sf2PresetCount))) return false;
            if (!readStreamBytes(stream, &sf2PresetHash, sizeof(sf2PresetHash))) return false;
            uint32_t numParts = 0;
            if (!readStreamBytes(stream, &numParts, sizeof(numParts))) return false;
            if (numParts == 0 || numParts > 64) return false;
            for (uint32_t i = 0; i < numParts; ++i) {
                PartStateData tmp;
                if (!tmp.readFromStream(stream, version)) return false;
                if (i < static_cast<uint32_t>(kNumParts)) {
                    parts[i] = std::move(tmp);
                }
            }
            return true;
        }

        // Legacy v1..v6 single-part state: load into Part 1 (index 0)
        PartStateData& p0 = parts[0];
        double vol = kDefaultVolumeNorm;
        if (!readStreamBytes(stream, &vol, sizeof(vol))) return false;
        p0.volumeNorm = std::clamp(vol, 0.0, 1.0);

        uint32_t pathLen = 0;
        if (!readStreamBytes(stream, &pathLen, sizeof(pathLen))) return false;
        if (pathLen > 65536) return false;

        std::string path;
        if (pathLen > 0) {
            path.resize(pathLen);
            if (!readStreamBytes(stream, &path[0], static_cast<int32_t>(pathLen))) return false;
        }
        sf2Path = std::move(path);

        if (version >= kStateVersion2) {
            int32_t presetIdx = 0;
            double modWheel = kDefaultModWheelNorm;
            uint8_t adsrFlag = 1;
            double a = kDefaultAttackNorm;
            double d = kDefaultDecayNorm;
            double s = kDefaultSustainLevelNorm;
            double r = kDefaultReleaseNorm;

            if (!readStreamBytes(stream, &presetIdx, sizeof(presetIdx))) return false;
            if (!readStreamBytes(stream, &modWheel, sizeof(modWheel))) return false;
            if (!readStreamBytes(stream, &adsrFlag, sizeof(adsrFlag))) return false;
            if (!readStreamBytes(stream, &a, sizeof(a))) return false;
            if (!readStreamBytes(stream, &d, sizeof(d))) return false;
            if (!readStreamBytes(stream, &s, sizeof(s))) return false;
            if (!readStreamBytes(stream, &r, sizeof(r))) return false;

            p0.selectedPresetIndex = std::max<int32_t>(0, presetIdx);
            p0.modWheelNorm = std::clamp(modWheel, 0.0, 1.0);
            p0.adsr.enabled = (adsrFlag != 0);
            p0.adsr.attackNorm = std::clamp(a, 0.0, 1.0);
            p0.adsr.decayNorm = std::clamp(d, 0.0, 1.0);
            p0.adsr.sustainNorm = std::clamp(s, 0.0, 1.0);
            p0.adsr.releaseNorm = std::clamp(r, 0.0, 1.0);
        }

        if (version >= kStateVersion3) {
            double coarse = kDefaultCoarseTuneNorm;
            double fine = kDefaultFineTuneNorm;
            if (!readStreamBytes(stream, &coarse, sizeof(coarse))) return false;
            if (!readStreamBytes(stream, &fine, sizeof(fine))) return false;
            p0.coarseTuneNorm = std::clamp(coarse, 0.0, 1.0);
            p0.fineTuneNorm = std::clamp(fine, 0.0, 1.0);
        }

        if (version >= kStateVersion4) {
            uint8_t portaFlag = 0;
            uint8_t legatoFlag = 0;
            double glide = kDefaultGlideTimeNorm;
            if (!readStreamBytes(stream, &portaFlag, sizeof(portaFlag))) return false;
            if (!readStreamBytes(stream, &legatoFlag, sizeof(legatoFlag))) return false;
            if (!readStreamBytes(stream, &glide, sizeof(glide))) return false;
            p0.portamento.enabled = (portaFlag != 0);
            p0.portamento.legato = (legatoFlag != 0);
            p0.portamento.glideNorm = std::clamp(glide, 0.0, 1.0);
        }

        if (version >= kStateVersion5) {
            double x1 = kDefaultVelP1X, y1 = kDefaultVelP1Y;
            double x2 = kDefaultVelP2X, y2 = kDefaultVelP2Y;
            if (!readStreamBytes(stream, &x1, sizeof(x1))) return false;
            if (!readStreamBytes(stream, &y1, sizeof(y1))) return false;
            if (!readStreamBytes(stream, &x2, sizeof(x2))) return false;
            if (!readStreamBytes(stream, &y2, sizeof(y2))) return false;
            p0.velocityCurve.p1x = std::clamp(x1, 0.0, 1.0);
            p0.velocityCurve.p1y = std::clamp(y1, 0.0, 1.0);
            p0.velocityCurve.p2x = std::clamp(x2, 0.0, 1.0);
            p0.velocityCurve.p2y = std::clamp(y2, 0.0, 1.0);
        }

        if (version >= kStateVersion6) {
            int32_t bank = -1;
            int32_t program = -1;
            uint32_t nameLen = 0;
            if (!readStreamBytes(stream, &bank, sizeof(bank))) return false;
            if (!readStreamBytes(stream, &program, sizeof(program))) return false;
            if (!readStreamBytes(stream, &nameLen, sizeof(nameLen))) return false;
            if (nameLen > 4096) return false;
            std::string name;
            if (nameLen > 0) {
                name.resize(nameLen);
                if (!readStreamBytes(stream, &name[0], static_cast<int32_t>(nameLen))) return false;
            }
            int32_t presetCount = -1;
            uint64_t presetHash = 0;
            if (!readStreamBytes(stream, &presetCount, sizeof(presetCount))) return false;
            if (!readStreamBytes(stream, &presetHash, sizeof(presetHash))) return false;

            p0.selectedPresetBank = bank;
            p0.selectedPresetProgram = program;
            p0.selectedPresetName = std::move(name);
            sf2PresetCount = presetCount;
            sf2PresetHash = presetHash;
        }

        return true;
    }
};

} // namespace SuperSimpleSF2
