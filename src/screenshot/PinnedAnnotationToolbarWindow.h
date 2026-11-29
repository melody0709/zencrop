#pragma once

#include "screenshot/ScreenshotAnnotationLegacy.h"
#include "screenshot/ScreenshotFontCache.h"
#include "screenshot/ScreenshotTypes.h"
#include "screenshot/annotation/AnnotationEditSession.h"
#include "screenshot/annotation/AnnotationModel.h"
#include "screenshot/editor/ScreenshotEditorState.h"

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
    PinnedToolbarSurfaceOutput& out);

class PinnedAnnotationToolbarWindow {
public:
    struct Callbacks {
        std::function<void(ScreenshotToolbarCommand command, POINT screenAnchor)> onCommand;
        std::function<bool(ScreenshotToolbarCommand command, POINT screenPt, const RECT& trackRect)> onSliderDrag;
        std::function<bool(ScreenshotToolbarCommand command, POINT screenPt, const RECT& pickerRect)> onColorPickerDrag;
        std::function<void()> onEndDrag;
    };

    PinnedAnnotationToolbarWindow(
        HWND ownerPinHwnd,
        ScreenshotEditorState& editorState,
        const AnnotationDocument& document,
        const AnnotationEditSession& editSession,
        Callbacks callbacks);
    ~PinnedAnnotationToolbarWindow();

    bool IsValid() const { return m_window && IsWindow(m_window); }
    HWND GetHwnd() const { return m_window; }

    void Show();
    void Hide();
    void Refresh();
    void RepositionAroundOwner();

private:
    HWND m_ownerHwnd = nullptr;
    HWND m_window = nullptr;
    ScreenshotEditorState& m_editorState;
    const AnnotationDocument& m_document;
    const AnnotationEditSession& m_editSession;
    Callbacks m_callbacks;
    ScreenshotFontCache m_fontCache;
    ScreenshotColorPickerSvCache m_svCache;
    std::vector<ScreenshotToolbarButton> m_buttons;
    std::vector<RECT> m_panelRectsScreen;
    RECT m_windowScreenRect = {};
    bool m_visible = false;
    bool m_trackingMouseLeave = false;

    static void RegisterWindowClass();
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    bool HitTestButtonScreen(POINT ptScreen, ScreenshotToolbarButton& outBtn) const;
    bool IsPointInVisiblePanels(POINT ptScreen) const;
    void HandleHoverMove(POINT ptScreen);
};
