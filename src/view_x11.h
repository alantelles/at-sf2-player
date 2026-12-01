#pragma once

#include "plugin_ids.h"
#include "pluginterfaces/gui/iplugview.h"

#include <X11/Xlib.h>
#include <cairo/cairo.h>

#include <array>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace SuperSimpleSF2 {

class Controller;
struct Sf2Status;

class X11View : public Steinberg::IPlugView,
                public Steinberg::Linux::IEventHandler,
                public Steinberg::Linux::ITimerHandler {
public:
    explicit X11View(Controller* controller);
    virtual ~X11View();

    // FUnknown
    DECLARE_FUNKNOWN_METHODS

    // IPlugView
    Steinberg::tresult PLUGIN_API isPlatformTypeSupported(Steinberg::FIDString type) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API attached(void* parent, Steinberg::FIDString type) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API removed() SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onWheel(float distance) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onKeyDown(Steinberg::char16 key, Steinberg::int16 keyCode,
                                            Steinberg::int16 modifiers) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onKeyUp(Steinberg::char16 key, Steinberg::int16 keyCode,
                                          Steinberg::int16 modifiers) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getSize(Steinberg::ViewRect* size) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onSize(Steinberg::ViewRect* newSize) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API onFocus(Steinberg::TBool state) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setFrame(Steinberg::IPlugFrame* frame) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API canResize() SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API checkSizeConstraint(Steinberg::ViewRect* rect) SMTG_OVERRIDE;

    // Linux::IEventHandler
    void PLUGIN_API onFDIsSet(Steinberg::Linux::FileDescriptor fd) SMTG_OVERRIDE;

    // Linux::ITimerHandler
    void PLUGIN_API onTimer() SMTG_OVERRIDE;

    void requestRedraw();
    void detachController();

    static constexpr int kSidebarWidth = 290;
    static constexpr int kMainWidth = 700;
    static constexpr int kWidth = kSidebarWidth + kMainWidth;
    static constexpr int kHeight = 506;

private:
    struct Rect {
        double x, y, w, h;
        bool contains(double px, double py) const {
            return px >= x && px <= (x + w) && py >= y && py <= (y + h);
        }
    };

    enum class DropdownMode {
        Closed = 0,
        Bank,
        Patch,
        Search,
    };

    struct SliderSpec {
        Steinberg::Vst::ParamID paramId;
        const char* label;
        double defaultValue;
        bool isAdsr;
        bool isBipolar;
        Rect labelRect;
        Rect trackRect;
        Rect hitRect;
        Rect valueRect;
    };

    struct PickerState {
        std::mutex mutex;
        std::atomic<bool> open{false};
        std::atomic<bool> hasResult{false};
        std::string selectedPath;
        int mode = 0; // 0 = load SF2, 1 = save part preset, 2 = load part preset
    };

    void processXEvents();
    void handleButtonPress(int x, int y, unsigned int button, unsigned long timeMs);
    void handleButtonRelease(int x, int y, unsigned int button);
    void handleMotion(int x, int y);
    bool handleSearchKey(char asciiChar, int virtualKeyCode);
    void draw();
    void drawDropdown(const Sf2Status& status);

    void launchFilePicker();
    void launchSavePartDialog();
    void launchLoadPartDialog();
    void stepBank(int delta);
    void stepPatch(int delta);
    void updateScrollFromMouseY(int y, int totalItems);
    void ensureAdsrEnabledIfNeeded(const SliderSpec& spec);
    void resetTuning();
    void resetEnvelope();
    void setVelocityPoints(double x1, double y1, double x2, double y2);
    void drawSidebar(const Sf2Status& status);
    void drawSf2Browser(const Sf2Status& status);
    void drawVelocityPanel();
    void openSf2Browser();
    void selectActiveChannel(int ch);
    void copyActivePart();
    void pasteToActivePart();
    bool savePartPresetToFile(const std::string& path) const;
    bool loadPartPresetFromFile(const std::string& path);
    void applyPartValuesToActiveChannel(int presetIndex, const std::array<double, kParamsPerPart>& params);
    Steinberg::Vst::ParamID activeParam(Steinberg::Vst::ParamID localId) const {
        return makePartParamId(m_activeChannel, localId);
    }
    std::vector<const PresetEntry*> filterPresetsByQuery(const Sf2Status& status) const;
    static double sliderValueFromX(const SliderSpec& spec, int x);
    static double rackVolFromX(int x);
    static double rackPanFromX(int x);
    static const std::array<SliderSpec, 11>& sliders();

    static Rect partRowRect(int ch);
    static Rect partMuteRect(int ch);
    static Rect partSoloRect(int ch);
    static Rect partVolTrackRect(int ch);
    static Rect partVolHitRect(int ch);
    static Rect partPanTrackRect(int ch);
    static Rect partPanHitRect(int ch);
    static Rect allVolEncoderRect();
    static Rect copyPartRect();
    static Rect pastePartRect();
    static Rect savePartRect();
    static Rect loadPartRect();
    static Rect browserModalRect();
    static Rect browserCloseRect();
    static Rect browserBankPaneRect();
    static Rect browserPatchPaneRect();

    static Rect loadButtonRect();
    static Rect presetsButtonRect();
    static Rect pathLineRect();
    static Rect prevBankRect();
    static Rect bankBoxRect();
    static Rect nextBankRect();
    static Rect prevPatchRect();
    static Rect patchBoxRect();
    static Rect nextPatchRect();
    static Rect searchBoxRect();
    static Rect searchClearRect();
    static Rect activePopupRect(DropdownMode mode);
    static Rect resetTuneRect();
    static Rect portaToggleRect();
    static Rect portaModeRect();
    static Rect resetAdsrRect();
    static Rect adsrToggleRect();
    static Rect velGraphRect();
    static Rect resetVelRect();
    static Rect velPresetRect(int idx);
    static Rect insertBtnRect(int idx);

    Controller* m_controller = nullptr;
    Steinberg::IPlugFrame* m_plugFrame = nullptr;
    Steinberg::Linux::IRunLoop* m_runLoop = nullptr;

    Display* m_display = nullptr;
    Window m_window = 0;
    cairo_surface_t* m_surface = nullptr;
    cairo_t* m_cr = nullptr;
    cairo_surface_t* m_backSurface = nullptr;
    cairo_t* m_backCr = nullptr;

    bool m_attached = false;
    int m_lastMouseX = 0;
    int m_lastMouseY = 0;

    bool m_hoverButton = false;
    bool m_hoverPresetsBtn = false;
    bool m_hoverPath = false;
    bool m_pressedButton = false;
    bool m_hoverPrevBank = false;
    bool m_hoverNextBank = false;
    bool m_hoverBankBox = false;
    bool m_hoverPrevPatch = false;
    bool m_hoverNextPatch = false;
    bool m_hoverPatchBox = false;
    bool m_hoverSearchBox = false;
    bool m_hoverSearchClear = false;
    bool m_hoverResetTune = false;
    bool m_hoverPortaToggle = false;
    bool m_hoverPortaMode = false;
    bool m_hoverResetAdsr = false;
    bool m_hoverAdsrToggle = false;
    bool m_hoverResetVel = false;
    int m_hoverVelPreset = -1;
    int m_hoverInsertBtn = -1;
    int m_hoverVelPoint = -1;    // 0 = P1, 1 = P2
    int m_draggingVelPoint = -1; // 0 = P1, 1 = P2

    bool m_searchFocused = false;
    std::string m_searchQuery;
    int m_selectedSearchRow = 0;
    int m_lastSearchClickRow = -1;
    unsigned long m_lastSearchClickTime = 0;

    std::chrono::steady_clock::time_point m_lastKeyTime{};
    int m_lastKeyCodeOrChar = -1;

    DropdownMode m_dropdownMode = DropdownMode::Closed;
    int m_menuScrollOffset = 0;
    int m_hoverPopupRow = -1;
    bool m_hoverScrollbar = false;
    bool m_draggingScrollbar = false;

    struct CopiedPartBuffer {
        bool hasData = false;
        int sourceChannel = 0;
        int presetIndex = 0;
        std::array<double, kParamsPerPart> params{};
    };
    CopiedPartBuffer m_copiedPart;
    bool m_hoverCopyPart = false;
    bool m_hoverPastePart = false;
    bool m_hoverSavePart = false;
    bool m_hoverLoadPart = false;

    bool m_browserOpen = false;
    int m_browserBank = 0;
    int m_browserBankScroll = 0;
    int m_browserPatchScroll = 0;
    int m_hoverBrowserBankRow = -1;
    int m_hoverBrowserPatchRow = -1;
    bool m_hoverBrowserClose = false;
    bool m_draggingBrowserBankScroll = false;
    bool m_draggingBrowserPatchScroll = false;

    int m_hoverSliderIdx = -1;
    int m_draggingSliderIdx = -1;
    int m_activeChannel = 0;
    int m_hoverPartRow = -1;
    int m_hoverMuteCh = -1;
    int m_hoverSoloCh = -1;
    int m_hoverRackVolCh = -1;
    int m_draggingRackVolCh = -1;
    int m_hoverRackPanCh = -1;
    int m_draggingRackPanCh = -1;
    bool m_hoverAllVol = false;
    bool m_draggingAllVol = false;
    int m_allVolAnchorX = 0;
    double m_allVolDeltaDisplay = 0.0;
    std::array<double, kNumParts> m_allVolStart{};
    unsigned long m_lastClickTime = 0;

    std::atomic<bool> m_needsRedraw{false};
    std::shared_ptr<PickerState> m_pickerState;
};

} // namespace SuperSimpleSF2
