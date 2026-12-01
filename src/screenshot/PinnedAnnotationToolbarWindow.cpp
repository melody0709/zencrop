#include "screenshot/PinnedAnnotationToolbarWindow.h"

#include "screenshot/ScreenshotAnnotationHelpers.h"
#include "screenshot/ScreenshotPixelUtils.h"
#include "screenshot/ScreenshotToolbarText.h"
#include "screenshot/editor/ScreenshotCommandKind.h"
#include "screenshot/editor/ScreenshotCommandPayloadMap.h"
#include "window/WindowCapturePrivacy.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <shellscalingapi.h>
#include <windowsx.h>

namespace {

const wchar_t* kPinnedAnnotationToolbarClass = L"ZenCrop.PinnedAnnotationToolbar";
std::once_flag s_pinnedToolbarClassReg;

void PremultiplySurfacePixelsLocal(DWORD* pixels, size_t count) {
    if (!pixels) return;
    for (size_t i = 0; i < count; ++i) {
        const DWORD px = pixels[i];
        const DWORD a = (px >> 24) & 0xFF;
        if (a == 255) continue;
        if (a == 0) {
            pixels[i] = 0;
            continue;
        }
        const DWORD r = (((px >> 16) & 0xFF) * a + 127) / 255;
        const DWORD g = (((px >> 8) & 0xFF) * a + 127) / 255;
        const DWORD b = ((px & 0xFF) * a + 127) / 255;
        pixels[i] = (a << 24) | (r << 16) | (g << 8) | b;
    }
}

} // namespace

void PinnedAnnotationToolbarWindow::RegisterWindowClass() {
    std::call_once(s_pinnedToolbarClassReg, []() {
        WNDCLASSEXW wcex = {};
        wcex.cbSize = sizeof(wcex);
        wcex.style = CS_HREDRAW | CS_VREDRAW;
        wcex.lpfnWndProc = WndProc;
        wcex.hInstance = GetModuleHandleW(nullptr);
        wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wcex.lpszClassName = kPinnedAnnotationToolbarClass;
        RegisterClassExW(&wcex);
    });
}

PinnedAnnotationToolbarWindow::PinnedAnnotationToolbarWindow(
    HWND ownerPinHwnd,
    ScreenshotEditorState& editorState,
    const AnnotationDocument& document,
    const AnnotationEditSession& editSession,
    Callbacks callbacks, const RecordingToolbarControls* recording)
    : m_ownerHwnd(ownerPinHwnd),
      m_editorState(editorState),
      m_document(document),
      m_editSession(editSession),
      m_callbacks(std::move(callbacks)),
      m_recording(recording) {
    RegisterWindowClass();
    if (!m_recording && (!m_ownerHwnd || !IsWindow(m_ownerHwnd))) return;

    m_window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_NOACTIVATE |
            (m_recording ? WS_EX_APPWINDOW : WS_EX_TOOLWINDOW),
        kPinnedAnnotationToolbarClass,
        L"",
        WS_POPUP,
        0, 0, 1, 1,
        m_ownerHwnd,
        nullptr,
        GetModuleHandleW(nullptr),
        this);
    if (m_recording && m_window && !RequireWindowCaptureExclusion(m_window)) {
        DestroyWindow(m_window);
    }
}

PinnedAnnotationToolbarWindow::~PinnedAnnotationToolbarWindow() {
    if (m_window && IsWindow(m_window)) {
        DestroyWindow(m_window);
    }
    m_window = nullptr;
}

bool PinnedAnnotationToolbarWindow::Show() {
    if (!IsValid()) return false;
    m_visible = true;
    if (!RepositionAroundOwner() && m_recording) {
        m_visible = false;
        return false;
    }
    ShowWindow(m_window, SW_SHOWNOACTIVATE);
    return true;
}

void PinnedAnnotationToolbarWindow::Hide() {
    m_visible = false;
    ScreenshotEditorSyncHoverToolbar(
        m_editorState, ScreenshotToolbarCommand::Confirm, ScreenshotToolbarCommand::Confirm, false);
    ScreenshotEditorSyncHoveredToolbarChrome(m_editorState, 0, 0, 0, 0, L"");
    if (IsValid()) {
        ShowWindow(m_window, SW_HIDE);
    }
}

void PinnedAnnotationToolbarWindow::Refresh() {
    if (!m_visible || !IsValid()) return;
    RepositionAroundOwner();
}

bool PinnedAnnotationToolbarWindow::RepositionAroundOwner() {
    if (!m_visible || !IsValid()) return false;

    RECT ownerRc = {};
    if (m_recording) ownerRc = m_recording->selection;
    else if (!GetWindowRect(m_ownerHwnd, &ownerRc)) return false;
    HMONITOR monitor = MonitorFromRect(&ownerRc, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    RECT workRc = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (monitor && GetMonitorInfoW(monitor, &mi)) {
        workRc = mi.rcWork;
    }

    UINT dpi = (std::max)(96u, GetDpiForWindow(m_ownerHwnd));
    if (m_recording && monitor) {
        UINT dpiY = dpi;
        GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &dpi, &dpiY);
    }
    const auto scale = [dpi](int v) { return MulDiv(v, static_cast<int>(dpi), 96); };
    const int workW = (std::max)(1, static_cast<int>(workRc.right - workRc.left));
    const int workH = (std::max)(1, static_cast<int>(workRc.bottom - workRc.top));
    const int surfW = (std::min)(workW, scale(820));
    const int surfH = (std::min)(workH, scale(760));

    const int ownerCenterX = (ownerRc.left + ownerRc.right) / 2;
    int surfLeft = ownerCenterX - surfW / 2;
    if (surfLeft + surfW > workRc.right) surfLeft = workRc.right - surfW;
    if (surfLeft < workRc.left) surfLeft = workRc.left;

    const bool hasDrawingTool = ScreenshotIsDrawingToolCommand(ScreenshotEditorActiveTool(m_editorState));
    const int gap = scale(6);
    const int stackH = m_recording ? scale(48) * 3 + scale(6) * 2 :
        (hasDrawingTool ? scale(48 + 6 + 48) : scale(48));
    int barTopScreen = static_cast<int>(ownerRc.bottom) + gap;
    if (barTopScreen + stackH > workRc.bottom &&
        static_cast<int>(ownerRc.top) - gap - stackH >= workRc.top) {
        barTopScreen = static_cast<int>(ownerRc.top) - gap - stackH;
    }
    const int maxBarTop = (std::max)(static_cast<int>(workRc.top), static_cast<int>(workRc.bottom) - stackH);
    barTopScreen = (std::clamp)(barTopScreen, static_cast<int>(workRc.top), maxBarTop);

    const int belowRoom = static_cast<int>(workRc.bottom) - (barTopScreen + stackH);
    const int aboveRoom = barTopScreen - static_cast<int>(workRc.top);
    int surfTop = (belowRoom >= scale(595) || belowRoom >= aboveRoom)
        ? (barTopScreen - scale(48))
        : (barTopScreen + stackH + scale(16) - surfH);
    if (surfTop + surfH > workRc.bottom) surfTop = workRc.bottom - surfH;
    if (surfTop < workRc.top) surfTop = workRc.top;

    m_windowScreenRect = { surfLeft, surfTop, surfLeft + surfW, surfTop + surfH };

    return ScreenshotPresentTopDownArgbLayeredWindow(
        m_window,
        POINT{ surfLeft, surfTop },
        SIZE{ surfW, surfH },
        255,
        [&](HDC memDc, DWORD* bits) {
            PinnedToolbarSurfaceOutput renderOut;
            if (!ScreenshotRenderPinnedToolbarSurface(
                bits,
                surfW,
                surfH,
                memDc,
                m_fontCache,
                static_cast<int>(dpi),
                m_windowScreenRect,
                ownerRc,
                workRc,
                m_editorState,
                m_document,
                m_editSession,
                m_svCache,
                renderOut,
                m_recording)) return false;
            m_buttons = std::move(renderOut.buttons);
            m_panelRectsScreen = std::move(renderOut.panelRectsScreen);
            if (m_keyboardButton >= m_buttons.size()) m_keyboardButton = 0;
            PremultiplySurfacePixelsLocal(bits, static_cast<size_t>(surfW) * static_cast<size_t>(surfH));
            return true;
        });
}

bool PinnedAnnotationToolbarWindow::HitTestButtonScreen(
    POINT ptScreen,
    ScreenshotToolbarButton& outBtn) const {
    for (auto it = m_buttons.rbegin(); it != m_buttons.rend(); ++it) {
        if (it->enabled && PtInRect(&it->rect, ptScreen)) {
            outBtn = *it;
            return true;
        }
    }
    return false;
}

bool PinnedAnnotationToolbarWindow::IsPointInVisiblePanels(POINT ptScreen) const {
    for (const RECT& rc : m_panelRectsScreen) {
        if (PtInRect(&rc, ptScreen)) return true;
    }
    ScreenshotToolbarButton unused;
    return HitTestButtonScreen(ptScreen, unused);
}

void PinnedAnnotationToolbarWindow::HandleHoverMove(POINT ptScreen) {
    ScreenshotToolbarButton hit = {};
    const bool hasHit = HitTestButtonScreen(ptScreen, hit);
    const wchar_t* label = hasHit ? ScreenshotToolbarTooltipTextLocal(hit.command, hit.label.c_str()) : L"";
    const ScreenshotToolbarCommand newCmd = hasHit ? hit.command : ScreenshotToolbarCommand::Confirm;
    const RECT prevRc = {
        ScreenshotEditorHoveredToolbarRectLeft(m_editorState),
        ScreenshotEditorHoveredToolbarRectTop(m_editorState),
        ScreenshotEditorHoveredToolbarRectRight(m_editorState),
        ScreenshotEditorHoveredToolbarRectBottom(m_editorState)
    };
    const bool same =
        ScreenshotEditorHoveredToolbarButton(m_editorState) == newCmd &&
        EqualRect(&prevRc, &hit.rect);
    if (same) return;

    if (hasHit && label && label[0]) {
        ScreenshotEditorSyncHoverToolbar(m_editorState, newCmd, ScreenshotToolbarCommand::Confirm, true);
        ScreenshotEditorSyncHoveredToolbarChrome(
            m_editorState, hit.rect.left, hit.rect.top, hit.rect.right, hit.rect.bottom, label);
    } else {
        ScreenshotEditorSyncHoverToolbar(
            m_editorState, ScreenshotToolbarCommand::Confirm, ScreenshotToolbarCommand::Confirm, false);
        ScreenshotEditorSyncHoveredToolbarChrome(m_editorState, 0, 0, 0, 0, L"");
    }
    Refresh();
}

LRESULT CALLBACK PinnedAnnotationToolbarWindow::WndProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PinnedAnnotationToolbarWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<PinnedAnnotationToolbarWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<PinnedAnnotationToolbarWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->MessageHandler(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PinnedAnnotationToolbarWindow::MessageHandler(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;

    case WM_CLOSE:
        if (m_callbacks.onClose) {
            m_callbacks.onClose();
            return 0;
        }
        break;

    case WM_KEYDOWN:
        if (!m_recording) break;
        if (wParam == VK_ESCAPE) {
            if (!ScreenshotEditorIsOpenToolGroup(m_editorState, ScreenshotToolbarCommand::Confirm) ||
                !ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::Confirm)) {
                ScreenshotEditorCloseAllToolbarPanels(m_editorState);
                Refresh();
            } else if (m_callbacks.onClose) {
                m_callbacks.onClose();
            }
            return 0;
        }
        if (!m_buttons.empty() && (wParam == VK_TAB || wParam == VK_RIGHT || wParam == VK_LEFT)) {
            const size_t count = m_buttons.size();
            const size_t step = wParam == VK_LEFT || (wParam == VK_TAB && GetKeyState(VK_SHIFT) < 0) ? count - 1 : 1;
            for (size_t i = 0; i < count; ++i) {
                m_keyboardButton = (m_keyboardButton + step) % count;
                const auto& item = m_buttons[m_keyboardButton];
                if (!item.enabled || item.command == ScreenshotToolbarCommand::ConfigConsume) continue;
                HandleHoverMove({(item.rect.left + item.rect.right) / 2, (item.rect.top + item.rect.bottom) / 2});
                break;
            }
            return 0;
        }
        if ((wParam == VK_RETURN || wParam == VK_SPACE) && m_keyboardButton < m_buttons.size()) {
            const auto selected = m_buttons[m_keyboardButton];
            if (selected.enabled && selected.command != ScreenshotToolbarCommand::ConfigConsume && m_callbacks.onCommand) {
                m_callbacks.onCommand(selected.command, {(selected.rect.left + selected.rect.right) / 2,
                    (selected.rect.top + selected.rect.bottom) / 2});
                if (IsWindow(hwnd)) Refresh();
            }
            return 0;
        }
        break;

    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        return IsPointInVisiblePanels(pt) ? HTCLIENT : HTTRANSPARENT;
    }

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            SetCursor(LoadCursorW(nullptr, IDC_HAND));
            return TRUE;
        }
        break;

    case WM_LBUTTONDOWN: {
        POINT ptScreen = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &ptScreen);
        ScreenshotToolbarButton hit = {};
        if (!HitTestButtonScreen(ptScreen, hit)) return 0;

        if (ScreenshotCommandIsColorPickerDrag(hit.command)) {
            ScreenshotEditorSyncColorPickerDrag(
                m_editorState, true, hit.command,
                hit.rect.left, hit.rect.top, hit.rect.right, hit.rect.bottom);
            SetCapture(hwnd);
            if (m_callbacks.onColorPickerDrag) {
                m_callbacks.onColorPickerDrag(hit.command, ptScreen, hit.rect);
            }
            Refresh();
            return 0;
        }
        if (ScreenshotCommandIsSliderControl(hit.command)) {
            ScreenshotEditorSyncSliderDrag(
                m_editorState, true, hit.command,
                hit.rect.left, hit.rect.top, hit.rect.right, hit.rect.bottom);
            SetCapture(hwnd);
            if (m_callbacks.onSliderDrag) {
                m_callbacks.onSliderDrag(hit.command, ptScreen, hit.rect);
            }
            Refresh();
            return 0;
        }
        if (m_callbacks.onCommand) {
            m_callbacks.onCommand(hit.command, ptScreen);
        }
        if (IsWindow(hwnd)) Refresh();
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!m_trackingMouseLeave) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            m_trackingMouseLeave = TrackMouseEvent(&tme) != FALSE;
        }
        POINT ptScreen = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &ptScreen);

        if (ScreenshotEditorIsDraggingSlider(m_editorState)) {
            const RECT rc = {
                ScreenshotEditorSliderDragLeft(m_editorState),
                ScreenshotEditorSliderDragTop(m_editorState),
                ScreenshotEditorSliderDragRight(m_editorState),
                ScreenshotEditorSliderDragBottom(m_editorState)
            };
            if (m_callbacks.onSliderDrag) {
                m_callbacks.onSliderDrag(ScreenshotEditorDraggingSlider(m_editorState), ptScreen, rc);
            }
            Refresh();
            return 0;
        }
        if (ScreenshotEditorIsDraggingColorPicker(m_editorState)) {
            const RECT rc = {
                ScreenshotEditorColorPickerDragLeft(m_editorState),
                ScreenshotEditorColorPickerDragTop(m_editorState),
                ScreenshotEditorColorPickerDragRight(m_editorState),
                ScreenshotEditorColorPickerDragBottom(m_editorState)
            };
            if (m_callbacks.onColorPickerDrag) {
                m_callbacks.onColorPickerDrag(ScreenshotEditorDraggingColorPicker(m_editorState), ptScreen, rc);
            }
            Refresh();
            return 0;
        }

        HandleHoverMove(ptScreen);
        return 0;
    }

    case WM_LBUTTONUP:
        if (ScreenshotEditorIsDraggingSlider(m_editorState) ||
            ScreenshotEditorIsDraggingColorPicker(m_editorState)) {
            if (GetCapture() == hwnd) ReleaseCapture();
            if (m_callbacks.onEndDrag) m_callbacks.onEndDrag();
            Refresh();
            return 0;
        }
        return 0;

    case WM_CAPTURECHANGED:
        if (ScreenshotEditorIsDraggingSlider(m_editorState) ||
            ScreenshotEditorIsDraggingColorPicker(m_editorState)) {
            if (m_callbacks.onEndDrag) m_callbacks.onEndDrag();
        }
        return 0;

    case WM_MOUSELEAVE:
        m_trackingMouseLeave = false;
        if (!ScreenshotEditorIsDraggingSlider(m_editorState) &&
            !ScreenshotEditorIsDraggingColorPicker(m_editorState)) {
            ScreenshotEditorSyncHoverToolbar(
                m_editorState, ScreenshotToolbarCommand::Confirm, ScreenshotToolbarCommand::Confirm, false);
            ScreenshotEditorSyncHoveredToolbarChrome(m_editorState, 0, 0, 0, 0, L"");
            Refresh();
        }
        return 0;

    case WM_NCDESTROY:
        m_window = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
