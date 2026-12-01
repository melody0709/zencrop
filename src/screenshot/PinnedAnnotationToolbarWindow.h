#pragma once

#include "screenshot/ScreenshotAnnotationLegacy.h"
#include "screenshot/ScreenshotFontCache.h"
#include "screenshot/ScreenshotTypes.h"
#include "screenshot/annotation/AnnotationEditSession.h"
#include "screenshot/annotation/AnnotationModel.h"
#include "screenshot/editor/ScreenshotEditorState.h"
#include "window/ScreenRecordingFormat.h"

#include <functional>
#include <vector>
#include <windows.h>

// Implemented in OverlayWindowScreenshot.ToolbarRender.cpp so OverlayWindow and
// PinnedAnnotationToolbarWindow share one toolbar/config/popup/color-picker renderer.
struct PinnedToolbarSurfaceOutput {
    RECT windowScreenRect = {};
    std::vector<ScreenshotToolbarButton> buttons;
    std::vector<RECT> panelRectsScreen;
};

struct RecordingToolbarControls {
    RECT selection{};
    bool ready = true;
    bool saving = false;
    bool exportingAv1 = false;
    int exportPercent = -1;
    bool starting = false;
    bool paused = false;
    bool drawing = false;
    zencrop::capture::ScreenRecordingFormat format = zencrop::capture::ScreenRecordingFormat::Mp4;
    bool cursor = true;
    bool highlight = false;
    bool systemAudio = true;
    bool microphone = false;
    DWORD trailColor = 0;
    DWORD rippleColor = 0;
    unsigned trailDurationMs = 500;
    unsigned rippleDurationMs = 450;
    uint32_t elapsedSeconds = 0;
};

struct RecordingFormatChoice {
    ScreenshotToolbarCommand command;
    zencrop::capture::ScreenRecordingFormat format;
    const wchar_t* label;
};

inline constexpr RecordingFormatChoice kRecordingFormats[]{
    {ScreenshotToolbarCommand::RecordingMp4, zencrop::capture::ScreenRecordingFormat::Mp4, L"MP4"},
    {ScreenshotToolbarCommand::RecordingGif, zencrop::capture::ScreenRecordingFormat::Gif, L"GIF"},
    {ScreenshotToolbarCommand::RecordingApng, zencrop::capture::ScreenRecordingFormat::Apng, L"APNG"},
    {ScreenshotToolbarCommand::RecordingWebP, zencrop::capture::ScreenRecordingFormat::WebP, L"WebP"},
};

inline constexpr DWORD kRecordingEffectColors[]{0x58d447, 0xf05254, 0x5397fa, 0xffcf38};
inline constexpr unsigned kRecordingEffectDurations[]{250, 450, 500, 1000};

bool ScreenshotRenderPinnedToolbarSurface(
    DWORD* surfacePixels,
    int surfaceWidth,
    int surfaceHeight,
    HDC memDc,
    ScreenshotFontCache& fontCache,
    int dpi,
    RECT surfaceScreenRect,
    RECT ownerScreenRect,
    RECT monitorWorkScreenRect,
    ScreenshotEditorState& editorState,
    const AnnotationDocument& document,
    const AnnotationEditSession& editSession,
    ScreenshotColorPickerSvCache& colorPickerSvCache,
    PinnedToolbarSurfaceOutput& out,
    const RecordingToolbarControls* recording = nullptr);

class PinnedAnnotationToolbarWindow {
public:
    struct Callbacks {
        std::function<void(ScreenshotToolbarCommand command, POINT screenAnchor)> onCommand;
        std::function<bool(ScreenshotToolbarCommand command, POINT screenPt, const RECT& trackRect)> onSliderDrag;
        std::function<bool(ScreenshotToolbarCommand command, POINT screenPt, const RECT& pickerRect)> onColorPickerDrag;
        std::function<void()> onEndDrag;
        std::function<void()> onClose;
    };

    PinnedAnnotationToolbarWindow(
        HWND ownerPinHwnd,
        ScreenshotEditorState& editorState,
        const AnnotationDocument& document,
        const AnnotationEditSession& editSession,
        Callbacks callbacks,
        const RecordingToolbarControls* recording = nullptr);
    ~PinnedAnnotationToolbarWindow();

    bool IsValid() const { return m_window && IsWindow(m_window); }
    HWND GetHwnd() const { return m_window; }

    bool Show();
    void Hide();
    void Refresh();
    bool RepositionAroundOwner();
    bool Contains(POINT screenPoint) const { return IsPointInVisiblePanels(screenPoint); }
    const std::vector<RECT>& Panels() const { return m_panelRectsScreen; }

private:
    HWND m_ownerHwnd = nullptr;
    HWND m_window = nullptr;
    ScreenshotEditorState& m_editorState;
    const AnnotationDocument& m_document;
    const AnnotationEditSession& m_editSession;
    Callbacks m_callbacks;
    const RecordingToolbarControls* m_recording = nullptr;
    ScreenshotFontCache m_fontCache;
    ScreenshotColorPickerSvCache m_svCache;
    std::vector<ScreenshotToolbarButton> m_buttons;
    std::vector<RECT> m_panelRectsScreen;
    RECT m_windowScreenRect = {};
    bool m_visible = false;
    bool m_trackingMouseLeave = false;
    size_t m_keyboardButton = 0;

    static void RegisterWindowClass();
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool HitTestButtonScreen(POINT ptScreen, ScreenshotToolbarButton& outBtn) const;
    bool IsPointInVisiblePanels(POINT ptScreen) const;
    void HandleHoverMove(POINT ptScreen);
};
