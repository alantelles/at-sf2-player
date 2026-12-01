#pragma once

#include "plugin_ids.h"
#include "synth_engine.h"

#include "pluginterfaces/vst/ivstaudioprocessor.h"
#include "pluginterfaces/vst/ivstcomponent.h"
#include "pluginterfaces/vst/ivsthostapplication.h"
#include "pluginterfaces/vst/ivstmessage.h"

#include <array>
#include <atomic>
#include <mutex>
#include <string>

namespace SuperSimpleSF2 {

class Processor : public Steinberg::Vst::IComponent,
                  public Steinberg::Vst::IAudioProcessor,
                  public Steinberg::Vst::IConnectionPoint,
                  public Steinberg::Vst::IProcessContextRequirements {
public:
    Processor();
    virtual ~Processor();

    static Steinberg::FUnknown* createInstance(void*) {
        return static_cast<Steinberg::Vst::IComponent*>(new Processor());
    }

    // FUnknown
    DECLARE_FUNKNOWN_METHODS

    // IPluginBase
    Steinberg::tresult PLUGIN_API initialize(Steinberg::FUnknown* context) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API terminate() SMTG_OVERRIDE;

    // IComponent
    Steinberg::tresult PLUGIN_API getControllerClassId(Steinberg::TUID classId) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setIoMode(Steinberg::Vst::IoMode mode) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getBusCount(Steinberg::Vst::MediaType type,
                                              Steinberg::Vst::BusDirection dir) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getBusInfo(Steinberg::Vst::MediaType type,
                                             Steinberg::Vst::BusDirection dir,
                                             Steinberg::int32 index,
                                             Steinberg::Vst::BusInfo& bus) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getRoutingInfo(Steinberg::Vst::RoutingInfo& inInfo,
                                                 Steinberg::Vst::RoutingInfo& outInfo) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API activateBus(Steinberg::Vst::MediaType type,
                                              Steinberg::Vst::BusDirection dir,
                                              Steinberg::int32 index,
                                              Steinberg::TBool state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setActive(Steinberg::TBool state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setState(Steinberg::IBStream* state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getState(Steinberg::IBStream* state) SMTG_OVERRIDE;

    // IAudioProcessor
    Steinberg::tresult PLUGIN_API setBusArrangements(Steinberg::Vst::SpeakerArrangement* inputs,
                                                     Steinberg::int32 numIns,
                                                     Steinberg::Vst::SpeakerArrangement* outputs,
                                                     Steinberg::int32 numOuts) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getBusArrangement(Steinberg::Vst::BusDirection dir,
                                                    Steinberg::int32 index,
                                                    Steinberg::Vst::SpeakerArrangement& arr) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API canProcessSampleSize(Steinberg::int32 symbolicSampleSize) SMTG_OVERRIDE;
    Steinberg::uint32 PLUGIN_API getLatencySamples() SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setupProcessing(Steinberg::Vst::ProcessSetup& setup) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setProcessing(Steinberg::TBool state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API process(Steinberg::Vst::ProcessData& data) SMTG_OVERRIDE;
    Steinberg::uint32 PLUGIN_API getTailSamples() SMTG_OVERRIDE;

    // IConnectionPoint
    Steinberg::tresult PLUGIN_API connect(Steinberg::Vst::IConnectionPoint* other) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API disconnect(Steinberg::Vst::IConnectionPoint* other) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API notify(Steinberg::Vst::IMessage* message) SMTG_OVERRIDE;

    // IProcessContextRequirements
    Steinberg::uint32 PLUGIN_API getProcessContextRequirements() SMTG_OVERRIDE;

private:
    struct PartAtomics {
        std::atomic<double> volumeNorm{kDefaultVolumeNorm};
        std::atomic<double> modWheelNorm{kDefaultModWheelNorm};
        std::atomic<bool> adsrEnabled{false};
        std::atomic<double> attackNorm{kDefaultAttackNorm};
        std::atomic<double> decayNorm{kDefaultDecayNorm};
        std::atomic<double> sustainNorm{kDefaultSustainLevelNorm};
        std::atomic<double> releaseNorm{kDefaultReleaseNorm};
        std::atomic<double> coarseTuneNorm{kDefaultCoarseTuneNorm};
        std::atomic<double> fineTuneNorm{kDefaultFineTuneNorm};
        std::atomic<bool> portaEnabled{false};
        std::atomic<bool> portaLegato{false};
        std::atomic<double> glideTimeNorm{kDefaultGlideTimeNorm};
        std::atomic<double> velP1X{kDefaultVelP1X};
        std::atomic<double> velP1Y{kDefaultVelP1Y};
        std::atomic<double> velP2X{kDefaultVelP2X};
        std::atomic<double> velP2Y{kDefaultVelP2Y};
        std::atomic<bool> muted{false};
        std::atomic<bool> soloed{false};
        std::atomic<double> reverbSendNorm{kDefaultReverbSendNorm};
        std::atomic<double> chorusSendNorm{kDefaultChorusSendNorm};
        std::atomic<int> insertBus{0};
        std::atomic<double> panNorm{kDefaultPanNorm};
    };

    void handleParameterChanges(Steinberg::Vst::IParameterChanges* paramChanges);
    void sendStatusToController(const Sf2Status& status);

    Steinberg::Vst::IHostApplication* m_hostApp = nullptr;
    Steinberg::Vst::IConnectionPoint* m_peer = nullptr;
    std::mutex m_peerMutex;

    SynthEngine m_synth;

    bool m_audioOutActive = true;
    bool m_reverbOutActive = true;
    bool m_chorusOutActive = true;
    std::array<bool, kNumInsertBuses> m_insertOutActive{{true, true, true, true}};
    bool m_eventInActive = true;
    int m_sampleRate = 44100;
    int m_maxBlockSize = 4096;

    std::array<PartAtomics, kNumParts> m_parts;

    std::mutex m_stateMutex;
    std::string m_sf2Path;
    int32_t m_sf2PresetCount = -1;
    uint64_t m_sf2PresetHash = 0;
    std::array<int32_t, kNumParts> m_selectedPresetIndices{};
    std::array<ExpectedPresetInfo, kNumParts> m_expectedPresets;
};

} // namespace SuperSimpleSF2
