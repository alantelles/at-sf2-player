#include "view_x11.h"
#include "controller.h"

#include "pluginterfaces/base/keycodes.h"

#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cairo/cairo-xlib.h>
#include <pango/pangocairo.h>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <thread>
#include <vector>

#ifndef PLUGIN_VERSION
#define PLUGIN_VERSION "1.0.0"
#endif

namespace SuperSimpleSF2 {

using namespace Steinberg;
using namespace Steinberg::Vst;

namespace {

constexpr int kPopupMaxVisibleRows = 9;
constexpr double kPopupRowHeight = 22.0;
constexpr double kSearchHeaderHeight = 24.0;
constexpr double kScrollbarWidth = 14.0;

void drawRoundedRect(cairo_t* cr, double x, double y, double w, double h, double r) {
    const double pi = 3.14159265358979323846;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -pi / 2.0, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, pi / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, pi / 2.0, pi);
    cairo_arc(cr, x + r, y + r, r, pi, 3.0 * pi / 2.0);
    cairo_close_path(cr);
}

void drawText(cairo_t* cr, const char* text, double x, double y, double maxW,
              const char* fontDescStr, double r, double g, double b, double a,
              PangoAlignment align = PANGO_ALIGN_LEFT,
              PangoEllipsizeMode ellipsize = PANGO_ELLIPSIZE_NONE) {
    PangoLayout* layout = pango_cairo_create_layout(cr);
    PangoFontDescription* desc = pango_font_description_from_string(fontDescStr);
    pango_layout_set_font_description(layout, desc);
    pango_font_description_free(desc);

    pango_layout_set_text(layout, text ? text : "", -1);
    if (maxW > 0.0) {
        pango_layout_set_width(layout, static_cast<int>(maxW * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, ellipsize);
    }
    pango_layout_set_alignment(layout, align);

    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    cairo_new_path(cr);
    cairo_restore(cr);

    g_object_unref(layout);
}

std::string basenameOf(const std::string& path) {
    if (path.empty()) return "";
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos) return path;
    return path.substr(slash + 1);
}

std::string dirnameWithTrailingSlash(const std::string& path) {
    if (path.empty()) return "";
    const auto slash = path.find_last_of('/');
    if (slash == std::string::npos) return "";
    return path.substr(0, slash + 1);
}

bool containsCaseInsensitive(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        });
    return it != haystack.end();
}

std::vector<int> collectBanks(const Sf2Status& status) {
    std::vector<int> banks;
    for (const auto& p : status.presets) {
        if (std::find(banks.begin(), banks.end(), p.bank) == banks.end()) {
            banks.push_back(p.bank);
        }
    }
    std::sort(banks.begin(), banks.end());
    return banks;
}

std::vector<const PresetEntry*> collectPatchesInBank(const Sf2Status& status, int bank) {
    std::vector<const PresetEntry*> patches;
    for (const auto& p : status.presets) {
        if (p.bank == bank) {
            patches.push_back(&p);
        }
    }
    std::sort(patches.begin(), patches.end(), [](const PresetEntry* a, const PresetEntry* b) {
        if (a->program != b->program) return a->program < b->program;
        return a->index < b->index;
    });
    return patches;
}

int currentSelectedBank(const Sf2Status& status, int channel) {
    if (status.presets.empty()) return 0;
    const int rawIdx = status.selectedPresetIndices[static_cast<size_t>(std::clamp(channel, 0, kNumParts - 1))];
    const int idx = std::clamp(rawIdx, 0, static_cast<int>(status.presets.size()) - 1);
    return status.presets[static_cast<size_t>(idx)].bank;
}

std::string formatPatchEntry(const PresetEntry& p) {
    char buf[300] = {};
    std::snprintf(buf, sizeof(buf), "%03d  %s", p.program, p.name.c_str());
    return buf;
}

std::string formatBankLabel(int bank) {
    char buf[64] = {};
    if (bank == 128) {
        std::snprintf(buf, sizeof(buf), "128 (Drums)");
    } else {
        std::snprintf(buf, sizeof(buf), "Bank %03d", bank);
    }
    return buf;
}

void formatSliderValue(ParamID id, double norm, char* buf, size_t size) {
    switch (id) {
        case kParamVolume:
        case kParamModWheel:
        case kParamSustainLevel:
        case kParamReverbSend:
        case kParamChorusSend:
            std::snprintf(buf, size, "%.0f%%", norm * 100.0);
            break;
        case kParamCoarseTune: {
            const int st = coarseNormToSemitones(norm);
            std::snprintf(buf, size, "%+d st", st);
            break;
        }
        case kParamFineTune: {
            const int ct = static_cast<int>(std::lround(fineNormToCents(norm)));
            std::snprintf(buf, size, "%+d ct", ct);
            break;
        }
        case kParamAttack: {
            const float sec = attackNormToSec(norm);
            if (sec < 1.0f) std::snprintf(buf, size, "%.0f ms", sec * 1000.0f);
            else std::snprintf(buf, size, "%.2f s", sec);
            break;
        }
        case kParamDecay: {
            const float sec = decayNormToSec(norm);
            if (sec < 1.0f) std::snprintf(buf, size, "%.0f ms", sec * 1000.0f);
            else std::snprintf(buf, size, "%.2f s", sec);
            break;
        }
        case kParamRelease: {
            const float sec = releaseNormToSec(norm);
            if (sec < 1.0f) std::snprintf(buf, size, "%.0f ms", sec * 1000.0f);
            else std::snprintf(buf, size, "%.2f s", sec);
            break;
        }
        case kParamGlideTime: {
            const float sec = glideNormToSec(norm);
            if (sec < 1.0f) std::snprintf(buf, size, "%.0f ms", sec * 1000.0f);
            else std::snprintf(buf, size, "%.2f s", sec);
            break;
        }
        default:
            std::snprintf(buf, size, "%.2f", norm);
            break;
    }
}


std::string runDialogCommand(const std::vector<const char*>& argv) {
    int pipefd[2];
    if (pipe(pipefd) != 0) return "";

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return "";
    }

    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        execvp(argv[0], const_cast<char* const*>(argv.data()));
        _exit(127);
    }

    close(pipefd[1]);
    std::string output;
    char buf[512];
    ssize_t n = 0;
    while ((n = read(pipefd[0], buf, sizeof(buf))) > 0) {
        output.append(buf, static_cast<size_t>(n));
    }
    close(pipefd[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        return "";
    }
    while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) {
        output.pop_back();
    }
    return output;
}

std::string openSf2FileDialogBlocking(const std::string& initialDir) {
    std::vector<const char*> zenityArgs = {
        "zenity",
        "--file-selection",
        "--title=Select SoundFont (.sf2)",
        "--file-filter=SoundFont2 (*.sf2 *.SF2) | *.sf2 *.SF2",
        "--file-filter=All files | *"
    };
    std::string filenameArg;
    if (!initialDir.empty()) {
        filenameArg = "--filename=" + initialDir;
        zenityArgs.push_back(filenameArg.c_str());
    }
    zenityArgs.push_back(nullptr);

    std::string chosen = runDialogCommand(zenityArgs);
    if (!chosen.empty()) return chosen;

    if (access("/usr/bin/zenity", X_OK) != 0) {
        const char* startDir = initialDir.empty() ? "." : initialDir.c_str();
        std::vector<const char*> kdialogArgs = {
            "kdialog",
            "--getopenfilename",
            startDir,
            "*.sf2 *.SF2 |SoundFont2 (*.sf2)",
            nullptr
        };
        chosen = runDialogCommand(kdialogArgs);
    }
    return chosen;
}

std::string partFileDialogBlocking(bool save, const std::string& defaultName) {
    std::vector<const char*> zenityArgs = {
        "zenity",
        "--file-selection",
    };
    if (save) {
        zenityArgs.push_back("--save");
        zenityArgs.push_back("--confirm-overwrite");
        zenityArgs.push_back("--title=Save Part Preset (.sf2part)");
    } else {
        zenityArgs.push_back("--title=Load Part Preset (.sf2part)");
    }
    zenityArgs.push_back("--file-filter=AT SF2 Part (*.sf2part) | *.sf2part");
    zenityArgs.push_back("--file-filter=All files | *");
    std::string filenameArg;
    if (save && !defaultName.empty()) {
        filenameArg = "--filename=" + defaultName;
        zenityArgs.push_back(filenameArg.c_str());
    }
    zenityArgs.push_back(nullptr);

    std::string chosen = runDialogCommand(zenityArgs);
    if (!chosen.empty()) {
        if (save && chosen.find('.') == std::string::npos) {
            chosen += ".sf2part";
        }
        return chosen;
    }

    if (access("/usr/bin/zenity", X_OK) != 0) {
        std::vector<const char*> kdialogArgs = {
            "kdialog",
            save ? "--getsavefilename" : "--getopenfilename",
            save && !defaultName.empty() ? defaultName.c_str() : ".",
            "*.sf2part |AT SF2 Part (*.sf2part)",
            nullptr
        };
        chosen = runDialogCommand(kdialogArgs);
        if (save && !chosen.empty() && chosen.find('.') == std::string::npos) {
            chosen += ".sf2part";
        }
    }
    return chosen;
}

} // namespace

X11View::X11View(Controller* controller)
    : m_controller(controller), m_pickerState(std::make_shared<PickerState>()) {
    FUNKNOWN_CTOR
}

X11View::~X11View() {
    FUNKNOWN_DTOR
    removed();
    if (m_controller) {
        m_controller->detachView(this);
        m_controller = nullptr;
    }
    if (m_plugFrame) {
        m_plugFrame->release();
        m_plugFrame = nullptr;
    }
}


IMPLEMENT_REFCOUNT(X11View)

tresult PLUGIN_API X11View::queryInterface(const TUID _iid, void** obj) {
    QUERY_INTERFACE(_iid, obj, FUnknown::iid, IPlugView)
    QUERY_INTERFACE(_iid, obj, IPlugView::iid, IPlugView)
    QUERY_INTERFACE(_iid, obj, Linux::IEventHandler::iid, Linux::IEventHandler)
    QUERY_INTERFACE(_iid, obj, Linux::ITimerHandler::iid, Linux::ITimerHandler)
    *obj = nullptr;
    return kNoInterface;
}

tresult PLUGIN_API X11View::isPlatformTypeSupported(FIDString type) {
    if (type && std::strcmp(type, kPlatformTypeX11EmbedWindowID) == 0) {
        return kResultTrue;
    }
    return kResultFalse;
}

tresult PLUGIN_API X11View::attached(void* parent, FIDString type) {
    if (!parent || !type || std::strcmp(type, kPlatformTypeX11EmbedWindowID) != 0) {
        return kResultFalse;
    }
    if (m_attached) {
        removed();
    }

    m_display = XOpenDisplay(nullptr);
    if (!m_display) {
        return kResultFalse;
    }

    const Window parentWin = static_cast<Window>(reinterpret_cast<uintptr_t>(parent));
    const int screen = DefaultScreen(m_display);

    XSetWindowAttributes attrs;
    std::memset(&attrs, 0, sizeof(attrs));
    attrs.background_pixel = 0x181B22;
    attrs.event_mask = ExposureMask | ButtonPressMask | ButtonReleaseMask |
                       PointerMotionMask | LeaveWindowMask | StructureNotifyMask | KeyPressMask;

    m_window = XCreateWindow(
        m_display, parentWin, 0, 0, kWidth, kHeight, 0,
        CopyFromParent, InputOutput, CopyFromParent,
        CWBackPixel | CWEventMask, &attrs);

    if (!m_window) {
        XCloseDisplay(m_display);
        m_display = nullptr;
        return kResultFalse;
    }

    XMapWindow(m_display, m_window);
    XFlush(m_display);

    m_surface = cairo_xlib_surface_create(
        m_display, m_window, DefaultVisual(m_display, screen), kWidth, kHeight);
    m_cr = cairo_create(m_surface);
    m_backSurface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, kWidth, kHeight);
    m_backCr = cairo_create(m_backSurface);

    if (m_plugFrame) {
        m_plugFrame->queryInterface(Linux::IRunLoop::iid, reinterpret_cast<void**>(&m_runLoop));
        if (m_runLoop) {
            m_runLoop->registerEventHandler(this, ConnectionNumber(m_display));
            m_runLoop->registerTimer(this, 50);
        }
    }

    m_attached = true;
    draw();
    return kResultOk;
}

tresult PLUGIN_API X11View::removed() {
    if (!m_attached) {
        return kResultOk;
    }
    m_attached = false;

    if (m_runLoop) {
        m_runLoop->unregisterTimer(this);
        m_runLoop->unregisterEventHandler(this);
        m_runLoop->release();
        m_runLoop = nullptr;
    }

    if (m_backCr) {
        cairo_destroy(m_backCr);
        m_backCr = nullptr;
    }
    if (m_backSurface) {
        cairo_surface_destroy(m_backSurface);
        m_backSurface = nullptr;
    }
    if (m_cr) {
        cairo_destroy(m_cr);
        m_cr = nullptr;
    }
    if (m_surface) {
        cairo_surface_destroy(m_surface);
        m_surface = nullptr;
    }
    if (m_display) {
        if (m_window) {
            XDestroyWindow(m_display, m_window);
            m_window = 0;
        }
        XFlush(m_display);
        XCloseDisplay(m_display);
        m_display = nullptr;
    }

    return kResultOk;
}

std::vector<const PresetEntry*> X11View::filterPresetsByQuery(const Sf2Status& status) const {
    std::vector<const PresetEntry*> matches;
    matches.reserve(status.presets.size());
    for (const auto& p : status.presets) {
        if (m_searchQuery.empty() || containsCaseInsensitive(p.name, m_searchQuery)) {
            matches.push_back(&p);
        } else {
            char bp[32] = {};
            std::snprintf(bp, sizeof(bp), "%03d:%03d", p.bank, p.program);
            if (containsCaseInsensitive(bp, m_searchQuery)) {
                matches.push_back(&p);
            }
        }
    }
    return matches;
}

tresult PLUGIN_API X11View::onWheel(float distance) {
    if (!m_controller) return kResultFalse;

    if (m_browserOpen) {
        const Sf2Status status = m_controller->getUiStatus();
        const int mx = m_lastMouseX - kSidebarWidth;
        const int my = m_lastMouseY;
        const int delta = -static_cast<int>(std::round(distance));
        if (browserBankPaneRect().contains(mx, my)) {
            const int total = static_cast<int>(collectBanks(status).size());
            const int visibleRows = static_cast<int>(browserBankPaneRect().h / kPopupRowHeight);
            const int maxScroll = std::max(0, total - visibleRows);
            m_browserBankScroll = std::clamp(m_browserBankScroll + delta, 0, maxScroll);
            requestRedraw();
            return kResultTrue;
        }
        if (browserPatchPaneRect().contains(mx, my)) {
            const int total = static_cast<int>(collectPatchesInBank(status, m_browserBank).size());
            const int visibleRows = static_cast<int>(browserPatchPaneRect().h / kPopupRowHeight);
            const int maxScroll = std::max(0, total - visibleRows);
            m_browserPatchScroll = std::clamp(m_browserPatchScroll + delta, 0, maxScroll);
            requestRedraw();
            return kResultTrue;
        }
        return kResultTrue;
    }

    if (m_dropdownMode != DropdownMode::Closed) {
        const Sf2Status status = m_controller->getUiStatus();
        int total = 0;
        if (m_dropdownMode == DropdownMode::Bank) {
            total = static_cast<int>(collectBanks(status).size());
        } else if (m_dropdownMode == DropdownMode::Patch) {
            total = static_cast<int>(collectPatchesInBank(status, currentSelectedBank(status, m_activeChannel)).size());
        } else if (m_dropdownMode == DropdownMode::Search) {
            total = static_cast<int>(filterPresetsByQuery(status).size());
        }
        const int maxScroll = std::max(0, total - kPopupMaxVisibleRows);
        m_menuScrollOffset = std::clamp(m_menuScrollOffset - static_cast<int>(std::round(distance)), 0, maxScroll);
        requestRedraw();
        return kResultTrue;
    }

    if (m_hoverAllVol) {
        const double delta = static_cast<double>(distance) * 0.03;
        for (int ch = 0; ch < kNumParts; ++ch) {
            const ParamID pid = makePartParamId(ch, kParamVolume);
            const double next = std::clamp(m_controller->getParamNormalized(pid) + delta, 0.0, 1.0);
            m_controller->beginParamEdit(pid);
            m_controller->setParamFromView(pid, next);
            m_controller->endParamEdit(pid);
        }
        requestRedraw();
        return kResultTrue;
    }

    if (m_hoverRackVolCh >= 0 && m_hoverRackVolCh < kNumParts) {
        const ParamID pid = makePartParamId(m_hoverRackVolCh, kParamVolume);
        double cur = m_controller->getParamNormalized(pid);
        cur = std::clamp(cur + static_cast<double>(distance) * 0.04, 0.0, 1.0);
        m_controller->beginParamEdit(pid);
        m_controller->setParamFromView(pid, cur);
        m_controller->endParamEdit(pid);
        requestRedraw();
        return kResultTrue;
    }

    if (m_hoverRackPanCh >= 0 && m_hoverRackPanCh < kNumParts) {
        const ParamID pid = makePartParamId(m_hoverRackPanCh, kParamPan);
        double cur = m_controller->getParamNormalized(pid);
        cur = std::clamp(cur + static_cast<double>(distance) * 0.04, 0.0, 1.0);
        m_controller->beginParamEdit(pid);
        m_controller->setParamFromView(pid, cur);
        m_controller->endParamEdit(pid);
        requestRedraw();
        return kResultTrue;
    }

    const int mx = m_lastMouseX - kSidebarWidth;
    const int my = m_lastMouseY;

    int targetIdx = m_hoverSliderIdx;
    if (targetIdx < 0) {
        if (bankBoxRect().contains(mx, my)) {
            stepBank(distance > 0 ? -1 : 1);
            return kResultTrue;
        }
        if (patchBoxRect().contains(mx, my)) {
            stepPatch(distance > 0 ? -1 : 1);
            return kResultTrue;
        }
        targetIdx = 0;
    }

    const auto& spec = sliders()[static_cast<size_t>(targetIdx)];
    const ParamID pid = activeParam(spec.paramId);
    double cur = m_controller->getParamNormalized(pid);
    const double step = (spec.paramId == kParamCoarseTune) ? (1.0 / 48.0) : 0.04;
    cur = std::clamp(cur + static_cast<double>(distance) * step, 0.0, 1.0);
    ensureAdsrEnabledIfNeeded(spec);
    m_controller->beginParamEdit(pid);
    m_controller->setParamFromView(pid, cur);
    m_controller->endParamEdit(pid);
    requestRedraw();
    return kResultTrue;
}

bool X11View::handleSearchKey(char asciiChar, int virtualKeyCode) {
    if (!m_searchFocused || !m_controller) return false;

    const auto now = std::chrono::steady_clock::now();
    const int keyId = (virtualKeyCode != 0) ? (0x10000 + virtualKeyCode) : static_cast<unsigned char>(asciiChar);
    if (keyId == m_lastKeyCodeOrChar &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - m_lastKeyTime).count() < 15) {
        return true; // Deduplicate host + X11 double delivery
    }
    m_lastKeyTime = now;
    m_lastKeyCodeOrChar = keyId;

    const Sf2Status status = m_controller->getUiStatus();
    const auto matches = filterPresetsByQuery(status);
    const int total = static_cast<int>(matches.size());

    if (virtualKeyCode == KEY_ESCAPE) {
        m_dropdownMode = DropdownMode::Closed;
        m_searchFocused = false;
        m_needsRedraw.store(true);
        return true;
    }
    if (virtualKeyCode == KEY_RETURN || virtualKeyCode == KEY_ENTER) {
        if (total > 0) {
            const int row = std::clamp(m_selectedSearchRow, 0, total - 1);
            m_controller->requestSelectPreset(m_activeChannel, matches[static_cast<size_t>(row)]->index);
            m_dropdownMode = DropdownMode::Closed;
            m_searchFocused = false;
            m_needsRedraw.store(true);
        }
        return true;
    }
    if (virtualKeyCode == KEY_UP) {
        if (total > 0) {
            m_selectedSearchRow = std::max(0, m_selectedSearchRow - 1);
            if (m_selectedSearchRow < m_menuScrollOffset) {
                m_menuScrollOffset = m_selectedSearchRow;
            }
            m_dropdownMode = DropdownMode::Search;
            m_needsRedraw.store(true);
        }
        return true;
    }
    if (virtualKeyCode == KEY_DOWN) {
        if (total > 0) {
            m_selectedSearchRow = std::min(total - 1, m_selectedSearchRow + 1);
            if (m_selectedSearchRow >= m_menuScrollOffset + kPopupMaxVisibleRows) {
                m_menuScrollOffset = m_selectedSearchRow - kPopupMaxVisibleRows + 1;
            }
            m_dropdownMode = DropdownMode::Search;
            m_needsRedraw.store(true);
        }
        return true;
    }
    if (virtualKeyCode == KEY_BACK) {
        if (!m_searchQuery.empty()) {
            m_searchQuery.pop_back();
            m_menuScrollOffset = 0;
            m_selectedSearchRow = 0;
            m_dropdownMode = DropdownMode::Search;
            m_needsRedraw.store(true);
        }
        return true;
    }

    if (asciiChar >= 0x20 && asciiChar <= 0x7E) {
        if (m_searchQuery.size() < 48) {
            m_searchQuery.push_back(asciiChar);
            m_menuScrollOffset = 0;
            m_selectedSearchRow = 0;
            m_dropdownMode = DropdownMode::Search;
            m_needsRedraw.store(true);
        }
        return true;
    }
    return false;
}

tresult PLUGIN_API X11View::onKeyDown(char16 key, int16 keyCode, int16 /*modifiers*/) {
    if (m_browserOpen && keyCode == KEY_ESCAPE) {
        m_browserOpen = false;
        m_needsRedraw.store(true);
        return kResultTrue;
    }
    if (!m_searchFocused) return kResultFalse;
    const char ascii = (key >= 0x20 && key <= 0x7E) ? static_cast<char>(key) : 0;
    return handleSearchKey(ascii, keyCode) ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API X11View::onKeyUp(char16 /*key*/, int16 /*keyCode*/, int16 /*modifiers*/) {
    return m_searchFocused ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API X11View::getSize(ViewRect* size) {
    if (!size) return kInvalidArgument;
    *size = ViewRect(0, 0, kWidth, kHeight);
    return kResultOk;
}

tresult PLUGIN_API X11View::onSize(ViewRect* newSize) {
    if (!newSize) return kInvalidArgument;
    if (m_attached && m_display && m_window) {
        XResizeWindow(m_display, m_window, kWidth, kHeight);
        if (m_surface) {
            cairo_xlib_surface_set_size(m_surface, kWidth, kHeight);
        }
        draw();
    }
    return kResultOk;
}

tresult PLUGIN_API X11View::onFocus(TBool state) {
    if (!state && m_searchFocused) {
        m_searchFocused = false;
        if (m_dropdownMode == DropdownMode::Search) {
            m_dropdownMode = DropdownMode::Closed;
        }
        m_needsRedraw.store(true);
    }
    return kResultOk;
}

tresult PLUGIN_API X11View::setFrame(IPlugFrame* frame) {
    if (m_plugFrame) {
        m_plugFrame->release();
        m_plugFrame = nullptr;
    }
    m_plugFrame = frame;
    if (m_plugFrame) {
        m_plugFrame->addRef();
    }
    return kResultOk;
}

tresult PLUGIN_API X11View::canResize() {
    return kResultFalse;
}

tresult PLUGIN_API X11View::checkSizeConstraint(ViewRect* rect) {
    if (!rect) return kInvalidArgument;
    rect->right = rect->left + kWidth;
    rect->bottom = rect->top + kHeight;
    return kResultOk;
}

void PLUGIN_API X11View::onFDIsSet(Linux::FileDescriptor /*fd*/) {
    if (!m_attached || !m_display) return;
    processXEvents();
    if (m_needsRedraw.exchange(false)) {
        draw();
    }
}


void PLUGIN_API X11View::onTimer() {
    if (!m_attached || !m_display) return;

    if (m_pickerState->hasResult.exchange(false)) {
        std::string chosen;
        int mode = 0;
        {
            std::lock_guard<std::mutex> lock(m_pickerState->mutex);
            chosen = std::move(m_pickerState->selectedPath);
            mode = m_pickerState->mode;
        }
        if (!chosen.empty() && m_controller) {
            if (mode == 0) {
                m_dropdownMode = DropdownMode::Closed;
                m_searchFocused = false;
                m_searchQuery.clear();
                m_controller->requestLoadSf2(chosen);
            } else if (mode == 1) {
                savePartPresetToFile(chosen);
            } else if (mode == 2) {
                loadPartPresetFromFile(chosen);
            }
        }
        m_needsRedraw.store(true);
    }

    processXEvents();
    if (m_needsRedraw.exchange(false)) {
        draw();
    }
}


void X11View::requestRedraw() {
    m_needsRedraw.store(true);
}

void X11View::detachController() {
    m_controller = nullptr;
}

void X11View::processXEvents() {
    while (XPending(m_display) > 0) {
        XEvent ev;
        XNextEvent(m_display, &ev);
        switch (ev.type) {
            case Expose:
                if (ev.xexpose.count == 0) {
                    m_needsRedraw.store(true);
                }
                break;
            case KeyPress:
                if (m_searchFocused) {
                    char buf[16] = {};
                    KeySym ks = NoSymbol;
                    const int len = XLookupString(&ev.xkey, buf, sizeof(buf), &ks, nullptr);
                    int vkey = 0;
                    if (ks == XK_BackSpace) vkey = KEY_BACK;
                    else if (ks == XK_Return || ks == XK_KP_Enter) vkey = KEY_RETURN;
                    else if (ks == XK_Escape) vkey = KEY_ESCAPE;
                    else if (ks == XK_Up) vkey = KEY_UP;
                    else if (ks == XK_Down) vkey = KEY_DOWN;
                    const char ch = (len > 0 && static_cast<unsigned char>(buf[0]) >= 0x20 &&
                                     static_cast<unsigned char>(buf[0]) <= 0x7E)
                                        ? buf[0]
                                        : 0;
                    handleSearchKey(ch, vkey);
                }
                break;
            case ButtonPress:
                m_lastMouseX = ev.xbutton.x;
                m_lastMouseY = ev.xbutton.y;
                handleButtonPress(ev.xbutton.x, ev.xbutton.y, ev.xbutton.button, ev.xbutton.time);
                break;
            case ButtonRelease:
                m_lastMouseX = ev.xbutton.x;
                m_lastMouseY = ev.xbutton.y;
                handleButtonRelease(ev.xbutton.x, ev.xbutton.y, ev.xbutton.button);
                break;
            case MotionNotify:
                m_lastMouseX = ev.xmotion.x;
                m_lastMouseY = ev.xmotion.y;
                handleMotion(ev.xmotion.x, ev.xmotion.y);
                break;
            case LeaveNotify:
                m_hoverButton = false;
                m_hoverPath = false;
                m_hoverPrevBank = false;
                m_hoverNextBank = false;
                m_hoverBankBox = false;
                m_hoverPrevPatch = false;
                m_hoverNextPatch = false;
                m_hoverPatchBox = false;
                m_hoverSearchBox = false;
                m_hoverSearchClear = false;
                m_hoverResetTune = false;
                m_hoverPortaToggle = false;
                m_hoverPortaMode = false;
                m_hoverResetAdsr = false;
                m_hoverAdsrToggle = false;
                m_hoverResetVel = false;
                m_hoverVelPreset = -1;
                m_hoverVelPoint = -1;
                m_hoverSliderIdx = -1;
                m_hoverPopupRow = -1;
                m_hoverScrollbar = false;
                m_needsRedraw.store(true);
                break;
            default:
                break;
        }
    }
}


X11View::Rect X11View::loadButtonRect()    { return {354.0, 49.0, 112.0, 32.0}; }
X11View::Rect X11View::presetsButtonRect() { return {392.0, 152.0, 78.0, 26.0}; }
X11View::Rect X11View::pathLineRect()      { return {26.0, 84.0, 448.0, 22.0}; }

X11View::Rect X11View::prevBankRect()    { return {66.0, 120.0, 22.0, 26.0}; }
X11View::Rect X11View::bankBoxRect()     { return {90.0, 120.0, 64.0, 26.0}; }
X11View::Rect X11View::nextBankRect()    { return {156.0, 120.0, 22.0, 26.0}; }

X11View::Rect X11View::prevPatchRect()   { return {228.0, 120.0, 22.0, 26.0}; }
X11View::Rect X11View::patchBoxRect()    { return {252.0, 120.0, 194.0, 26.0}; }
X11View::Rect X11View::nextPatchRect()   { return {448.0, 120.0, 22.0, 26.0}; }

X11View::Rect X11View::searchBoxRect()   { return {30.0, 152.0, 356.0, 26.0}; }
X11View::Rect X11View::searchClearRect() { return {360.0, 154.0, 24.0, 22.0}; }

X11View::Rect X11View::activePopupRect(DropdownMode mode) {
    const double h = kPopupMaxVisibleRows * kPopupRowHeight + 4.0;
    if (mode == DropdownMode::Bank) {
        return {90.0, 148.0, 140.0, h};
    }
    if (mode == DropdownMode::Patch) {
        return {228.0, 148.0, 242.0, h};
    }
    // Search results window (with column header)
    return {30.0, 180.0, 440.0, kSearchHeaderHeight + h};
}

X11View::Rect X11View::resetTuneRect()   { return {420.0, 282.0, 48.0, 22.0}; }
X11View::Rect X11View::portaToggleRect() { return {30.0, 332.0, 80.0, 22.0}; }
X11View::Rect X11View::portaModeRect()   { return {116.0, 332.0, 64.0, 22.0}; }
X11View::Rect X11View::resetAdsrRect()   { return {296.0, 378.0, 68.0, 22.0}; }
X11View::Rect X11View::adsrToggleRect()  { return {372.0, 378.0, 94.0, 22.0}; }
X11View::Rect X11View::velGraphRect()    { return {506.0, 90.0, 160.0, 160.0}; }
X11View::Rect X11View::resetVelRect()    { return {624.0, 56.0, 46.0, 20.0}; }
X11View::Rect X11View::velPresetRect(int idx) {
    const int col = idx % 2;
    const int row = idx / 2;
    return {506.0 + col * 83.0, 354.0 + row * 28.0, 77.0, 22.0};
}

X11View::Rect X11View::insertBtnRect(int idx) {
    if (idx == 0) return {506.0, 448.0, 48.0, 22.0};
    return {558.0 + (idx - 1) * 28.0, 448.0, 25.0, 22.0};
}

const std::array<X11View::SliderSpec, 11>& X11View::sliders() {
    static const std::array<SliderSpec, 11> kSliders = {{
        {
            kParamVolume, "Vol", kDefaultVolumeNorm, false, false,
            {32.0, 202.0, 30.0, 20.0},
            {64.0, 209.0, 142.0, 6.0},
            {56.0, 196.0, 158.0, 28.0},
            {210.0, 202.0, 42.0, 20.0}
        },
        {
            kParamModWheel, "Mod", kDefaultModWheelNorm, false, false,
            {266.0, 202.0, 34.0, 20.0},
            {304.0, 209.0, 116.0, 6.0},
            {296.0, 196.0, 132.0, 28.0},
            {424.0, 202.0, 42.0, 20.0}
        },
        {
            kParamReverbSend, "Rev", kDefaultReverbSendNorm, false, false,
            {32.0, 232.0, 30.0, 20.0},
            {64.0, 239.0, 142.0, 6.0},
            {56.0, 226.0, 158.0, 28.0},
            {210.0, 232.0, 42.0, 20.0}
        },
        {
            kParamChorusSend, "Cho", kDefaultChorusSendNorm, false, false,
            {266.0, 232.0, 34.0, 20.0},
            {304.0, 239.0, 116.0, 6.0},
            {296.0, 226.0, 132.0, 28.0},
            {424.0, 232.0, 42.0, 20.0}
        },
        {
            kParamCoarseTune, "Coarse", kDefaultCoarseTuneNorm, false, true,
            {32.0, 283.0, 42.0, 20.0},
            {74.0, 290.0, 100.0, 6.0},
            {68.0, 276.0, 112.0, 32.0},
            {176.0, 283.0, 42.0, 20.0}
        },
        {
            kParamFineTune, "Fine", kDefaultFineTuneNorm, false, true,
            {226.0, 283.0, 30.0, 20.0},
            {256.0, 290.0, 110.0, 6.0},
            {250.0, 276.0, 122.0, 32.0},
            {370.0, 283.0, 44.0, 20.0}
        },
        {
            kParamGlideTime, "Glide", kDefaultGlideTimeNorm, false, false,
            {190.0, 333.0, 34.0, 20.0},
            {226.0, 340.0, 186.0, 6.0},
            {218.0, 326.0, 202.0, 32.0},
            {416.0, 333.0, 52.0, 20.0}
        },
        {
            kParamAttack, "A", kDefaultAttackNorm, true, false,
            {34.0, 412.0, 18.0, 20.0},
            {54.0, 419.0, 134.0, 6.0},
            {46.0, 406.0, 150.0, 28.0},
            {192.0, 412.0, 52.0, 20.0}
        },
        {
            kParamDecay, "D", kDefaultDecayNorm, true, false,
            {262.0, 412.0, 18.0, 20.0},
            {282.0, 419.0, 134.0, 6.0},
            {274.0, 406.0, 150.0, 28.0},
            {420.0, 412.0, 48.0, 20.0}
        },
        {
            kParamSustainLevel, "S", kDefaultSustainLevelNorm, true, false,
            {34.0, 448.0, 18.0, 20.0},
            {54.0, 455.0, 134.0, 6.0},
            {46.0, 442.0, 150.0, 28.0},
            {192.0, 448.0, 52.0, 20.0}
        },
        {
            kParamRelease, "R", kDefaultReleaseNorm, true, false,
            {262.0, 448.0, 18.0, 20.0},
            {282.0, 455.0, 134.0, 6.0},
            {274.0, 442.0, 150.0, 28.0},
            {420.0, 448.0, 48.0, 20.0}
        },
    }};
    return kSliders;
}

double X11View::sliderValueFromX(const SliderSpec& spec, int x) {
    const double t = (static_cast<double>(x) - spec.trackRect.x) / spec.trackRect.w;
    return std::clamp(t, 0.0, 1.0);
}

X11View::Rect X11View::partRowRect(int ch) {
    return {16.0, 68.0 + ch * 24.0, 266.0, 22.0};
}

X11View::Rect X11View::partMuteRect(int ch) {
    const Rect row = partRowRect(ch);
    return {row.x + 25.0, row.y + 2.0, 18.0, 18.0};
}

X11View::Rect X11View::partSoloRect(int ch) {
    const Rect row = partRowRect(ch);
    return {row.x + 45.0, row.y + 2.0, 18.0, 18.0};
}

X11View::Rect X11View::partVolTrackRect(int ch) {
    const Rect row = partRowRect(ch);
    return {row.x + 159.0, row.y + 8.5, 50.0, 5.0};
}

X11View::Rect X11View::partVolHitRect(int ch) {
    const Rect row = partRowRect(ch);
    return {row.x + 157.0, row.y, 54.0, row.h};
}

X11View::Rect X11View::partPanTrackRect(int ch) {
    const Rect row = partRowRect(ch);
    return {row.x + 216.0, row.y + 8.5, 44.0, 5.0};
}

X11View::Rect X11View::partPanHitRect(int ch) {
    const Rect row = partRowRect(ch);
    return {row.x + 213.0, row.y, 50.0, row.h};
}

X11View::Rect X11View::allVolEncoderRect() {
    return {92.0, 458.0, 186.0, 20.0};
}

X11View::Rect X11View::copyPartRect()  { return {292.0, 10.0, 56.0, 22.0}; }
X11View::Rect X11View::pastePartRect() { return {354.0, 10.0, 82.0, 22.0}; }
X11View::Rect X11View::savePartRect()     { return {444.0, 10.0, 74.0, 22.0}; }
X11View::Rect X11View::loadPartRect()     { return {524.0, 10.0, 74.0, 22.0}; }
X11View::Rect X11View::browserModalRect() { return {18.0, 42.0, 664.0, 444.0}; }
X11View::Rect X11View::browserCloseRect() { return {614.0, 48.0, 58.0, 22.0}; }
X11View::Rect X11View::browserBankPaneRect()  { return {28.0, 98.0, 210.0, 376.0}; }
X11View::Rect X11View::browserPatchPaneRect() { return {246.0, 98.0, 426.0, 376.0}; }

void X11View::applyPartValuesToActiveChannel(int presetIndex, const std::array<double, kParamsPerPart>& params) {
    if (!m_controller) return;
    m_controller->requestSelectPreset(m_activeChannel, presetIndex);
    static constexpr ParamID kCopyableParams[] = {
        kParamVolume, kParamModWheel, kParamReverbSend, kParamChorusSend,
        kParamAdsrEnabled, kParamAttack, kParamDecay, kParamSustainLevel, kParamRelease,
        kParamCoarseTune, kParamFineTune,
        kParamPortamentoEnabled, kParamPortamentoMode, kParamGlideTime,
        kParamVelP1X, kParamVelP1Y, kParamVelP2X, kParamVelP2Y,
        kParamInsertBus, kParamPan,
    };
    for (ParamID localId : kCopyableParams) {
        const ParamID dstId = activeParam(localId);
        const double val = std::clamp(params[static_cast<size_t>(localId)], 0.0, 1.0);
        m_controller->beginParamEdit(dstId);
        m_controller->setParamFromView(dstId, val);
        m_controller->endParamEdit(dstId);
    }
    m_needsRedraw.store(true);
}

void X11View::copyActivePart() {
    if (!m_controller) return;
    const Sf2Status status = m_controller->getUiStatus();
    m_copiedPart.hasData = true;
    m_copiedPart.sourceChannel = m_activeChannel;
    m_copiedPart.presetIndex = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];
    for (int i = 0; i < kParamsPerPart; ++i) {
        m_copiedPart.params[static_cast<size_t>(i)] =
            m_controller->getParamNormalized(makePartParamId(m_activeChannel, static_cast<ParamID>(i)));
    }
    m_needsRedraw.store(true);
}

void X11View::pasteToActivePart() {
    if (!m_controller || !m_copiedPart.hasData) return;
    applyPartValuesToActiveChannel(m_copiedPart.presetIndex, m_copiedPart.params);
}

bool X11View::savePartPresetToFile(const std::string& path) const {
    if (!m_controller || path.empty()) return false;
    std::ofstream out(path, std::ios::out | std::ios::trunc);
    if (!out.is_open()) return false;

    const Sf2Status status = m_controller->getUiStatus();
    const int presetIdx = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];
    int bank = -1;
    int program = -1;
    std::string presetName;
    if (presetIdx >= 0 && presetIdx < static_cast<int>(status.presets.size())) {
        const auto& p = status.presets[static_cast<size_t>(presetIdx)];
        bank = p.bank;
        program = p.program;
        presetName = p.name;
    }

    auto param = [this](ParamID localId) {
        return m_controller->getParamNormalized(activeParam(localId));
    };

    out << "ATSF2Part v1\n";
    out << "presetIndex=" << presetIdx << "\n";
    out << "presetBank=" << bank << "\n";
    out << "presetProgram=" << program << "\n";
    out << "presetName=" << presetName << "\n";
    out << "volume=" << param(kParamVolume) << "\n";
    out << "modWheel=" << param(kParamModWheel) << "\n";
    out << "reverbSend=" << param(kParamReverbSend) << "\n";
    out << "chorusSend=" << param(kParamChorusSend) << "\n";
    out << "adsrEnabled=" << param(kParamAdsrEnabled) << "\n";
    out << "attack=" << param(kParamAttack) << "\n";
    out << "decay=" << param(kParamDecay) << "\n";
    out << "sustain=" << param(kParamSustainLevel) << "\n";
    out << "release=" << param(kParamRelease) << "\n";
    out << "coarseTune=" << param(kParamCoarseTune) << "\n";
    out << "fineTune=" << param(kParamFineTune) << "\n";
    out << "portaEnabled=" << param(kParamPortamentoEnabled) << "\n";
    out << "portaMode=" << param(kParamPortamentoMode) << "\n";
    out << "glideTime=" << param(kParamGlideTime) << "\n";
    out << "velP1X=" << param(kParamVelP1X) << "\n";
    out << "velP1Y=" << param(kParamVelP1Y) << "\n";
    out << "velP2X=" << param(kParamVelP2X) << "\n";
    out << "velP2Y=" << param(kParamVelP2Y) << "\n";
    out << "insertBus=" << param(kParamInsertBus) << "\n";
    out << "pan=" << param(kParamPan) << "\n";
    return out.good();
}

bool X11View::loadPartPresetFromFile(const std::string& path) {
    if (!m_controller || path.empty()) return false;
    std::ifstream in(path);
    if (!in.is_open()) return false;

    std::string header;
    if (!std::getline(in, header)) return false;
    while (!header.empty() && (header.back() == '\r' || header.back() == '\n')) header.pop_back();
    if (header != "ATSF2Part v1") return false;

    std::array<double, kParamsPerPart> params{};
    params[kParamVolume] = kDefaultVolumeNorm;
    params[kParamModWheel] = kDefaultModWheelNorm;
    params[kParamReverbSend] = kDefaultReverbSendNorm;
    params[kParamChorusSend] = kDefaultChorusSendNorm;
    params[kParamAdsrEnabled] = kDefaultAdsrEnabledNorm;
    params[kParamAttack] = kDefaultAttackNorm;
    params[kParamDecay] = kDefaultDecayNorm;
    params[kParamSustainLevel] = kDefaultSustainLevelNorm;
    params[kParamRelease] = kDefaultReleaseNorm;
    params[kParamCoarseTune] = kDefaultCoarseTuneNorm;
    params[kParamFineTune] = kDefaultFineTuneNorm;
    params[kParamPortamentoEnabled] = kDefaultPortamentoEnabledNorm;
    params[kParamPortamentoMode] = kDefaultPortamentoModeNorm;
    params[kParamGlideTime] = kDefaultGlideTimeNorm;
    params[kParamVelP1X] = kDefaultVelP1X;
    params[kParamVelP1Y] = kDefaultVelP1Y;
    params[kParamVelP2X] = kDefaultVelP2X;
    params[kParamVelP2Y] = kDefaultVelP2Y;
    params[kParamInsertBus] = kDefaultInsertBusNorm;
    params[kParamPan] = kDefaultPanNorm;

    int presetIdx = 0;
    int bank = -1;
    int program = -1;
    std::string presetName;

    std::string line;
    while (std::getline(in, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        const auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        const std::string key = line.substr(0, eq);
        const std::string val = line.substr(eq + 1);
        auto parseDouble = [&](ParamID id) {
            try { params[static_cast<size_t>(id)] = std::clamp(std::stod(val), 0.0, 1.0); } catch (...) {}
        };
        if (key == "presetIndex") { try { presetIdx = std::max(0, std::stoi(val)); } catch (...) {} }
        else if (key == "presetBank") { try { bank = std::stoi(val); } catch (...) {} }
        else if (key == "presetProgram") { try { program = std::stoi(val); } catch (...) {} }
        else if (key == "presetName") { presetName = val; }
        else if (key == "volume") parseDouble(kParamVolume);
        else if (key == "modWheel") parseDouble(kParamModWheel);
        else if (key == "reverbSend") parseDouble(kParamReverbSend);
        else if (key == "chorusSend") parseDouble(kParamChorusSend);
        else if (key == "adsrEnabled") parseDouble(kParamAdsrEnabled);
        else if (key == "attack") parseDouble(kParamAttack);
        else if (key == "decay") parseDouble(kParamDecay);
        else if (key == "sustain") parseDouble(kParamSustainLevel);
        else if (key == "release") parseDouble(kParamRelease);
        else if (key == "coarseTune") parseDouble(kParamCoarseTune);
        else if (key == "fineTune") parseDouble(kParamFineTune);
        else if (key == "portaEnabled") parseDouble(kParamPortamentoEnabled);
        else if (key == "portaMode") parseDouble(kParamPortamentoMode);
        else if (key == "glideTime") parseDouble(kParamGlideTime);
        else if (key == "velP1X") parseDouble(kParamVelP1X);
        else if (key == "velP1Y") parseDouble(kParamVelP1Y);
        else if (key == "velP2X") parseDouble(kParamVelP2X);
        else if (key == "velP2Y") parseDouble(kParamVelP2Y);
        else if (key == "insertBus") parseDouble(kParamInsertBus);
        else if (key == "pan") parseDouble(kParamPan);
    }

    const Sf2Status status = m_controller->getUiStatus();
    if (!status.presets.empty() && bank >= 0 && program >= 0 && !presetName.empty()) {
        for (const auto& entry : status.presets) {
            if (entry.bank == bank && entry.program == program && entry.name == presetName) {
                presetIdx = entry.index;
                break;
            }
        }
    }

    applyPartValuesToActiveChannel(presetIdx, params);
    return true;
}

double X11View::rackVolFromX(int x) {
    const Rect tr = partVolTrackRect(0);
    return std::clamp((static_cast<double>(x) - tr.x) / tr.w, 0.0, 1.0);
}

double X11View::rackPanFromX(int x) {
    const Rect tr = partPanTrackRect(0);
    return std::clamp((static_cast<double>(x) - tr.x) / tr.w, 0.0, 1.0);
}

void X11View::selectActiveChannel(int ch) {
    ch = std::clamp(ch, 0, kNumParts - 1);
    if (ch == m_activeChannel) return;
    m_activeChannel = ch;
    m_dropdownMode = DropdownMode::Closed;
    m_searchFocused = false;
    m_hoverPopupRow = -1;
    m_menuScrollOffset = 0;
    if (m_browserOpen && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        m_browserBank = currentSelectedBank(status, m_activeChannel);
        m_browserPatchScroll = 0;
    }
    m_needsRedraw.store(true);
}

void X11View::openSf2Browser() {
    if (!m_controller) return;
    const Sf2Status status = m_controller->getUiStatus();
    if (!status.loaded || status.presets.empty()) return;

    m_dropdownMode = DropdownMode::Closed;
    m_searchFocused = false;
    m_browserOpen = true;
    m_browserBank = currentSelectedBank(status, m_activeChannel);

    const auto banks = collectBanks(status);
    auto bit = std::find(banks.begin(), banks.end(), m_browserBank);
    const int bPos = (bit != banks.end()) ? static_cast<int>(bit - banks.begin()) : 0;
    const int bankVis = static_cast<int>(browserBankPaneRect().h / kPopupRowHeight);
    m_browserBankScroll = std::clamp(bPos - 3, 0, std::max(0, static_cast<int>(banks.size()) - bankVis));

    const auto patches = collectPatchesInBank(status, m_browserBank);
    const int activePresetIdx = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];
    int pPos = 0;
    for (int i = 0; i < static_cast<int>(patches.size()); ++i) {
        if (patches[static_cast<size_t>(i)]->index == activePresetIdx) {
            pPos = i;
            break;
        }
    }
    const int patchVis = static_cast<int>(browserPatchPaneRect().h / kPopupRowHeight);
    m_browserPatchScroll = std::clamp(pPos - 3, 0, std::max(0, static_cast<int>(patches.size()) - patchVis));
    m_hoverBrowserBankRow = -1;
    m_hoverBrowserPatchRow = -1;
    m_needsRedraw.store(true);
}

void X11View::ensureAdsrEnabledIfNeeded(const SliderSpec& spec) {
    if (!spec.isAdsr || !m_controller) return;
    const ParamID adsrId = activeParam(kParamAdsrEnabled);
    if (m_controller->getParamNormalized(adsrId) < 0.5) {
        m_controller->beginParamEdit(adsrId);
        m_controller->setParamFromView(adsrId, 1.0);
        m_controller->endParamEdit(adsrId);
    }
}


void X11View::resetTuning() {
    if (!m_controller) return;
    auto resetOne = [this](ParamID localId, double defVal) {
        const ParamID id = activeParam(localId);
        m_controller->beginParamEdit(id);
        m_controller->setParamFromView(id, defVal);
        m_controller->endParamEdit(id);
    };
    resetOne(kParamCoarseTune, kDefaultCoarseTuneNorm);
    resetOne(kParamFineTune, kDefaultFineTuneNorm);
    m_needsRedraw.store(true);
}

void X11View::resetEnvelope() {
    if (!m_controller) return;
    auto resetOne = [this](ParamID localId, double defVal) {
        const ParamID id = activeParam(localId);
        m_controller->beginParamEdit(id);
        m_controller->setParamFromView(id, defVal);
        m_controller->endParamEdit(id);
    };
    resetOne(kParamAttack, kDefaultAttackNorm);
    resetOne(kParamDecay, kDefaultDecayNorm);
    resetOne(kParamSustainLevel, kDefaultSustainLevelNorm);
    resetOne(kParamRelease, kDefaultReleaseNorm);
    m_needsRedraw.store(true);
}

void X11View::setVelocityPoints(double x1, double y1, double x2, double y2) {
    if (!m_controller) return;
    auto setOne = [this](ParamID localId, double v) {
        const ParamID id = activeParam(localId);
        m_controller->beginParamEdit(id);
        m_controller->setParamFromView(id, std::clamp(v, 0.0, 1.0));
        m_controller->endParamEdit(id);
    };
    setOne(kParamVelP1X, x1);
    setOne(kParamVelP1Y, y1);
    setOne(kParamVelP2X, x2);
    setOne(kParamVelP2Y, y2);
    m_needsRedraw.store(true);
}

void X11View::stepBank(int delta) {
    if (!m_controller) return;
    const Sf2Status status = m_controller->getUiStatus();
    if (!status.loaded || status.presets.empty()) return;

    const std::vector<int> banks = collectBanks(status);
    if (banks.empty()) return;

    const int curBank = currentSelectedBank(status, m_activeChannel);
    auto it = std::find(banks.begin(), banks.end(), curBank);
    int pos = (it != banks.end()) ? static_cast<int>(it - banks.begin()) : 0;
    pos = (pos + delta) % static_cast<int>(banks.size());
    if (pos < 0) pos += static_cast<int>(banks.size());

    const auto patches = collectPatchesInBank(status, banks[static_cast<size_t>(pos)]);
    if (!patches.empty()) {
        m_controller->requestSelectPreset(m_activeChannel, patches[0]->index);
    }
}


void X11View::stepPatch(int delta) {
    if (!m_controller) return;
    const Sf2Status status = m_controller->getUiStatus();
    if (!status.loaded || status.presets.empty()) return;

    const int curBank = currentSelectedBank(status, m_activeChannel);
    const auto patches = collectPatchesInBank(status, curBank);
    if (patches.empty()) return;

    const int activePresetIdx = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];
    int pos = 0;
    for (int i = 0; i < static_cast<int>(patches.size()); ++i) {
        if (patches[static_cast<size_t>(i)]->index == activePresetIdx) {
            pos = i;
            break;
        }
    }
    pos = (pos + delta) % static_cast<int>(patches.size());
    if (pos < 0) pos += static_cast<int>(patches.size());
    m_controller->requestSelectPreset(m_activeChannel, patches[static_cast<size_t>(pos)]->index);
}

void X11View::updateScrollFromMouseY(int y, int totalItems) {
    if (totalItems <= kPopupMaxVisibleRows) {
        m_menuScrollOffset = 0;
        return;
    }
    const Rect popup = activePopupRect(m_dropdownMode);
    const double headerH = (m_dropdownMode == DropdownMode::Search) ? kSearchHeaderHeight : 0.0;
    const double barY = popup.y + headerH + 4.0;
    const double barH = kPopupMaxVisibleRows * kPopupRowHeight - 4.0;
    const double t = std::clamp((static_cast<double>(y) - barY) / barH, 0.0, 1.0);
    const int maxScroll = totalItems - kPopupMaxVisibleRows;
    m_menuScrollOffset = static_cast<int>(std::lround(t * maxScroll));
}

void X11View::handleButtonPress(int x, int y, unsigned int button, unsigned long timeMs) {
    if (button == Button4) {
        onWheel(1.0f);
        return;
    }
    if (button == Button5) {
        onWheel(-1.0f);
        return;
    }
    if (button != Button1) return;

    if (copyPartRect().contains(x, y)) {
        copyActivePart();
        return;
    }
    if (m_copiedPart.hasData && pastePartRect().contains(x, y)) {
        pasteToActivePart();
        return;
    }
    if (savePartRect().contains(x, y)) {
        launchSavePartDialog();
        return;
    }
    if (loadPartRect().contains(x, y)) {
        launchLoadPartDialog();
        return;
    }

    // Left sidebar: 16-part rack (Mute, Solo, Volume slider, Row select)
    if (x < kSidebarWidth && m_controller) {
        if (m_dropdownMode != DropdownMode::Closed) {
            m_dropdownMode = DropdownMode::Closed;
            m_searchFocused = false;
            m_hoverPopupRow = -1;
        }
        for (int ch = 0; ch < kNumParts; ++ch) {
            if (partMuteRect(ch).contains(x, y)) {
                const ParamID pid = makePartParamId(ch, kParamMute);
                const double next = (m_controller->getParamNormalized(pid) >= 0.5) ? 0.0 : 1.0;
                m_controller->beginParamEdit(pid);
                m_controller->setParamFromView(pid, next);
                m_controller->endParamEdit(pid);
                m_needsRedraw.store(true);
                return;
            }
            if (partSoloRect(ch).contains(x, y)) {
                const ParamID pid = makePartParamId(ch, kParamSolo);
                const double next = (m_controller->getParamNormalized(pid) >= 0.5) ? 0.0 : 1.0;
                m_controller->beginParamEdit(pid);
                m_controller->setParamFromView(pid, next);
                m_controller->endParamEdit(pid);
                m_needsRedraw.store(true);
                return;
            }
            if (partVolHitRect(ch).contains(x, y)) {
                const bool isDoubleClick = (timeMs - m_lastClickTime) < 300;
                m_lastClickTime = timeMs;
                const ParamID pid = makePartParamId(ch, kParamVolume);
                m_draggingRackVolCh = ch;
                m_controller->beginParamEdit(pid);
                const double val = isDoubleClick ? kDefaultVolumeNorm : rackVolFromX(x);
                m_controller->setParamFromView(pid, val);
                if (isDoubleClick) {
                    m_draggingRackVolCh = -1;
                    m_controller->endParamEdit(pid);
                }
                m_needsRedraw.store(true);
                return;
            }
            if (partPanHitRect(ch).contains(x, y)) {
                const bool isDoubleClick = (timeMs - m_lastClickTime) < 300;
                m_lastClickTime = timeMs;
                const ParamID pid = makePartParamId(ch, kParamPan);
                m_draggingRackPanCh = ch;
                m_controller->beginParamEdit(pid);
                const double val = isDoubleClick ? kDefaultPanNorm : rackPanFromX(x);
                m_controller->setParamFromView(pid, val);
                if (isDoubleClick) {
                    m_draggingRackPanCh = -1;
                    m_controller->endParamEdit(pid);
                }
                m_needsRedraw.store(true);
                return;
            }
            if (partRowRect(ch).contains(x, y)) {
                selectActiveChannel(ch);
                return;
            }
        }
        if (allVolEncoderRect().contains(x, y)) {
            m_draggingAllVol = true;
            m_allVolAnchorX = x;
            m_allVolDeltaDisplay = 0.0;
            for (int ch = 0; ch < kNumParts; ++ch) {
                const ParamID pid = makePartParamId(ch, kParamVolume);
                m_allVolStart[static_cast<size_t>(ch)] = m_controller->getParamNormalized(pid);
                m_controller->beginParamEdit(pid);
            }
            m_needsRedraw.store(true);
            return;
        }
        m_needsRedraw.store(true);
        return;
    }

    const int mx = x - kSidebarWidth;

    if (m_browserOpen && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        const Rect modal = browserModalRect();
        if (!modal.contains(mx, y) || browserCloseRect().contains(mx, y)) {
            m_browserOpen = false;
            m_needsRedraw.store(true);
            return;
        }
        const Rect bPane = browserBankPaneRect();
        const Rect pPane = browserPatchPaneRect();
        const auto banks = collectBanks(status);
        const auto patches = collectPatchesInBank(status, m_browserBank);

        if (bPane.contains(mx, y)) {
            const int total = static_cast<int>(banks.size());
            const int vis = static_cast<int>(bPane.h / kPopupRowHeight);
            const bool hasScroll = total > vis;
            if (hasScroll && mx >= (bPane.x + bPane.w - kScrollbarWidth - 4.0)) {
                m_draggingBrowserBankScroll = true;
                const double t = std::clamp((static_cast<double>(y) - bPane.y) / bPane.h, 0.0, 1.0);
                m_browserBankScroll = static_cast<int>(std::lround(t * std::max(0, total - vis)));
                m_needsRedraw.store(true);
                return;
            }
            const int row = static_cast<int>((static_cast<double>(y) - bPane.y - 2.0) / kPopupRowHeight);
            const int itemIdx = m_browserBankScroll + row;
            if (row >= 0 && itemIdx >= 0 && itemIdx < total) {
                m_browserBank = banks[static_cast<size_t>(itemIdx)];
                m_browserPatchScroll = 0;
                m_needsRedraw.store(true);
            }
            return;
        }
        if (pPane.contains(mx, y)) {
            const int total = static_cast<int>(patches.size());
            const int vis = static_cast<int>(pPane.h / kPopupRowHeight);
            const bool hasScroll = total > vis;
            if (hasScroll && mx >= (pPane.x + pPane.w - kScrollbarWidth - 4.0)) {
                m_draggingBrowserPatchScroll = true;
                const double t = std::clamp((static_cast<double>(y) - pPane.y) / pPane.h, 0.0, 1.0);
                m_browserPatchScroll = static_cast<int>(std::lround(t * std::max(0, total - vis)));
                m_needsRedraw.store(true);
                return;
            }
            const int row = static_cast<int>((static_cast<double>(y) - pPane.y - 2.0) / kPopupRowHeight);
            const int itemIdx = m_browserPatchScroll + row;
            if (row >= 0 && itemIdx >= 0 && itemIdx < total) {
                const bool isDoubleClick = (itemIdx == m_lastSearchClickRow) && ((timeMs - m_lastSearchClickTime) < 350);
                m_lastSearchClickRow = itemIdx;
                m_lastSearchClickTime = timeMs;
                m_controller->requestSelectPreset(m_activeChannel, patches[static_cast<size_t>(itemIdx)]->index);
                if (isDoubleClick) {
                    m_browserOpen = false;
                }
                m_needsRedraw.store(true);
            }
            return;
        }
        return;
    }

    // Click "Presets" button next to search box to open 2-pane Bank/Patch Browser modal
    if (presetsButtonRect().contains(mx, y) && m_controller) {
        openSf2Browser();
        return;
    }

    // Handle Search Clear button first
    if (!m_searchQuery.empty() && searchClearRect().contains(mx, y)) {
        m_searchQuery.clear();
        m_menuScrollOffset = 0;
        m_selectedSearchRow = 0;
        m_needsRedraw.store(true);
        return;
    }

    // Handle clicking inside Search Box
    if (searchBoxRect().contains(mx, y) && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        if (status.loaded && !status.presets.empty()) {
            m_searchFocused = true;
            m_dropdownMode = DropdownMode::Search;
            if (m_display && m_window) {
                XSetInputFocus(m_display, m_window, RevertToParent, CurrentTime);
            }
            m_needsRedraw.store(true);
        }
        return;
    }

    if (m_dropdownMode != DropdownMode::Closed && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        const std::vector<int> banks = collectBanks(status);
        const int curBank = currentSelectedBank(status, m_activeChannel);
        const auto patches = collectPatchesInBank(status, curBank);
        const auto searchMatches = (m_dropdownMode == DropdownMode::Search)
                                       ? filterPresetsByQuery(status)
                                       : std::vector<const PresetEntry*>{};

        int total = 0;
        if (m_dropdownMode == DropdownMode::Bank) total = static_cast<int>(banks.size());
        else if (m_dropdownMode == DropdownMode::Patch) total = static_cast<int>(patches.size());
        else total = static_cast<int>(searchMatches.size());

        const double headerH = (m_dropdownMode == DropdownMode::Search) ? kSearchHeaderHeight : 0.0;
        const int visible = std::min(kPopupMaxVisibleRows, total);
        const Rect popup = activePopupRect(m_dropdownMode);
        const double actualH = headerH + std::max(1, visible) * kPopupRowHeight + 4.0;
        const Rect actualPopup{popup.x, popup.y, popup.w, actualH};

        if (actualPopup.contains(mx, y)) {
            const bool hasScrollbar = total > kPopupMaxVisibleRows;
            if (hasScrollbar && mx >= (popup.x + popup.w - kScrollbarWidth - 4.0) &&
                y >= (popup.y + headerH)) {
                m_draggingScrollbar = true;
                updateScrollFromMouseY(y, total);
                m_needsRedraw.store(true);
                return;
            }

            if (y >= (popup.y + headerH + 2.0) && total > 0) {
                const int row = static_cast<int>((static_cast<double>(y) - (popup.y + headerH + 2.0)) / kPopupRowHeight);
                if (row >= 0 && row < visible) {
                    const int itemIdx = m_menuScrollOffset + row;
                    if (m_dropdownMode == DropdownMode::Search) {
                        const bool isDoubleClick =
                            (itemIdx == m_lastSearchClickRow) && ((timeMs - m_lastSearchClickTime) < 400);
                        m_selectedSearchRow = itemIdx;
                        m_lastSearchClickRow = itemIdx;
                        m_lastSearchClickTime = timeMs;
                        if (isDoubleClick && itemIdx < static_cast<int>(searchMatches.size())) {
                            m_controller->requestSelectPreset(m_activeChannel, searchMatches[static_cast<size_t>(itemIdx)]->index);
                            m_dropdownMode = DropdownMode::Closed;
                            m_searchFocused = false;
                            m_hoverPopupRow = -1;
                        }
                        m_needsRedraw.store(true);
                        return;
                    }

                    if (m_dropdownMode == DropdownMode::Bank && itemIdx < static_cast<int>(banks.size())) {
                        const auto bankPatches = collectPatchesInBank(status, banks[static_cast<size_t>(itemIdx)]);
                        if (!bankPatches.empty()) {
                            m_controller->requestSelectPreset(m_activeChannel, bankPatches[0]->index);
                        }
                    } else if (m_dropdownMode == DropdownMode::Patch && itemIdx < static_cast<int>(patches.size())) {
                        m_controller->requestSelectPreset(m_activeChannel, patches[static_cast<size_t>(itemIdx)]->index);
                    }
                    m_dropdownMode = DropdownMode::Closed;
                    m_hoverPopupRow = -1;
                    m_needsRedraw.store(true);
                }
            }
            return;
        }

        const DropdownMode prevMode = m_dropdownMode;
        m_dropdownMode = DropdownMode::Closed;
        m_searchFocused = false;
        m_hoverPopupRow = -1;
        m_needsRedraw.store(true);
        if ((prevMode == DropdownMode::Bank && bankBoxRect().contains(mx, y)) ||
            (prevMode == DropdownMode::Patch && patchBoxRect().contains(mx, y))) {
            return;
        }
    } else {
        m_searchFocused = false;
    }

    if (loadButtonRect().contains(mx, y)) {
        m_pressedButton = true;
        m_needsRedraw.store(true);
        return;
    }

    if (prevBankRect().contains(mx, y)) { stepBank(-1); return; }
    if (nextBankRect().contains(mx, y)) { stepBank(1); return; }
    if (prevPatchRect().contains(mx, y)) { stepPatch(-1); return; }
    if (nextPatchRect().contains(mx, y)) { stepPatch(1); return; }

    if (bankBoxRect().contains(mx, y) && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        if (status.loaded && !status.presets.empty()) {
            m_dropdownMode = DropdownMode::Bank;
            const auto banks = collectBanks(status);
            const int curBank = currentSelectedBank(status, m_activeChannel);
            auto it = std::find(banks.begin(), banks.end(), curBank);
            const int pos = (it != banks.end()) ? static_cast<int>(it - banks.begin()) : 0;
            const int maxScroll = std::max(0, static_cast<int>(banks.size()) - kPopupMaxVisibleRows);
            m_menuScrollOffset = std::clamp(pos - 3, 0, maxScroll);
            m_needsRedraw.store(true);
        }
        return;
    }

    if (patchBoxRect().contains(mx, y) && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        if (status.loaded && !status.presets.empty()) {
            m_dropdownMode = DropdownMode::Patch;
            const auto patches = collectPatchesInBank(status, currentSelectedBank(status, m_activeChannel));
            const int activePresetIdx = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];
            int pos = 0;
            for (int i = 0; i < static_cast<int>(patches.size()); ++i) {
                if (patches[static_cast<size_t>(i)]->index == activePresetIdx) {
                    pos = i;
                    break;
                }
            }
            const int maxScroll = std::max(0, static_cast<int>(patches.size()) - kPopupMaxVisibleRows);
            m_menuScrollOffset = std::clamp(pos - 3, 0, maxScroll);
            m_needsRedraw.store(true);
        }
        return;
    }

    if (resetTuneRect().contains(mx, y)) {
        resetTuning();
        return;
    }

    if (portaToggleRect().contains(mx, y) && m_controller) {
        const ParamID pid = activeParam(kParamPortamentoEnabled);
        const double cur = m_controller->getParamNormalized(pid);
        const double next = (cur >= 0.5) ? 0.0 : 1.0;
        m_controller->beginParamEdit(pid);
        m_controller->setParamFromView(pid, next);
        m_controller->endParamEdit(pid);
        m_needsRedraw.store(true);
        return;
    }

    if (portaModeRect().contains(mx, y) && m_controller) {
        const ParamID pid = activeParam(kParamPortamentoMode);
        const double cur = m_controller->getParamNormalized(pid);
        const double next = (cur >= 0.5) ? 0.0 : 1.0;
        m_controller->beginParamEdit(pid);
        m_controller->setParamFromView(pid, next);
        m_controller->endParamEdit(pid);
        m_needsRedraw.store(true);
        return;
    }

    if (resetAdsrRect().contains(mx, y)) {
        resetEnvelope();
        return;
    }

    if (adsrToggleRect().contains(mx, y) && m_controller) {
        const ParamID pid = activeParam(kParamAdsrEnabled);
        const double cur = m_controller->getParamNormalized(pid);
        const double next = (cur >= 0.5) ? 0.0 : 1.0;
        m_controller->beginParamEdit(pid);
        m_controller->setParamFromView(pid, next);
        m_controller->endParamEdit(pid);
        m_needsRedraw.store(true);
        return;
    }

    if (resetVelRect().contains(mx, y)) {
        setVelocityPoints(kDefaultVelP1X, kDefaultVelP1Y, kDefaultVelP2X, kDefaultVelP2Y);
        return;
    }

    for (int p = 0; p < 4; ++p) {
        if (velPresetRect(p).contains(mx, y)) {
            if (p == 0) setVelocityPoints(0.33, 0.33, 0.67, 0.67);      // Linear
            else if (p == 1) setVelocityPoints(0.42, 0.14, 0.78, 0.48); // Soft
            else if (p == 2) setVelocityPoints(0.22, 0.52, 0.58, 0.86); // Hard
            else setVelocityPoints(0.0, 1.0, 1.0, 1.0);                 // Fixed 127
            return;
        }
    }

    for (int b = 0; b <= kNumInsertBuses; ++b) {
        if (insertBtnRect(b).contains(mx, y) && m_controller) {
            const ParamID pid = activeParam(kParamInsertBus);
            m_controller->beginParamEdit(pid);
            m_controller->setParamFromView(pid, insertBusToNorm(b));
            m_controller->endParamEdit(pid);
            m_needsRedraw.store(true);
            return;
        }
    }

    const Rect vg = velGraphRect();
    const Rect vgHit{vg.x - 10.0, vg.y - 10.0, vg.w + 20.0, vg.h + 20.0};
    if (vgHit.contains(mx, y) && m_controller) {
        const double p1x = m_controller->getParamNormalized(activeParam(kParamVelP1X));
        const double p1y = m_controller->getParamNormalized(activeParam(kParamVelP1Y));
        const double p2x = m_controller->getParamNormalized(activeParam(kParamVelP2X));
        const double p2y = m_controller->getParamNormalized(activeParam(kParamVelP2Y));

        const double sx1 = vg.x + p1x * vg.w;
        const double sy1 = vg.y + (1.0 - p1y) * vg.h;
        const double sx2 = vg.x + p2x * vg.w;
        const double sy2 = vg.y + (1.0 - p2y) * vg.h;

        const double d1 = std::hypot(mx - sx1, y - sy1);
        const double d2 = std::hypot(mx - sx2, y - sy2);
        int chosenPt = (d1 <= d2) ? 0 : 1;
        if (std::min(d1, d2) > 16.0) {
            const double gx = std::clamp((mx - vg.x) / vg.w, 0.0, 1.0);
            chosenPt = (std::abs(gx - p1x) <= std::abs(gx - p2x)) ? 0 : 1;
        }

        const bool isDoubleClick = (timeMs - m_lastClickTime) < 300;
        m_lastClickTime = timeMs;
        if (isDoubleClick) {
            setVelocityPoints(kDefaultVelP1X, kDefaultVelP1Y, kDefaultVelP2X, kDefaultVelP2Y);
            return;
        }

        m_draggingVelPoint = chosenPt;
        if (chosenPt == 0) {
            m_controller->beginParamEdit(activeParam(kParamVelP1X));
            m_controller->beginParamEdit(activeParam(kParamVelP1Y));
        } else {
            m_controller->beginParamEdit(activeParam(kParamVelP2X));
            m_controller->beginParamEdit(activeParam(kParamVelP2Y));
        }
        m_needsRedraw.store(true);
        return;
    }

    const auto& allSliders = sliders();
    for (int i = 0; i < static_cast<int>(allSliders.size()); ++i) {
        const auto& spec = allSliders[static_cast<size_t>(i)];
        if (spec.hitRect.contains(mx, y) && m_controller) {
            const bool isDoubleClick = (timeMs - m_lastClickTime) < 300;
            m_lastClickTime = timeMs;
            ensureAdsrEnabledIfNeeded(spec);
            m_draggingSliderIdx = i;
            const ParamID pid = activeParam(spec.paramId);
            m_controller->beginParamEdit(pid);
            const double val = isDoubleClick ? spec.defaultValue : sliderValueFromX(spec, mx);
            m_controller->setParamFromView(pid, val);
            if (isDoubleClick) {
                m_draggingSliderIdx = -1;
                m_controller->endParamEdit(pid);
            }
            m_needsRedraw.store(true);
            return;
        }
    }
}


void X11View::handleButtonRelease(int x, int y, unsigned int button) {
    if (button != Button1) return;

    if (m_draggingRackVolCh >= 0) {
        const int ch = m_draggingRackVolCh;
        m_draggingRackVolCh = -1;
        if (m_controller) {
            m_controller->endParamEdit(makePartParamId(ch, kParamVolume));
        }
        m_needsRedraw.store(true);
    }

    if (m_draggingRackPanCh >= 0) {
        const int ch = m_draggingRackPanCh;
        m_draggingRackPanCh = -1;
        if (m_controller) {
            m_controller->endParamEdit(makePartParamId(ch, kParamPan));
        }
        m_needsRedraw.store(true);
    }

    if (m_draggingAllVol) {
        m_draggingAllVol = false;
        m_allVolDeltaDisplay = 0.0;
        if (m_controller) {
            for (int ch = 0; ch < kNumParts; ++ch) {
                m_controller->endParamEdit(makePartParamId(ch, kParamVolume));
            }
        }
        m_needsRedraw.store(true);
    }

    if (m_draggingScrollbar) {
        m_draggingScrollbar = false;
        m_needsRedraw.store(true);
    }

    if (m_draggingBrowserBankScroll || m_draggingBrowserPatchScroll) {
        m_draggingBrowserBankScroll = false;
        m_draggingBrowserPatchScroll = false;
        m_needsRedraw.store(true);
    }

    const int mx = x - kSidebarWidth;

    if (m_pressedButton) {
        m_pressedButton = false;
        if (loadButtonRect().contains(mx, y)) {
            launchFilePicker();
        }
        m_needsRedraw.store(true);
    }

    if (m_draggingSliderIdx >= 0) {
        const auto& spec = sliders()[static_cast<size_t>(m_draggingSliderIdx)];
        m_draggingSliderIdx = -1;
        if (m_controller) {
            m_controller->endParamEdit(activeParam(spec.paramId));
        }
        m_needsRedraw.store(true);
    }

    if (m_draggingVelPoint >= 0) {
        const int pt = m_draggingVelPoint;
        m_draggingVelPoint = -1;
        if (m_controller) {
            if (pt == 0) {
                m_controller->endParamEdit(activeParam(kParamVelP1X));
                m_controller->endParamEdit(activeParam(kParamVelP1Y));
            } else {
                m_controller->endParamEdit(activeParam(kParamVelP2X));
                m_controller->endParamEdit(activeParam(kParamVelP2Y));
            }
        }
        m_needsRedraw.store(true);
    }
}


void X11View::handleMotion(int x, int y) {
    if (m_draggingRackVolCh >= 0 && m_controller) {
        const ParamID pid = makePartParamId(m_draggingRackVolCh, kParamVolume);
        m_controller->setParamFromView(pid, rackVolFromX(x));
        m_needsRedraw.store(true);
        return;
    }

    if (m_draggingRackPanCh >= 0 && m_controller) {
        const ParamID pid = makePartParamId(m_draggingRackPanCh, kParamPan);
        m_controller->setParamFromView(pid, rackPanFromX(x));
        m_needsRedraw.store(true);
        return;
    }

    if (m_draggingAllVol && m_controller) {
        const double delta = static_cast<double>(x - m_allVolAnchorX) / 160.0;
        m_allVolDeltaDisplay = std::clamp(delta, -1.0, 1.0);
        for (int ch = 0; ch < kNumParts; ++ch) {
            const ParamID pid = makePartParamId(ch, kParamVolume);
            const double next = std::clamp(m_allVolStart[static_cast<size_t>(ch)] + delta, 0.0, 1.0);
            m_controller->setParamFromView(pid, next);
        }
        m_needsRedraw.store(true);
        return;
    }

    const int mx = x - kSidebarWidth;

    if (m_browserOpen && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        const Rect bPane = browserBankPaneRect();
        const Rect pPane = browserPatchPaneRect();
        if (m_draggingBrowserBankScroll) {
            const int total = static_cast<int>(collectBanks(status).size());
            const int vis = static_cast<int>(bPane.h / kPopupRowHeight);
            const double t = std::clamp((static_cast<double>(y) - bPane.y) / bPane.h, 0.0, 1.0);
            m_browserBankScroll = static_cast<int>(std::lround(t * std::max(0, total - vis)));
            m_needsRedraw.store(true);
            return;
        }
        if (m_draggingBrowserPatchScroll) {
            const int total = static_cast<int>(collectPatchesInBank(status, m_browserBank).size());
            const int vis = static_cast<int>(pPane.h / kPopupRowHeight);
            const double t = std::clamp((static_cast<double>(y) - pPane.y) / pPane.h, 0.0, 1.0);
            m_browserPatchScroll = static_cast<int>(std::lround(t * std::max(0, total - vis)));
            m_needsRedraw.store(true);
            return;
        }
        const bool nextClose = browserCloseRect().contains(mx, y);
        int nextBRow = -1;
        int nextPRow = -1;
        if (bPane.contains(mx, y) && mx < (bPane.x + bPane.w - kScrollbarWidth - 4.0)) {
            nextBRow = static_cast<int>((static_cast<double>(y) - bPane.y - 2.0) / kPopupRowHeight);
        }
        if (pPane.contains(mx, y) && mx < (pPane.x + pPane.w - kScrollbarWidth - 4.0)) {
            nextPRow = static_cast<int>((static_cast<double>(y) - pPane.y - 2.0) / kPopupRowHeight);
        }
        if (nextClose != m_hoverBrowserClose || nextBRow != m_hoverBrowserBankRow || nextPRow != m_hoverBrowserPatchRow) {
            m_hoverBrowserClose = nextClose;
            m_hoverBrowserBankRow = nextBRow;
            m_hoverBrowserPatchRow = nextPRow;
            m_needsRedraw.store(true);
        }
        return;
    }

    if (m_draggingScrollbar && m_dropdownMode != DropdownMode::Closed && m_controller) {
        const Sf2Status status = m_controller->getUiStatus();
        int total = 0;
        if (m_dropdownMode == DropdownMode::Bank) total = static_cast<int>(collectBanks(status).size());
        else if (m_dropdownMode == DropdownMode::Patch) total = static_cast<int>(collectPatchesInBank(status, currentSelectedBank(status, m_activeChannel)).size());
        else total = static_cast<int>(filterPresetsByQuery(status).size());
        updateScrollFromMouseY(y, total);
        m_needsRedraw.store(true);
        return;
    }

    if (m_draggingSliderIdx >= 0 && m_controller) {
        const auto& spec = sliders()[static_cast<size_t>(m_draggingSliderIdx)];
        m_controller->setParamFromView(activeParam(spec.paramId), sliderValueFromX(spec, mx));
        m_needsRedraw.store(true);
        return;
    }

    if (m_draggingVelPoint >= 0 && m_controller) {
        const Rect vg = velGraphRect();
        double nx = std::clamp((static_cast<double>(mx) - vg.x) / vg.w, 0.0, 1.0);
        double ny = std::clamp(1.0 - (static_cast<double>(y) - vg.y) / vg.h, 0.0, 1.0);

        if (m_draggingVelPoint == 0) {
            const double p2x = m_controller->getParamNormalized(activeParam(kParamVelP2X));
            if (nx < 0.015) nx = 0.0;
            nx = std::min(nx, std::max(0.0, p2x - 0.02));
            m_controller->setParamFromView(activeParam(kParamVelP1X), nx);
            m_controller->setParamFromView(activeParam(kParamVelP1Y), ny);
        } else {
            const double p1x = m_controller->getParamNormalized(activeParam(kParamVelP1X));
            if (nx > 0.985) nx = 1.0;
            nx = std::max(nx, std::min(1.0, p1x + 0.02));
            m_controller->setParamFromView(activeParam(kParamVelP2X), nx);
            m_controller->setParamFromView(activeParam(kParamVelP2Y), ny);
        }
        m_needsRedraw.store(true);
        return;
    }

    int nextPartRow = -1;
    int nextMuteCh = -1;
    int nextSoloCh = -1;
    int nextRackVolCh = -1;
    int nextRackPanCh = -1;
    bool nextHoverAllVol = false;
    if (x < kSidebarWidth) {
        for (int ch = 0; ch < kNumParts; ++ch) {
            if (partMuteRect(ch).contains(x, y)) { nextMuteCh = ch; break; }
            if (partSoloRect(ch).contains(x, y)) { nextSoloCh = ch; break; }
            if (partVolHitRect(ch).contains(x, y)) { nextRackVolCh = ch; break; }
            if (partPanHitRect(ch).contains(x, y)) { nextRackPanCh = ch; break; }
            if (partRowRect(ch).contains(x, y)) { nextPartRow = ch; break; }
        }
        if (allVolEncoderRect().contains(x, y)) {
            nextHoverAllVol = true;
        }
    }

    int nextPopupRow = -1;
    bool nextHoverScroll = false;
    if (m_dropdownMode != DropdownMode::Closed) {
        const Rect popup = activePopupRect(m_dropdownMode);
        const double headerH = (m_dropdownMode == DropdownMode::Search) ? kSearchHeaderHeight : 0.0;
        if (popup.contains(mx, y) && y >= (popup.y + headerH)) {
            if (mx >= (popup.x + popup.w - kScrollbarWidth - 4.0)) {
                nextHoverScroll = true;
            } else {
                nextPopupRow = static_cast<int>((static_cast<double>(y) - (popup.y + headerH + 2.0)) / kPopupRowHeight);
            }
        }
    }

    const bool menuOpen = (m_dropdownMode != DropdownMode::Closed);
    const bool hoverCopy = !menuOpen && copyPartRect().contains(x, y);
    const bool hoverPaste = !menuOpen && m_copiedPart.hasData && pastePartRect().contains(x, y);
    const bool hoverSavePart = !menuOpen && savePartRect().contains(x, y);
    const bool hoverLoadPart = !menuOpen && loadPartRect().contains(x, y);
    const bool hoverBtn = !menuOpen && loadButtonRect().contains(mx, y);
    const bool hoverPresets = !menuOpen && presetsButtonRect().contains(mx, y);
    const bool hoverPath = !menuOpen && pathLineRect().contains(mx, y);
    const bool hoverPB = !menuOpen && prevBankRect().contains(mx, y);
    const bool hoverNB = !menuOpen && nextBankRect().contains(mx, y);
    const bool hoverBB = bankBoxRect().contains(mx, y);
    const bool hoverPP = !menuOpen && prevPatchRect().contains(mx, y);
    const bool hoverNP = !menuOpen && nextPatchRect().contains(mx, y);
    const bool hoverPaB = patchBoxRect().contains(mx, y);
    const bool hoverSrch = searchBoxRect().contains(mx, y);
    const bool hoverClr = !m_searchQuery.empty() && searchClearRect().contains(mx, y);
    const bool hoverRstTune = !menuOpen && resetTuneRect().contains(mx, y);
    const bool hoverPortaTog = !menuOpen && portaToggleRect().contains(mx, y);
    const bool hoverPortaMode = !menuOpen && portaModeRect().contains(mx, y);
    const bool hoverRstAdsr = !menuOpen && resetAdsrRect().contains(mx, y);
    const bool hoverAdsr = !menuOpen && adsrToggleRect().contains(mx, y);
    const bool hoverRstVel = !menuOpen && resetVelRect().contains(mx, y);

    int nextVelPresetHover = -1;
    int nextInsertBtnHover = -1;
    int nextVelPtHover = -1;
    if (!menuOpen) {
        for (int p = 0; p < 4; ++p) {
            if (velPresetRect(p).contains(mx, y)) {
                nextVelPresetHover = p;
                break;
            }
        }
        for (int b = 0; b <= kNumInsertBuses; ++b) {
            if (insertBtnRect(b).contains(mx, y)) {
                nextInsertBtnHover = b;
                break;
            }
        }
        const Rect vg = velGraphRect();
        const Rect vgHit{vg.x - 10.0, vg.y - 10.0, vg.w + 20.0, vg.h + 20.0};
        if (vgHit.contains(mx, y) && m_controller) {
            const double sx1 = vg.x + m_controller->getParamNormalized(activeParam(kParamVelP1X)) * vg.w;
            const double sy1 = vg.y + (1.0 - m_controller->getParamNormalized(activeParam(kParamVelP1Y))) * vg.h;
            const double sx2 = vg.x + m_controller->getParamNormalized(activeParam(kParamVelP2X)) * vg.w;
            const double sy2 = vg.y + (1.0 - m_controller->getParamNormalized(activeParam(kParamVelP2Y))) * vg.h;
            if (std::hypot(mx - sx1, y - sy1) <= 13.0) nextVelPtHover = 0;
            else if (std::hypot(mx - sx2, y - sy2) <= 13.0) nextVelPtHover = 1;
        }
    }

    int nextSliderHover = -1;
    if (!menuOpen) {
        const auto& allSliders = sliders();
        for (int i = 0; i < static_cast<int>(allSliders.size()); ++i) {
            if (allSliders[static_cast<size_t>(i)].hitRect.contains(mx, y)) {
                nextSliderHover = i;
                break;
            }
        }
    }

    if (hoverCopy != m_hoverCopyPart || hoverPaste != m_hoverPastePart ||
        hoverSavePart != m_hoverSavePart || hoverLoadPart != m_hoverLoadPart ||
        hoverBtn != m_hoverButton || hoverPresets != m_hoverPresetsBtn || hoverPath != m_hoverPath || hoverPB != m_hoverPrevBank || hoverNB != m_hoverNextBank ||
        hoverBB != m_hoverBankBox || hoverPP != m_hoverPrevPatch || hoverNP != m_hoverNextPatch ||
        hoverPaB != m_hoverPatchBox || hoverSrch != m_hoverSearchBox || hoverClr != m_hoverSearchClear ||
        hoverRstTune != m_hoverResetTune || hoverPortaTog != m_hoverPortaToggle ||
        hoverPortaMode != m_hoverPortaMode || hoverRstAdsr != m_hoverResetAdsr ||
        hoverAdsr != m_hoverAdsrToggle || hoverRstVel != m_hoverResetVel ||
        nextVelPresetHover != m_hoverVelPreset || nextInsertBtnHover != m_hoverInsertBtn ||
        nextVelPtHover != m_hoverVelPoint ||
        nextSliderHover != m_hoverSliderIdx || nextPopupRow != m_hoverPopupRow ||
        nextHoverScroll != m_hoverScrollbar || nextPartRow != m_hoverPartRow ||
        nextMuteCh != m_hoverMuteCh || nextSoloCh != m_hoverSoloCh || nextRackVolCh != m_hoverRackVolCh ||
        nextRackPanCh != m_hoverRackPanCh || nextHoverAllVol != m_hoverAllVol) {
        m_hoverCopyPart = hoverCopy;
        m_hoverPastePart = hoverPaste;
        m_hoverSavePart = hoverSavePart;
        m_hoverLoadPart = hoverLoadPart;
        m_hoverPartRow = nextPartRow;
        m_hoverMuteCh = nextMuteCh;
        m_hoverSoloCh = nextSoloCh;
        m_hoverRackVolCh = nextRackVolCh;
        m_hoverRackPanCh = nextRackPanCh;
        m_hoverAllVol = nextHoverAllVol;
        m_hoverButton = hoverBtn;
        m_hoverPresetsBtn = hoverPresets;
        m_hoverPath = hoverPath;
        m_hoverPrevBank = hoverPB;
        m_hoverNextBank = hoverNB;
        m_hoverBankBox = hoverBB;
        m_hoverPrevPatch = hoverPP;
        m_hoverNextPatch = hoverNP;
        m_hoverPatchBox = hoverPaB;
        m_hoverSearchBox = hoverSrch;
        m_hoverSearchClear = hoverClr;
        m_hoverResetTune = hoverRstTune;
        m_hoverPortaToggle = hoverPortaTog;
        m_hoverPortaMode = hoverPortaMode;
        m_hoverResetAdsr = hoverRstAdsr;
        m_hoverAdsrToggle = hoverAdsr;
        m_hoverResetVel = hoverRstVel;
        m_hoverVelPreset = nextVelPresetHover;
        m_hoverInsertBtn = nextInsertBtnHover;
        m_hoverVelPoint = nextVelPtHover;
        m_hoverSliderIdx = nextSliderHover;
        m_hoverPopupRow = nextPopupRow;
        m_hoverScrollbar = nextHoverScroll;
        m_needsRedraw.store(true);
    }
}


void X11View::launchFilePicker() {
    if (m_pickerState->open.exchange(true)) {
        return;
    }

    std::string initialDir;
    if (m_controller) {
        initialDir = dirnameWithTrailingSlash(m_controller->getUiStatus().path);
    }

    std::shared_ptr<PickerState> state = m_pickerState;
    std::thread([state, initialDir]() {
        std::string selected = openSf2FileDialogBlocking(initialDir);
        if (!selected.empty()) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->mode = 0;
            state->selectedPath = std::move(selected);
            state->hasResult.store(true);
        }
        state->open.store(false);
    }).detach();
}

void X11View::launchSavePartDialog() {
    if (m_pickerState->open.exchange(true)) return;
    char defaultName[64] = {};
    std::snprintf(defaultName, sizeof(defaultName), "part-%02d.sf2part", m_activeChannel + 1);
    std::string defStr = defaultName;
    std::shared_ptr<PickerState> state = m_pickerState;
    std::thread([state, defStr]() {
        std::string selected = partFileDialogBlocking(true, defStr);
        if (!selected.empty()) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->mode = 1;
            state->selectedPath = std::move(selected);
            state->hasResult.store(true);
        }
        state->open.store(false);
    }).detach();
}

void X11View::launchLoadPartDialog() {
    if (m_pickerState->open.exchange(true)) return;
    std::shared_ptr<PickerState> state = m_pickerState;
    std::thread([state]() {
        std::string selected = partFileDialogBlocking(false, "");
        if (!selected.empty()) {
            std::lock_guard<std::mutex> lock(state->mutex);
            state->mode = 2;
            state->selectedPath = std::move(selected);
            state->hasResult.store(true);
        }
        state->open.store(false);
    }).detach();
}

void X11View::drawDropdown(const Sf2Status& status) {
    const std::vector<int> banks = collectBanks(status);
    const int curBank = currentSelectedBank(status, m_activeChannel);
    const int activePresetIdx = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];
    const auto patches = collectPatchesInBank(status, curBank);
    const auto searchMatches = (m_dropdownMode == DropdownMode::Search)
                                   ? filterPresetsByQuery(status)
                                   : std::vector<const PresetEntry*>{};

    int total = 0;
    if (m_dropdownMode == DropdownMode::Bank) total = static_cast<int>(banks.size());
    else if (m_dropdownMode == DropdownMode::Patch) total = static_cast<int>(patches.size());
    else total = static_cast<int>(searchMatches.size());

    const Rect popup = activePopupRect(m_dropdownMode);
    const double headerH = (m_dropdownMode == DropdownMode::Search) ? kSearchHeaderHeight : 0.0;
    const int visible = std::min(kPopupMaxVisibleRows, total);
    const double actualH = headerH + std::max(1, visible) * kPopupRowHeight + 4.0;

    // Shadow
    drawRoundedRect(m_cr, popup.x + 2.0, popup.y + 3.0, popup.w, actualH, 6.0);
    cairo_set_source_rgba(m_cr, 0.0, 0.0, 0.0, 0.55);
    cairo_fill(m_cr);

    // Background
    drawRoundedRect(m_cr, popup.x, popup.y, popup.w, actualH, 6.0);
    cairo_set_source_rgb(m_cr, 0.11, 0.13, 0.17);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.28, 0.34, 0.44);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    if (m_dropdownMode == DropdownMode::Search) {
        // Column header bar
        cairo_set_source_rgb(m_cr, 0.15, 0.18, 0.24);
        cairo_rectangle(m_cr, popup.x + 1.0, popup.y + 1.0, popup.w - 2.0, headerH - 1.0);
        cairo_fill(m_cr);

        drawText(m_cr, "Bank", popup.x + 10.0, popup.y + 4.0, 44.0, "Sans Bold 8.5", 0.62, 0.70, 0.82, 1.0);
        drawText(m_cr, "Patch", popup.x + 56.0, popup.y + 4.0, 46.0, "Sans Bold 8.5", 0.62, 0.70, 0.82, 1.0);
        drawText(m_cr, "Preset", popup.x + 106.0, popup.y + 4.0, 200.0, "Sans Bold 8.5", 0.62, 0.70, 0.82, 1.0);

        char countBuf[48] = {};
        std::snprintf(countBuf, sizeof(countBuf), "%d found (2x click)", total);
        drawText(m_cr, countBuf, popup.x + 290.0, popup.y + 4.0, 140.0, "Sans 8",
                 0.55, 0.63, 0.74, 1.0, PANGO_ALIGN_RIGHT);

        if (total == 0) {
            drawText(m_cr, "No matching presets", popup.x + 12.0, popup.y + headerH + 5.0, popup.w - 24.0,
                     "Sans 9.5", 0.55, 0.60, 0.68, 1.0);
            return;
        }
    }

    if (total <= 0) return;

    const bool hasScrollbar = total > kPopupMaxVisibleRows;
    const double rowW = hasScrollbar ? (popup.w - kScrollbarWidth - 8.0) : (popup.w - 6.0);

    for (int r = 0; r < visible; ++r) {
        const int itemIdx = m_menuScrollOffset + r;
        if (itemIdx < 0 || itemIdx >= total) break;
        const double ry = popup.y + headerH + 2.0 + r * kPopupRowHeight;

        const bool isHovered = (r == m_hoverPopupRow);
        bool isSelected = false;

        if (m_dropdownMode == DropdownMode::Search) {
            const PresetEntry* p = searchMatches[static_cast<size_t>(itemIdx)];
            isSelected = (itemIdx == m_selectedSearchRow);
            const bool isActivePreset = (p->index == activePresetIdx);

            if (isSelected || isHovered || isActivePreset) {
                drawRoundedRect(m_cr, popup.x + 3.0, ry + 1.0, rowW, kPopupRowHeight - 2.0, 4.0);
                if (isSelected) cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
                else if (isActivePreset) cairo_set_source_rgb(m_cr, 0.16, 0.25, 0.39);
                else cairo_set_source_rgb(m_cr, 0.19, 0.23, 0.30);
                cairo_fill(m_cr);
            }

            char bBuf[16] = {}, pBuf[16] = {};
            std::snprintf(bBuf, sizeof(bBuf), "%03d", p->bank);
            std::snprintf(pBuf, sizeof(pBuf), "%03d", p->program);
            drawText(m_cr, bBuf, popup.x + 10.0, ry + 3.0, 40.0, "Sans 9", 0.78, 0.86, 0.96, 1.0);
            drawText(m_cr, pBuf, popup.x + 56.0, ry + 3.0, 42.0, "Sans 9", 0.78, 0.86, 0.96, 1.0);
            drawText(m_cr, p->name.c_str(), popup.x + 106.0, ry + 3.0, rowW - 114.0, "Sans 9.5",
                     0.95, 0.97, 1.0, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);
        } else {
            std::string line;
            if (m_dropdownMode == DropdownMode::Bank) {
                const int b = banks[static_cast<size_t>(itemIdx)];
                isSelected = (b == curBank);
                line = formatBankLabel(b);
            } else {
                const PresetEntry* p = patches[static_cast<size_t>(itemIdx)];
                isSelected = (p->index == activePresetIdx);
                line = formatPatchEntry(*p);
            }

            if (isSelected || isHovered) {
                drawRoundedRect(m_cr, popup.x + 3.0, ry + 1.0, rowW, kPopupRowHeight - 2.0, 4.0);
                if (isSelected) cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
                else cairo_set_source_rgb(m_cr, 0.19, 0.23, 0.30);
                cairo_fill(m_cr);
            }

            drawText(m_cr, line.c_str(), popup.x + 10.0, ry + 3.0, rowW - 14.0, "Sans 9.5",
                     0.94, 0.96, 0.99, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);
        }
    }

    if (hasScrollbar) {
        const double barX = popup.x + popup.w - kScrollbarWidth - 3.0;
        const double barY = popup.y + headerH + 4.0;
        const double barH = (actualH - headerH) - 8.0;
        const double thumbH = std::max(24.0, barH * (static_cast<double>(kPopupMaxVisibleRows) / total));
        const double maxScroll = static_cast<double>(total - kPopupMaxVisibleRows);
        const double thumbY = barY + (barH - thumbH) * (m_menuScrollOffset / maxScroll);

        drawRoundedRect(m_cr, barX, barY, kScrollbarWidth, barH, 6.0);
        cairo_set_source_rgb(m_cr, 0.08, 0.09, 0.12);
        cairo_fill(m_cr);

        drawRoundedRect(m_cr, barX + 2.0, thumbY, kScrollbarWidth - 4.0, thumbH, 5.0);
        if (m_draggingScrollbar || m_hoverScrollbar) {
            cairo_set_source_rgb(m_cr, 0.45, 0.58, 0.78);
        } else {
            cairo_set_source_rgb(m_cr, 0.35, 0.43, 0.56);
        }
        cairo_fill(m_cr);
    }
}


void X11View::drawSf2Browser(const Sf2Status& status) {
    // Dim backdrop over main panel
    cairo_set_source_rgba(m_cr, 0.04, 0.05, 0.08, 0.72);
    cairo_rectangle(m_cr, 0.0, 38.0, static_cast<double>(kMainWidth), static_cast<double>(kHeight) - 38.0);
    cairo_fill(m_cr);

    const Rect modal = browserModalRect();
    drawRoundedRect(m_cr, modal.x + 3.0, modal.y + 4.0, modal.w, modal.h, 8.0);
    cairo_set_source_rgba(m_cr, 0.0, 0.0, 0.0, 0.55);
    cairo_fill(m_cr);

    drawRoundedRect(m_cr, modal.x, modal.y, modal.w, modal.h, 8.0);
    cairo_set_source_rgb(m_cr, 0.115, 0.133, 0.176);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.28, 0.34, 0.45);
    cairo_set_line_width(m_cr, 1.2);
    cairo_stroke(m_cr);

    // Header
    std::string sf2Name = basenameOf(status.path);
    if (sf2Name.empty()) sf2Name = "SoundFont";
    char hdrBuf[256] = {};
    std::snprintf(hdrBuf, sizeof(hdrBuf), "SoundFont Browser  •  %s  (Part %02d)",
                  sf2Name.c_str(), m_activeChannel + 1);
    drawText(m_cr, hdrBuf, modal.x + 12.0, modal.y + 10.0, modal.w - 88.0, "Sans Bold 10",
             0.94, 0.96, 0.99, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);

    // Close button
    const Rect cbtn = browserCloseRect();
    drawRoundedRect(m_cr, cbtn.x, cbtn.y, cbtn.w, cbtn.h, 11.0);
    cairo_set_source_rgb(m_cr, m_hoverBrowserClose ? 0.294 : 0.20,
                         m_hoverBrowserClose ? 0.561 : 0.24,
                         m_hoverBrowserClose ? 0.980 : 0.31);
    cairo_fill(m_cr);
    drawText(m_cr, "Close", cbtn.x, cbtn.y + 4.0, cbtn.w, "Sans Bold 8.5",
             1.0, 1.0, 1.0, 1.0, PANGO_ALIGN_CENTER);

    // Pane titles
    const Rect bPane = browserBankPaneRect();
    const Rect pPane = browserPatchPaneRect();
    drawText(m_cr, "BANKS", bPane.x + 4.0, bPane.y - 18.0, bPane.w, "Sans Bold 8.5",
             0.62, 0.70, 0.82, 1.0);
    char patchHdr[64] = {};
    std::snprintf(patchHdr, sizeof(patchHdr), "PATCHES IN %s", formatBankLabel(m_browserBank).c_str());
    drawText(m_cr, patchHdr, pPane.x + 4.0, pPane.y - 18.0, pPane.w, "Sans Bold 8.5",
             0.62, 0.70, 0.82, 1.0);

    // Pane backgrounds
    auto drawPaneBg = [&](const Rect& r) {
        drawRoundedRect(m_cr, r.x, r.y, r.w, r.h, 6.0);
        cairo_set_source_rgb(m_cr, 0.085, 0.098, 0.128);
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, 0.22, 0.26, 0.34);
        cairo_set_line_width(m_cr, 1.0);
        cairo_stroke(m_cr);
    };
    drawPaneBg(bPane);
    drawPaneBg(pPane);

    // Left Pane: Banks
    const auto banks = collectBanks(status);
    const int bankTotal = static_cast<int>(banks.size());
    const int bankVis = static_cast<int>(bPane.h / kPopupRowHeight);
    const bool bankHasScroll = bankTotal > bankVis;
    const double bankRowW = bankHasScroll ? (bPane.w - kScrollbarWidth - 8.0) : (bPane.w - 6.0);

    for (int r = 0; r < bankVis; ++r) {
        const int idx = m_browserBankScroll + r;
        if (idx < 0 || idx >= bankTotal) break;
        const int b = banks[static_cast<size_t>(idx)];
        const double ry = bPane.y + 2.0 + r * kPopupRowHeight;
        const bool isSel = (b == m_browserBank);
        const bool isHov = (r == m_hoverBrowserBankRow);
        if (isSel || isHov) {
            drawRoundedRect(m_cr, bPane.x + 3.0, ry + 1.0, bankRowW, kPopupRowHeight - 2.0, 4.0);
            if (isSel) cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
            else cairo_set_source_rgb(m_cr, 0.18, 0.22, 0.29);
            cairo_fill(m_cr);
        }
        const std::string bLabel = formatBankLabel(b);
        drawText(m_cr, bLabel.c_str(), bPane.x + 10.0, ry + 3.0, bankRowW - 14.0, "Sans 9",
                 0.94, 0.96, 0.99, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);
    }

    if (bankHasScroll) {
        const double barX = bPane.x + bPane.w - kScrollbarWidth - 3.0;
        const double barY = bPane.y + 4.0;
        const double barH = bPane.h - 8.0;
        const double thumbH = std::max(24.0, barH * (static_cast<double>(bankVis) / bankTotal));
        const double maxScroll = static_cast<double>(bankTotal - bankVis);
        const double thumbY = barY + (barH - thumbH) * (m_browserBankScroll / maxScroll);
        drawRoundedRect(m_cr, barX, barY, kScrollbarWidth, barH, 6.0);
        cairo_set_source_rgb(m_cr, 0.06, 0.07, 0.10);
        cairo_fill(m_cr);
        drawRoundedRect(m_cr, barX + 2.0, thumbY, kScrollbarWidth - 4.0, thumbH, 5.0);
        cairo_set_source_rgb(m_cr, m_draggingBrowserBankScroll ? 0.45 : 0.35,
                             m_draggingBrowserBankScroll ? 0.58 : 0.43,
                             m_draggingBrowserBankScroll ? 0.78 : 0.56);
        cairo_fill(m_cr);
    }

    // Right Pane: Patches in selected bank
    const auto patches = collectPatchesInBank(status, m_browserBank);
    const int patchTotal = static_cast<int>(patches.size());
    const int patchVis = static_cast<int>(pPane.h / kPopupRowHeight);
    const bool patchHasScroll = patchTotal > patchVis;
    const double patchRowW = patchHasScroll ? (pPane.w - kScrollbarWidth - 8.0) : (pPane.w - 6.0);
    const int activePresetIdx = status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)];

    for (int r = 0; r < patchVis; ++r) {
        const int idx = m_browserPatchScroll + r;
        if (idx < 0 || idx >= patchTotal) break;
        const PresetEntry* p = patches[static_cast<size_t>(idx)];
        const double ry = pPane.y + 2.0 + r * kPopupRowHeight;
        const bool isSel = (p->index == activePresetIdx);
        const bool isHov = (r == m_hoverBrowserPatchRow);
        if (isSel || isHov) {
            drawRoundedRect(m_cr, pPane.x + 3.0, ry + 1.0, patchRowW, kPopupRowHeight - 2.0, 4.0);
            if (isSel) cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
            else cairo_set_source_rgb(m_cr, 0.18, 0.22, 0.29);
            cairo_fill(m_cr);
        }
        const std::string pLabel = formatPatchEntry(*p);
        drawText(m_cr, pLabel.c_str(), pPane.x + 10.0, ry + 3.0, patchRowW - 14.0, "Sans 9.5",
                 0.94, 0.96, 0.99, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);
    }

    if (patchHasScroll) {
        const double barX = pPane.x + pPane.w - kScrollbarWidth - 3.0;
        const double barY = pPane.y + 4.0;
        const double barH = pPane.h - 8.0;
        const double thumbH = std::max(24.0, barH * (static_cast<double>(patchVis) / patchTotal));
        const double maxScroll = static_cast<double>(patchTotal - patchVis);
        const double thumbY = barY + (barH - thumbH) * (m_browserPatchScroll / maxScroll);
        drawRoundedRect(m_cr, barX, barY, kScrollbarWidth, barH, 6.0);
        cairo_set_source_rgb(m_cr, 0.06, 0.07, 0.10);
        cairo_fill(m_cr);
        drawRoundedRect(m_cr, barX + 2.0, thumbY, kScrollbarWidth - 4.0, thumbH, 5.0);
        cairo_set_source_rgb(m_cr, m_draggingBrowserPatchScroll ? 0.45 : 0.35,
                             m_draggingBrowserPatchScroll ? 0.58 : 0.43,
                             m_draggingBrowserPatchScroll ? 0.78 : 0.56);
        cairo_fill(m_cr);
    }
}

void X11View::drawSidebar(const Sf2Status& status) {
    // Sidebar card background
    drawRoundedRect(m_cr, 12.0, 42.0, 274.0, 444.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    drawText(m_cr, "PARTS (CH 1–16)", 20.0, 48.0, 140.0, "Sans Bold 8.5",
             0.62, 0.68, 0.78, 1.0);
    drawText(m_cr, "VOL", 175.0, 48.0, 50.0, "Sans Bold 8",
             0.52, 0.58, 0.68, 1.0, PANGO_ALIGN_CENTER);
    drawText(m_cr, "PAN", 232.0, 48.0, 44.0, "Sans Bold 8",
             0.52, 0.58, 0.68, 1.0, PANGO_ALIGN_CENTER);

    bool anySolo = false;
    if (m_controller) {
        for (int ch = 0; ch < kNumParts; ++ch) {
            if (m_controller->getParamNormalized(makePartParamId(ch, kParamSolo)) >= 0.5) {
                anySolo = true;
                break;
            }
        }
    }

    const bool hasPresets = status.loaded && !status.presets.empty();

    for (int ch = 0; ch < kNumParts; ++ch) {
        const Rect row = partRowRect(ch);
        const bool isActive = (ch == m_activeChannel);
        const bool isRowHover = (ch == m_hoverPartRow);

        const bool muted = m_controller && (m_controller->getParamNormalized(makePartParamId(ch, kParamMute)) >= 0.5);
        const bool soloed = m_controller && (m_controller->getParamNormalized(makePartParamId(ch, kParamSolo)) >= 0.5);
        const double vol = m_controller ? m_controller->getParamNormalized(makePartParamId(ch, kParamVolume)) : kDefaultVolumeNorm;
        const bool audible = !muted && (!anySolo || soloed);

        if (isActive || isRowHover) {
            drawRoundedRect(m_cr, row.x, row.y, row.w, row.h, 4.0);
            if (isActive) {
                cairo_set_source_rgba(m_cr, 0.231, 0.510, 0.965, 0.22);
                cairo_fill_preserve(m_cr);
                cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
                cairo_set_line_width(m_cr, 1.0);
                cairo_stroke(m_cr);
            } else {
                cairo_set_source_rgba(m_cr, 1.0, 1.0, 1.0, 0.05);
                cairo_fill(m_cr);
            }
        }

        // Channel number
        char chBuf[8] = {};
        std::snprintf(chBuf, sizeof(chBuf), "%02d", ch + 1);
        drawText(m_cr, chBuf, row.x + 3.0, row.y + 4.0, 20.0, "Sans Bold 8.5",
                 isActive ? 0.55 : 0.68, isActive ? 0.80 : 0.74, isActive ? 1.0 : 0.82, 1.0,
                 PANGO_ALIGN_CENTER);

        // Mute button
        const Rect mr = partMuteRect(ch);
        drawRoundedRect(m_cr, mr.x, mr.y, mr.w, mr.h, 3.0);
        if (muted) {
            cairo_set_source_rgb(m_cr, (m_hoverMuteCh == ch) ? 0.92 : 0.82, 0.22, 0.22);
        } else {
            cairo_set_source_rgb(m_cr, (m_hoverMuteCh == ch) ? 0.24 : 0.16,
                                 (m_hoverMuteCh == ch) ? 0.28 : 0.19,
                                 (m_hoverMuteCh == ch) ? 0.36 : 0.25);
        }
        cairo_fill(m_cr);
        drawText(m_cr, "M", mr.x, mr.y + 2.5, mr.w, "Sans Bold 8",
                 muted ? 1.0 : 0.72, muted ? 1.0 : 0.76, muted ? 1.0 : 0.82, 1.0, PANGO_ALIGN_CENTER);

        // Solo button
        const Rect sr = partSoloRect(ch);
        drawRoundedRect(m_cr, sr.x, sr.y, sr.w, sr.h, 3.0);
        if (soloed) {
            cairo_set_source_rgb(m_cr, (m_hoverSoloCh == ch) ? 0.98 : 0.90,
                                 (m_hoverSoloCh == ch) ? 0.68 : 0.58, 0.08);
        } else {
            cairo_set_source_rgb(m_cr, (m_hoverSoloCh == ch) ? 0.24 : 0.16,
                                 (m_hoverSoloCh == ch) ? 0.28 : 0.19,
                                 (m_hoverSoloCh == ch) ? 0.36 : 0.25);
        }
        cairo_fill(m_cr);
        drawText(m_cr, "S", sr.x, sr.y + 2.5, sr.w, "Sans Bold 8",
                 soloed ? 0.08 : 0.72, soloed ? 0.08 : 0.76, soloed ? 0.08 : 0.82, 1.0, PANGO_ALIGN_CENTER);

        // Patch name
        std::string patchName = "---";
        if (hasPresets) {
            const int idx = std::clamp(status.selectedPresetIndices[static_cast<size_t>(ch)],
                                       0, static_cast<int>(status.presets.size()) - 1);
            patchName = status.presets[static_cast<size_t>(idx)].name;
        }
        drawText(m_cr, patchName.c_str(), row.x + 67.0, row.y + 4.0, 88.0, "Sans 8.5",
                 isActive ? 0.96 : 0.84, isActive ? 0.98 : 0.88, isActive ? 1.0 : 0.93,
                 audible ? 1.0 : 0.42, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);

        // Compact Volume Slider
        const Rect tr = partVolTrackRect(ch);
        drawRoundedRect(m_cr, tr.x, tr.y, tr.w, tr.h, 2.5);
        cairo_set_source_rgb(m_cr, 0.08, 0.09, 0.12);
        cairo_fill(m_cr);

        const double fillW = tr.w * std::clamp(vol, 0.0, 1.0);
        if (fillW > 0.5) {
            drawRoundedRect(m_cr, tr.x, tr.y, fillW, tr.h, 2.5);
            if (audible) {
                cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
            } else {
                cairo_set_source_rgb(m_cr, 0.36, 0.42, 0.52);
            }
            cairo_fill(m_cr);
        }

        const double thumbX = tr.x + fillW;
        const double thumbR = (m_draggingRackVolCh == ch || m_hoverRackVolCh == ch) ? 5.0 : 4.0;
        cairo_arc(m_cr, thumbX, tr.y + tr.h * 0.5, thumbR, 0.0, 2.0 * 3.14159265358979323846);
        cairo_set_source_rgb(m_cr, 0.95, 0.97, 1.0);
        cairo_fill(m_cr);

        // Compact Bipolar Pan Slider
        const double pan = m_controller ? m_controller->getParamNormalized(makePartParamId(ch, kParamPan)) : kDefaultPanNorm;
        const Rect pr = partPanTrackRect(ch);
        drawRoundedRect(m_cr, pr.x, pr.y, pr.w, pr.h, 2.5);
        cairo_set_source_rgb(m_cr, 0.08, 0.09, 0.12);
        cairo_fill(m_cr);

        // Center tick
        const double panMidX = pr.x + pr.w * 0.5;
        cairo_set_source_rgba(m_cr, 0.50, 0.56, 0.66, 0.55);
        cairo_rectangle(m_cr, panMidX - 0.5, pr.y - 1.5, 1.0, pr.h + 3.0);
        cairo_fill(m_cr);

        const double panThumbX = pr.x + pr.w * std::clamp(pan, 0.0, 1.0);
        const double panFillX = std::min(panMidX, panThumbX);
        const double panFillW = std::abs(panThumbX - panMidX);
        if (panFillW > 0.5) {
            drawRoundedRect(m_cr, panFillX, pr.y, panFillW, pr.h, 2.0);
            if (audible) {
                cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
            } else {
                cairo_set_source_rgb(m_cr, 0.36, 0.42, 0.52);
            }
            cairo_fill(m_cr);
        }

        const double panThumbR = (m_draggingRackPanCh == ch || m_hoverRackPanCh == ch) ? 5.0 : 3.8;
        cairo_arc(m_cr, panThumbX, pr.y + pr.h * 0.5, panThumbR, 0.0, 2.0 * 3.14159265358979323846);
        cairo_set_source_rgb(m_cr, 0.95, 0.97, 1.0);
        cairo_fill(m_cr);
    }

    // Relative "ALL VOL" encoder at bottom of sidebar
    drawText(m_cr, "ALL VOL", 20.0, 461.0, 68.0, "Sans Bold 8.5", 0.65, 0.72, 0.82, 1.0);
    const Rect avr = allVolEncoderRect();
    drawRoundedRect(m_cr, avr.x, avr.y, avr.w, avr.h, 10.0);
    cairo_set_source_rgb(m_cr, (m_draggingAllVol || m_hoverAllVol) ? 0.16 : 0.10,
                         (m_draggingAllVol || m_hoverAllVol) ? 0.19 : 0.12,
                         (m_draggingAllVol || m_hoverAllVol) ? 0.26 : 0.16);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, m_draggingAllVol ? 0.231 : 0.25,
                         m_draggingAllVol ? 0.510 : 0.30,
                         m_draggingAllVol ? 0.965 : 0.39);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    const double avMidX = avr.x + avr.w * 0.5;
    if (m_draggingAllVol && std::abs(m_allVolDeltaDisplay) > 0.005) {
        const double barEnd = std::clamp(avMidX + m_allVolDeltaDisplay * (avr.w * 0.46), avr.x + 3.0, avr.x + avr.w - 3.0);
        const double bx = std::min(avMidX, barEnd);
        const double bw = std::abs(barEnd - avMidX);
        drawRoundedRect(m_cr, bx, avr.y + 3.0, bw, avr.h - 6.0, 4.0);
        cairo_set_source_rgba(m_cr, 0.231, 0.510, 0.965, 0.45);
        cairo_fill(m_cr);

        char deltaBuf[24] = {};
        const int pct = static_cast<int>(std::lround(m_allVolDeltaDisplay * 100.0));
        std::snprintf(deltaBuf, sizeof(deltaBuf), "◄  %+d%%  ►", pct);
        drawText(m_cr, deltaBuf, avr.x, avr.y + 3.0, avr.w, "Sans Bold 8",
                 0.95, 0.97, 1.0, 1.0, PANGO_ALIGN_CENTER);
    } else {
        drawText(m_cr, "◄   drag / wheel   ►", avr.x, avr.y + 3.0, avr.w, "Sans 8",
                 (m_hoverAllVol ? 0.85 : 0.58), (m_hoverAllVol ? 0.90 : 0.65), (m_hoverAllVol ? 0.96 : 0.75),
                 1.0, PANGO_ALIGN_CENTER);
    }
}


void X11View::draw() {
    if (!m_cr || !m_surface || !m_backCr || !m_backSurface) return;

    cairo_t* const origCr = m_cr;
    m_cr = m_backCr;
    cairo_new_path(m_cr);

    const Sf2Status status = m_controller ? m_controller->getUiStatus() : Sf2Status{};
    const bool adsrEnabled = m_controller ? (m_controller->getParamNormalized(activeParam(kParamAdsrEnabled)) >= 0.5) : false;

    // Background
    cairo_set_source_rgb(m_cr, 0.094, 0.106, 0.133); // #181B22
    cairo_paint(m_cr);

    // Top accent strip
    cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965); // #3B82F6
    cairo_rectangle(m_cr, 0.0, 0.0, kWidth, 3.0);
    cairo_fill(m_cr);

    // Title & subtitle across full top bar
    drawText(m_cr, "AT SF2 Player • MULTI-PART", 14.0, 15.0, 264.0, "Sans Bold 11.5",
             0.94, 0.96, 0.98, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);

    // Top-bar Copy / Paste / Save / Load Part buttons
    {
        const Rect cpr = copyPartRect();
        drawRoundedRect(m_cr, cpr.x, cpr.y, cpr.w, cpr.h, 11.0);
        cairo_set_source_rgb(m_cr, m_hoverCopyPart ? 0.24 : 0.18,
                             m_hoverCopyPart ? 0.28 : 0.21,
                             m_hoverCopyPart ? 0.36 : 0.27);
        cairo_fill(m_cr);
        drawText(m_cr, "Copy", cpr.x, cpr.y + 4.0, cpr.w, "Sans Bold 8.5",
                 0.88, 0.92, 0.98, 1.0, PANGO_ALIGN_CENTER);

        const Rect ppr = pastePartRect();
        drawRoundedRect(m_cr, ppr.x, ppr.y, ppr.w, ppr.h, 11.0);
        if (m_copiedPart.hasData) {
            cairo_set_source_rgb(m_cr, m_hoverPastePart ? 0.294 : 0.231,
                                 m_hoverPastePart ? 0.561 : 0.510,
                                 m_hoverPastePart ? 0.980 : 0.965);
        } else {
            cairo_set_source_rgb(m_cr, 0.14, 0.16, 0.21);
        }
        cairo_fill(m_cr);
        char pasteBuf[24] = "Paste";
        if (m_copiedPart.hasData) {
            std::snprintf(pasteBuf, sizeof(pasteBuf), "Paste (%02d)", m_copiedPart.sourceChannel + 1);
        }
        drawText(m_cr, pasteBuf, ppr.x, ppr.y + 4.0, ppr.w, "Sans Bold 8.5",
                 m_copiedPart.hasData ? 1.0 : 0.45,
                 m_copiedPart.hasData ? 1.0 : 0.50,
                 m_copiedPart.hasData ? 1.0 : 0.58, 1.0, PANGO_ALIGN_CENTER);

        const Rect spr = savePartRect();
        drawRoundedRect(m_cr, spr.x, spr.y, spr.w, spr.h, 11.0);
        cairo_set_source_rgb(m_cr, m_hoverSavePart ? 0.24 : 0.18,
                             m_hoverSavePart ? 0.28 : 0.21,
                             m_hoverSavePart ? 0.36 : 0.27);
        cairo_fill(m_cr);
        drawText(m_cr, "Save Part", spr.x, spr.y + 4.0, spr.w, "Sans Bold 8.5",
                 0.88, 0.92, 0.98, 1.0, PANGO_ALIGN_CENTER);

        const Rect lpr = loadPartRect();
        drawRoundedRect(m_cr, lpr.x, lpr.y, lpr.w, lpr.h, 11.0);
        cairo_set_source_rgb(m_cr, m_hoverLoadPart ? 0.24 : 0.18,
                             m_hoverLoadPart ? 0.28 : 0.21,
                             m_hoverLoadPart ? 0.36 : 0.27);
        cairo_fill(m_cr);
        drawText(m_cr, "Load Part", lpr.x, lpr.y + 4.0, lpr.w, "Sans Bold 8.5",
                 0.88, 0.92, 0.98, 1.0, PANGO_ALIGN_CENTER);
    }

    char partSubBuf[96] = {};
    std::snprintf(partSubBuf, sizeof(partSubBuf), "v" PLUGIN_VERSION "  •  Editing Part %02d (MIDI Ch %d)",
                  m_activeChannel + 1, m_activeChannel + 1);
    drawText(m_cr, partSubBuf, kWidth - 360.0, 17.0, 340.0, "Sans 9.5",
             0.58, 0.64, 0.72, 1.0, PANGO_ALIGN_RIGHT);

    // Left 16-part Rack Sidebar
    drawSidebar(status);

    // Translate into right-hand 700px main panel
    cairo_save(m_cr);
    cairo_translate(m_cr, static_cast<double>(kSidebarWidth), 0.0);

    // SoundFont file card
    drawRoundedRect(m_cr, 20.0, 42.0, 460.0, 66.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    const std::string& activeWarning = status.warnings[static_cast<size_t>(m_activeChannel)];
    const bool hasError = !status.loading && !status.error.empty();
    const bool hasWarning = !status.loading && status.loaded && !activeWarning.empty();

    // Status LED
    double ledR = 0.45, ledG = 0.50, ledB = 0.58;
    if (status.loading || hasWarning) {
        ledR = 0.96; ledG = 0.62; ledB = 0.04;
    } else if (hasError) {
        ledR = 0.94; ledG = 0.27; ledB = 0.27;
    } else if (status.loaded) {
        ledR = 0.13; ledG = 0.77; ledB = 0.37;
    }
    cairo_arc(m_cr, 36.0, 60.0, 4.5, 0.0, 2.0 * 3.14159265358979323846);
    cairo_set_source_rgb(m_cr, ledR, ledG, ledB);
    cairo_fill(m_cr);

    std::string mainLine = basenameOf(status.path);
    if (mainLine.empty()) mainLine = "No SoundFont loaded";

    std::string subLine;
    if (status.loading) {
        subLine = "Loading SoundFont...";
    } else if (hasError) {
        subLine = status.error;
    } else if (hasWarning) {
        subLine = activeWarning;
    } else if (status.loaded) {
        const auto banks = collectBanks(status);
        char buf[128] = {};
        std::snprintf(buf, sizeof(buf), "%d preset%s in %zu bank%s",
                      status.presetCount, status.presetCount == 1 ? "" : "s",
                      banks.size(), banks.size() == 1 ? "" : "s");
        subLine = buf;
    } else {
        subLine = "Click \"Load .sf2...\" to choose a SoundFont";
    }

    double subR = 0.62, subG = 0.68, subB = 0.76;
    if (hasError) {
        subR = 0.94; subG = 0.45; subB = 0.45;
    } else if (hasWarning) {
        subR = 0.96; subG = 0.72; subB = 0.25;
    }

    drawText(m_cr, mainLine.c_str(), 50.0, 47.0, 294.0, "Sans Bold 10.5",
             0.93, 0.95, 0.98, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_MIDDLE);
    drawText(m_cr, subLine.c_str(), 50.0, 66.0, 294.0, "Sans 8.5",
             subR, subG, subB, 1.0,
             PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);

    if (!status.path.empty()) {
        const std::string pathLine = hasError ? ("Expected: " + status.path) : status.path;
        drawText(m_cr, pathLine.c_str(), 32.0, 87.0, 436.0, "Sans 8",
                 hasError ? 0.82 : 0.56, hasError ? 0.86 : 0.62, hasError ? 0.92 : 0.71, 1.0,
                 PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_MIDDLE);
    }

    // Load button
    const Rect btn = loadButtonRect();
    drawRoundedRect(m_cr, btn.x, btn.y, btn.w, btn.h, 6.0);
    if (m_pressedButton) cairo_set_source_rgb(m_cr, 0.145, 0.388, 0.922);
    else if (m_hoverButton) cairo_set_source_rgb(m_cr, 0.294, 0.561, 0.980);
    else cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
    cairo_fill(m_cr);
    drawText(m_cr, "Load .sf2...", btn.x, btn.y + 7.5, btn.w, "Sans Bold 10",
             1.0, 1.0, 1.0, 1.0, PANGO_ALIGN_CENTER);

    // Bank, Patch & Search card
    drawRoundedRect(m_cr, 20.0, 114.0, 460.0, 72.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    auto drawSmallBtn = [&](const Rect& r, const char* label, bool hover, bool enabled) {
        drawRoundedRect(m_cr, r.x, r.y, r.w, r.h, 5.0);
        if (!enabled) cairo_set_source_rgb(m_cr, 0.15, 0.17, 0.22);
        else if (hover) cairo_set_source_rgb(m_cr, 0.24, 0.28, 0.36);
        else cairo_set_source_rgb(m_cr, 0.18, 0.21, 0.27);
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, 0.27, 0.31, 0.39);
        cairo_set_line_width(m_cr, 1.0);
        cairo_stroke(m_cr);
        drawText(m_cr, label, r.x, r.y + 4.0, r.w, "Sans Bold 9.5",
                 enabled ? 0.92 : 0.42, enabled ? 0.94 : 0.45, enabled ? 0.98 : 0.50, 1.0,
                 PANGO_ALIGN_CENTER);
    };

    const bool hasPresets = status.loaded && !status.presets.empty();
    drawText(m_cr, "Bank", 30.0, 125.0, 34.0, "Sans 9", 0.80, 0.84, 0.90, 1.0);
    drawSmallBtn(prevBankRect(), "<", m_hoverPrevBank, hasPresets);
    drawSmallBtn(nextBankRect(), ">", m_hoverNextBank, hasPresets);

    const Rect bbox = bankBoxRect();
    drawRoundedRect(m_cr, bbox.x, bbox.y, bbox.w, bbox.h, 5.0);
    cairo_set_source_rgb(m_cr, (m_hoverBankBox && hasPresets) ? 0.16 : 0.10,
                         (m_hoverBankBox && hasPresets) ? 0.19 : 0.12,
                         (m_hoverBankBox && hasPresets) ? 0.25 : 0.16);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, (m_dropdownMode == DropdownMode::Bank) ? 0.231 : 0.25,
                         (m_dropdownMode == DropdownMode::Bank) ? 0.510 : 0.29,
                         (m_dropdownMode == DropdownMode::Bank) ? 0.965 : 0.37);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    char bankStr[32] = "---";
    if (hasPresets) {
        std::snprintf(bankStr, sizeof(bankStr), "%03d", currentSelectedBank(status, m_activeChannel));
    }
    drawText(m_cr, bankStr, bbox.x + 6.0, bbox.y + 5.0, bbox.w - 22.0, "Sans 9.5",
             hasPresets ? 0.94 : 0.48, hasPresets ? 0.96 : 0.52, hasPresets ? 0.99 : 0.58, 1.0);
    drawText(m_cr, (m_dropdownMode == DropdownMode::Bank) ? "▲" : "▼",
             bbox.x + bbox.w - 18.0, bbox.y + 6.0, 14.0, "Sans 7.5",
             hasPresets ? 0.72 : 0.40, hasPresets ? 0.78 : 0.44, hasPresets ? 0.86 : 0.50, 1.0,
             PANGO_ALIGN_CENTER);

    drawText(m_cr, "Patch", 186.0, 125.0, 40.0, "Sans 9", 0.80, 0.84, 0.90, 1.0);
    drawSmallBtn(prevPatchRect(), "<", m_hoverPrevPatch, hasPresets);
    drawSmallBtn(nextPatchRect(), ">", m_hoverNextPatch, hasPresets);

    const Rect pbox = patchBoxRect();
    drawRoundedRect(m_cr, pbox.x, pbox.y, pbox.w, pbox.h, 5.0);
    cairo_set_source_rgb(m_cr, (m_hoverPatchBox && hasPresets) ? 0.16 : 0.10,
                         (m_hoverPatchBox && hasPresets) ? 0.19 : 0.12,
                         (m_hoverPatchBox && hasPresets) ? 0.25 : 0.16);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, (m_dropdownMode == DropdownMode::Patch) ? 0.231 : 0.25,
                         (m_dropdownMode == DropdownMode::Patch) ? 0.510 : 0.29,
                         (m_dropdownMode == DropdownMode::Patch) ? 0.965 : 0.37);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    std::string patchLabel = "No patches";
    if (hasPresets) {
        const int idx = std::clamp(status.selectedPresetIndices[static_cast<size_t>(m_activeChannel)],
                                   0, static_cast<int>(status.presets.size()) - 1);
        patchLabel = formatPatchEntry(status.presets[static_cast<size_t>(idx)]);
    }
    drawText(m_cr, patchLabel.c_str(), pbox.x + 8.0, pbox.y + 5.0, pbox.w - 26.0, "Sans 9.5",
             hasPresets ? 0.94 : 0.48, hasPresets ? 0.96 : 0.52, hasPresets ? 0.99 : 0.58, 1.0,
             PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);
    drawText(m_cr, (m_dropdownMode == DropdownMode::Patch) ? "▲" : "▼",
             pbox.x + pbox.w - 20.0, pbox.y + 6.0, 14.0, "Sans 7.5",
             hasPresets ? 0.72 : 0.40, hasPresets ? 0.78 : 0.44, hasPresets ? 0.86 : 0.50, 1.0,
             PANGO_ALIGN_CENTER);

    // Search input box
    const Rect sbox = searchBoxRect();
    drawRoundedRect(m_cr, sbox.x, sbox.y, sbox.w, sbox.h, 5.0);
    cairo_set_source_rgb(m_cr, (m_searchFocused || m_hoverSearchBox) ? 0.12 : 0.09,
                         (m_searchFocused || m_hoverSearchBox) ? 0.14 : 0.11,
                         (m_searchFocused || m_hoverSearchBox) ? 0.19 : 0.15);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, m_searchFocused ? 0.231 : 0.24,
                         m_searchFocused ? 0.510 : 0.28,
                         m_searchFocused ? 0.965 : 0.36);
    cairo_set_line_width(m_cr, m_searchFocused ? 1.5 : 1.0);
    cairo_stroke(m_cr);

    if (m_searchQuery.empty()) {
        const char* placeholder = m_searchFocused
                                      ? "Type preset name (e.g. piano, organ, strings)..."
                                      : "Search presets by text...";
        drawText(m_cr, placeholder, sbox.x + 10.0, sbox.y + 5.0, sbox.w - 36.0, "Sans 9",
                 0.48, 0.54, 0.62, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_END);
    } else {
        std::string displayQuery = m_searchQuery + (m_searchFocused ? "|" : "");
        drawText(m_cr, displayQuery.c_str(), sbox.x + 10.0, sbox.y + 5.0, sbox.w - 38.0, "Sans 9.5",
                 0.94, 0.96, 0.99, 1.0, PANGO_ALIGN_LEFT, PANGO_ELLIPSIZE_START);
        const Rect clr = searchClearRect();
        drawText(m_cr, "×", clr.x, clr.y + 1.0, clr.w, "Sans Bold 11",
                 m_hoverSearchClear ? 0.98 : 0.65, m_hoverSearchClear ? 0.98 : 0.72,
                 m_hoverSearchClear ? 1.0 : 0.80, 1.0, PANGO_ALIGN_CENTER);
    }

    // Presets browser button next to search box
    {
        const Rect pbtn = presetsButtonRect();
        const bool canBrowse = hasPresets;
        drawRoundedRect(m_cr, pbtn.x, pbtn.y, pbtn.w, pbtn.h, 5.0);
        if (!canBrowse) {
            cairo_set_source_rgb(m_cr, 0.14, 0.16, 0.21);
        } else if (m_browserOpen) {
            cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
        } else {
            cairo_set_source_rgb(m_cr, m_hoverPresetsBtn ? 0.24 : 0.18,
                                 m_hoverPresetsBtn ? 0.28 : 0.21,
                                 m_hoverPresetsBtn ? 0.36 : 0.27);
        }
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, canBrowse ? 0.27 : 0.20, canBrowse ? 0.33 : 0.23, canBrowse ? 0.42 : 0.29);
        cairo_set_line_width(m_cr, 1.0);
        cairo_stroke(m_cr);
        drawText(m_cr, "Presets", pbtn.x, pbtn.y + 5.0, pbtn.w, "Sans Bold 9",
                 canBrowse ? 0.94 : 0.45, canBrowse ? 0.96 : 0.50, canBrowse ? 1.0 : 0.58, 1.0,
                 PANGO_ALIGN_CENTER);
    }

    // Volume, Mod, Reverb & Chorus card
    drawRoundedRect(m_cr, 20.0, 194.0, 460.0, 68.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    // Coarse & Fine Tuning card
    drawRoundedRect(m_cr, 20.0, 272.0, 460.0, 42.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    auto drawPillBtn = [&](const Rect& r, const char* label, bool active, bool hover, bool dimmed = false) {
        drawRoundedRect(m_cr, r.x, r.y, r.w, r.h, 11.0);
        if (active) {
            cairo_set_source_rgb(m_cr, hover ? 0.294 : 0.231, hover ? 0.561 : 0.510, hover ? 0.980 : 0.965);
        } else {
            cairo_set_source_rgb(m_cr, hover ? 0.24 : 0.18, hover ? 0.28 : 0.21, hover ? 0.36 : 0.27);
        }
        cairo_fill(m_cr);
        const double ta = dimmed ? 0.50 : 1.0;
        drawText(m_cr, label, r.x, r.y + 4.0, r.w, "Sans Bold 8.5",
                 active ? 1.0 : 0.80, active ? 1.0 : 0.84, active ? 1.0 : 0.90, ta, PANGO_ALIGN_CENTER);
    };

    drawPillBtn(resetTuneRect(), "Reset", false, m_hoverResetTune);

    // Portamento card
    drawRoundedRect(m_cr, 20.0, 322.0, 460.0, 42.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    const bool portaEnabled = m_controller ? (m_controller->getParamNormalized(activeParam(kParamPortamentoEnabled)) >= 0.5) : false;
    const bool portaLegato = m_controller ? (m_controller->getParamNormalized(activeParam(kParamPortamentoMode)) >= 0.5) : false;
    drawPillBtn(portaToggleRect(), portaEnabled ? "Porta: ON" : "Porta: OFF", portaEnabled, m_hoverPortaToggle);
    drawPillBtn(portaModeRect(), portaLegato ? "Legato" : "Retrig", portaEnabled, m_hoverPortaMode, !portaEnabled);

    // ADSR card
    drawRoundedRect(m_cr, 20.0, 372.0, 460.0, 114.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    drawText(m_cr, "Envelope (ADSR)", 34.0, 380.0, 140.0, "Sans Bold 9.5",
             0.88, 0.91, 0.96, 1.0);
    if (!adsrEnabled) {
        drawText(m_cr, "SF2 native (15 ms anti-click)", 158.0, 381.0, 134.0, "Sans 8",
                 0.55, 0.61, 0.69, 1.0);
    }

    drawPillBtn(resetAdsrRect(), "Reset", false, m_hoverResetAdsr);
    drawPillBtn(adsrToggleRect(), adsrEnabled ? "ADSR: ON" : "ADSR: OFF", adsrEnabled, m_hoverAdsrToggle);

    // Draw all 9 sliders uniformly
    const auto& allSliders = sliders();
    for (int i = 0; i < static_cast<int>(allSliders.size()); ++i) {
        const auto& spec = allSliders[static_cast<size_t>(i)];
        const double val = m_controller ? m_controller->getParamNormalized(activeParam(spec.paramId)) : spec.defaultValue;
        const bool dimmed = (spec.isAdsr && !adsrEnabled) || (spec.paramId == kParamGlideTime && !portaEnabled);
        const double alpha = dimmed ? 0.45 : 1.0;

        drawText(m_cr, spec.label, spec.labelRect.x, spec.labelRect.y, spec.labelRect.w, "Sans 9",
                 0.82, 0.86, 0.92, alpha);

        drawRoundedRect(m_cr, spec.trackRect.x, spec.trackRect.y, spec.trackRect.w, spec.trackRect.h, 3.0);
        cairo_set_source_rgba(m_cr, 0.08, 0.09, 0.12, 1.0);
        cairo_fill(m_cr);

        if (spec.isBipolar) {
            const double centerX = spec.trackRect.x + spec.trackRect.w * 0.5;
            const double thumbX = spec.trackRect.x + spec.trackRect.w * val;
            const double fx = std::min(centerX, thumbX);
            const double fw = std::abs(thumbX - centerX);
            if (fw > 1.0) {
                drawRoundedRect(m_cr, fx, spec.trackRect.y, fw, spec.trackRect.h, 3.0);
                cairo_set_source_rgba(m_cr, 0.231, 0.510, 0.965, alpha);
                cairo_fill(m_cr);
            }
            cairo_set_source_rgba(m_cr, 0.45, 0.50, 0.60, 0.6);
            cairo_rectangle(m_cr, centerX - 0.5, spec.trackRect.y - 2.0, 1.0, spec.trackRect.h + 4.0);
            cairo_fill(m_cr);
        } else {
            const double fillW = std::max(0.0, spec.trackRect.w * val);
            if (fillW > 1.0) {
                drawRoundedRect(m_cr, spec.trackRect.x, spec.trackRect.y, fillW, spec.trackRect.h, 3.0);
                cairo_set_source_rgba(m_cr, 0.231, 0.510, 0.965, dimmed ? 0.35 : 1.0);
                cairo_fill(m_cr);
            }
        }

        const double thumbX = spec.trackRect.x + spec.trackRect.w * val;
        const double thumbY = spec.trackRect.y + spec.trackRect.h * 0.5;
        const double thumbR = (m_draggingSliderIdx == i || m_hoverSliderIdx == i) ? 7.5 : 6.5;
        cairo_arc(m_cr, thumbX, thumbY, thumbR, 0.0, 2.0 * 3.14159265358979323846);
        cairo_set_source_rgba(m_cr, 0.95, 0.97, 1.0, dimmed ? 0.55 : 1.0);
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgba(m_cr, 0.231, 0.510, 0.965, dimmed ? 0.45 : 1.0);
        cairo_set_line_width(m_cr, 1.6);
        cairo_stroke(m_cr);

        char valBuf[32] = {};
        formatSliderValue(spec.paramId, val, valBuf, sizeof(valBuf));
        drawText(m_cr, valBuf, spec.valueRect.x, spec.valueRect.y, spec.valueRect.w, "Sans Bold 8.5",
                 0.86, 0.90, 0.95, alpha, PANGO_ALIGN_RIGHT);
    }

    drawVelocityPanel();

    if (m_dropdownMode != DropdownMode::Closed && hasPresets) {
        drawDropdown(status);
    }

    // Full path tooltip on hover
    if (m_hoverPath && m_dropdownMode == DropdownMode::Closed && !status.path.empty()) {
        const std::string tipText = hasError ? ("Expected: " + status.path) : status.path;
        PangoLayout* layout = pango_cairo_create_layout(m_cr);
        PangoFontDescription* desc = pango_font_description_from_string("Sans 8.5");
        pango_layout_set_font_description(layout, desc);
        pango_font_description_free(desc);

        constexpr double kMaxTipW = kWidth - 48.0;
        pango_layout_set_width(layout, static_cast<int>(kMaxTipW * PANGO_SCALE));
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_text(layout, tipText.c_str(), -1);

        int tw = 0, th = 0;
        pango_layout_get_pixel_size(layout, &tw, &th);

        constexpr double kPadX = 10.0;
        constexpr double kPadY = 6.0;
        const double boxW = static_cast<double>(tw) + kPadX * 2.0;
        const double boxH = static_cast<double>(th) + kPadY * 2.0;
        const double boxX = std::clamp(24.0, 16.0, static_cast<double>(kWidth) - boxW - 16.0);
        const double boxY = 109.0;

        // Subtle shadow
        drawRoundedRect(m_cr, boxX + 2.0, boxY + 3.0, boxW, boxH, 6.0);
        cairo_set_source_rgba(m_cr, 0.0, 0.0, 0.0, 0.45);
        cairo_fill(m_cr);

        // Tooltip background & border
        drawRoundedRect(m_cr, boxX, boxY, boxW, boxH, 6.0);
        cairo_set_source_rgba(m_cr, 0.078, 0.094, 0.133, 0.97);
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, hasError ? 0.85 : 0.32, hasError ? 0.35 : 0.42, hasError ? 0.35 : 0.58);
        cairo_set_line_width(m_cr, 1.0);
        cairo_stroke(m_cr);

        cairo_save(m_cr);
        cairo_set_source_rgb(m_cr, 0.95, 0.97, 1.0);
        cairo_move_to(m_cr, boxX + kPadX, boxY + kPadY);
        pango_cairo_show_layout(m_cr, layout);
        cairo_new_path(m_cr);
        cairo_restore(m_cr);
        g_object_unref(layout);
    }

    if (m_browserOpen) {
        drawSf2Browser(status);
    }

    cairo_restore(m_cr); // end main panel translation

    cairo_surface_flush(m_backSurface);
    m_cr = origCr;
    cairo_set_source_surface(m_cr, m_backSurface, 0.0, 0.0);
    cairo_paint(m_cr);

    cairo_surface_flush(m_surface);
    XFlush(m_display);
}

void X11View::drawVelocityPanel() {
    // Card background
    drawRoundedRect(m_cr, 492.0, 48.0, 188.0, 438.0, 8.0);
    cairo_set_source_rgb(m_cr, 0.129, 0.149, 0.192);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.20, 0.23, 0.29);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    drawText(m_cr, "Velocity Curve", 504.0, 58.0, 114.0, "Sans Bold 9.5", 0.90, 0.93, 0.97, 1.0);

    // Reset button
    const Rect rbtn = resetVelRect();
    drawRoundedRect(m_cr, rbtn.x, rbtn.y, rbtn.w, rbtn.h, 10.0);
    cairo_set_source_rgb(m_cr, m_hoverResetVel ? 0.24 : 0.18,
                         m_hoverResetVel ? 0.28 : 0.21,
                         m_hoverResetVel ? 0.36 : 0.27);
    cairo_fill(m_cr);
    drawText(m_cr, "Reset", rbtn.x, rbtn.y + 3.0, rbtn.w, "Sans Bold 8",
             0.84, 0.88, 0.94, 1.0, PANGO_ALIGN_CENTER);

    // Graph box
    const Rect vg = velGraphRect();
    cairo_set_source_rgb(m_cr, 0.085, 0.098, 0.128);
    cairo_rectangle(m_cr, vg.x, vg.y, vg.w, vg.h);
    cairo_fill_preserve(m_cr);
    cairo_set_source_rgb(m_cr, 0.24, 0.28, 0.36);
    cairo_set_line_width(m_cr, 1.0);
    cairo_stroke(m_cr);

    // 4x4 grid
    cairo_set_source_rgba(m_cr, 0.30, 0.36, 0.46, 0.35);
    cairo_set_line_width(m_cr, 0.8);
    for (int i = 1; i < 4; ++i) {
        const double frac = i * 0.25;
        cairo_move_to(m_cr, vg.x + frac * vg.w, vg.y);
        cairo_line_to(m_cr, vg.x + frac * vg.w, vg.y + vg.h);
        cairo_move_to(m_cr, vg.x, vg.y + frac * vg.h);
        cairo_line_to(m_cr, vg.x + vg.w, vg.y + frac * vg.h);
    }
    cairo_stroke(m_cr);

    // Diagonal linear reference (dashed)
    const double dashes[2] = {4.0, 4.0};
    cairo_set_dash(m_cr, dashes, 2, 0.0);
    cairo_set_source_rgba(m_cr, 0.45, 0.52, 0.64, 0.35);
    cairo_move_to(m_cr, vg.x, vg.y + vg.h);
    cairo_line_to(m_cr, vg.x + vg.w, vg.y);
    cairo_stroke(m_cr);
    cairo_set_dash(m_cr, nullptr, 0, 0.0);

    // OUT / IN axis labels
    drawText(m_cr, "OUT", vg.x + 6.0, vg.y + 4.0, 32.0, "Sans Bold 7.5", 0.55, 0.62, 0.72, 0.85);
    drawText(m_cr, "IN", vg.x + vg.w - 22.0, vg.y + vg.h - 14.0, 18.0, "Sans Bold 7.5",
             0.55, 0.62, 0.72, 0.85, PANGO_ALIGN_RIGHT);

    const VelocityCurve curve{
        m_controller ? m_controller->getParamNormalized(activeParam(kParamVelP1X)) : kDefaultVelP1X,
        m_controller ? m_controller->getParamNormalized(activeParam(kParamVelP1Y)) : kDefaultVelP1Y,
        m_controller ? m_controller->getParamNormalized(activeParam(kParamVelP2X)) : kDefaultVelP2X,
        m_controller ? m_controller->getParamNormalized(activeParam(kParamVelP2Y)) : kDefaultVelP2Y,
    };

    // Shaded area under curve
    cairo_save(m_cr);
    cairo_rectangle(m_cr, vg.x, vg.y, vg.w, vg.h);
    cairo_clip(m_cr);

    constexpr int kSteps = 64;
    cairo_move_to(m_cr, vg.x, vg.y + vg.h);
    for (int i = 0; i <= kSteps; ++i) {
        const float tx = static_cast<float>(i) / kSteps;
        const float ty = curve.evaluate(tx);
        cairo_line_to(m_cr, vg.x + tx * vg.w, vg.y + (1.0 - ty) * vg.h);
    }
    cairo_line_to(m_cr, vg.x + vg.w, vg.y + vg.h);
    cairo_close_path(m_cr);
    cairo_set_source_rgba(m_cr, 0.231, 0.510, 0.965, 0.16);
    cairo_fill(m_cr);

    // Curve stroke
    for (int i = 0; i <= kSteps; ++i) {
        const float tx = static_cast<float>(i) / kSteps;
        const float ty = curve.evaluate(tx);
        const double px = vg.x + tx * vg.w;
        const double py = vg.y + (1.0 - ty) * vg.h;
        if (i == 0) cairo_move_to(m_cr, px, py);
        else cairo_line_to(m_cr, px, py);
    }
    cairo_set_source_rgb(m_cr, 0.30, 0.62, 0.99);
    cairo_set_line_width(m_cr, 2.2);
    cairo_stroke(m_cr);
    cairo_restore(m_cr);

    // Control points P1 & P2
    auto drawHandle = [&](int idx, double pxNorm, double pyNorm, const char* tag) {
        const double hx = vg.x + pxNorm * vg.w;
        const double hy = vg.y + (1.0 - pyNorm) * vg.h;
        const bool active = (m_draggingVelPoint == idx || m_hoverVelPoint == idx);
        const double rad = active ? 7.5 : 6.0;

        cairo_new_path(m_cr);
        cairo_arc(m_cr, hx, hy, rad, 0.0, 2.0 * 3.14159265358979323846);
        cairo_set_source_rgb(m_cr, active ? 1.0 : 0.94, active ? 1.0 : 0.96, 1.0);
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, 0.231, 0.510, 0.965);
        cairo_set_line_width(m_cr, 2.0);
        cairo_stroke(m_cr);

        const double tx = (hx + 20.0 > vg.x + vg.w) ? (hx - 20.0) : (hx + 8.0);
        const double ty = (hy - 14.0 < vg.y) ? (hy + 6.0) : (hy - 14.0);
        drawText(m_cr, tag, tx, ty, 20.0, "Sans Bold 7.5", 0.85, 0.91, 0.98, 0.9);
    };
    drawHandle(0, curve.p1x, curve.p1y, "P1");
    drawHandle(1, curve.p2x, curve.p2y, "P2");

    // Readout of P1 & P2 in MIDI velocity units (0..127)
    char p1Buf[64] = {}, p2Buf[64] = {};
    std::snprintf(p1Buf, sizeof(p1Buf), "P1: In %d -> Out %d",
                  static_cast<int>(std::lround(curve.p1x * 127.0)),
                  static_cast<int>(std::lround(curve.p1y * 127.0)));
    std::snprintf(p2Buf, sizeof(p2Buf), "P2: In %d -> Out %d",
                  static_cast<int>(std::lround(curve.p2x * 127.0)),
                  static_cast<int>(std::lround(curve.p2y * 127.0)));
    drawText(m_cr, p1Buf, 506.0, 264.0, 160.0, "Sans 8.5", 0.78, 0.84, 0.92, 1.0);
    drawText(m_cr, p2Buf, 506.0, 284.0, 160.0, "Sans 8.5", 0.78, 0.84, 0.92, 1.0);

    // Quick curve preset buttons
    drawText(m_cr, "Quick Presets", 506.0, 330.0, 160.0, "Sans Bold 8.5", 0.65, 0.72, 0.82, 1.0);
    static constexpr const char* kPresetNames[4] = {"Linear", "Soft", "Hard", "Fixed 127"};
    for (int p = 0; p < 4; ++p) {
        const Rect pr = velPresetRect(p);
        const bool hov = (m_hoverVelPreset == p);
        drawRoundedRect(m_cr, pr.x, pr.y, pr.w, pr.h, 5.0);
        cairo_set_source_rgb(m_cr, hov ? 0.24 : 0.18, hov ? 0.28 : 0.21, hov ? 0.36 : 0.27);
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, 0.27, 0.32, 0.40);
        cairo_set_line_width(m_cr, 1.0);
        cairo_stroke(m_cr);
        drawText(m_cr, kPresetNames[p], pr.x, pr.y + 3.0, pr.w, "Sans Bold 8",
                 0.88, 0.92, 0.98, 1.0, PANGO_ALIGN_CENTER);
    }

    // Pre-volume Insert Output selector
    drawText(m_cr, "Insert Out (Pre-Vol)", 506.0, 424.0, 162.0, "Sans Bold 8.5", 0.65, 0.72, 0.82, 1.0);
    const int activeIns = m_controller ? insertBusFromNorm(m_controller->getParamNormalized(activeParam(kParamInsertBus))) : 0;
    static constexpr const char* kInsLabels[5] = {"Main", "1", "2", "3", "4"};
    for (int b = 0; b <= kNumInsertBuses; ++b) {
        const Rect ir = insertBtnRect(b);
        const bool isActive = (b == activeIns);
        const bool hov = (m_hoverInsertBtn == b);
        drawRoundedRect(m_cr, ir.x, ir.y, ir.w, ir.h, 5.0);
        if (isActive) {
            cairo_set_source_rgb(m_cr, hov ? 0.294 : 0.231, hov ? 0.561 : 0.510, hov ? 0.980 : 0.965);
        } else {
            cairo_set_source_rgb(m_cr, hov ? 0.24 : 0.18, hov ? 0.28 : 0.21, hov ? 0.36 : 0.27);
        }
        cairo_fill_preserve(m_cr);
        cairo_set_source_rgb(m_cr, isActive ? 0.35 : 0.27, isActive ? 0.62 : 0.32, isActive ? 0.99 : 0.40);
        cairo_set_line_width(m_cr, 1.0);
        cairo_stroke(m_cr);
        drawText(m_cr, kInsLabels[b], ir.x, ir.y + 3.5, ir.w, "Sans Bold 8",
                 isActive ? 1.0 : 0.84, isActive ? 1.0 : 0.88, isActive ? 1.0 : 0.94, 1.0, PANGO_ALIGN_CENTER);
    }
}


} // namespace SuperSimpleSF2
