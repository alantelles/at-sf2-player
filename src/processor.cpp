#include "processor.h"

#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstevents.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/vstspeaker.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace SuperSimpleSF2 {

using namespace Steinberg;
using namespace Steinberg::Vst;

Processor::Processor() {
    FUNKNOWN_CTOR
    for (int ch = 0; ch < kNumParts; ++ch) {
        m_synth.setPartVolumeGain(ch, volumeNormToGain(kDefaultVolumeNorm));
    }
    m_synth.setStatusCallback([this](const Sf2Status& status) {
        if (status.loaded) {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_sf2PresetCount = status.presetCount;
            m_sf2PresetHash = status.presetHash;
            for (int ch = 0; ch < kNumParts; ++ch) {
                const size_t idx = static_cast<size_t>(ch);
                const int32_t presetIdx = status.selectedPresetIndices[idx];
                m_selectedPresetIndices[idx] = presetIdx;
                m_expectedPresets[idx].active = false;
                m_expectedPresets[idx].index = presetIdx;
                m_expectedPresets[idx].sf2PresetCount = status.presetCount;
                m_expectedPresets[idx].sf2PresetHash = status.presetHash;
                if (presetIdx >= 0 && presetIdx < static_cast<int32_t>(status.presets.size())) {
                    const auto& p = status.presets[static_cast<size_t>(presetIdx)];
                    m_expectedPresets[idx].bank = p.bank;
                    m_expectedPresets[idx].program = p.program;
                    m_expectedPresets[idx].name = p.name;
                }
            }
        }
        sendStatusToController(status);
    });
}

Processor::~Processor() {
    FUNKNOWN_DTOR
    m_synth.setStatusCallback(nullptr);
    {
        std::lock_guard<std::mutex> lock(m_peerMutex);
        if (m_peer) {
            m_peer->release();
            m_peer = nullptr;
        }
    }
    if (m_hostApp) {
        m_hostApp->release();
        m_hostApp = nullptr;
    }
}

IMPLEMENT_REFCOUNT(Processor)

tresult PLUGIN_API Processor::queryInterface(const TUID _iid, void** obj) {
    QUERY_INTERFACE(_iid, obj, FUnknown::iid, IComponent)
    QUERY_INTERFACE(_iid, obj, IPluginBase::iid, IComponent)
    QUERY_INTERFACE(_iid, obj, IComponent::iid, IComponent)
    QUERY_INTERFACE(_iid, obj, IAudioProcessor::iid, IAudioProcessor)
    QUERY_INTERFACE(_iid, obj, IConnectionPoint::iid, IConnectionPoint)
    QUERY_INTERFACE(_iid, obj, IProcessContextRequirements::iid, IProcessContextRequirements)
    *obj = nullptr;
    return kNoInterface;
}

tresult PLUGIN_API Processor::initialize(FUnknown* context) {
    if (m_hostApp) {
        m_hostApp->release();
        m_hostApp = nullptr;
    }
    if (context) {
        context->queryInterface(IHostApplication::iid, reinterpret_cast<void**>(&m_hostApp));
    }
    return kResultOk;
}

tresult PLUGIN_API Processor::terminate() {
    m_synth.setStatusCallback(nullptr);
    {
        std::lock_guard<std::mutex> lock(m_peerMutex);
        if (m_peer) {
            m_peer->release();
            m_peer = nullptr;
        }
    }
    if (m_hostApp) {
        m_hostApp->release();
        m_hostApp = nullptr;
    }
    return kResultOk;
}

tresult PLUGIN_API Processor::getControllerClassId(TUID classId) {
    kControllerUID.toTUID(classId);
    return kResultOk;
}

tresult PLUGIN_API Processor::setIoMode(IoMode /*mode*/) {
    return kResultOk;
}

int32 PLUGIN_API Processor::getBusCount(MediaType type, BusDirection dir) {
    if (type == kAudio && dir == kOutput) return 3 + kNumInsertBuses;
    if (type == kEvent && dir == kInput) return 1;
    return 0;
}

tresult PLUGIN_API Processor::getBusInfo(MediaType type, BusDirection dir, int32 index, BusInfo& bus) {
    if (type == kAudio && dir == kOutput) {
        if (index < 0 || index >= 3 + kNumInsertBuses) return kInvalidArgument;
        bus.mediaType = kAudio;
        bus.direction = kOutput;
        bus.channelCount = 2;
        if (index == 0) {
            UString128("Main Out").copyTo(bus.name, 128);
            bus.busType = kMain;
            bus.flags = BusInfo::kDefaultActive;
        } else if (index == 1) {
            UString128("Reverb Send").copyTo(bus.name, 128);
            bus.busType = kAux;
            bus.flags = BusInfo::kDefaultActive;
        } else if (index == 2) {
            UString128("Chorus Send").copyTo(bus.name, 128);
            bus.busType = kAux;
            bus.flags = BusInfo::kDefaultActive;
        } else {
            char buf[32] = {};
            std::snprintf(buf, sizeof(buf), "Insert %d", index - 2);
            UString128(buf).copyTo(bus.name, 128);
            bus.busType = kAux;
            bus.flags = BusInfo::kDefaultActive;
        }
        return kResultOk;
    }
    if (type == kEvent && dir == kInput) {
        if (index != 0) return kInvalidArgument;
        bus.mediaType = kEvent;
        bus.direction = kInput;
        bus.channelCount = 16;
        UString128("MIDI In").copyTo(bus.name, 128);
        bus.busType = kMain;
        bus.flags = BusInfo::kDefaultActive;
        return kResultOk;
    }
    return kInvalidArgument;
}

tresult PLUGIN_API Processor::getRoutingInfo(RoutingInfo& /*inInfo*/, RoutingInfo& /*outInfo*/) {
    return kNotImplemented;
}

tresult PLUGIN_API Processor::activateBus(MediaType type, BusDirection dir, int32 index, TBool state) {
    if (type == kAudio && dir == kOutput) {
        if (index == 0) { m_audioOutActive = (state != 0); return kResultOk; }
        if (index == 1) { m_reverbOutActive = (state != 0); return kResultOk; }
        if (index == 2) { m_chorusOutActive = (state != 0); return kResultOk; }
        if (index >= 3 && index < 3 + kNumInsertBuses) {
            m_insertOutActive[static_cast<size_t>(index - 3)] = (state != 0);
            return kResultOk;
        }
        return kInvalidArgument;
    }
    if (type == kEvent && dir == kInput) {
        if (index != 0) return kInvalidArgument;
        m_eventInActive = (state != 0);
        return kResultOk;
    }
    return kInvalidArgument;
}

tresult PLUGIN_API Processor::setActive(TBool state) {
    if (!state) {
        m_synth.allNotesOff();
    }
    return kResultOk;
}

tresult PLUGIN_API Processor::setState(IBStream* state) {
    PluginStateData data;
    if (!data.readFromStream(state)) return kResultFalse;

    std::array<int32_t, kNumParts> targetPresets{};
    for (int ch = 0; ch < kNumParts; ++ch) {
        const size_t idx = static_cast<size_t>(ch);
        const PartStateData& pd = data.parts[idx];
        PartAtomics& pa = m_parts[idx];

        pa.volumeNorm.store(pd.volumeNorm, std::memory_order_relaxed);
        pa.modWheelNorm.store(pd.modWheelNorm, std::memory_order_relaxed);
        pa.adsrEnabled.store(pd.adsr.enabled, std::memory_order_relaxed);
        pa.attackNorm.store(pd.adsr.attackNorm, std::memory_order_relaxed);
        pa.decayNorm.store(pd.adsr.decayNorm, std::memory_order_relaxed);
        pa.sustainNorm.store(pd.adsr.sustainNorm, std::memory_order_relaxed);
        pa.releaseNorm.store(pd.adsr.releaseNorm, std::memory_order_relaxed);
        pa.coarseTuneNorm.store(pd.coarseTuneNorm, std::memory_order_relaxed);
        pa.fineTuneNorm.store(pd.fineTuneNorm, std::memory_order_relaxed);
        pa.portaEnabled.store(pd.portamento.enabled, std::memory_order_relaxed);
        pa.portaLegato.store(pd.portamento.legato, std::memory_order_relaxed);
        pa.glideTimeNorm.store(pd.portamento.glideNorm, std::memory_order_relaxed);
        pa.velP1X.store(pd.velocityCurve.p1x, std::memory_order_relaxed);
        pa.velP1Y.store(pd.velocityCurve.p1y, std::memory_order_relaxed);
        pa.velP2X.store(pd.velocityCurve.p2x, std::memory_order_relaxed);
        pa.velP2Y.store(pd.velocityCurve.p2y, std::memory_order_relaxed);
        pa.muted.store(pd.muted, std::memory_order_relaxed);
        pa.soloed.store(pd.soloed, std::memory_order_relaxed);
        pa.reverbSendNorm.store(pd.reverbSendNorm, std::memory_order_relaxed);
        pa.chorusSendNorm.store(pd.chorusSendNorm, std::memory_order_relaxed);
        pa.insertBus.store(pd.insertBus, std::memory_order_relaxed);
        pa.panNorm.store(pd.panNorm, std::memory_order_relaxed);

        m_synth.setPartVolumeGain(ch, volumeNormToGain(pd.volumeNorm));
        m_synth.setPartPan(ch, static_cast<float>(pd.panNorm));
        m_synth.setPartMute(ch, pd.muted);
        m_synth.setPartSolo(ch, pd.soloed);
        m_synth.setPartReverbSend(ch, static_cast<float>(pd.reverbSendNorm));
        m_synth.setPartChorusSend(ch, static_cast<float>(pd.chorusSendNorm));
        m_synth.setPartInsertBus(ch, pd.insertBus);
        m_synth.setModWheel(ch, static_cast<float>(pd.modWheelNorm));
        m_synth.setAdsrSettings(ch, pd.adsr);
        m_synth.setTuning(ch, tuningSemitonesTotal(pd.coarseTuneNorm, pd.fineTuneNorm));
        m_synth.setPortamentoSettings(ch, pd.portamento);

        targetPresets[idx] = pd.selectedPresetIndex;
    }

    std::string previousPath;
    std::array<int32_t, kNumParts> previousPresets{};
    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        previousPath = m_sf2Path;
        previousPresets = m_selectedPresetIndices;
        m_sf2Path = data.sf2Path;
        m_sf2PresetCount = data.sf2PresetCount;
        m_sf2PresetHash = data.sf2PresetHash;
        for (int ch = 0; ch < kNumParts; ++ch) {
            const size_t idx = static_cast<size_t>(ch);
            const PartStateData& pd = data.parts[idx];
            m_selectedPresetIndices[idx] = pd.selectedPresetIndex;
            m_expectedPresets[idx].active = false;
            m_expectedPresets[idx].index = pd.selectedPresetIndex;
            m_expectedPresets[idx].bank = pd.selectedPresetBank;
            m_expectedPresets[idx].program = pd.selectedPresetProgram;
            m_expectedPresets[idx].name = pd.selectedPresetName;
            m_expectedPresets[idx].sf2PresetCount = data.sf2PresetCount;
            m_expectedPresets[idx].sf2PresetHash = data.sf2PresetHash;
        }
    }

    if (data.sf2Path != previousPath || (!data.sf2Path.empty() && !m_synth.getStatus().loaded)) {
        m_synth.requestLoadAsync(data.sf2Path, targetPresets);
    } else {
        for (int ch = 0; ch < kNumParts; ++ch) {
            const size_t idx = static_cast<size_t>(ch);
            if (targetPresets[idx] != previousPresets[idx]) {
                m_synth.setSelectedPreset(ch, targetPresets[idx]);
            }
        }
    }
    return kResultOk;
}

tresult PLUGIN_API Processor::getState(IBStream* state) {
    PluginStateData data;
    for (int ch = 0; ch < kNumParts; ++ch) {
        const size_t idx = static_cast<size_t>(ch);
        const PartAtomics& pa = m_parts[idx];
        PartStateData& pd = data.parts[idx];

        pd.volumeNorm = pa.volumeNorm.load(std::memory_order_relaxed);
        pd.modWheelNorm = pa.modWheelNorm.load(std::memory_order_relaxed);
        pd.adsr.enabled = pa.adsrEnabled.load(std::memory_order_relaxed);
        pd.adsr.attackNorm = pa.attackNorm.load(std::memory_order_relaxed);
        pd.adsr.decayNorm = pa.decayNorm.load(std::memory_order_relaxed);
        pd.adsr.sustainNorm = pa.sustainNorm.load(std::memory_order_relaxed);
        pd.adsr.releaseNorm = pa.releaseNorm.load(std::memory_order_relaxed);
        pd.coarseTuneNorm = pa.coarseTuneNorm.load(std::memory_order_relaxed);
        pd.fineTuneNorm = pa.fineTuneNorm.load(std::memory_order_relaxed);
        pd.portamento.enabled = pa.portaEnabled.load(std::memory_order_relaxed);
        pd.portamento.legato = pa.portaLegato.load(std::memory_order_relaxed);
        pd.portamento.glideNorm = pa.glideTimeNorm.load(std::memory_order_relaxed);
        pd.velocityCurve.p1x = pa.velP1X.load(std::memory_order_relaxed);
        pd.velocityCurve.p1y = pa.velP1Y.load(std::memory_order_relaxed);
        pd.velocityCurve.p2x = pa.velP2X.load(std::memory_order_relaxed);
        pd.velocityCurve.p2y = pa.velP2Y.load(std::memory_order_relaxed);
        pd.muted = pa.muted.load(std::memory_order_relaxed);
        pd.soloed = pa.soloed.load(std::memory_order_relaxed);
        pd.reverbSendNorm = pa.reverbSendNorm.load(std::memory_order_relaxed);
        pd.chorusSendNorm = pa.chorusSendNorm.load(std::memory_order_relaxed);
        pd.insertBus = pa.insertBus.load(std::memory_order_relaxed);
        pd.panNorm = pa.panNorm.load(std::memory_order_relaxed);
    }

    {
        std::lock_guard<std::mutex> lock(m_stateMutex);
        data.sf2Path = m_sf2Path;
        data.sf2PresetCount = m_sf2PresetCount;
        data.sf2PresetHash = m_sf2PresetHash;
        for (int ch = 0; ch < kNumParts; ++ch) {
            const size_t idx = static_cast<size_t>(ch);
            data.parts[idx].selectedPresetIndex = m_selectedPresetIndices[idx];
            data.parts[idx].selectedPresetBank = m_expectedPresets[idx].bank;
            data.parts[idx].selectedPresetProgram = m_expectedPresets[idx].program;
            data.parts[idx].selectedPresetName = m_expectedPresets[idx].name;
        }
    }
    return data.writeToStream(state) ? kResultOk : kResultFalse;
}

tresult PLUGIN_API Processor::setBusArrangements(SpeakerArrangement* /*inputs*/, int32 numIns,
                                                 SpeakerArrangement* outputs, int32 numOuts) {
    if (numIns == 0 && outputs && (numOuts == 1 || numOuts == 3 || numOuts == 3 + kNumInsertBuses)) {
        for (int32 i = 0; i < numOuts; ++i) {
            if (outputs[i] != SpeakerArr::kStereo) return kResultFalse;
        }
        return kResultTrue;
    }
    return kResultFalse;
}

tresult PLUGIN_API Processor::getBusArrangement(BusDirection dir, int32 index, SpeakerArrangement& arr) {
    if (dir == kOutput && index >= 0 && index < 3 + kNumInsertBuses) {
        arr = SpeakerArr::kStereo;
        return kResultOk;
    }
    return kInvalidArgument;
}

tresult PLUGIN_API Processor::canProcessSampleSize(int32 symbolicSampleSize) {
    return (symbolicSampleSize == kSample32) ? kResultTrue : kResultFalse;
}

uint32 PLUGIN_API Processor::getLatencySamples() {
    return 0;
}

tresult PLUGIN_API Processor::setupProcessing(ProcessSetup& setup) {
    m_sampleRate = static_cast<int>(std::lround(setup.sampleRate));
    if (m_sampleRate < 8000) m_sampleRate = 44100;
    m_maxBlockSize = setup.maxSamplesPerBlock > 0 ? setup.maxSamplesPerBlock : 4096;
    m_synth.setSampleRate(m_sampleRate, m_maxBlockSize);
    return kResultOk;
}

tresult PLUGIN_API Processor::setProcessing(TBool state) {
    if (!state) {
        m_synth.allNotesOff();
    }
    return kResultOk;
}

void Processor::handleParameterChanges(IParameterChanges* paramChanges) {
    if (!paramChanges) return;
    std::array<bool, kNumParts> adsrChanged{};
    std::array<bool, kNumParts> tuningChanged{};
    std::array<bool, kNumParts> portaChanged{};

    const int32 count = paramChanges->getParameterCount();
    for (int32 i = 0; i < count; ++i) {
        IParamValueQueue* queue = paramChanges->getParameterData(i);
        if (!queue) continue;
        const int32 numPoints = queue->getPointCount();
        if (numPoints <= 0) continue;

        int32 offset = 0;
        ParamValue val = 0.0;
        if (queue->getPoint(numPoints - 1, offset, val) != kResultOk) continue;
        val = std::clamp(val, 0.0, 1.0);

        const ParamID pid = queue->getParameterId();
        if (!isValidPartParamId(pid)) continue;
        const int ch = paramChannel(pid);
        const size_t idx = static_cast<size_t>(ch);
        PartAtomics& pa = m_parts[idx];

        switch (paramLocalId(pid)) {
            case kParamVolume:
                pa.volumeNorm.store(val, std::memory_order_relaxed);
                m_synth.setPartVolumeGain(ch, volumeNormToGain(val));
                break;
            case kParamPitchBend:
                m_synth.setPitchWheel(ch, static_cast<int>(std::lround(val * 16383.0)));
                break;
            case kParamSustain:
                m_synth.setSustain(ch, val >= 0.5);
                break;
            case kParamModWheel:
                pa.modWheelNorm.store(val, std::memory_order_relaxed);
                m_synth.setModWheel(ch, static_cast<float>(val));
                break;
            case kParamAdsrEnabled:
                pa.adsrEnabled.store(val >= 0.5, std::memory_order_relaxed);
                adsrChanged[idx] = true;
                break;
            case kParamAttack:
                pa.attackNorm.store(val, std::memory_order_relaxed);
                adsrChanged[idx] = true;
                break;
            case kParamDecay:
                pa.decayNorm.store(val, std::memory_order_relaxed);
                adsrChanged[idx] = true;
                break;
            case kParamSustainLevel:
                pa.sustainNorm.store(val, std::memory_order_relaxed);
                adsrChanged[idx] = true;
                break;
            case kParamRelease:
                pa.releaseNorm.store(val, std::memory_order_relaxed);
                adsrChanged[idx] = true;
                break;
            case kParamCoarseTune:
                pa.coarseTuneNorm.store(val, std::memory_order_relaxed);
                tuningChanged[idx] = true;
                break;
            case kParamFineTune:
                pa.fineTuneNorm.store(val, std::memory_order_relaxed);
                tuningChanged[idx] = true;
                break;
            case kParamPortamentoEnabled:
                pa.portaEnabled.store(val >= 0.5, std::memory_order_relaxed);
                portaChanged[idx] = true;
                break;
            case kParamPortamentoMode:
                pa.portaLegato.store(val >= 0.5, std::memory_order_relaxed);
                portaChanged[idx] = true;
                break;
            case kParamGlideTime:
                pa.glideTimeNorm.store(val, std::memory_order_relaxed);
                portaChanged[idx] = true;
                break;
            case kParamVelP1X:
                pa.velP1X.store(val, std::memory_order_relaxed);
                break;
            case kParamVelP1Y:
                pa.velP1Y.store(val, std::memory_order_relaxed);
                break;
            case kParamVelP2X:
                pa.velP2X.store(val, std::memory_order_relaxed);
                break;
            case kParamVelP2Y:
                pa.velP2Y.store(val, std::memory_order_relaxed);
                break;
            case kParamMute:
                pa.muted.store(val >= 0.5, std::memory_order_relaxed);
                m_synth.setPartMute(ch, val >= 0.5);
                break;
            case kParamSolo:
                pa.soloed.store(val >= 0.5, std::memory_order_relaxed);
                m_synth.setPartSolo(ch, val >= 0.5);
                break;
            case kParamReverbSend:
                pa.reverbSendNorm.store(val, std::memory_order_relaxed);
                m_synth.setPartReverbSend(ch, static_cast<float>(val));
                break;
            case kParamChorusSend:
                pa.chorusSendNorm.store(val, std::memory_order_relaxed);
                m_synth.setPartChorusSend(ch, static_cast<float>(val));
                break;
            case kParamInsertBus: {
                const int bus = insertBusFromNorm(val);
                pa.insertBus.store(bus, std::memory_order_relaxed);
                m_synth.setPartInsertBus(ch, bus);
                break;
            }
            case kParamPan:
                pa.panNorm.store(val, std::memory_order_relaxed);
                m_synth.setPartPan(ch, static_cast<float>(val));
                break;
            default:
                break;
        }
    }

    for (int ch = 0; ch < kNumParts; ++ch) {
        const size_t idx = static_cast<size_t>(ch);
        const PartAtomics& pa = m_parts[idx];
        if (adsrChanged[idx]) {
            AdsrSettings adsr;
            adsr.enabled = pa.adsrEnabled.load(std::memory_order_relaxed);
            adsr.attackNorm = pa.attackNorm.load(std::memory_order_relaxed);
            adsr.decayNorm = pa.decayNorm.load(std::memory_order_relaxed);
            adsr.sustainNorm = pa.sustainNorm.load(std::memory_order_relaxed);
            adsr.releaseNorm = pa.releaseNorm.load(std::memory_order_relaxed);
            m_synth.setAdsrSettings(ch, adsr);
        }

        if (tuningChanged[idx]) {
            m_synth.setTuning(ch, tuningSemitonesTotal(
                pa.coarseTuneNorm.load(std::memory_order_relaxed),
                pa.fineTuneNorm.load(std::memory_order_relaxed)));
        }

        if (portaChanged[idx]) {
            PortamentoSettings porta;
            porta.enabled = pa.portaEnabled.load(std::memory_order_relaxed);
            porta.legato = pa.portaLegato.load(std::memory_order_relaxed);
            porta.glideNorm = pa.glideTimeNorm.load(std::memory_order_relaxed);
            m_synth.setPortamentoSettings(ch, porta);
        }
    }
}

tresult PLUGIN_API Processor::process(ProcessData& data) {
    handleParameterChanges(data.inputParameterChanges);

    if (data.numSamples <= 0 || data.numOutputs < 1 || !data.outputs) {
        return kResultOk;
    }

    AudioBusBuffers& outBus = data.outputs[0];
    if (outBus.numChannels < 2 || !outBus.channelBuffers32 ||
        !outBus.channelBuffers32[0] || !outBus.channelBuffers32[1]) {
        return kResultOk;
    }

    float* outL = outBus.channelBuffers32[0];
    float* outR = outBus.channelBuffers32[1];

    float* revL = nullptr;
    float* revR = nullptr;
    if (m_reverbOutActive && data.numOutputs >= 2) {
        AudioBusBuffers& revBus = data.outputs[1];
        if (revBus.numChannels >= 2 && revBus.channelBuffers32 &&
            revBus.channelBuffers32[0] && revBus.channelBuffers32[1]) {
            revL = revBus.channelBuffers32[0];
            revR = revBus.channelBuffers32[1];
            revBus.silenceFlags = 0;
        }
    }

    float* choL = nullptr;
    float* choR = nullptr;
    if (m_chorusOutActive && data.numOutputs >= 3) {
        AudioBusBuffers& choBus = data.outputs[2];
        if (choBus.numChannels >= 2 && choBus.channelBuffers32 &&
            choBus.channelBuffers32[0] && choBus.channelBuffers32[1]) {
            choL = choBus.channelBuffers32[0];
            choR = choBus.channelBuffers32[1];
            choBus.silenceFlags = 0;
        }
    }

    std::array<float*, kNumInsertBuses> insL{};
    std::array<float*, kNumInsertBuses> insR{};
    for (int b = 0; b < kNumInsertBuses; ++b) {
        const int busIdx = 3 + b;
        if (m_insertOutActive[static_cast<size_t>(b)] && data.numOutputs > busIdx) {
            AudioBusBuffers& insBus = data.outputs[busIdx];
            if (insBus.numChannels >= 2 && insBus.channelBuffers32 &&
                insBus.channelBuffers32[0] && insBus.channelBuffers32[1]) {
                insL[static_cast<size_t>(b)] = insBus.channelBuffers32[0];
                insR[static_cast<size_t>(b)] = insBus.channelBuffers32[1];
                insBus.silenceFlags = 0;
            }
        }
    }

    if (!m_audioOutActive) {
        const size_t bytes = static_cast<size_t>(data.numSamples) * sizeof(float);
        std::memset(outL, 0, bytes);
        std::memset(outR, 0, bytes);
        outBus.silenceFlags = 0x3;
    }

    auto renderBlock = [&](int start, int count) {
        std::array<float*, kNumInsertBuses> blkInsL{};
        std::array<float*, kNumInsertBuses> blkInsR{};
        for (int b = 0; b < kNumInsertBuses; ++b) {
            const size_t idx = static_cast<size_t>(b);
            blkInsL[idx] = insL[idx] ? (insL[idx] + start) : nullptr;
            blkInsR[idx] = insR[idx] ? (insR[idx] + start) : nullptr;
        }
        m_synth.render(
            m_audioOutActive ? (outL + start) : nullptr,
            m_audioOutActive ? (outR + start) : nullptr,
            revL ? (revL + start) : nullptr,
            revR ? (revR + start) : nullptr,
            choL ? (choL + start) : nullptr,
            choR ? (choR + start) : nullptr,
            blkInsL.data(),
            blkInsR.data(),
            count);
    };

    int32 currentSample = 0;
    IEventList* events = (m_eventInActive ? data.inputEvents : nullptr);
    const int32 eventCount = events ? events->getEventCount() : 0;

    for (int32 i = 0; i < eventCount; ++i) {
        Event e;
        if (events->getEvent(i, e) != kResultOk) continue;

        int32 offset = e.sampleOffset;
        if (offset < currentSample) offset = currentSample;
        if (offset > data.numSamples) offset = data.numSamples;

        if (offset > currentSample) {
            renderBlock(currentSample, offset - currentSample);
            currentSample = offset;
        }

        if (e.type == Event::kNoteOnEvent) {
            const int ch = std::clamp<int>(e.noteOn.channel, 0, kNumParts - 1);
            float vel = e.noteOn.velocity;
            if (vel > 0.0f) {
                const PartAtomics& pa = m_parts[static_cast<size_t>(ch)];
                VelocityCurve curve{
                    pa.velP1X.load(std::memory_order_relaxed),
                    pa.velP1Y.load(std::memory_order_relaxed),
                    pa.velP2X.load(std::memory_order_relaxed),
                    pa.velP2Y.load(std::memory_order_relaxed)
                };
                vel = curve.evaluate(vel);
            }
            m_synth.noteOn(ch, e.noteOn.pitch, vel);
        } else if (e.type == Event::kNoteOffEvent) {
            const int ch = std::clamp<int>(e.noteOff.channel, 0, kNumParts - 1);
            m_synth.noteOff(ch, e.noteOff.pitch);
        }
    }

    if (currentSample < data.numSamples) {
        renderBlock(currentSample, data.numSamples - currentSample);
    }

    if (m_audioOutActive) {
        outBus.silenceFlags = 0;
    }
    return kResultOk;
}

uint32 PLUGIN_API Processor::getTailSamples() {
    return kInfiniteTail;
}

tresult PLUGIN_API Processor::connect(IConnectionPoint* other) {
    if (!other) return kInvalidArgument;
    {
        std::lock_guard<std::mutex> lock(m_peerMutex);
        if (m_peer) m_peer->release();
        m_peer = other;
        m_peer->addRef();
    }
    sendStatusToController(m_synth.getStatus());
    return kResultOk;
}

tresult PLUGIN_API Processor::disconnect(IConnectionPoint* other) {
    std::lock_guard<std::mutex> lock(m_peerMutex);
    if (m_peer && (!other || m_peer == other)) {
        m_peer->release();
        m_peer = nullptr;
        return kResultOk;
    }
    return kResultFalse;
}

tresult PLUGIN_API Processor::notify(IMessage* message) {
    if (!message) return kInvalidArgument;
    const char* msgId = message->getMessageID();
    if (!msgId) return kResultFalse;

    if (std::strcmp(msgId, kMsgLoadSf2) == 0) {
        IAttributeList* attrs = message->getAttributes();
        if (!attrs) return kResultFalse;
        const void* rawData = nullptr;
        uint32 sizeBytes = 0;
        std::string newPath;
        if (attrs->getBinary(kAttrPath, rawData, sizeBytes) == kResultOk && rawData && sizeBytes > 0) {
            newPath.assign(static_cast<const char*>(rawData), sizeBytes);
        }
        const Sf2Status prevStatus = m_synth.getStatus();
        const bool wasMissing = !prevStatus.loaded && !prevStatus.path.empty();
        std::array<ExpectedPresetInfo, kNumParts> expected;
        std::array<int32_t, kNumParts> targetPresets{};
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_sf2Path = newPath;
            if (wasMissing) {
                expected = m_expectedPresets;
                for (auto& e : expected) e.active = true;
                targetPresets = m_selectedPresetIndices;
            } else {
                m_selectedPresetIndices.fill(0);
                m_expectedPresets = {};
            }
        }
        m_synth.requestLoadAsync(newPath, targetPresets, expected);
        return kResultOk;
    }

    if (std::strcmp(msgId, kMsgSelectPreset) == 0) {
        IAttributeList* attrs = message->getAttributes();
        if (!attrs) return kResultFalse;
        int64 presetIdx = 0;
        if (attrs->getInt(kAttrPresetIndex, presetIdx) != kResultOk) return kResultFalse;
        int64 channelVal = 0;
        attrs->getInt(kAttrChannel, channelVal);
        const int ch = std::clamp<int>(static_cast<int>(channelVal), 0, kNumParts - 1);
        {
            std::lock_guard<std::mutex> lock(m_stateMutex);
            m_selectedPresetIndices[static_cast<size_t>(ch)] = static_cast<int32_t>(std::max<int64>(0, presetIdx));
        }
        m_synth.setSelectedPreset(ch, static_cast<int>(presetIdx));
        return kResultOk;
    }

    return kResultFalse;
}

uint32 PLUGIN_API Processor::getProcessContextRequirements() {
    return 0;
}

void Processor::sendStatusToController(const Sf2Status& status) {
    std::lock_guard<std::mutex> lock(m_peerMutex);
    if (!m_peer || !m_hostApp) return;

    IMessage* msg = allocateMessage(m_hostApp);
    if (!msg) return;

    msg->setMessageID(kMsgSf2Status);
    if (IAttributeList* attrs = msg->getAttributes()) {
        attrs->setInt(kAttrLoaded, status.loaded ? 1 : 0);
        attrs->setInt(kAttrPresetCount, status.presetCount);
        if (!status.path.empty()) {
            attrs->setBinary(kAttrPath, status.path.data(), static_cast<uint32>(status.path.size()));
        }
        if (!status.presets.empty()) {
            const std::vector<uint8_t> blob = serializePresetList(status.presets);
            attrs->setBinary(kAttrPresetBlob, blob.data(), static_cast<uint32>(blob.size()));
        }
        const std::vector<uint8_t> partPresetsBlob = serializePartPresets(status.selectedPresetIndices);
        attrs->setBinary(kAttrPartPresetsBlob, partPresetsBlob.data(), static_cast<uint32>(partPresetsBlob.size()));
        const std::vector<uint8_t> partWarningsBlob = serializePartWarnings(status.warnings);
        attrs->setBinary(kAttrPartWarningsBlob, partWarningsBlob.data(), static_cast<uint32>(partWarningsBlob.size()));
        if (!status.error.empty()) {
            attrs->setBinary(kAttrError, status.error.data(), static_cast<uint32>(status.error.size()));
        }
    }

    m_peer->notify(msg);
    msg->release();
}

} // namespace SuperSimpleSF2
