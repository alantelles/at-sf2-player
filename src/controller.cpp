#include "controller.h"
#include "view_x11.h"

#include "pluginterfaces/base/ustring.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace SuperSimpleSF2 {

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

void formatTimeSec(float sec, char* buf, size_t bufSize) {
    if (sec < 1.0f) {
        std::snprintf(buf, bufSize, "%.0f ms", sec * 1000.0f);
    } else {
        std::snprintf(buf, bufSize, "%.2f s", sec);
    }
}

void setChannelPrefixedTitle(String128 dst, int channel, const char* title) {
    char buf[128] = {};
    std::snprintf(buf, sizeof(buf), "Ch %d: %s", channel + 1, title);
    UString128(buf).copyTo(dst, 128);
}

} // namespace

Controller::Controller() {
    FUNKNOWN_CTOR
}

Controller::~Controller() {
    FUNKNOWN_DTOR
    if (m_peer) {
        m_peer->release();
        m_peer = nullptr;
    }
    if (m_componentHandler) {
        m_componentHandler->release();
        m_componentHandler = nullptr;
    }
    if (m_hostApp) {
        m_hostApp->release();
        m_hostApp = nullptr;
    }
}

IMPLEMENT_REFCOUNT(Controller)

tresult PLUGIN_API Controller::queryInterface(const TUID _iid, void** obj) {
    QUERY_INTERFACE(_iid, obj, FUnknown::iid, IEditController)
    QUERY_INTERFACE(_iid, obj, IPluginBase::iid, IEditController)
    QUERY_INTERFACE(_iid, obj, IEditController::iid, IEditController)
    QUERY_INTERFACE(_iid, obj, IMidiMapping::iid, IMidiMapping)
    QUERY_INTERFACE(_iid, obj, IConnectionPoint::iid, IConnectionPoint)
    *obj = nullptr;
    return kNoInterface;
}

tresult PLUGIN_API Controller::initialize(FUnknown* context) {
    if (m_hostApp) {
        m_hostApp->release();
        m_hostApp = nullptr;
    }
    if (context) {
        context->queryInterface(IHostApplication::iid, reinterpret_cast<void**>(&m_hostApp));
    }
    return kResultOk;
}

tresult PLUGIN_API Controller::terminate() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_activeView = nullptr;
    }
    if (m_peer) {
        m_peer->release();
        m_peer = nullptr;
    }
    if (m_componentHandler) {
        m_componentHandler->release();
        m_componentHandler = nullptr;
    }
    if (m_hostApp) {
        m_hostApp->release();
        m_hostApp = nullptr;
    }
    return kResultOk;
}

tresult PLUGIN_API Controller::setComponentState(IBStream* state) {
    PluginStateData data;
    if (!data.readFromStream(state)) return kResultFalse;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (int ch = 0; ch < kNumParts; ++ch) {
            const size_t idx = static_cast<size_t>(ch);
            const PartStateData& pd = data.parts[idx];
            PartParams& cp = m_parts[idx];

            cp.volumeNorm = pd.volumeNorm;
            cp.modWheelNorm = pd.modWheelNorm;
            cp.adsrEnabledNorm = pd.adsr.enabled ? 1.0 : 0.0;
            cp.attackNorm = pd.adsr.attackNorm;
            cp.decayNorm = pd.adsr.decayNorm;
            cp.sustainLevelNorm = pd.adsr.sustainNorm;
            cp.releaseNorm = pd.adsr.releaseNorm;
            cp.coarseTuneNorm = pd.coarseTuneNorm;
            cp.fineTuneNorm = pd.fineTuneNorm;
            cp.portaEnabledNorm = pd.portamento.enabled ? 1.0 : 0.0;
            cp.portaModeNorm = pd.portamento.legato ? 1.0 : 0.0;
            cp.glideTimeNorm = pd.portamento.glideNorm;
            cp.velP1X = pd.velocityCurve.p1x;
            cp.velP1Y = pd.velocityCurve.p1y;
            cp.velP2X = pd.velocityCurve.p2x;
            cp.velP2Y = pd.velocityCurve.p2y;
            cp.muteNorm = pd.muted ? 1.0 : 0.0;
            cp.soloNorm = pd.soloed ? 1.0 : 0.0;
            cp.reverbSendNorm = pd.reverbSendNorm;
            cp.chorusSendNorm = pd.chorusSendNorm;
            cp.insertBusNorm = insertBusToNorm(pd.insertBus);
            cp.panNorm = pd.panNorm;
            m_status.selectedPresetIndices[idx] = pd.selectedPresetIndex;
        }
        if (m_status.path != data.sf2Path) {
            m_status.path = data.sf2Path;
            m_status.loaded = false;
            m_status.loading = !data.sf2Path.empty();
            m_status.presets.clear();
            m_status.error.clear();
            for (auto& w : m_status.warnings) w.clear();
        }
    }
    notifyView();
    return kResultOk;
}

tresult PLUGIN_API Controller::setState(IBStream* /*state*/) {
    return kResultOk;
}

tresult PLUGIN_API Controller::getState(IBStream* /*state*/) {
    return kResultOk;
}

int32 PLUGIN_API Controller::getParameterCount() {
    return kNumParts * kParamsPerPart;
}

tresult PLUGIN_API Controller::getParameterInfo(int32 paramIndex, ParameterInfo& info) {
    if (paramIndex < 0 || paramIndex >= kNumParts * kParamsPerPart) {
        return kInvalidArgument;
    }

    const int ch = paramIndex / kParamsPerPart;
    const ParamID localId = static_cast<ParamID>(paramIndex % kParamsPerPart);

    std::memset(&info, 0, sizeof(info));
    info.id = makePartParamId(ch, localId);

    switch (localId) {
        case kParamVolume:
            setChannelPrefixedTitle(info.title, ch, "Volume");
            UString128("Vol").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultVolumeNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamPitchBend:
            setChannelPrefixedTitle(info.title, ch, "Pitch Bend");
            UString128("Pitch").copyTo(info.shortTitle, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultPitchBendNorm;
            info.flags = ParameterInfo::kNoFlags;
            return kResultOk;
        case kParamSustain:
            setChannelPrefixedTitle(info.title, ch, "Sustain Pedal");
            UString128("Pedal").copyTo(info.shortTitle, 128);
            info.stepCount = 1;
            info.defaultNormalizedValue = kDefaultSustainNorm;
            info.flags = ParameterInfo::kNoFlags;
            return kResultOk;
        case kParamModWheel:
            setChannelPrefixedTitle(info.title, ch, "Modulation");
            UString128("Mod").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultModWheelNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamAdsrEnabled:
            setChannelPrefixedTitle(info.title, ch, "ADSR Override");
            UString128("ADSR").copyTo(info.shortTitle, 128);
            info.stepCount = 1;
            info.defaultNormalizedValue = kDefaultAdsrEnabledNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamAttack:
            setChannelPrefixedTitle(info.title, ch, "Attack");
            UString128("Atk").copyTo(info.shortTitle, 128);
            UString128("s").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultAttackNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamDecay:
            setChannelPrefixedTitle(info.title, ch, "Decay");
            UString128("Dec").copyTo(info.shortTitle, 128);
            UString128("s").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultDecayNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamSustainLevel:
            setChannelPrefixedTitle(info.title, ch, "Sustain");
            UString128("Sus").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultSustainLevelNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamRelease:
            setChannelPrefixedTitle(info.title, ch, "Release");
            UString128("Rel").copyTo(info.shortTitle, 128);
            UString128("s").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultReleaseNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamCoarseTune:
            setChannelPrefixedTitle(info.title, ch, "Coarse Tune");
            UString128("Coarse").copyTo(info.shortTitle, 128);
            UString128("st").copyTo(info.units, 128);
            info.stepCount = 48;
            info.defaultNormalizedValue = kDefaultCoarseTuneNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamFineTune:
            setChannelPrefixedTitle(info.title, ch, "Fine Tune");
            UString128("Fine").copyTo(info.shortTitle, 128);
            UString128("ct").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultFineTuneNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamPortamentoEnabled:
            setChannelPrefixedTitle(info.title, ch, "Portamento");
            UString128("Porta").copyTo(info.shortTitle, 128);
            info.stepCount = 1;
            info.defaultNormalizedValue = kDefaultPortamentoEnabledNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamPortamentoMode:
            setChannelPrefixedTitle(info.title, ch, "Glide Mode");
            UString128("Mode").copyTo(info.shortTitle, 128);
            info.stepCount = 1;
            info.defaultNormalizedValue = kDefaultPortamentoModeNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamGlideTime:
            setChannelPrefixedTitle(info.title, ch, "Glide Time");
            UString128("Glide").copyTo(info.shortTitle, 128);
            UString128("s").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultGlideTimeNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamVelP1X:
            setChannelPrefixedTitle(info.title, ch, "Vel P1 In");
            UString128("VP1X").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultVelP1X;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamVelP1Y:
            setChannelPrefixedTitle(info.title, ch, "Vel P1 Out");
            UString128("VP1Y").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultVelP1Y;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamVelP2X:
            setChannelPrefixedTitle(info.title, ch, "Vel P2 In");
            UString128("VP2X").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultVelP2X;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamVelP2Y:
            setChannelPrefixedTitle(info.title, ch, "Vel P2 Out");
            UString128("VP2Y").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultVelP2Y;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamMute:
            setChannelPrefixedTitle(info.title, ch, "Mute");
            UString128("Mute").copyTo(info.shortTitle, 128);
            info.stepCount = 1;
            info.defaultNormalizedValue = kDefaultMuteNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamSolo:
            setChannelPrefixedTitle(info.title, ch, "Solo");
            UString128("Solo").copyTo(info.shortTitle, 128);
            info.stepCount = 1;
            info.defaultNormalizedValue = kDefaultSoloNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamReverbSend:
            setChannelPrefixedTitle(info.title, ch, "Reverb Send");
            UString128("Rev").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultReverbSendNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamChorusSend:
            setChannelPrefixedTitle(info.title, ch, "Chorus Send");
            UString128("Cho").copyTo(info.shortTitle, 128);
            UString128("%").copyTo(info.units, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultChorusSendNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamInsertBus:
            setChannelPrefixedTitle(info.title, ch, "Insert Out");
            UString128("Ins").copyTo(info.shortTitle, 128);
            info.stepCount = kNumInsertBuses;
            info.defaultNormalizedValue = kDefaultInsertBusNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        case kParamPan:
            setChannelPrefixedTitle(info.title, ch, "Pan");
            UString128("Pan").copyTo(info.shortTitle, 128);
            info.stepCount = 0;
            info.defaultNormalizedValue = kDefaultPanNorm;
            info.flags = ParameterInfo::kCanAutomate;
            return kResultOk;
        default:
            return kInvalidArgument;
    }
}

tresult PLUGIN_API Controller::getParamStringByValue(ParamID id, ParamValue valueNormalized, String128 string) {
    if (!isValidPartParamId(id)) return kInvalidArgument;
    char buf[64] = {};
    switch (paramLocalId(id)) {
        case kParamVolume:
        case kParamModWheel:
        case kParamSustainLevel:
        case kParamReverbSend:
        case kParamChorusSend:
        case kParamVelP1X:
        case kParamVelP1Y:
        case kParamVelP2X:
        case kParamVelP2Y:
            std::snprintf(buf, sizeof(buf), "%.0f%%", valueNormalized * 100.0);
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        case kParamPitchBend:
            std::snprintf(buf, sizeof(buf), "%+.2f", (valueNormalized - 0.5) * 2.0);
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        case kParamSustain:
        case kParamAdsrEnabled:
        case kParamPortamentoEnabled:
        case kParamMute:
        case kParamSolo:
            UString128(valueNormalized >= 0.5 ? "On" : "Off").copyTo(string, 128);
            return kResultOk;
        case kParamAttack:
            formatTimeSec(attackNormToSec(valueNormalized), buf, sizeof(buf));
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        case kParamDecay:
            formatTimeSec(decayNormToSec(valueNormalized), buf, sizeof(buf));
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        case kParamRelease:
            formatTimeSec(releaseNormToSec(valueNormalized), buf, sizeof(buf));
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        case kParamCoarseTune: {
            const int st = coarseNormToSemitones(valueNormalized);
            std::snprintf(buf, sizeof(buf), "%+d st", st);
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        }
        case kParamFineTune: {
            const float ct = fineNormToCents(valueNormalized);
            std::snprintf(buf, sizeof(buf), "%+.0f ct", ct);
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        }
        case kParamPortamentoMode:
            UString128(valueNormalized >= 0.5 ? "Legato" : "Retrigger").copyTo(string, 128);
            return kResultOk;
        case kParamGlideTime:
            formatTimeSec(glideNormToSec(valueNormalized), buf, sizeof(buf));
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        case kParamInsertBus: {
            const int bus = insertBusFromNorm(valueNormalized);
            if (bus == 0) std::snprintf(buf, sizeof(buf), "Main");
            else std::snprintf(buf, sizeof(buf), "Insert %d", bus);
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        }
        case kParamPan: {
            const int pct = static_cast<int>(std::lround((valueNormalized - 0.5) * 200.0));
            if (pct == 0) std::snprintf(buf, sizeof(buf), "C");
            else if (pct < 0) std::snprintf(buf, sizeof(buf), "L%d", -pct);
            else std::snprintf(buf, sizeof(buf), "R%d", pct);
            UString128(buf).copyTo(string, 128);
            return kResultOk;
        }
        default:
            return kInvalidArgument;
    }
}

tresult PLUGIN_API Controller::getParamValueByString(ParamID id, TChar* string, ParamValue& valueNormalized) {
    if (!string || !isValidPartParamId(id)) return kInvalidArgument;
    UString wrapper(string, 128);
    double val = 0.0;
    const ParamID localId = paramLocalId(id);
    if ((localId == kParamVolume || localId == kParamModWheel || localId == kParamSustainLevel ||
         localId == kParamReverbSend || localId == kParamChorusSend) &&
        wrapper.scanFloat(val)) {
        valueNormalized = std::clamp(val / 100.0, 0.0, 1.0);
        return kResultOk;
    }
    return kResultFalse;
}

ParamValue PLUGIN_API Controller::normalizedParamToPlain(ParamID id, ParamValue valueNormalized) {
    if (!isValidPartParamId(id)) return valueNormalized;
    switch (paramLocalId(id)) {
        case kParamVolume:
        case kParamModWheel:
        case kParamSustainLevel:
        case kParamReverbSend:
        case kParamChorusSend:
            return valueNormalized * 100.0;
        case kParamPitchBend:
            return (valueNormalized - 0.5) * 2.0;
        case kParamAttack:
            return attackNormToSec(valueNormalized);
        case kParamDecay:
            return decayNormToSec(valueNormalized);
        case kParamRelease:
            return releaseNormToSec(valueNormalized);
        case kParamCoarseTune:
            return static_cast<ParamValue>(coarseNormToSemitones(valueNormalized));
        case kParamFineTune:
            return static_cast<ParamValue>(fineNormToCents(valueNormalized));
        case kParamGlideTime:
            return glideNormToSec(valueNormalized);
        case kParamInsertBus:
            return static_cast<ParamValue>(insertBusFromNorm(valueNormalized));
        case kParamPan:
            return (valueNormalized - 0.5) * 200.0;
        default:
            return valueNormalized;
    }
}

ParamValue PLUGIN_API Controller::plainParamToNormalized(ParamID id, ParamValue plainValue) {
    if (!isValidPartParamId(id)) return std::clamp(plainValue, 0.0, 1.0);
    switch (paramLocalId(id)) {
        case kParamVolume:
        case kParamModWheel:
        case kParamSustainLevel:
        case kParamReverbSend:
        case kParamChorusSend:
            return std::clamp(plainValue / 100.0, 0.0, 1.0);
        case kParamPitchBend:
            return std::clamp((plainValue * 0.5) + 0.5, 0.0, 1.0);
        case kParamAttack:
            return std::cbrt(std::clamp((plainValue - 0.002) / 2.998, 0.0, 1.0));
        case kParamDecay:
            return std::cbrt(std::clamp((plainValue - 0.010) / 4.990, 0.0, 1.0));
        case kParamRelease:
            return std::cbrt(std::clamp((plainValue - 0.012) / 4.988, 0.0, 1.0));
        case kParamCoarseTune:
            return std::clamp((plainValue + 24.0) / 48.0, 0.0, 1.0);
        case kParamFineTune:
            return std::clamp((plainValue + 100.0) / 200.0, 0.0, 1.0);
        case kParamGlideTime:
            return std::cbrt(std::clamp((plainValue - 0.005) / 1.995, 0.0, 1.0));
        case kParamInsertBus:
            return insertBusToNorm(static_cast<int>(std::lround(plainValue)));
        case kParamPan:
            return std::clamp((plainValue / 200.0) + 0.5, 0.0, 1.0);
        default:
            return std::clamp(plainValue, 0.0, 1.0);
    }
}

ParamValue PLUGIN_API Controller::getParamNormalized(ParamID id) {
    if (!isValidPartParamId(id)) return 0.0;
    const int ch = paramChannel(id);
    std::lock_guard<std::mutex> lock(m_mutex);
    const PartParams& cp = m_parts[static_cast<size_t>(ch)];
    switch (paramLocalId(id)) {
        case kParamVolume: return cp.volumeNorm;
        case kParamPitchBend: return cp.pitchBendNorm;
        case kParamSustain: return cp.sustainNorm;
        case kParamModWheel: return cp.modWheelNorm;
        case kParamAdsrEnabled: return cp.adsrEnabledNorm;
        case kParamAttack: return cp.attackNorm;
        case kParamDecay: return cp.decayNorm;
        case kParamSustainLevel: return cp.sustainLevelNorm;
        case kParamRelease: return cp.releaseNorm;
        case kParamCoarseTune: return cp.coarseTuneNorm;
        case kParamFineTune: return cp.fineTuneNorm;
        case kParamPortamentoEnabled: return cp.portaEnabledNorm;
        case kParamPortamentoMode: return cp.portaModeNorm;
        case kParamGlideTime: return cp.glideTimeNorm;
        case kParamVelP1X: return cp.velP1X;
        case kParamVelP1Y: return cp.velP1Y;
        case kParamVelP2X: return cp.velP2X;
        case kParamVelP2Y: return cp.velP2Y;
        case kParamMute: return cp.muteNorm;
        case kParamSolo: return cp.soloNorm;
        case kParamReverbSend: return cp.reverbSendNorm;
        case kParamChorusSend: return cp.chorusSendNorm;
        case kParamInsertBus: return cp.insertBusNorm;
        case kParamPan: return cp.panNorm;
        default: return 0.0;
    }
}

tresult PLUGIN_API Controller::setParamNormalized(ParamID id, ParamValue value) {
    if (!isValidPartParamId(id)) return kInvalidArgument;
    value = std::clamp(value, 0.0, 1.0);
    const int ch = paramChannel(id);

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        PartParams& cp = m_parts[static_cast<size_t>(ch)];
        switch (paramLocalId(id)) {
            case kParamVolume: cp.volumeNorm = value; break;
            case kParamPitchBend: cp.pitchBendNorm = value; break;
            case kParamSustain: cp.sustainNorm = value; break;
            case kParamModWheel: cp.modWheelNorm = value; break;
            case kParamAdsrEnabled: cp.adsrEnabledNorm = value; break;
            case kParamAttack: cp.attackNorm = value; break;
            case kParamDecay: cp.decayNorm = value; break;
            case kParamSustainLevel: cp.sustainLevelNorm = value; break;
            case kParamRelease: cp.releaseNorm = value; break;
            case kParamCoarseTune: cp.coarseTuneNorm = value; break;
            case kParamFineTune: cp.fineTuneNorm = value; break;
            case kParamPortamentoEnabled: cp.portaEnabledNorm = value; break;
            case kParamPortamentoMode: cp.portaModeNorm = value; break;
            case kParamGlideTime: cp.glideTimeNorm = value; break;
            case kParamVelP1X: cp.velP1X = value; break;
            case kParamVelP1Y: cp.velP1Y = value; break;
            case kParamVelP2X: cp.velP2X = value; break;
            case kParamVelP2Y: cp.velP2Y = value; break;
            case kParamMute: cp.muteNorm = value; break;
            case kParamSolo: cp.soloNorm = value; break;
            case kParamReverbSend: cp.reverbSendNorm = value; break;
            case kParamChorusSend: cp.chorusSendNorm = value; break;
            case kParamInsertBus: cp.insertBusNorm = value; break;
            case kParamPan: cp.panNorm = value; break;
            default: return kInvalidArgument;
        }
    }
    notifyView();
    return kResultOk;
}

tresult PLUGIN_API Controller::setComponentHandler(IComponentHandler* handler) {
    if (m_componentHandler) {
        m_componentHandler->release();
        m_componentHandler = nullptr;
    }
    m_componentHandler = handler;
    if (m_componentHandler) {
        m_componentHandler->addRef();
    }
    return kResultOk;
}

IPlugView* PLUGIN_API Controller::createView(FIDString name) {
    if (name && std::strcmp(name, ViewType::kEditor) == 0) {
        auto* view = new X11View(this);
        std::lock_guard<std::mutex> lock(m_mutex);
        m_activeView = view;
        return view;
    }
    return nullptr;
}

tresult PLUGIN_API Controller::getMidiControllerAssignment(int32 busIndex, int16 channel,
                                                         CtrlNumber midiControllerNumber,
                                                         ParamID& id) {
    if (busIndex != 0) return kResultFalse;
    if (channel < 0 || channel >= kNumParts) return kResultFalse;

    ParamID localId = 0;
    if (midiControllerNumber == kCtrlVolume) localId = kParamVolume;
    else if (midiControllerNumber == kPitchBend) localId = kParamPitchBend;
    else if (midiControllerNumber == kCtrlSustainOnOff) localId = kParamSustain;
    else if (midiControllerNumber == kCtrlModWheel) localId = kParamModWheel;
    else if (midiControllerNumber == kCtrlPortaOnOff) localId = kParamPortamentoEnabled;
    else if (midiControllerNumber == kCtrlPortaTime) localId = kParamGlideTime;
    else if (midiControllerNumber == kCtrlEff1Depth) localId = kParamReverbSend;
    else if (midiControllerNumber == kCtrlEff3Depth) localId = kParamChorusSend;
    else if (midiControllerNumber == kCtrlPan) localId = kParamPan;
    else return kResultFalse;

    id = makePartParamId(channel, localId);
    return kResultTrue;
}

tresult PLUGIN_API Controller::connect(IConnectionPoint* other) {
    if (!other) return kInvalidArgument;
    if (m_peer) m_peer->release();
    m_peer = other;
    m_peer->addRef();
    return kResultOk;
}

tresult PLUGIN_API Controller::disconnect(IConnectionPoint* other) {
    if (m_peer && (!other || m_peer == other)) {
        m_peer->release();
        m_peer = nullptr;
        return kResultOk;
    }
    return kResultFalse;
}

tresult PLUGIN_API Controller::notify(IMessage* message) {
    if (!message) return kInvalidArgument;
    const char* msgId = message->getMessageID();
    if (!msgId || std::strcmp(msgId, kMsgSf2Status) != 0) return kResultFalse;

    IAttributeList* attrs = message->getAttributes();
    if (!attrs) return kResultFalse;

    Sf2Status next;
    int64 loaded = 0;
    int64 presetCount = 0;
    if (attrs->getInt(kAttrLoaded, loaded) == kResultOk) {
        next.loaded = (loaded != 0);
    }
    if (attrs->getInt(kAttrPresetCount, presetCount) == kResultOk) {
        next.presetCount = static_cast<int>(presetCount);
    }

    const void* raw = nullptr;
    uint32 size = 0;
    if (attrs->getBinary(kAttrPath, raw, size) == kResultOk && raw && size > 0) {
        next.path.assign(static_cast<const char*>(raw), size);
    }
    if (attrs->getBinary(kAttrPresetBlob, raw, size) == kResultOk && raw && size > 0) {
        next.presets = deserializePresetList(raw, size);
    }
    if (attrs->getBinary(kAttrPartPresetsBlob, raw, size) == kResultOk && raw && size > 0) {
        next.selectedPresetIndices = deserializePartPresets(raw, size);
    }
    if (attrs->getBinary(kAttrPartWarningsBlob, raw, size) == kResultOk && raw && size > 0) {
        next.warnings = deserializePartWarnings(raw, size);
    }
    if (attrs->getBinary(kAttrError, raw, size) == kResultOk && raw && size > 0) {
        next.error.assign(static_cast<const char*>(raw), size);
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status = std::move(next);
    }
    notifyView();
    return kResultOk;
}

void Controller::beginParamEdit(ParamID id) {
    if (m_componentHandler) {
        m_componentHandler->beginEdit(id);
    }
}

void Controller::setParamFromView(ParamID id, double valueNormalized) {
    valueNormalized = std::clamp(valueNormalized, 0.0, 1.0);
    setParamNormalized(id, valueNormalized);
    if (m_componentHandler) {
        m_componentHandler->performEdit(id, valueNormalized);
    }
}

void Controller::endParamEdit(ParamID id) {
    if (m_componentHandler) {
        m_componentHandler->endEdit(id);
    }
}

void Controller::requestLoadSf2(const std::string& path) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_status.path = path;
        m_status.loading = true;
        m_status.loaded = false;
        m_status.selectedPresetIndices.fill(0);
        m_status.presets.clear();
        m_status.error.clear();
        for (auto& w : m_status.warnings) w.clear();
    }
    notifyView();

    if (m_peer && m_hostApp) {
        if (IMessage* msg = allocateMessage(m_hostApp)) {
            msg->setMessageID(kMsgLoadSf2);
            if (IAttributeList* attrs = msg->getAttributes()) {
                attrs->setBinary(kAttrPath, path.data(), static_cast<uint32>(path.size()));
            }
            m_peer->notify(msg);
            msg->release();
        }
    }
    markHostDirty();
}

void Controller::requestSelectPreset(int channel, int presetIndex) {
    if (channel < 0 || channel >= kNumParts) return;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_status.presetCount > 0) {
            presetIndex = std::clamp(presetIndex, 0, m_status.presetCount - 1);
        } else {
            presetIndex = 0;
        }
        m_status.selectedPresetIndices[static_cast<size_t>(channel)] = presetIndex;
        m_status.warnings[static_cast<size_t>(channel)].clear();
    }
    notifyView();

    if (m_peer && m_hostApp) {
        if (IMessage* msg = allocateMessage(m_hostApp)) {
            msg->setMessageID(kMsgSelectPreset);
            if (IAttributeList* attrs = msg->getAttributes()) {
                attrs->setInt(kAttrChannel, channel);
                attrs->setInt(kAttrPresetIndex, presetIndex);
            }
            m_peer->notify(msg);
            msg->release();
        }
    }
    markHostDirty();
}

void Controller::markHostDirty() {
    if (!m_componentHandler) return;
    IComponentHandler2* handler2 = nullptr;
    if (m_componentHandler->queryInterface(IComponentHandler2::iid, reinterpret_cast<void**>(&handler2)) == kResultOk &&
        handler2) {
        handler2->setDirty(1);
        handler2->release();
    }
}

Sf2Status Controller::getUiStatus() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_status;
}

void Controller::detachView(X11View* view) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_activeView == view) {
        m_activeView = nullptr;
    }
}

void Controller::notifyView() {
    X11View* view = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        view = m_activeView;
    }
    if (view) {
        view->requestRedraw();
    }
}

} // namespace SuperSimpleSF2
