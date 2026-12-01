#pragma once

#include "plugin_ids.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

struct tsf;
struct tsf_envelope;

namespace SuperSimpleSF2 {

struct Sf2Status {
    bool loaded = false;
    bool loading = false;
    int presetCount = 0;
    uint64_t presetHash = 0;
    std::string path;
    std::string error;
    std::array<int32_t, kNumParts> selectedPresetIndices{};
    std::array<std::string, kNumParts> warnings;
    std::vector<PresetEntry> presets;
};

/**
 * Thread-safe 16-part SoundFont2 synthesizer engine wrapping TinySoundFont.
 *
 * A single loaded SF2 is shared across all 16 MIDI channels, while each part
 * maintains independent preset, volume, mute/solo, modwheel, tuning,
 * portamento, and ADSR settings.
 */
class SynthEngine {
public:
    using StatusCallback = std::function<void(const Sf2Status&)>;

    SynthEngine();
    ~SynthEngine();

    SynthEngine(const SynthEngine&) = delete;
    SynthEngine& operator=(const SynthEngine&) = delete;

    void setStatusCallback(StatusCallback cb);

    void setSampleRate(int sampleRate, int maxBlockSize);
    void setPartVolumeGain(int channel, float targetGain);
    void setPartPan(int channel, float pan);
    void setPartMute(int channel, bool muted);
    void setPartSolo(int channel, bool soloed);
    void setPartReverbSend(int channel, float send);
    void setPartChorusSend(int channel, float send);
    void setPartInsertBus(int channel, int insertBus);
    void setAdsrSettings(int channel, const AdsrSettings& adsr);
    void setPortamentoSettings(int channel, const PortamentoSettings& porta);
    void setSelectedPreset(int channel, int presetIndex);

    void requestLoadAsync(const std::string& path,
                          const std::array<int32_t, kNumParts>& initialPresets = {},
                          const std::array<ExpectedPresetInfo, kNumParts>& expected = {});
    bool loadSync(const std::string& path,
                  const std::array<int32_t, kNumParts>& initialPresets = {},
                  const std::array<ExpectedPresetInfo, kNumParts>& expected = {});

    void noteOn(int channel, int key, float velocity);
    void noteOff(int channel, int key);
    void allNotesOff();
    void setPitchWheel(int channel, int wheel14Bit);
    void setSustain(int channel, bool on);
    void setModWheel(int channel, float value);
    void setTuning(int channel, float semitones);

    // Renders stereo float audio into outL/outR, Aux sends (revL/revR, choL/choR),
    // and optional pre-volume Insert buses (insL/insR arrays of kNumInsertBuses).
    // Safe for real-time audio thread.
    void render(float* outL, float* outR,
                float* revL, float* revR,
                float* choL, float* choR,
                float* const* insL, float* const* insR,
                int numSamples);

    Sf2Status getStatus() const;
    int activeVoiceCount() const;
    uint16_t activeChannelMask() const;

private:
    struct PartEngineState {
        int selectedPresetIndex = 0;
        float volumeGain = 0.64f;
        float pan = 0.5f;
        bool muted = false;
        bool soloed = false;
        float reverbSend = 0.0f;
        float chorusSend = 0.0f;
        int insertBus = 0;
        float modWheel = 0.0f;
        float tuningSemitones = 0.0f;
        AdsrSettings adsr;
        PortamentoSettings portamento;
    };

    struct ChannelGlideState {
        int lastKey = -1;
        std::vector<int> heldKeys;
    };

    void loaderThreadMain();
    bool loadInternal(const std::string& path,
                      const std::array<int32_t, kNumParts>& initialPresets,
                      const std::array<ExpectedPresetInfo, kNumParts>& expected,
                      Sf2Status& outStatus);
    void updateChannelVolumeLocked(int channel);
    void updateAllChannelVolumesLocked();
    static void configureChannels(tsf* synth, int sampleRate,
                                  const std::array<PartEngineState, kNumParts>& parts);
    static void applyChannelAdsrToActiveVoices(tsf* synth, int channel,
                                               const std::vector<std::vector<tsf_envelope>>& origEnvs,
                                               const AdsrSettings& adsr,
                                               bool resetSegments,
                                               int onlyKey = -1);
    static void captureOriginalEnvelopes(tsf* synth, std::vector<std::vector<tsf_envelope>>& outEnvs);
    static void enforceMinReleaseFloor(tsf* synth);
    static bool glideActiveVoicesToKey(tsf* synth, int channel, int newKey, float glideDecayPerSample);
    static void applyInitialGlideToKey(tsf* synth, int channel, int newKey, float startGlideCents, float glideDecayPerSample);

    mutable std::mutex m_synthMutex;
    tsf* m_synth = nullptr;
    std::vector<std::vector<tsf_envelope>> m_originalEnvelopes;
    std::array<PartEngineState, kNumParts> m_parts;
    std::vector<ChannelGlideState> m_channelGlide;

    int m_sampleRate = 44100;
    float m_limiterGain = 1.0f;
    std::vector<float> m_scratchBuffer;
    std::vector<float> m_reverbScratch;
    std::vector<float> m_chorusScratch;
    std::array<std::vector<float>, kNumInsertBuses> m_insertScratch;
    std::vector<float> m_voiceScratch;

    std::atomic<int> m_activeVoices{0};
    std::atomic<uint16_t> m_activeChannelMask{0};

    mutable std::mutex m_statusMutex;
    Sf2Status m_status;
    StatusCallback m_statusCallback;

    // Background loader thread state
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::string m_pendingPath;
    std::array<int32_t, kNumParts> m_pendingPresets{};
    std::array<ExpectedPresetInfo, kNumParts> m_pendingExpected;
    bool m_hasPendingLoad = false;
    bool m_stopLoader = false;
    std::thread m_loaderThread;
};

} // namespace SuperSimpleSF2
