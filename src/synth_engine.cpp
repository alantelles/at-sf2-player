#include "synth_engine.h"

#define TSF_IMPLEMENTATION
#include "tsf.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace SuperSimpleSF2 {

namespace {
constexpr int kMaxSynthVoices = 256;
constexpr float kMinReleaseFloorSec = 0.040f; // 40 ms anti-click release floor
constexpr float kMasterLimiterCeiling = 0.944060876f; // -0.5 dBFS

std::string formatMissingPatchWarning(const ExpectedPresetInfo& expected) {
    if (expected.bank >= 0 && expected.program >= 0 && !expected.name.empty()) {
        char buf[256] = {};
        std::snprintf(buf, sizeof(buf), "Prev patch missing: %03d:%03d %s",
                      expected.bank, expected.program, expected.name.c_str());
        return buf;
    }
    if (!expected.name.empty()) {
        return "Prev patch missing: " + expected.name;
    }
    return "Prev patch missing: Preset #" + std::to_string(expected.index);
}

tsf_envelope buildCustomEnvelope(const AdsrSettings& adsr) {
    tsf_envelope env{};
    env.delay = 0.0f;
    env.attack = attackNormToSec(adsr.attackNorm);
    env.hold = 0.0f;
    env.decay = decayNormToSec(adsr.decayNorm);
    env.sustain = sustainNormToLevel(adsr.sustainNorm);
    env.release = std::max(kMinReleaseFloorSec, releaseNormToSec(adsr.releaseNorm));
    env.keynumToHold = 0.0f;
    env.keynumToDecay = 0.0f;
    return env;
}
} // namespace

SynthEngine::SynthEngine() {
    m_scratchBuffer.resize(4096 * 2, 0.0f);
    m_reverbScratch.resize(4096 * 2, 0.0f);
    m_chorusScratch.resize(4096 * 2, 0.0f);
    for (auto& buf : m_insertScratch) {
        buf.resize(4096 * 2, 0.0f);
    }
    m_voiceScratch.resize(4096 * 2, 0.0f);
    m_channelGlide.resize(kNumParts);
    for (auto& ch : m_channelGlide) {
        ch.heldKeys.reserve(32);
    }
    for (auto& part : m_parts) {
        part.volumeGain = volumeNormToGain(kDefaultVolumeNorm);
    }
    m_loaderThread = std::thread(&SynthEngine::loaderThreadMain, this);
}

SynthEngine::~SynthEngine() {
    {
        std::lock_guard<std::mutex> lock(m_queueMutex);
        m_stopLoader = true;
    }
    m_queueCv.notify_all();
    if (m_loaderThread.joinable()) {
        m_loaderThread.join();
    }

    std::lock_guard<std::mutex> lock(m_synthMutex);
    if (m_synth) {
        tsf_close(m_synth);
        m_synth = nullptr;
    }
}

void SynthEngine::setStatusCallback(StatusCallback cb) {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    m_statusCallback = std::move(cb);
}

void SynthEngine::setSampleRate(int sampleRate, int maxBlockSize) {
    if (sampleRate < 8000) sampleRate = 44100;
    if (maxBlockSize < 64) maxBlockSize = 4096;

    std::lock_guard<std::mutex> lock(m_synthMutex);
    m_sampleRate = sampleRate;
    m_limiterGain = 1.0f;
    if (static_cast<int>(m_scratchBuffer.size()) < maxBlockSize * 2) {
        const size_t newSize = static_cast<size_t>(maxBlockSize) * 2;
        m_scratchBuffer.resize(newSize, 0.0f);
        m_reverbScratch.resize(newSize, 0.0f);
        m_chorusScratch.resize(newSize, 0.0f);
        for (auto& buf : m_insertScratch) {
            buf.resize(newSize, 0.0f);
        }
        m_voiceScratch.resize(newSize, 0.0f);
    }
    if (m_synth) {
        tsf_set_output(m_synth, TSF_STEREO_UNWEAVED, m_sampleRate, 0.0f);
    }
}

void SynthEngine::updateChannelVolumeLocked(int channel) {
    if (!m_synth || channel < 0 || channel >= kNumParts) return;
    bool anySolo = false;
    for (const auto& p : m_parts) {
        if (p.soloed) {
            anySolo = true;
            break;
        }
    }
    const PartEngineState& part = m_parts[static_cast<size_t>(channel)];
    const bool audible = !part.muted && (!anySolo || part.soloed);
    const float chVol = (part.insertBus > 0) ? 1.0f : part.volumeGain;
    tsf_channel_set_volume(m_synth, channel, audible ? chVol : 0.0f);
}

void SynthEngine::updateAllChannelVolumesLocked() {
    if (!m_synth) return;
    for (int ch = 0; ch < kNumParts; ++ch) {
        updateChannelVolumeLocked(ch);
    }
}

void SynthEngine::setPartVolumeGain(int channel, float targetGain) {
    if (channel < 0 || channel >= kNumParts) return;
    targetGain = std::clamp(targetGain, 0.0f, 2.0f);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].volumeGain = targetGain;
    if (lock.owns_lock() && m_synth) {
        updateChannelVolumeLocked(channel);
    }
}

void SynthEngine::setPartPan(int channel, float pan) {
    if (channel < 0 || channel >= kNumParts) return;
    pan = std::clamp(pan, 0.0f, 1.0f);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].pan = pan;
    if (lock.owns_lock() && m_synth) {
        tsf_channel_set_pan(m_synth, channel, pan);
    }
}

void SynthEngine::setPartMute(int channel, bool muted) {
    if (channel < 0 || channel >= kNumParts) return;
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].muted = muted;
    if (lock.owns_lock() && m_synth) {
        updateChannelVolumeLocked(channel);
    }
}

void SynthEngine::setPartSolo(int channel, bool soloed) {
    if (channel < 0 || channel >= kNumParts) return;
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].soloed = soloed;
    if (lock.owns_lock() && m_synth) {
        updateAllChannelVolumesLocked();
    }
}

void SynthEngine::setPartReverbSend(int channel, float send) {
    if (channel < 0 || channel >= kNumParts) return;
    send = std::clamp(send, 0.0f, 1.0f);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].reverbSend = send;
}

void SynthEngine::setPartChorusSend(int channel, float send) {
    if (channel < 0 || channel >= kNumParts) return;
    send = std::clamp(send, 0.0f, 1.0f);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].chorusSend = send;
}

void SynthEngine::setPartInsertBus(int channel, int insertBus) {
    if (channel < 0 || channel >= kNumParts) return;
    insertBus = std::clamp(insertBus, 0, kNumInsertBuses);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].insertBus = insertBus;
    if (lock.owns_lock() && m_synth) {
        updateChannelVolumeLocked(channel);
    }
}

void SynthEngine::setAdsrSettings(int channel, const AdsrSettings& adsr) {
    if (channel < 0 || channel >= kNumParts) return;
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].adsr = adsr;
    if (!lock.owns_lock() || !m_synth) {
        return;
    }
    applyChannelAdsrToActiveVoices(m_synth, channel, m_originalEnvelopes, adsr, false);
}

void SynthEngine::setPortamentoSettings(int channel, const PortamentoSettings& porta) {
    if (channel < 0 || channel >= kNumParts) return;
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    m_parts[static_cast<size_t>(channel)].portamento = porta;
}

void SynthEngine::setSelectedPreset(int channel, int presetIndex) {
    if (channel < 0 || channel >= kNumParts) return;
    Sf2Status updatedStatus;
    StatusCallback cb;

    int clamped = std::max(0, presetIndex);
    {
        std::lock_guard<std::mutex> lock(m_synthMutex);
        if (m_synth && m_synth->presetNum > 0) {
            clamped = std::clamp(clamped, 0, m_synth->presetNum - 1);
            tsf_channel_set_presetindex(m_synth, channel, clamped);
        }
        m_parts[static_cast<size_t>(channel)].selectedPresetIndex = clamped;
    }

    {
        std::lock_guard<std::mutex> statusLock(m_statusMutex);
        if (m_status.loaded && m_status.presetCount > 0) {
            clamped = std::clamp(clamped, 0, m_status.presetCount - 1);
        }
        m_status.selectedPresetIndices[static_cast<size_t>(channel)] = clamped;
        m_status.warnings[static_cast<size_t>(channel)].clear();
        updatedStatus = m_status;
        cb = m_statusCallback;
    }

    if (cb && updatedStatus.loaded) {
        cb(updatedStatus);
    }
}

void SynthEngine::requestLoadAsync(const std::string& path,
                                   const std::array<int32_t, kNumParts>& initialPresets,
                                   const std::array<ExpectedPresetInfo, kNumParts>& expected) {
    {
        std::lock_guard<std::mutex> statusLock(m_statusMutex);
        m_status.loading = true;
        m_status.path = path;
        for (int ch = 0; ch < kNumParts; ++ch) {
            m_status.selectedPresetIndices[static_cast<size_t>(ch)] = std::max<int32_t>(0, initialPresets[static_cast<size_t>(ch)]);
            m_status.warnings[static_cast<size_t>(ch)].clear();
        }
        m_status.error.clear();
    }
    {
        std::lock_guard<std::mutex> qLock(m_queueMutex);
        m_pendingPath = path;
        m_pendingPresets = initialPresets;
        m_pendingExpected = expected;
        m_hasPendingLoad = true;
    }
    m_queueCv.notify_one();
}

bool SynthEngine::loadSync(const std::string& path,
                           const std::array<int32_t, kNumParts>& initialPresets,
                           const std::array<ExpectedPresetInfo, kNumParts>& expected) {
    Sf2Status nextStatus;
    const bool ok = loadInternal(path, initialPresets, expected, nextStatus);
    StatusCallback cb;
    {
        std::lock_guard<std::mutex> lock(m_statusMutex);
        m_status = nextStatus;
        cb = m_statusCallback;
    }
    if (cb) {
        cb(nextStatus);
    }
    return ok;
}

void SynthEngine::loaderThreadMain() {
    while (true) {
        std::string pathToLoad;
        std::array<int32_t, kNumParts> presetsToSelect{};
        std::array<ExpectedPresetInfo, kNumParts> expected;
        {
            std::unique_lock<std::mutex> lock(m_queueMutex);
            m_queueCv.wait(lock, [this]() { return m_hasPendingLoad || m_stopLoader; });
            if (m_stopLoader) break;
            pathToLoad = std::move(m_pendingPath);
            presetsToSelect = m_pendingPresets;
            expected = std::move(m_pendingExpected);
            m_hasPendingLoad = false;
        }

        Sf2Status nextStatus;
        loadInternal(pathToLoad, presetsToSelect, expected, nextStatus);

        bool hasNewer = false;
        {
            std::lock_guard<std::mutex> lock(m_queueMutex);
            hasNewer = m_hasPendingLoad;
        }
        if (hasNewer) {
            continue;
        }

        StatusCallback cb;
        {
            std::lock_guard<std::mutex> lock(m_statusMutex);
            m_status = nextStatus;
            cb = m_statusCallback;
        }
        if (cb) {
            cb(nextStatus);
        }
    }
}

void SynthEngine::captureOriginalEnvelopes(tsf* synth, std::vector<std::vector<tsf_envelope>>& outEnvs) {
    outEnvs.clear();
    if (!synth) return;
    outEnvs.resize(static_cast<size_t>(synth->presetNum));
    for (int p = 0; p < synth->presetNum; ++p) {
        const struct tsf_preset& preset = synth->presets[p];
        auto& regionEnvs = outEnvs[static_cast<size_t>(p)];
        regionEnvs.resize(static_cast<size_t>(preset.regionNum));
        for (int r = 0; r < preset.regionNum; ++r) {
            regionEnvs[static_cast<size_t>(r)] = preset.regions[r].ampenv;
        }
    }
}

void SynthEngine::enforceMinReleaseFloor(tsf* synth) {
    if (!synth) return;
    for (int p = 0; p < synth->presetNum; ++p) {
        struct tsf_preset& preset = synth->presets[p];
        for (int r = 0; r < preset.regionNum; ++r) {
            if (preset.regions[r].ampenv.release < kMinReleaseFloorSec) {
                preset.regions[r].ampenv.release = kMinReleaseFloorSec;
            }
        }
    }
}

void SynthEngine::applyChannelAdsrToActiveVoices(tsf* synth, int channel,
                                                 const std::vector<std::vector<tsf_envelope>>& /*origEnvs*/,
                                                 const AdsrSettings& adsr,
                                                 bool resetSegments,
                                                 int onlyKey) {
    if (!synth || !synth->voices || synth->voiceNum <= 0) return;

    tsf_envelope customEnv = buildCustomEnvelope(adsr);

    for (int i = 0; i < synth->voiceNum; ++i) {
        struct tsf_voice& v = synth->voices[i];
        if (v.playingPreset == -1 || v.playingChannel != channel || !v.region) continue;
        if (onlyKey >= 0 && (v.playingKey != onlyKey || v.ampenv.segment >= TSF_SEGMENT_RELEASE)) continue;

        if (adsr.enabled) {
            if (resetSegments) {
                tsf_voice_envelope_setup(&v.ampenv, &customEnv, v.playingKey, v.ampenv.midiVelocity, TSF_TRUE, synth->outSampleRate);
            } else {
                v.ampenv.parameters = customEnv;
            }
        } else if (!resetSegments) {
            v.ampenv.parameters = v.region->ampenv;
            if (v.ampenv.parameters.release < kMinReleaseFloorSec) {
                v.ampenv.parameters.release = kMinReleaseFloorSec;
            }
        }
    }
}

void SynthEngine::configureChannels(tsf* synth, int sampleRate,
                                    const std::array<PartEngineState, kNumParts>& parts) {
    tsf_set_output(synth, TSF_STEREO_UNWEAVED, sampleRate, 0.0f);
    tsf_set_max_voices(synth, kMaxSynthVoices);

    const int presetCount = tsf_get_presetcount(synth);
    bool anySolo = false;
    for (const auto& p : parts) {
        if (p.soloed) {
            anySolo = true;
            break;
        }
    }

    for (int ch = 0; ch < kNumParts; ++ch) {
        const PartEngineState& part = parts[static_cast<size_t>(ch)];
        if (presetCount > 0) {
            const int clampedPreset = std::clamp(part.selectedPresetIndex, 0, presetCount - 1);
            tsf_channel_set_presetindex(synth, ch, clampedPreset);
        }
        const bool audible = !part.muted && (!anySolo || part.soloed);
        const float chVol = (part.insertBus > 0) ? 1.0f : part.volumeGain;
        tsf_channel_set_volume(synth, ch, audible ? chVol : 0.0f);
        tsf_channel_set_pan(synth, ch, part.pan);
        tsf_channel_set_pitchrange(synth, ch, 2.0f);
        tsf_channel_set_modwheel(synth, ch, part.modWheel);
        tsf_channel_set_tuning(synth, ch, part.tuningSemitones);
    }
}

bool SynthEngine::loadInternal(const std::string& path,
                               const std::array<int32_t, kNumParts>& initialPresets,
                               const std::array<ExpectedPresetInfo, kNumParts>& expected,
                               Sf2Status& outStatus) {
    outStatus.path = path;
    outStatus.loading = false;

    if (path.empty()) {
        tsf* oldSynth = nullptr;
        {
            std::lock_guard<std::mutex> lock(m_synthMutex);
            oldSynth = m_synth;
            m_synth = nullptr;
            m_originalEnvelopes.clear();
            for (auto& part : m_parts) {
                part.selectedPresetIndex = 0;
            }
        }
        if (oldSynth) tsf_close(oldSynth);
        m_activeVoices.store(0, std::memory_order_relaxed);
        m_activeChannelMask.store(0, std::memory_order_relaxed);
        outStatus.loaded = false;
        return false;
    }

    tsf* newSynth = tsf_load_filename(path.c_str());
    if (!newSynth) {
        outStatus.loaded = false;
        outStatus.error = "Failed to load SoundFont (.sf2)";
        return false;
    }

    enforceMinReleaseFloor(newSynth);
    std::vector<std::vector<tsf_envelope>> origEnvs;
    captureOriginalEnvelopes(newSynth, origEnvs);

    const int presetCount = tsf_get_presetcount(newSynth);

    std::vector<PresetEntry> presets;
    presets.reserve(static_cast<size_t>(presetCount));
    for (int i = 0; i < presetCount; ++i) {
        PresetEntry entry;
        entry.index = i;
        entry.bank = newSynth->presets[i].bank;
        entry.program = newSynth->presets[i].preset;
        const char* pname = tsf_get_presetname(newSynth, i);
        entry.name = pname ? pname : ("Preset " + std::to_string(i));
        presets.push_back(std::move(entry));
    }

    const uint64_t newHash = computePresetListHash(presets);

    std::array<int32_t, kNumParts> resolvedPresets{};
    std::array<std::string, kNumParts> warnings;

    for (int ch = 0; ch < kNumParts; ++ch) {
        const size_t idx = static_cast<size_t>(ch);
        int selectedIdx = (presetCount > 0) ? std::clamp<int>(initialPresets[idx], 0, presetCount - 1) : 0;

        if (expected[idx].active) {
            if (expected[idx].sf2PresetHash != 0 && newHash == expected[idx].sf2PresetHash &&
                presetCount == expected[idx].sf2PresetCount) {
                selectedIdx = (presetCount > 0) ? std::clamp(expected[idx].index, 0, presetCount - 1) : 0;
            } else if (!expected[idx].name.empty() && expected[idx].bank >= 0 && expected[idx].program >= 0) {
                bool matched = false;
                for (const auto& entry : presets) {
                    if (entry.bank == expected[idx].bank && entry.program == expected[idx].program &&
                        entry.name == expected[idx].name) {
                        selectedIdx = entry.index;
                        matched = true;
                        break;
                    }
                }
                if (!matched) {
                    selectedIdx = 0;
                    warnings[idx] = formatMissingPatchWarning(expected[idx]);
                }
            } else if (expected[idx].sf2PresetHash == 0 && expected[idx].index >= 0 && expected[idx].index < presetCount) {
                selectedIdx = expected[idx].index;
            } else {
                selectedIdx = 0;
                warnings[idx] = formatMissingPatchWarning(expected[idx]);
            }
        }
        resolvedPresets[idx] = selectedIdx;
    }

    tsf* oldSynth = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_synthMutex);
        for (int ch = 0; ch < kNumParts; ++ch) {
            m_parts[static_cast<size_t>(ch)].selectedPresetIndex = resolvedPresets[static_cast<size_t>(ch)];
        }
        configureChannels(newSynth, m_sampleRate, m_parts);
        oldSynth = m_synth;
        m_synth = newSynth;
        m_originalEnvelopes = std::move(origEnvs);
    }
    if (oldSynth) {
        tsf_close(oldSynth);
    }

    outStatus.loaded = true;
    outStatus.presetCount = presetCount;
    outStatus.presetHash = newHash;
    outStatus.selectedPresetIndices = resolvedPresets;
    outStatus.warnings = std::move(warnings);
    outStatus.presets = std::move(presets);
    outStatus.error.clear();
    return true;
}

bool SynthEngine::glideActiveVoicesToKey(tsf* synth, int channel, int newKey, float glideDecayPerSample) {
    if (!synth || !synth->voices || synth->voiceNum <= 0) return false;
    float pitchShift = 0.0f;
    if (synth->channels && channel >= 0 && channel < synth->channels->channelNum) {
        const struct tsf_channel& c = synth->channels->channels[channel];
        pitchShift = (c.pitchWheel == 8192)
                         ? c.tuning
                         : ((c.pitchWheel / 16383.0f * c.pitchRange * 2.0f) - c.pitchRange + c.tuning);
    }
    bool found = false;
    for (int i = 0; i < synth->voiceNum; ++i) {
        struct tsf_voice& v = synth->voices[i];
        if (v.playingPreset != -1 && v.playingChannel == channel &&
            v.ampenv.segment < TSF_SEGMENT_RELEASE && v.region) {
            const double currentPitchCents = v.pitchInputTimecents + static_cast<double>(v.glideCents);
            v.playingKey = newKey;
            tsf_voice_calcpitchratio(&v, pitchShift, synth->outSampleRate);
            v.glideCents = static_cast<float>(currentPitchCents - v.pitchInputTimecents);
            v.glideDecay = glideDecayPerSample;
            found = true;
        }
    }
    return found;
}

void SynthEngine::applyInitialGlideToKey(tsf* synth, int channel, int newKey, float startGlideCents, float glideDecayPerSample) {
    if (!synth || !synth->voices || synth->voiceNum <= 0) return;
    for (int i = 0; i < synth->voiceNum; ++i) {
        struct tsf_voice& v = synth->voices[i];
        if (v.playingPreset != -1 && v.playingChannel == channel && v.playingKey == newKey &&
            v.ampenv.segment < TSF_SEGMENT_RELEASE) {
            v.glideCents = startGlideCents;
            v.glideDecay = glideDecayPerSample;
        }
    }
}

void SynthEngine::noteOn(int channel, int key, float velocity) {
    if (channel < 0 || channel >= kNumParts) channel = 0;
    if (key < 0 || key > 127) return;
    if (velocity <= 0.0f) {
        noteOff(channel, key);
        return;
    }
    if (velocity > 1.0f) velocity = 1.0f;

    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_synth) return;

    const PartEngineState& part = m_parts[static_cast<size_t>(channel)];
    ChannelGlideState& gs = m_channelGlide[static_cast<size_t>(channel)];
    auto addHeldKey = [&gs, key]() {
        if (std::find(gs.heldKeys.begin(), gs.heldKeys.end(), key) == gs.heldKeys.end()) {
            if (gs.heldKeys.size() < 32) {
                gs.heldKeys.push_back(key);
            }
        }
    };

    if (!part.portamento.enabled) {
        addHeldKey();
        gs.lastKey = key;
        tsf_channel_note_on(m_synth, channel, key, velocity);
        if (part.adsr.enabled) {
            applyChannelAdsrToActiveVoices(m_synth, channel, m_originalEnvelopes, part.adsr, true, key);
        }
        return;
    }

    const float glideSec = std::max(0.005f, glideNormToSec(part.portamento.glideNorm));
    const float decayPerSample = std::exp(-4.6f / (glideSec * static_cast<float>(m_sampleRate)));

    if (part.portamento.legato) {
        if (!gs.heldKeys.empty()) {
            addHeldKey();
            gs.lastKey = key;
            if (glideActiveVoicesToKey(m_synth, channel, key, decayPerSample)) {
                return;
            }
        } else {
            addHeldKey();
            gs.lastKey = key;
        }
        tsf_channel_note_on(m_synth, channel, key, velocity);
        if (part.adsr.enabled) {
            applyChannelAdsrToActiveVoices(m_synth, channel, m_originalEnvelopes, part.adsr, true, key);
        }
        return;
    }

    // Retrigger mode
    const int prevKey = gs.lastKey;
    tsf_channel_note_off_all(m_synth, channel);
    gs.heldKeys.clear();
    addHeldKey();
    gs.lastKey = key;
    tsf_channel_note_on(m_synth, channel, key, velocity);
    if (part.adsr.enabled) {
        applyChannelAdsrToActiveVoices(m_synth, channel, m_originalEnvelopes, part.adsr, true, key);
    }
    if (prevKey >= 0 && prevKey != key) {
        applyInitialGlideToKey(m_synth, channel, key, static_cast<float>((prevKey - key) * 100), decayPerSample);
    }
}

void SynthEngine::noteOff(int channel, int key) {
    if (channel < 0 || channel >= kNumParts) channel = 0;
    if (key < 0 || key > 127) return;

    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_synth) return;

    const PartEngineState& part = m_parts[static_cast<size_t>(channel)];
    ChannelGlideState& gs = m_channelGlide[static_cast<size_t>(channel)];
    auto it = std::find(gs.heldKeys.begin(), gs.heldKeys.end(), key);
    if (it != gs.heldKeys.end()) {
        gs.heldKeys.erase(it);
    }

    if (part.portamento.enabled && part.portamento.legato && !gs.heldKeys.empty()) {
        const int targetKey = gs.heldKeys.back();
        const float glideSec = std::max(0.005f, glideNormToSec(part.portamento.glideNorm));
        const float decayPerSample = std::exp(-4.6f / (glideSec * static_cast<float>(m_sampleRate)));
        gs.lastKey = targetKey;
        if (glideActiveVoicesToKey(m_synth, channel, targetKey, decayPerSample)) {
            return;
        }
    }

    tsf_channel_note_off(m_synth, channel, key);
}

void SynthEngine::allNotesOff() {
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_synth) return;
    for (auto& gs : m_channelGlide) {
        gs.heldKeys.clear();
    }
    tsf_note_off_all(m_synth);
}

void SynthEngine::setPitchWheel(int channel, int wheel14Bit) {
    wheel14Bit = std::clamp(wheel14Bit, 0, 16383);

    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_synth) return;
    if (channel < 0) {
        for (int ch = 0; ch < kNumParts; ++ch) {
            tsf_channel_set_pitchwheel(m_synth, ch, wheel14Bit);
        }
    } else if (channel < kNumParts) {
        tsf_channel_set_pitchwheel(m_synth, channel, wheel14Bit);
    }
}

void SynthEngine::setSustain(int channel, bool on) {
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_synth) return;
    const int flag = on ? 1 : 0;
    if (channel < 0) {
        for (int ch = 0; ch < kNumParts; ++ch) {
            tsf_channel_set_sustain(m_synth, ch, flag);
        }
    } else if (channel < kNumParts) {
        tsf_channel_set_sustain(m_synth, channel, flag);
    }
}

void SynthEngine::setModWheel(int channel, float value) {
    value = std::clamp(value, 0.0f, 1.0f);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (channel < 0) {
        for (int ch = 0; ch < kNumParts; ++ch) {
            m_parts[static_cast<size_t>(ch)].modWheel = value;
            if (lock.owns_lock() && m_synth) {
                tsf_channel_set_modwheel(m_synth, ch, value);
            }
        }
    } else if (channel < kNumParts) {
        m_parts[static_cast<size_t>(channel)].modWheel = value;
        if (lock.owns_lock() && m_synth) {
            tsf_channel_set_modwheel(m_synth, channel, value);
        }
    }
}

void SynthEngine::setTuning(int channel, float semitones) {
    semitones = std::clamp(semitones, -25.0f, 25.0f);
    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (channel < 0) {
        for (int ch = 0; ch < kNumParts; ++ch) {
            m_parts[static_cast<size_t>(ch)].tuningSemitones = semitones;
            if (lock.owns_lock() && m_synth) {
                tsf_channel_set_tuning(m_synth, ch, semitones);
            }
        }
    } else if (channel < kNumParts) {
        m_parts[static_cast<size_t>(channel)].tuningSemitones = semitones;
        if (lock.owns_lock() && m_synth) {
            tsf_channel_set_tuning(m_synth, channel, semitones);
        }
    }
}

void SynthEngine::render(float* outL, float* outR,
                         float* revL, float* revR,
                         float* choL, float* choR,
                         float* const* insL, float* const* insR,
                         int numSamples) {
    if (numSamples <= 0) return;

    const bool hasMain = (outL != nullptr && outR != nullptr);
    const bool hasRev = (revL != nullptr && revR != nullptr);
    const bool hasCho = (choL != nullptr && choR != nullptr);
    std::array<bool, kNumInsertBuses> hasIns{};
    for (int b = 0; b < kNumInsertBuses; ++b) {
        hasIns[static_cast<size_t>(b)] = (insL != nullptr && insR != nullptr && insL[b] != nullptr && insR[b] != nullptr);
    }

    std::unique_lock<std::mutex> lock(m_synthMutex, std::try_to_lock);
    if (!lock.owns_lock() || !m_synth) {
        const size_t bytes = static_cast<size_t>(numSamples) * sizeof(float);
        if (hasMain) { std::memset(outL, 0, bytes); std::memset(outR, 0, bytes); }
        if (hasRev)  { std::memset(revL, 0, bytes); std::memset(revR, 0, bytes); }
        if (hasCho)  { std::memset(choL, 0, bytes); std::memset(choR, 0, bytes); }
        for (int b = 0; b < kNumInsertBuses; ++b) {
            if (hasIns[static_cast<size_t>(b)]) {
                std::memset(insL[b], 0, bytes);
                std::memset(insR[b], 0, bytes);
            }
        }
        m_activeVoices.store(0, std::memory_order_relaxed);
        m_activeChannelMask.store(0, std::memory_order_relaxed);
        return;
    }

    int offset = 0;
    const int scratchCapacity = static_cast<int>(m_scratchBuffer.size() / 2);

    while (offset < numSamples) {
        const int chunk = std::min(numSamples - offset, scratchCapacity);
        const size_t chunkBytes = static_cast<size_t>(chunk) * 2 * sizeof(float);

        float* mainBuf = m_scratchBuffer.data();
        float* revBuf = m_reverbScratch.data();
        float* choBuf = m_chorusScratch.data();
        float* voiceBuf = m_voiceScratch.data();

        std::memset(mainBuf, 0, chunkBytes);
        if (hasRev) std::memset(revBuf, 0, chunkBytes);
        if (hasCho) std::memset(choBuf, 0, chunkBytes);
        for (int b = 0; b < kNumInsertBuses; ++b) {
            if (hasIns[static_cast<size_t>(b)]) {
                std::memset(m_insertScratch[static_cast<size_t>(b)].data(), 0, chunkBytes);
            }
        }

        if (m_synth->voices && m_synth->voiceNum > 0) {
            struct tsf_voice* v = m_synth->voices;
            struct tsf_voice* vEnd = v + m_synth->voiceNum;
            for (; v != vEnd; ++v) {
                if (v->playingPreset == -1) continue;
                const int ch = std::clamp(v->playingChannel, 0, kNumParts - 1);
                const PartEngineState& part = m_parts[static_cast<size_t>(ch)];
                const int insIdx = part.insertBus;
                const float revGain = hasRev ? part.reverbSend : 0.0f;
                const float choGain = hasCho ? part.chorusSend : 0.0f;

                float* dryTarget = nullptr;
                if (insIdx >= 1 && insIdx <= kNumInsertBuses) {
                    if (hasIns[static_cast<size_t>(insIdx - 1)]) {
                        dryTarget = m_insertScratch[static_cast<size_t>(insIdx - 1)].data();
                    }
                } else if (hasMain) {
                    dryTarget = mainBuf;
                }

                if (revGain <= 0.0001f && choGain <= 0.0001f) {
                    if (dryTarget) {
                        tsf_voice_render(m_synth, v, dryTarget, chunk);
                    }
                } else {
                    std::memset(voiceBuf, 0, chunkBytes);
                    tsf_voice_render(m_synth, v, voiceBuf, chunk);
                    const int totalSamples = chunk * 2;
                    if (dryTarget) {
                        for (int s = 0; s < totalSamples; ++s) {
                            dryTarget[s] += voiceBuf[s];
                        }
                    }
                    // When routed to pre-volume insert, scale aux sends by part.volumeGain
                    const float sendScale = (insIdx > 0) ? part.volumeGain : 1.0f;
                    if (revGain > 0.0001f) {
                        const float g = revGain * sendScale;
                        for (int s = 0; s < totalSamples; ++s) {
                            revBuf[s] += voiceBuf[s] * g;
                        }
                    }
                    if (choGain > 0.0001f) {
                        const float g = choGain * sendScale;
                        for (int s = 0; s < totalSamples; ++s) {
                            choBuf[s] += voiceBuf[s] * g;
                        }
                    }
                }
            }
        }

        const size_t copyBytes = static_cast<size_t>(chunk) * sizeof(float);
        if (hasMain) {
            const float releaseCoeff = std::exp(-1.0f / (0.080f * static_cast<float>(m_sampleRate)));
            for (int i = 0; i < chunk; ++i) {
                const float l = mainBuf[i];
                const float r = mainBuf[chunk + i];
                const float peak = std::max(std::abs(l), std::abs(r));
                const float desiredGain = (peak > kMasterLimiterCeiling && peak > 1e-9f)
                                              ? (kMasterLimiterCeiling / peak)
                                              : 1.0f;
                if (desiredGain < m_limiterGain) {
                    m_limiterGain = desiredGain;
                } else {
                    m_limiterGain = releaseCoeff * m_limiterGain + (1.0f - releaseCoeff);
                }
                outL[offset + i] = l * m_limiterGain;
                outR[offset + i] = r * m_limiterGain;
            }
        }
        if (hasRev) {
            std::memcpy(revL + offset, revBuf, copyBytes);
            std::memcpy(revR + offset, revBuf + chunk, copyBytes);
        }
        if (hasCho) {
            std::memcpy(choL + offset, choBuf, copyBytes);
            std::memcpy(choR + offset, choBuf + chunk, copyBytes);
        }
        for (int b = 0; b < kNumInsertBuses; ++b) {
            if (hasIns[static_cast<size_t>(b)]) {
                const float* ib = m_insertScratch[static_cast<size_t>(b)].data();
                std::memcpy(insL[b] + offset, ib, copyBytes);
                std::memcpy(insR[b] + offset, ib + chunk, copyBytes);
            }
        }
        offset += chunk;
    }

    int activeCount = 0;
    uint16_t mask = 0;
    if (m_synth->voices && m_synth->voiceNum > 0) {
        for (int i = 0; i < m_synth->voiceNum; ++i) {
            const struct tsf_voice& v = m_synth->voices[i];
            if (v.playingPreset != -1) {
                ++activeCount;
                if (v.playingChannel >= 0 && v.playingChannel < kNumParts) {
                    mask |= static_cast<uint16_t>(1u << v.playingChannel);
                }
            }
        }
    }
    m_activeVoices.store(activeCount, std::memory_order_relaxed);
    m_activeChannelMask.store(mask, std::memory_order_relaxed);
}

Sf2Status SynthEngine::getStatus() const {
    std::lock_guard<std::mutex> lock(m_statusMutex);
    return m_status;
}

int SynthEngine::activeVoiceCount() const {
    return m_activeVoices.load(std::memory_order_relaxed);
}

uint16_t SynthEngine::activeChannelMask() const {
    return m_activeChannelMask.load(std::memory_order_relaxed);
}

} // namespace SuperSimpleSF2
