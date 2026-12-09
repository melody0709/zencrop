#include "OverlayWindow.h"
#include "SmartDetector.h"
#include "SmartDetectorThread.h"
#include "Strings.h"
#include "core/AppMessages.h"
#include "core/WideFormatLabels.h"
#include "core/WideColorUtils.h"
#include "core/WideCompareOps.h"
#include "core/GdiHandles.h"
#include "screenshot/annotation/AnnotationLegacyDocument.h"
#include "screenshot/annotation/AnnotationMigration.h"
#include "screenshot/CropAdjustMath.h"
#include "screenshot/ScreenshotUtils.h"
#include "screenshot/ScreenshotAnnotationHelpers.h"
#include "screenshot/ScreenshotAnnotationGeometry.h"
#include "screenshot/ScreenshotPixelUtils.h"
#include "screenshot/ScreenshotImageUtils.h"
#include "screenshot/ScreenshotToolbarText.h"
#include "screenshot/ScreenshotColorFormat.h"
#include "screenshot/ScreenshotKeyboardShortcuts.h"
#include "screenshot/editor/ScreenshotEditorStyle.h"
#include <windowsx.h>
#include <imm.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shellscalingapi.h>
#include <gdiplus.h>
#include <objidl.h>
#include <cmath>
#include <algorithm>
#include <condition_variable>
#include <format>
#include <optional>
#include <stop_token>
#include <thread>
#include <utility>

const wchar_t* OverlayWindow::ClassName = L"ZenCrop.OverlayWindow";
const int OverlayWindow::HandleSize = 8;
const int OverlayWindow::MinCropSize = 10;
const int OverlayWindow::ClickThreshold = 5;
// S-H-CLOSE-9: external linkage so screenshot-mode ctor real TU can share.
std::once_flag s_overlayClassReg;
static const UINT_PTR RectAnimationTimerId = 0x5A14;
static const UINT_PTR ScreenshotRefreshTimerId = 0x5A15;
static const UINT_PTR ScreenshotToolbarTooltipTimerId = 0x5A16;
static const UINT_PTR ToastHideTimerId = 0x5A17;
static const UINT_PTR QrDetectTimerId = 0x5A19;
static const UINT_PTR AutoMosaicScanTimerId = 0x5A1A;
static const DWORD RectAnimationFrameMs = 16;
static const DWORD ScreenshotRefreshFrameMs = 150;
static const DWORD ScreenshotToolbarTooltipDelayMs = 1000;
static const DWORD ToastDisplayMs = 1500;
static const DWORD QrDetectDebounceMs = 150;
static const DWORD SmartDetectionRequestFrameMs = 8;
static const DWORD HoverMagnifierFrameMs = 16;

// Custom message for marshaling async detection results from background thread to main thread.
// Value mirrored in OverlayWindowScreenshot.cpp as kWmAppSmartResultReady (multi-TU Host).
static const UINT WM_APP_SMART_RESULT_READY = WM_APP + 100;

namespace {

struct QrResultOverlayPayload {
    uint64_t sessionId = 0;
    uint64_t selectionGen = 0;
    QrDetectionResult result;
};

struct QrWorkerJob {
    HWND hwnd = nullptr;
    uint64_t sessionId = 0;
    uint64_t selectionGen = 0;
    int width = 0;
    int height = 0;
    std::vector<DWORD> pixels;
};

} // namespace

struct OverlayQrWorkerState {
    std::mutex mtx;
    std::condition_variable cv;
    bool exitRequested = false;
    std::stop_source activeStop;
    std::optional<QrWorkerJob> pending;
    std::optional<QrResultOverlayPayload> ready;
    std::jthread worker;

    void CancelPending() {
        std::stop_source toStop;
        {
            std::lock_guard<std::mutex> lock(mtx);
            pending.reset();
            ready.reset();
            toStop = activeStop;
        }
        toStop.request_stop();
    }

    void Enqueue(const std::shared_ptr<OverlayQrWorkerState>& self, QrWorkerJob job) {
        std::stop_source toStop;
        {
            std::lock_guard<std::mutex> lock(mtx);
            toStop = activeStop;
            activeStop = std::stop_source{};
            exitRequested = false;
            pending = std::move(job);
            ready.reset();
            if (!worker.joinable()) {
                worker = std::jthread([self](std::stop_token) {
                    for (;;) {
                        QrWorkerJob current;
                        std::stop_token stopToken;
                        {
                            std::unique_lock<std::mutex> lock(self->mtx);
                            self->cv.wait(lock, [&]() {
                                return self->exitRequested || self->pending.has_value();
                            });
                            if (self->exitRequested) return;
                            current = std::move(*self->pending);
                            self->pending.reset();
                            stopToken = self->activeStop.get_token();
                        }
                        if (stopToken.stop_requested()) continue;
                        QrDetectionResult res = DetectQrCodeFromBgraPixels(
                            current.pixels.data(), current.width, current.height, stopToken);
                        if (stopToken.stop_requested() || !res.found || res.text.empty()) {
                            continue;
                        }
                        bool shouldPost = false;
                        {
                            std::lock_guard<std::mutex> lock(self->mtx);
                            if (self->exitRequested || stopToken.stop_requested() || self->pending.has_value()) {
                                continue;
                            }
                            self->ready = QrResultOverlayPayload{
                                current.sessionId, current.selectionGen, std::move(res)
                            };
                            shouldPost = true;
                        }
                        if (shouldPost && current.hwnd && IsWindow(current.hwnd)) {
                            PostMessage(current.hwnd, WM_APP_OVERLAY_QR_READY, 0, 0);
                        }
                    }
                });
            }
        }
        toStop.request_stop();
        cv.notify_one();
    }

    std::optional<QrResultOverlayPayload> TakeReady(uint64_t sid, uint64_t gen) {
        std::lock_guard<std::mutex> lock(mtx);
        if (!ready || ready->sessionId != sid || ready->selectionGen != gen) {
            return std::nullopt;
        }
        auto out = std::move(*ready);
        ready.reset();
        return out;
    }

    void Shutdown() {
        std::stop_source toStop;
        {
            std::lock_guard<std::mutex> lock(mtx);
            exitRequested = true;
            pending.reset();
            ready.reset();
            toStop = activeStop;
        }
        toStop.request_stop();
        cv.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }
};

namespace {

bool IsValidRectLocal(const RECT& rect) {
    return rect.right > rect.left && rect.bottom > rect.top;
}

RECT InflateRectCopyLocal(RECT rect, int dx, int dy) {
    InflateRect(&rect, dx, dy);
    return rect;
}

long long DirtyRectAreaLocal(const RECT& rect) {
    if (!IsValidRectLocal(rect)) return 0;
    return (long long)(rect.right - rect.left) * (long long)(rect.bottom - rect.top);
}

void AddDirtyRectLocal(RECT* rects, int& count, int maxCount, RECT rect) {
    if (!IsValidRectLocal(rect) || count >= maxCount) return;
    rects[count++] = rect;
}

void AddRectDifferenceLocal(RECT rect, RECT subtract, RECT* rects, int& count, int maxCount) {
    if (!IsValidRectLocal(rect)) return;

    RECT inter = {};
    if (!IntersectRect(&inter, &rect, &subtract)) {
        AddDirtyRectLocal(rects, count, maxCount, rect);
        return;
    }

    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.left, rect.top, rect.right, inter.top });
    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.left, inter.bottom, rect.right, rect.bottom });
    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.left, inter.top, inter.left, inter.bottom });
    AddDirtyRectLocal(rects, count, maxCount,
                      { inter.right, inter.top, rect.right, inter.bottom });
}

void AddRectBorderDirtyLocal(RECT rect, int pad, RECT* rects, int& count, int maxCount) {
    if (!IsValidRectLocal(rect)) return;
    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.left - pad, rect.top - pad, rect.right + pad, rect.top + pad });
    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.left - pad, rect.bottom - pad, rect.right + pad, rect.bottom + pad });
    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.left - pad, rect.top - pad, rect.left + pad, rect.bottom + pad });
    AddDirtyRectLocal(rects, count, maxCount,
                      { rect.right - pad, rect.top - pad, rect.right + pad, rect.bottom + pad });
}

int BuildSmartRectAnimationDirtyRectsLocal(RECT oldRect, RECT newRect, int pad,
                                           RECT* rects, int maxCount) {
    int count = 0;
    if (!IsValidRectLocal(oldRect)) {
        AddDirtyRectLocal(rects, count, maxCount, InflateRectCopyLocal(newRect, pad, pad));
        return count;
    }
    if (!IsValidRectLocal(newRect)) {
        AddDirtyRectLocal(rects, count, maxCount, InflateRectCopyLocal(oldRect, pad, pad));
        return count;
    }

    AddRectDifferenceLocal(oldRect, newRect, rects, count, maxCount);
    AddRectDifferenceLocal(newRect, oldRect, rects, count, maxCount);
    AddRectBorderDirtyLocal(oldRect, pad, rects, count, maxCount);
    AddRectBorderDirtyLocal(newRect, pad, rects, count, maxCount);
    return count;
}

RECT UnionDirtyRectsLocal(const RECT* rects, int count) {
    RECT result = {};
    if (count <= 0) return result;
    result = rects[0];
    for (int i = 1; i < count; ++i) {
        UnionRect(&result, &result, &rects[i]);
    }
    return result;
}

long long SumDirtyRectAreasLocal(const RECT* rects, int count) {
    long long total = 0;
    for (int i = 0; i < count; ++i) {
        total += DirtyRectAreaLocal(rects[i]);
    }
    return total;
}

bool ShouldCoalesceDirtyRectsLocal(const RECT* rects, int count, RECT* outUnion) {
    if (count <= 1) return false;
    RECT dirtyUnion = UnionDirtyRectsLocal(rects, count);
    long long unionArea = DirtyRectAreaLocal(dirtyUnion);
    long long splitArea = SumDirtyRectAreasLocal(rects, count);
    if (unionArea <= 0 || splitArea <= 0) return false;
    if (outUnion) {
        *outUnion = dirtyUnion;
    }
    // The layered-window backing DIB is stateful: if we split old/new smart
    // rect damage into several independent commits, any missed border pixel
    // remains visible as a dashed-line ghost. Prefer a single union dirty for
    // correctness. Phase 2 already removed the magnifier from the main overlay,
    // so this union is limited to smart-rect animation work.
    return true;
}

} // namespace

void OverlayWindow::StartRectAnimation(RECT fromRect, RECT newRect) {
    m_runtime.StartAnimation(fromRect, newRect);
    m_runtime.SetLastAnimationFrameTick(0);
    SetTimer(m_window, RectAnimationTimerId, RectAnimationFrameMs, nullptr);
}

void OverlayWindow::PumpRectAnimationFrame(bool force) {
    if (!m_window || !m_runtime.IsAnimationActive()) return;

    DWORD now = GetTickCount();
    if (!force && m_runtime.LastAnimationFrameTick() != 0 &&
        now - m_runtime.LastAnimationFrameTick() < RectAnimationFrameMs) {
        return;
    }
    m_runtime.SetLastAnimationFrameTick(now);

    if (m_runtime.IsAnimationDone()) {
        RECT oldAnimRect = ScreenshotEditorLastDrawnRect(m_editorState);
        KillTimer(m_window, RectAnimationTimerId);
        m_runtime.StopAnimation();
        if (m_state == OverlayState::Hover && ScreenshotEditorHasSmartRect(m_editorState)) {
            RECT dirtyRects[16] = {};
            int dirtyCount = BuildSmartRectAnimationDirtyRectsLocal(
                oldAnimRect,
                ScreenshotEditorSmartRect(m_editorState),
                m_overlaySettings.thickness + 2,
                dirtyRects,
                (int)(sizeof(dirtyRects) / sizeof(dirtyRects[0])));
            RECT dirtyUnion = {};
            if (ShouldCoalesceDirtyRectsLocal(dirtyRects, dirtyCount, &dirtyUnion)) {
                UpdateOverlayPartial(dirtyUnion);
            } else {
                for (int i = 0; i < dirtyCount; ++i) {
                    UpdateOverlayPartial(dirtyRects[i]);
                }
            }
        } else {
            UpdateOverlay();
        }
        return;
    }

    if (m_state == OverlayState::Hover && ScreenshotEditorHasSmartRect(m_editorState)) {
        RECT newAnimRect = m_runtime.CurrentAnimationRect();
        RECT dirtyRects[16] = {};
        int dirtyCount = BuildSmartRectAnimationDirtyRectsLocal(
            ScreenshotEditorLastDrawnRect(m_editorState),
            newAnimRect,
            m_overlaySettings.thickness + 2,
            dirtyRects,
            (int)(sizeof(dirtyRects) / sizeof(dirtyRects[0])));
        RECT dirtyUnion = {};
        if (ShouldCoalesceDirtyRectsLocal(dirtyRects, dirtyCount, &dirtyUnion)) {
            UpdateOverlayPartial(dirtyUnion);
        } else {
            for (int i = 0; i < dirtyCount; ++i) {
                UpdateOverlayPartial(dirtyRects[i]);
            }
        }
    } else {
        UpdateOverlay();
    }
}

void OverlayWindow::CommitOverlay(const RECT* dirtyScreenRect) {
    if (!m_window || !m_memDc || m_bitmapWidth <= 0 || m_bitmapHeight <= 0) return;

    zencrop::ScopedWindowDC hdcScreen(nullptr, GetDC(nullptr));
    if (!hdcScreen) return;

    POINT ptSrc = { 0, 0 };
    SIZE sizeWnd = { m_bitmapWidth, m_bitmapHeight };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };

    if (dirtyScreenRect) {
        RECT dirty = *dirtyScreenRect;
        OffsetRect(&dirty, -ScreenshotEditorScreenRectLeft(m_editorState), -ScreenshotEditorScreenRectTop(m_editorState));
        if (dirty.left < 0) dirty.left = 0;
        if (dirty.top < 0) dirty.top = 0;
        if (dirty.right > m_bitmapWidth) dirty.right = m_bitmapWidth;
        if (dirty.bottom > m_bitmapHeight) dirty.bottom = m_bitmapHeight;

        if (dirty.right > dirty.left && dirty.bottom > dirty.top) {
            UPDATELAYEREDWINDOWINFO ulwi = {};
            ulwi.cbSize = sizeof(ulwi);
            ulwi.hdcDst = hdcScreen.get();
            ulwi.psize = &sizeWnd;
            ulwi.hdcSrc = m_memDc;
            ulwi.pptSrc = &ptSrc;
            ulwi.pblend = &blend;
            ulwi.dwFlags = ULW_ALPHA;
            ulwi.prcDirty = &dirty;
            if (UpdateLayeredWindowIndirect(m_window, &ulwi)) {
                return;
            }
        }
    }

    UpdateLayeredWindow(m_window, hdcScreen.get(), nullptr, &sizeWnd, m_memDc, &ptSrc, 0, &blend, ULW_ALPHA);
}

void OverlayWindow::RegisterWindowClass() {
    WNDCLASSEXW wcex = { sizeof(wcex) };
    wcex.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = GetModuleHandleW(nullptr);
    wcex.hCursor = LoadCursorW(nullptr, IDC_CROSS);
    wcex.lpszClassName = ClassName;
    RegisterClassExW(&wcex);
}

OverlayWindow::OverlayWindow(HWND targetWindow, CropCallback onCropped, bool enableSilentOcrCopy)
    : m_targetWindow(targetWindow),
      m_onCropped(std::move(onCropped)),
      m_enableSilentOcrCopy(enableSilentOcrCopy) {
    // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
    ScreenshotEditorSyncScreenHoverGeometry(
        m_editorState,
        ScreenshotEditorScreenRectLeft(m_editorState),
        ScreenshotEditorScreenRectTop(m_editorState),
        ScreenshotEditorScreenRectRight(m_editorState),
        ScreenshotEditorScreenRectBottom(m_editorState),
        ScreenshotEditorTargetRectLeft(m_editorState),
        ScreenshotEditorTargetRectTop(m_editorState),
        ScreenshotEditorTargetRectRight(m_editorState),
        ScreenshotEditorTargetRectBottom(m_editorState),
        ScreenshotEditorHoveredRectLeft(m_editorState),
        ScreenshotEditorHoveredRectTop(m_editorState),
        ScreenshotEditorHoveredRectRight(m_editorState),
        ScreenshotEditorHoveredRectBottom(m_editorState),
        ScreenshotEditorPendingCropRectLeft(m_editorState),
        ScreenshotEditorPendingCropRectTop(m_editorState),
        ScreenshotEditorPendingCropRectRight(m_editorState),
        ScreenshotEditorPendingCropRectBottom(m_editorState),
        ScreenshotEditorHasHoveredWindow(m_editorState));

    m_overlaySettings = LoadOverlaySettings();

    std::call_once(s_overlayClassReg, []() { RegisterWindowClass(); });

    m_hoveredWindow = targetWindow;
    // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
    // screen=virtual; target=client; hovered starts equal to target (legacy ctor seed).
    const RECT screenRect = GetVirtualScreenRect();
    const RECT targetRect = GetClientRectInScreenSpace(targetWindow);
    ScreenshotEditorSyncScreenHoverGeometry(
        m_editorState,
        screenRect.left,
        screenRect.top,
        screenRect.right,
        screenRect.bottom,
        targetRect.left,
        targetRect.top,
        targetRect.right,
        targetRect.bottom,
        targetRect.left,
        targetRect.top,
        targetRect.right,
        targetRect.bottom,
        ScreenshotEditorPendingCropRectLeft(m_editorState),
        ScreenshotEditorPendingCropRectTop(m_editorState),
        ScreenshotEditorPendingCropRectRight(m_editorState),
        ScreenshotEditorPendingCropRectBottom(m_editorState),
        targetWindow != nullptr);
    m_detectorThread = std::make_unique<SmartDetectorThread>();

    // Background thread callback: marshal result to main thread via PostMessage.
    // MUST NOT access OverlayWindow members here (runs on background thread).
    m_detectorThread->OnResultReady = [this](SmartDetectorThread::Result result) {
        auto* pResult = new SmartDetectorThread::Result(std::move(result));
        if (!PostMessage(m_window, WM_APP_SMART_RESULT_READY, 0, (LPARAM)pResult)) {
            delete pResult;
        }
    };
    // Capture the requested instant before waiting for the pre-overlay window snapshot.
    m_runtime.CaptureFrozenFrame(m_window, ScreenshotEditorScreenRect(m_editorState), LoadScreenshotSettings().includeCursor, ScreenshotEditorIsScreenshotMode(m_editorState));
    m_detectorThread->Start(ScreenshotEditorIsScreenshotMode(m_editorState));

    m_window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        ClassName, L"",
        WS_POPUP,
        ScreenshotEditorScreenRectLeft(m_editorState), ScreenshotEditorScreenRectTop(m_editorState),
        ScreenshotEditorScreenRectRight(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState),
        ScreenshotEditorScreenRectBottom(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState),
        nullptr, nullptr, GetModuleHandleW(nullptr), this
    );

    if (m_window) {
        UpdateOverlay();
    }
}

OverlayWindow::~OverlayWindow() {
    // Stop async detection thread BEFORE destroying window (joins background thread,
    // ensuring no PostMessage to a dead HWND).
    if (m_detectorThread) {
        m_detectorThread->Stop();
    }
    CancelAutoRedactScanState();
    CancelQrDetection();
    if (m_qrState) {
        m_qrState->Shutdown();
    }
    if (m_window) {
        KillTimer(m_window, RectAnimationTimerId);
        KillTimer(m_window, ScreenshotRefreshTimerId);
        KillTimer(m_window, ScreenshotToolbarTooltipTimerId);
        KillTimer(m_window, ToastHideTimerId);
        KillTimer(m_window, QrDetectTimerId);
        KillTimer(m_window, AutoMosaicScanTimerId);

        // NEW-4: drain any WM_APP_SMART_RESULT_READY that the background thread
        // posted between Stop() returning and window destruction. Stop() only
        // guarantees no NEW posts; already-queued messages would be discarded
        // by DestroyWindow, leaking their heap-allocated pResult.
        MSG msg;
        while (PeekMessageW(&msg, m_window, WM_APP_SMART_RESULT_READY,
                            WM_APP_SMART_RESULT_READY, PM_REMOVE)) {
            auto* pResult = reinterpret_cast<SmartDetectorThread::Result*>(msg.lParam);
            delete pResult;
        }
        while (PeekMessageW(&msg, m_window, WM_APP_OVERLAY_QR_READY,
                            WM_APP_OVERLAY_QR_READY, PM_REMOVE)) {
        }
    }
    ResetHoverMagnifierRefreshCache();
    m_hoverMagnifier.DestroyLayeredWindow();
    m_inPlaceOcr.Deactivate(false);
    FreeBitmap();
    if (m_window) {
        DestroyWindow(m_window);
        m_window = nullptr;
    }
    m_runtime.ClearFrozenFrame();
    m_screenshotHintSpriteCache.pixels.clear();
    m_screenshotHintSpriteCache.pixels.shrink_to_fit();
    m_screenshotColorPickerSvCache.pixels.clear();
    m_screenshotColorPickerSvCache.pixels.shrink_to_fit();
    if (auto onClosed = std::exchange(m_onClosed, {})) {
        onClosed();
    }
}

void OverlayWindow::Show() {
    if (m_window) {
        ImmAssociateContextEx(m_window, nullptr, 0);
        POINT initialCursorPt = {};
        bool hasInitialCursor = false;
        if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
            if (GetCursorPos(&initialCursorPt)) {
                hasInitialCursor = true;
                const bool movedSinceInit =
                    initialCursorPt.x != ScreenshotEditorCropCurrentX(m_editorState) ||
                    initialCursorPt.y != ScreenshotEditorCropCurrentY(m_editorState);
                ScreenshotEditorSyncCropDragSession(
                    m_editorState,
                    ScreenshotEditorIsCropDragging(m_editorState),
                    ScreenshotEditorCropStartX(m_editorState),
                    ScreenshotEditorCropStartY(m_editorState),
                    initialCursorPt.x,
                    initialCursorPt.y,
                    ScreenshotEditorCropClickStartX(m_editorState),
                    ScreenshotEditorCropClickStartY(m_editorState),
                    ScreenshotEditorAdjustActionOrdinal(m_editorState),
                    ScreenshotEditorLastSmartPointX(m_editorState),
                    ScreenshotEditorLastSmartPointY(m_editorState));
                if (movedSinceInit) {
                    UpdateOverlay();
                }
            }
            if (ScreenshotEditorIsHoverMagnifierEnabled(m_editorState)) {
                if (hasInitialCursor) {
                    m_hoverMagnifier.SetDpi(GetScreenPointDpiLocal(initialCursorPt));
                }
                m_hoverMagnifier.PrepareLayeredWindow(m_window);
            }
        }
        SetWindowPos(m_window, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE);
        ShowWindow(m_window, SW_SHOW);
        SetForegroundWindow(m_window);
        SetFocus(m_window);
        SetCapture(m_window);
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
            m_state == OverlayState::Hover && hasInitialCursor) {
            UpdateHoverMagnifierForPoint(initialCursorPt, ResolveActiveMagnifierRect(), true, true);
            HMONITOR hintMonitor = nullptr;
            bool hintObscured = false;
            if (EvaluateScreenshotHintHoverState(initialCursorPt, hintMonitor, hintObscured)) {
                UpdateOverlay();
            }
        }
    }
}

HWND OverlayWindow::WindowFromPointExcludingSelf(POINT pt) {
    LONG_PTR exStyle = GetWindowLongPtrW(m_window, GWL_EXSTYLE);
    SetWindowLongPtrW(m_window, GWL_EXSTYLE, exStyle | WS_EX_TRANSPARENT);
    HWND hwndBelow = ::WindowFromPoint(pt);
    SetWindowLongPtrW(m_window, GWL_EXSTYLE, exStyle);

    if (hwndBelow) {
        hwndBelow = GetAncestor(hwndBelow, GA_ROOT);
    }

    if (!hwndBelow || hwndBelow == GetDesktopWindow()) {
        return nullptr;
    }

    wchar_t className[64] = {};
    GetClassNameW(hwndBelow, className, 64);
    // P2: Class name blacklist.
    // NOTE: Progman/WorkerW (desktop) and Shell_TrayWnd/Shell_SecondaryTrayWnd
    // (taskbar) are NOT filtered so desktop icons and
    // taskbar elements (Start button, system tray icons, taskbar buttons).
    // Only filter transient UI elements that should never be screenshot targets.
    if (WideEquals(className, L"Volume33Class") ||    // Volume mixer (Win11)
        WideEquals(className, L"ApplicationFrame") || // UWP frame (without content)
        WideEquals(className, L"Windows.UI.Core.CoreWindow")) { // UWP
        return nullptr;
    }

    return hwndBelow;
}

void OverlayWindow::ScheduleSmartDetection(POINT pt) {
    if (!m_window || m_state != OverlayState::Hover) return;
    StartSmartDetectionForPoint(pt);
}

void OverlayWindow::StartSmartDetectionForPoint(POINT pt) {
    if (!m_detectorThread || m_state != OverlayState::Hover) return;
    if (pt.x == ScreenshotEditorSmartSelectionSuppressedX(m_editorState) &&
        pt.y == ScreenshotEditorSmartSelectionSuppressedY(m_editorState)) {
        return;
    }

    DWORD now = GetTickCount();
    const int dx = pt.x - ScreenshotEditorLastSmartDetectionRequestX(m_editorState);
    const int dy = pt.y - ScreenshotEditorLastSmartDetectionRequestY(m_editorState);
    const bool largeMove = dx * dx + dy * dy >= 64;
    if (ScreenshotEditorLastSmartDetectionRequestTick(m_editorState) != 0 &&
        !largeMove &&
        now - ScreenshotEditorLastSmartDetectionRequestTick(m_editorState) < SmartDetectionRequestFrameMs) {
        // S-B-20: crop-drag session sole on m_editorState.
        ScreenshotEditorSyncCropDragSession(
            m_editorState,
            ScreenshotEditorIsCropDragging(m_editorState),
            ScreenshotEditorCropStartX(m_editorState),
            ScreenshotEditorCropStartY(m_editorState),
            ScreenshotEditorCropCurrentX(m_editorState),
            ScreenshotEditorCropCurrentY(m_editorState),
            ScreenshotEditorCropClickStartX(m_editorState),
            ScreenshotEditorCropClickStartY(m_editorState),
            ScreenshotEditorAdjustActionOrdinal(m_editorState),
            (pt).x,
            (pt).y);
        return;
    }

    // S-B-16: smart-detection request sole on m_editorState.
    ScreenshotEditorSyncSmartDetectionRequest(
        m_editorState, pt.x, pt.y, static_cast<unsigned int>(now));
    // S-B-20: crop-drag session sole on m_editorState.
    ScreenshotEditorSyncCropDragSession(
        m_editorState,
        ScreenshotEditorIsCropDragging(m_editorState),
        ScreenshotEditorCropStartX(m_editorState),
        ScreenshotEditorCropStartY(m_editorState),
        ScreenshotEditorCropCurrentX(m_editorState),
        ScreenshotEditorCropCurrentY(m_editorState),
        ScreenshotEditorCropClickStartX(m_editorState),
        ScreenshotEditorCropClickStartY(m_editorState),
        ScreenshotEditorAdjustActionOrdinal(m_editorState),
        (pt).x,
        (pt).y);

    m_detectorThread->AsyncGetRectByPoint(pt, m_window);
}

void OverlayWindow::UpdateHoveredWindow(POINT pt) {
    if (m_state != OverlayState::Hover) return;

    if (pt.x != ScreenshotEditorSmartSelectionSuppressedX(m_editorState) ||
        pt.y != ScreenshotEditorSmartSelectionSuppressedY(m_editorState)) {
        // S-B-25: smartSelectionSuppressed sole on m_editorState.
        ScreenshotEditorSyncSmartSelectionSuppressed(m_editorState, -1, -1);
    }

    RECT smartRcWheel = ScreenshotEditorSmartRect(m_editorState);
    if (ScreenshotEditorIsWheelSelectionLocked(m_editorState) && ScreenshotEditorHasSmartRect(m_editorState) && !PtInRect(&smartRcWheel, pt)) {
    ScreenshotEditorSetWheelSelectionLocked(m_editorState, false);
    }

    ScheduleSmartDetection(pt);
}

void OverlayWindow::ResetHoverMagnifierRefreshCache() {
    // S-B-17: last hover-magnifier cache sole on m_editorState.
    ScreenshotEditorSyncLastHoverMagnifierCache(m_editorState, -1, -1, 0, 0, 0, 0, 0);
}

void OverlayWindow::ResetSmartHoverAnimationState() {
    if (m_window) {
        KillTimer(m_window, RectAnimationTimerId);
    }
    m_runtime.StopAnimation();
    m_runtime.SetLastAnimationFrameTick(0);
    // S-B-24: lastDrawn sole on m_editorState.
    ScreenshotEditorSyncLastDrawn(
        m_editorState,
        0,
        0,
        0,
        0,
        false);
    ScreenshotEditorSetNeedFullRedraw(m_editorState, true);
}

RECT OverlayWindow::ResolveMagnifierMonitorBounds(POINT pt) const {
    if (HMONITOR hmon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST)) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(hmon, &mi)) {
            return mi.rcMonitor;
        }
    }
    return ScreenshotEditorScreenRect(m_editorState);
}

RECT OverlayWindow::ResolveActiveMagnifierRect() const {
    if (m_state == OverlayState::Adjust) {
        return ScreenshotEditorCropRect(m_editorState);
    }
    if (m_state == OverlayState::DragCreate) {
        return ScreenshotEditorCropDragRect(m_editorState);
    }
    if (m_state == OverlayState::Hover && ScreenshotEditorHasSmartRect(m_editorState)) {
        return ScreenshotEditorSmartRect(m_editorState);
    }
    return {};
}

bool OverlayWindow::IsPointOverScreenshotToolbarUi(POINT pt) const {
    if (!ScreenshotEditorIsScreenshotMode(m_editorState) || m_state != OverlayState::Adjust) {
        return false;
    }
    ScreenshotToolbarCommand tbCmd = ScreenshotToolbarCommand::Confirm;
    if (HitTestScreenshotToolbar(pt, tbCmd)) {
        return true;
    }
    const POINT ptLocal = {
        pt.x - ScreenshotEditorScreenRectLeft(m_editorState),
        pt.y - ScreenshotEditorScreenRectTop(m_editorState)
    };
    for (const RECT& avoidRc : m_screenshotToolbarAvoidRectsLocal) {
        if (PtInRect(&avoidRc, ptLocal)) {
            return true;
        }
    }
    return false;
}

bool OverlayWindow::IsShiftColorFormatTapEligible() const {
    if (!ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !ScreenshotEditorIsHoverMagnifierEnabled(m_editorState) ||
        ScreenshotEditorIsHoldingRefresh(m_editorState) ||
        IsEditingScreenshotText() ||
        m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending() ||
        ScreenshotEditorHasDrawingTool(m_editorState) ||
        ScreenshotEditorIsDrawingAnnotation(m_editorState)) {
        return false;
    }
    if (m_state == OverlayState::Hover) {
        return true;
    }
    if (m_state == OverlayState::Adjust) {
        return static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)) == AdjustAction::None;
    }
    return false;
}

bool OverlayWindow::NudgePhysicalCursor(int dx, int dy) {
    if (dx == 0 && dy == 0) {
        return true;
    }
    POINT cur = {};
    if (!GetPhysicalCursorPos(&cur) && !GetCursorPos(&cur)) {
        return false;
    }
    const RECT screen = ScreenshotEditorScreenRect(m_editorState);
    const long maxX = (std::max)(screen.left, screen.right - 1);
    const long maxY = (std::max)(screen.top, screen.bottom - 1);
    const int targetX = static_cast<int>((std::clamp)(cur.x + static_cast<long>(dx), screen.left, maxX));
    const int targetY = static_cast<int>((std::clamp)(cur.y + static_cast<long>(dy), screen.top, maxY));

    if (!SetPhysicalCursorPos(targetX, targetY)) {
        SetCursorPos(targetX, targetY);
    }
    POINT actualPt = { targetX, targetY };
    if (!GetPhysicalCursorPos(&actualPt)) {
        GetCursorPos(&actualPt);
    }
    m_hasPendingNudgePoint = true;
    m_pendingNudgePoint = actualPt;

    if (m_state == OverlayState::DragCreate && ScreenshotEditorIsCropDragging(m_editorState)) {
        const RECT bounds = ScreenshotEditorCropBounds(m_editorState);
        POINT clamped = actualPt;
        if (clamped.x < bounds.left) clamped.x = bounds.left;
        if (clamped.x > bounds.right) clamped.x = bounds.right;
        if (clamped.y < bounds.top) clamped.y = bounds.top;
        if (clamped.y > bounds.bottom) clamped.y = bounds.bottom;
        ScreenshotEditorSyncCropDragSession(
            m_editorState,
            true,
            ScreenshotEditorCropStartX(m_editorState),
            ScreenshotEditorCropStartY(m_editorState),
            clamped.x,
            clamped.y,
            ScreenshotEditorCropClickStartX(m_editorState),
            ScreenshotEditorCropClickStartY(m_editorState),
            ScreenshotEditorAdjustActionOrdinal(m_editorState),
            ScreenshotEditorLastSmartPointX(m_editorState),
            ScreenshotEditorLastSmartPointY(m_editorState));
        UpdateHoverMagnifierForPoint(clamped, ScreenshotEditorCropDragRect(m_editorState), true, true);
        UpdateOverlay();
        return true;
    }

    ScreenshotEditorSyncCropDragSession(
        m_editorState,
        ScreenshotEditorIsCropDragging(m_editorState),
        ScreenshotEditorCropStartX(m_editorState),
        ScreenshotEditorCropStartY(m_editorState),
        actualPt.x,
        actualPt.y,
        ScreenshotEditorCropClickStartX(m_editorState),
        ScreenshotEditorCropClickStartY(m_editorState),
        ScreenshotEditorAdjustActionOrdinal(m_editorState),
        ScreenshotEditorLastSmartPointX(m_editorState),
        ScreenshotEditorLastSmartPointY(m_editorState));

    if (m_state == OverlayState::Hover) {
        UpdateHoveredWindow(actualPt);
        PumpRectAnimationFrame(false);
        UpdateHoverMagnifierForPoint(actualPt, ResolveActiveMagnifierRect(), true, true);
        if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
            HMONITOR hintMonitor = nullptr;
            bool hintObscured = false;
            if (EvaluateScreenshotHintHoverState(actualPt, hintMonitor, hintObscured)) {
                UpdateOverlay();
            } else if (ScreenshotEditorIsShowCropGuides(m_editorState)) {
                UpdateHoverCrosshairIncremental(actualPt);
            }
        }
        return true;
    }

    if (m_state == OverlayState::Adjust) {
        const AdjustAction adjustAction =
            static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState));
        if (adjustAction != AdjustAction::None) {
            RECT cropAdj = ApplyAdjustActionToRectLocal(
                ScreenshotEditorAdjustStartRect(m_editorState),
                adjustAction,
                ScreenshotEditorAdjustAnchor(m_editorState), actualPt, MinCropSize);
            ScreenshotEditorSyncCropRect(
                m_editorState, cropAdj.left, cropAdj.top, cropAdj.right, cropAdj.bottom);
            if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                ScreenshotEditorIsKeepAspectRatio(m_editorState) &&
                ScreenshotEditorAspectRatio(m_editorState) > 0.0) {
                RECT cropAspect = ApplyAspectRatioToRectLocal(
                    ScreenshotEditorCropRect(m_editorState),
                    adjustAction,
                    ScreenshotEditorAspectRatio(m_editorState),
                    ScreenshotEditorCropBounds(m_editorState), MinCropSize);
                ScreenshotEditorSyncCropRect(
                    m_editorState, cropAspect.left, cropAspect.top, cropAspect.right, cropAspect.bottom);
            }
            ClampCropRect();
            const RECT cropNow = ScreenshotEditorCropRect(m_editorState);
            const POINT samplePt = ScreenshotResolveMagnifierSamplePoint(
                OverlayState::Adjust, adjustAction, cropNow, actualPt);
            UpdateHoverMagnifierForPoint(samplePt, cropNow, true, true);
            UpdateOverlay();
        } else {
            UpdateCursorForPoint(actualPt);
            UpdateHoverMagnifierForPoint(actualPt, ScreenshotEditorCropRect(m_editorState), true, true);
            if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                HMONITOR hintMonitor = nullptr;
                bool hintObscured = false;
                if (EvaluateScreenshotHintHoverState(actualPt, hintMonitor, hintObscured)) {
                    UpdateOverlay();
                }
            }
        }
        return true;
    }
    return true;
}

void OverlayWindow::CycleHoverMagnifierColorFormat() {
    if (!ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !ScreenshotEditorIsHoverMagnifierEnabled(m_editorState)) {
        return;
    }
    m_editorState.hoverMagnifierPrefs.colorFormat =
        GetNextHoverColorFormat(m_editorState.hoverMagnifierPrefs.colorFormat);
    m_hoverMagnifier.SetFormatIndex(
        ScreenshotEditorHoverMagnifierPrefsOf(m_editorState).colorFormat);
    ScreenshotEditorSyncToolSettingsDirty(m_editorState, true);
    FlushScreenshotToolSettingsIfDirty();

    POINT curPt = { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) };
    if (GetPhysicalCursorPos(&curPt) || GetCursorPos(&curPt)) {
        UpdateHoverMagnifierForPoint(curPt, ResolveActiveMagnifierRect(), true, true);
    }
}

void OverlayWindow::ToggleHoverMagnifierCoordMode() {
    if (!ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !ScreenshotEditorIsHoverMagnifierEnabled(m_editorState)) {
        return;
    }
    m_editorState.hoverMagnifierPrefs.relativeCoord =
        !ScreenshotEditorIsHoverMagnifierRelativeCoord(m_editorState);
    m_hoverMagnifier.SetRelativeCoord(m_editorState.hoverMagnifierPrefs.relativeCoord);
    ScreenshotEditorSyncToolSettingsDirty(m_editorState, true);
    FlushScreenshotToolSettingsIfDirty();

    POINT curPt = { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) };
    if (GetPhysicalCursorPos(&curPt) || GetCursorPos(&curPt)) {
        UpdateHoverMagnifierForPoint(curPt, ResolveActiveMagnifierRect(), true, true);
    }
    if (m_state == OverlayState::Adjust) {
        const bool zh = S::IsChinese();
        ShowToast(m_editorState.hoverMagnifierPrefs.relativeCoord
            ? (zh ? L"\u5750\u6807\u6A21\u5F0F\uFF1A\u76F8\u5BF9\u9009\u533A" : L"Coords: Relative to selection")
            : (zh ? L"\u5750\u6807\u6A21\u5F0F\uFF1A\u5168\u5C40\u5C4F\u5E55" : L"Coords: Global screen"));
        UpdateOverlay();
    }
}

void OverlayWindow::ToggleHoverMagnifierVisibility() {
    if (!ScreenshotEditorIsScreenshotMode(m_editorState) ||
        (m_state != OverlayState::Hover && m_state != OverlayState::Adjust) ||
        ScreenshotEditorIsHoldingRefresh(m_editorState) ||
        m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending() ||
        ScreenshotEditorHasDrawingTool(m_editorState) ||
        ScreenshotEditorIsDrawingAnnotation(m_editorState)) {
        return;
    }
    m_editorState.hoverMagnifierPrefs.enabled =
        !ScreenshotEditorIsHoverMagnifierEnabled(m_editorState);
    ScreenshotEditorSyncToolSettingsDirty(m_editorState, true);
    FlushScreenshotToolSettingsIfDirty();
    if (!ScreenshotEditorIsHoverMagnifierEnabled(m_editorState)) {
        ResetHoverMagnifierRefreshCache();
        m_hoverMagnifier.SetVisible(false);
        m_hoverMagnifier.ClearSample();
    } else {
        POINT curPt = { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) };
        if (!GetPhysicalCursorPos(&curPt)) {
            GetCursorPos(&curPt);
        }
        m_hoverMagnifier.SetDpi(GetScreenPointDpiLocal(curPt));
        m_hoverMagnifier.PrepareLayeredWindow(m_window);
        UpdateHoverMagnifierForPoint(curPt, ResolveActiveMagnifierRect(), true, true);
    }
    if (m_state == OverlayState::Adjust) {
        const bool zh = S::IsChinese();
        ShowToast(m_editorState.hoverMagnifierPrefs.enabled
            ? (zh ? L"\u5DF2\u5F00\u542F\u53D6\u8272\u5668" : L"Color picker ON")
            : (zh ? L"\u5DF2\u5173\u95ED\u53D6\u8272\u5668" : L"Color picker OFF"));
    }
    UpdateOverlay();
}

void OverlayWindow::UpdateHoverMagnifierForPoint(POINT pt, const RECT& activeRect, bool allow, bool force) {
    ScreenshotColorPickerVisibilityInput visIn;
    visIn.screenshotMode = ScreenshotEditorIsScreenshotMode(m_editorState);
    visIn.prefEnabled = ScreenshotEditorIsHoverMagnifierEnabled(m_editorState);
    visIn.holdingRefresh = ScreenshotEditorIsHoldingRefresh(m_editorState);
    visIn.inPlaceOcrActive = m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending();
    visIn.drawingSuppressed = !allow ||
        ScreenshotEditorHasDrawingTool(m_editorState) ||
        ScreenshotEditorIsDrawingAnnotation(m_editorState) ||
        IsEditingScreenshotText();
    visIn.cursorOverToolbar = IsPointOverScreenshotToolbarUi(pt);
    visIn.state = m_state;
    visIn.adjustDragging =
        (m_state == OverlayState::Adjust &&
         static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)) != AdjustAction::None);
    visIn.activeRect = activeRect;
    visIn.samplePoint = pt;

    const ScreenshotColorPickerVisibility vis = ScreenshotEvaluateColorPickerVisibility(visIn);
    const DWORD* srcPixels = m_runtime.FrozenPixelCount() > 0
        ? reinterpret_cast<const DWORD*>(m_runtime.FrozenPixelData())
        : reinterpret_cast<const DWORD*>(m_pixels);

    if (!vis.sampleBackground || !srcPixels || m_bitmapWidth <= 0 || m_bitmapHeight <= 0) {
        ResetHoverMagnifierRefreshCache();
        if (m_hoverMagnifier.IsVisible()) {
            m_hoverMagnifier.SetVisible(false);
        }
        m_hoverMagnifier.ClearSample();
        return;
    }

    if (!vis.showPanel) {
        ResetHoverMagnifierRefreshCache();
        if (m_hoverMagnifier.IsVisible()) {
            m_hoverMagnifier.SetVisible(false);
        }
        m_hoverMagnifier.UpdateColorSample(
            pt, srcPixels, m_bitmapWidth, m_bitmapHeight,
            ScreenshotEditorScreenRect(m_editorState), activeRect);
        return;
    }

    if (m_state == OverlayState::Adjust &&
        activeRect.right > activeRect.left && activeRect.bottom > activeRect.top) {
        SetScreenshotOverlayDpi(GetScreenRectCenterDpiLocal(activeRect));
    } else {
        SetScreenshotOverlayDpi(GetScreenPointDpiLocal(pt));
    }
    // Always scale the floating magnifier card to the DPI of the monitor under the cursor.
    m_hoverMagnifier.SetDpi(GetScreenPointDpiLocal(pt));

    if (!force && m_hoverMagnifier.IsVisible()) {
        // OWN-88: pure last-hover cache is read authority on refresh gate.
        const RECT lastHoverRc = {
            ScreenshotEditorLastHoverMagnifierRectLeft(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectTop(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectRight(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectBottom(m_editorState)
        };
        if (pt.x == ScreenshotEditorLastHoverMagnifierPointX(m_editorState) &&
            pt.y == ScreenshotEditorLastHoverMagnifierPointY(m_editorState) &&
            EqualRect(&activeRect, &lastHoverRc)) {
            return;
        }

        DWORD now = GetTickCount();
        if (ScreenshotEditorLastHoverMagnifierUpdateTick(m_editorState) != 0 &&
            now - ScreenshotEditorLastHoverMagnifierUpdateTick(m_editorState) < HoverMagnifierFrameMs) {
            return;
        }
        // S-B-17: keep point/rect; update tick only on pure state.
        ScreenshotEditorSyncLastHoverMagnifierCache(
            m_editorState,
            ScreenshotEditorLastHoverMagnifierPointX(m_editorState),
            ScreenshotEditorLastHoverMagnifierPointY(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectLeft(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectTop(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectRight(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectBottom(m_editorState),
            static_cast<unsigned int>(now));
    } else {
        // S-B-17: keep point/rect; update tick only on pure state.
        ScreenshotEditorSyncLastHoverMagnifierCache(
            m_editorState,
            ScreenshotEditorLastHoverMagnifierPointX(m_editorState),
            ScreenshotEditorLastHoverMagnifierPointY(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectLeft(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectTop(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectRight(m_editorState),
            ScreenshotEditorLastHoverMagnifierRectBottom(m_editorState),
            static_cast<unsigned int>(GetTickCount()));
    }

    if (!m_hoverMagnifier.IsVisible()) {
        m_hoverMagnifier.SetVisible(true);
    }
    m_hoverMagnifier.OnMouseMove(pt, srcPixels, m_bitmapWidth, m_bitmapHeight,
                                 ScreenshotEditorScreenRect(m_editorState), activeRect);
    const RECT monitorBounds = ResolveMagnifierMonitorBounds(pt);
    if (m_hoverMagnifier.RenderLayeredWindow(m_window, monitorBounds, activeRect)) {
        // S-B-17: last hover-magnifier cache sole on m_editorState.
        ScreenshotEditorSyncLastHoverMagnifierCache(
            m_editorState,
            pt.x, pt.y,
            activeRect.left, activeRect.top, activeRect.right, activeRect.bottom,
            ScreenshotEditorLastHoverMagnifierUpdateTick(m_editorState));
    } else {
        ResetHoverMagnifierRefreshCache();
    }
}

void OverlayWindow::ClearSmartHoverSelection(POINT suppressPoint) {
    m_hoveredWindow = nullptr;
    // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
    ScreenshotEditorSyncScreenHoverGeometry(
        m_editorState,
        ScreenshotEditorScreenRectLeft(m_editorState),
        ScreenshotEditorScreenRectTop(m_editorState),
        ScreenshotEditorScreenRectRight(m_editorState),
        ScreenshotEditorScreenRectBottom(m_editorState),
        ScreenshotEditorTargetRectLeft(m_editorState),
        ScreenshotEditorTargetRectTop(m_editorState),
        ScreenshotEditorTargetRectRight(m_editorState),
        ScreenshotEditorTargetRectBottom(m_editorState),
        0,
        0,
        0,
        0,
        ScreenshotEditorPendingCropRectLeft(m_editorState),
        ScreenshotEditorPendingCropRectTop(m_editorState),
        ScreenshotEditorPendingCropRectRight(m_editorState),
        ScreenshotEditorPendingCropRectBottom(m_editorState),
        false);
    // S-B-26: smartRect sole on m_editorState.
    ScreenshotEditorSyncSmartRect(m_editorState, 0, 0, 0, 0);
    ScreenshotEditorSetHasSmartRect(m_editorState, false);
    ScreenshotEditorSetWheelSelectionLocked(m_editorState, false);
    // S-B-20: crop-drag session sole on m_editorState.
    ScreenshotEditorSyncCropDragSession(
        m_editorState,
        ScreenshotEditorIsCropDragging(m_editorState),
        ScreenshotEditorCropStartX(m_editorState),
        ScreenshotEditorCropStartY(m_editorState),
        ScreenshotEditorCropCurrentX(m_editorState),
        ScreenshotEditorCropCurrentY(m_editorState),
        ScreenshotEditorCropClickStartX(m_editorState),
        ScreenshotEditorCropClickStartY(m_editorState),
        ScreenshotEditorAdjustActionOrdinal(m_editorState),
        -1,
        -1);
    // S-B-16: clear smart-detection request sole on m_editorState.
    ScreenshotEditorSyncSmartDetectionRequest(m_editorState, -1, -1, 0);
    // S-B-25: smartSelectionSuppressed sole on m_editorState.
    ScreenshotEditorSyncSmartSelectionSuppressed(
        m_editorState, suppressPoint.x, suppressPoint.y);
    ResetSmartHoverAnimationState();
    ResetHoverMagnifierRefreshCache();
}

void OverlayWindow::ApplySmartDetectionResult(const SmartDetectorThread::Result& result) {
    if (m_state != OverlayState::Hover || !m_detectorThread || !m_detectorThread->IsCurrent(result)) return;
    const bool fallbackChanged = m_browserWindowFallback != (result.browser && result.browserDocument.empty());
    const bool browserFallback = result.browser && result.browserDocument.empty();
    if (result.isHoverRect) {
        if (m_state != OverlayState::Hover) {
            return;
        }
        if (result.pt.x == ScreenshotEditorSmartSelectionSuppressedX(m_editorState) &&
            result.pt.y == ScreenshotEditorSmartSelectionSuppressedY(m_editorState)) {
            return;
        }

        POINT currentPt = {};
        GetCursorPos(&currentPt);
        // S-B-20: crop-drag session sole on m_editorState.
        ScreenshotEditorSyncCropDragSession(
            m_editorState,
            ScreenshotEditorIsCropDragging(m_editorState),
            ScreenshotEditorCropStartX(m_editorState),
            ScreenshotEditorCropStartY(m_editorState),
            (currentPt).x,
            (currentPt).y,
            ScreenshotEditorCropClickStartX(m_editorState),
            ScreenshotEditorCropClickStartY(m_editorState),
            ScreenshotEditorAdjustActionOrdinal(m_editorState),
            ScreenshotEditorLastSmartPointX(m_editorState),
            ScreenshotEditorLastSmartPointY(m_editorState));
        const bool invalidated = result.browser && result.browserStatus == "geometry_invalidated";
        if (!ScreenshotEditorShouldAcceptSmartHover(
                m_editorState, {result.pt.x, result.pt.y}, {currentPt.x, currentPt.y},
                {result.rect.left, result.rect.top, result.rect.right, result.rect.bottom},
                {result.windowRect.left, result.windowRect.top, result.windowRect.right, result.windowRect.bottom},
                result.rectSuccess, invalidated)) {
            return;
        }
        m_browserWindowFallback = browserFallback;
        const bool hoverSuccess = result.rectSuccess && (!invalidated || PtInRect(&result.rect, currentPt));
        if (browserFallback)
            ScreenshotEditorSetWheelSelectionLocked(m_editorState, false);

        // S-B-26: smartRect sole on m_editorState.
        RECT oldSmartRect = ScreenshotEditorSmartRect(m_editorState);
        bool oldHasSmartRect = ScreenshotEditorHasSmartRect(m_editorState);

        if (hoverSuccess) {
            m_hoveredWindow = result.targetHwnd;
            const RECT hoveredSource =
                (result.windowRect.right > result.windowRect.left &&
                 result.windowRect.bottom > result.windowRect.top)
                    ? result.windowRect
                    : result.rect;
            // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
            ScreenshotEditorSyncScreenHoverGeometry(
                m_editorState,
                ScreenshotEditorScreenRectLeft(m_editorState),
                ScreenshotEditorScreenRectTop(m_editorState),
                ScreenshotEditorScreenRectRight(m_editorState),
                ScreenshotEditorScreenRectBottom(m_editorState),
                ScreenshotEditorTargetRectLeft(m_editorState),
                ScreenshotEditorTargetRectTop(m_editorState),
                ScreenshotEditorTargetRectRight(m_editorState),
                ScreenshotEditorTargetRectBottom(m_editorState),
                hoveredSource.left,
                hoveredSource.top,
                hoveredSource.right,
                hoveredSource.bottom,
                ScreenshotEditorPendingCropRectLeft(m_editorState),
                ScreenshotEditorPendingCropRectTop(m_editorState),
                ScreenshotEditorPendingCropRectRight(m_editorState),
                ScreenshotEditorPendingCropRectBottom(m_editorState),
                result.targetHwnd != nullptr);

            // S-B-26: smartRect sole on m_editorState.
            ScreenshotEditorSyncSmartRect(
                m_editorState,
                result.rect.left, result.rect.top, result.rect.right, result.rect.bottom);
            ScreenshotEditorSetHasSmartRect(m_editorState, true);
        } else {
            m_hoveredWindow = nullptr;
            // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
            ScreenshotEditorSyncScreenHoverGeometry(
                m_editorState,
                ScreenshotEditorScreenRectLeft(m_editorState),
                ScreenshotEditorScreenRectTop(m_editorState),
                ScreenshotEditorScreenRectRight(m_editorState),
                ScreenshotEditorScreenRectBottom(m_editorState),
                ScreenshotEditorTargetRectLeft(m_editorState),
                ScreenshotEditorTargetRectTop(m_editorState),
                ScreenshotEditorTargetRectRight(m_editorState),
                ScreenshotEditorTargetRectBottom(m_editorState),
                0,
                0,
                0,
                0,
                ScreenshotEditorPendingCropRectLeft(m_editorState),
                ScreenshotEditorPendingCropRectTop(m_editorState),
                ScreenshotEditorPendingCropRectRight(m_editorState),
                ScreenshotEditorPendingCropRectBottom(m_editorState),
                false);
            ScreenshotEditorSetHasSmartRect(m_editorState, false);
            ScreenshotEditorSetWheelSelectionLocked(m_editorState, false);
        }

        RECT newSmartRect = ScreenshotEditorSmartRect(m_editorState);
        bool smartRectChanged = (ScreenshotEditorHasSmartRect(m_editorState) != oldHasSmartRect) ||
            (ScreenshotEditorHasSmartRect(m_editorState) && !EqualRect(&newSmartRect, &oldSmartRect));
        if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Hover) {
            UpdateHoverMagnifierForPoint(currentPt, ResolveActiveMagnifierRect(), true, false);
        }
        if (smartRectChanged || fallbackChanged) {
            if (!fallbackChanged && ScreenshotEditorHasSmartRect(m_editorState) && oldHasSmartRect) {
                StartRectAnimation(oldSmartRect, newSmartRect);
                ScreenshotEditorSetNeedFullRedraw(m_editorState, false);
            } else {
                UpdateOverlay();
            }
        }
        return;
    }
    if (result.isNavigation) {
        m_browserWindowFallback = browserFallback;
        if (result.navigationSuccess) {
            // S-B-26: smartRect sole on m_editorState.
            RECT oldSmartRect = ScreenshotEditorSmartRect(m_editorState);
            bool oldHasSmartRect = ScreenshotEditorHasSmartRect(m_editorState);
            ScreenshotEditorSyncSmartRect(
                m_editorState,
                result.navigationRect.left, result.navigationRect.top,
                result.navigationRect.right, result.navigationRect.bottom);
            ScreenshotEditorSetHasSmartRect(m_editorState, true);
            ScreenshotEditorSetWheelSelectionLocked(m_editorState, !browserFallback);

            RECT newSmartRect = ScreenshotEditorSmartRect(m_editorState);
            if (oldHasSmartRect && !EqualRect(&oldSmartRect, &newSmartRect)) {
                StartRectAnimation(oldSmartRect, newSmartRect);
                ScreenshotEditorSetNeedFullRedraw(m_editorState, false);
            } else {
                UpdateOverlay();
            }
        }
        return;
    }

    return;
}

// S-E-6: GetCropRect deleted; pure ScreenshotEditorCropDragRect sole.

AdjustAction OverlayWindow::HitTestCropRect(POINT pt) const {
    if (ScreenshotEditorCropRectRight(m_editorState) - ScreenshotEditorCropRectLeft(m_editorState) <= 0 || ScreenshotEditorCropRectBottom(m_editorState) - ScreenshotEditorCropRectTop(m_editorState) <= 0) {
        return AdjustAction::None;
    }

    int hs = GetCropSelectionHitRadiusLocal();
    int left = ScreenshotEditorCropRectLeft(m_editorState), right = ScreenshotEditorCropRectRight(m_editorState);
    int top = ScreenshotEditorCropRectTop(m_editorState), bottom = ScreenshotEditorCropRectBottom(m_editorState);

    bool inLeftZone = pt.x >= left - hs && pt.x <= left + hs;
    bool inRightZone = pt.x >= right - hs && pt.x <= right + hs;
    bool inTopZone = pt.y >= top - hs && pt.y <= top + hs;
    bool inBottomZone = pt.y >= bottom - hs && pt.y <= bottom + hs;
    bool inInnerX = pt.x > left + hs && pt.x < right - hs;
    bool inInnerY = pt.y > top + hs && pt.y < bottom - hs;

    if (inLeftZone && inTopZone) return AdjustAction::ResizeTL;
    if (inRightZone && inTopZone) return AdjustAction::ResizeTR;
    if (inLeftZone && inBottomZone) return AdjustAction::ResizeBL;
    if (inRightZone && inBottomZone) return AdjustAction::ResizeBR;
    if (inTopZone && inInnerX) return AdjustAction::ResizeT;
    if (inBottomZone && inInnerX) return AdjustAction::ResizeB;
    if (inLeftZone && inInnerY) return AdjustAction::ResizeL;
    if (inRightZone && inInnerY) return AdjustAction::ResizeR;

    if (pt.x > left + hs && pt.x < right - hs && pt.y > top + hs && pt.y < bottom - hs) {
        return AdjustAction::Move;
    }

    return AdjustAction::None;
}

// S-E-6: GetCropBounds deleted; pure ScreenshotEditorCropBounds sole.

void OverlayWindow::ClampCropRect() {
    // S-B-28: cropRect sole on m_editorState — local mutate then pure Sync.
    RECT bounds = ScreenshotEditorCropBounds(m_editorState);
    RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (crop.left < bounds.left) crop.left = bounds.left;
    if (crop.top < bounds.top) crop.top = bounds.top;
    if (crop.right > bounds.right) crop.right = bounds.right;
    if (crop.bottom > bounds.bottom) crop.bottom = bounds.bottom;

    if (crop.right - crop.left < MinCropSize) {
        int cx = (crop.left + crop.right) / 2;
        crop.left = cx - MinCropSize / 2;
        crop.right = cx + MinCropSize / 2;
    }
    if (crop.bottom - crop.top < MinCropSize) {
        int cy = (crop.top + crop.bottom) / 2;
        crop.top = cy - MinCropSize / 2;
        crop.bottom = cy + MinCropSize / 2;
    }
    ScreenshotEditorSyncCropRect(m_editorState, crop.left, crop.top, crop.right, crop.bottom);
    const RECT scannedCrop = m_autoMosaicCtrl.ScannedSourceRect();
    if (!EqualRect(&crop, &scannedCrop) && m_autoMosaicCtrl.IsScanInProgress()) {
        CancelAutoRedactScanState();
    }
    m_autoMosaicCtrl.InvalidateIfSelectionChanged(crop);
    if ((m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending()) && !EqualRect(&crop, &m_inPlaceOcrCrop)) {
        m_inPlaceOcr.Deactivate(false);
    }
}

// S-B-30: SyncScreenshotAspectRatioFromCropRect deleted; pure ScreenshotEditorSyncAspectRatioFromCropRect.

bool OverlayWindow::ResizeCropRectByWheel(int wheelDelta) {
    int width = ScreenshotEditorCropRectRight(m_editorState) - ScreenshotEditorCropRectLeft(m_editorState);
    int height = ScreenshotEditorCropRectBottom(m_editorState) - ScreenshotEditorCropRectTop(m_editorState);
    if (width <= 0 || height <= 0 || wheelDelta == 0) return false;

    int notches = wheelDelta / WHEEL_DELTA;
    if (notches == 0) notches = (wheelDelta > 0) ? 1 : -1;

    int step = 2 * abs(notches);
    // S-B-28: cropRect sole on m_editorState.
    RECT r = ScreenshotEditorCropRect(m_editorState);

    if (notches > 0) {
        r.left -= step;
        r.right += step;
        r.top -= step;
        r.bottom += step;
    } else {
        int shrink = (std::min)(step, ((std::min)(width, height) - MinCropSize) / 2);
        if (shrink <= 0) return false;
        r.left += shrink;
        r.right -= shrink;
        r.top += shrink;
        r.bottom -= shrink;
    }

    ScreenshotEditorSyncCropRect(m_editorState, r.left, r.top, r.right, r.bottom);
    if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsKeepAspectRatio(m_editorState) && ScreenshotEditorAspectRatio(m_editorState) > 0.0) {
        RECT aspectCrop = ApplyCenteredAspectRatioToRectLocal(
            ScreenshotEditorCropRect(m_editorState),
            ScreenshotEditorAspectRatio(m_editorState), ScreenshotEditorCropBounds(m_editorState), MinCropSize);
        ScreenshotEditorSyncCropRect(
            m_editorState, aspectCrop.left, aspectCrop.top, aspectCrop.right, aspectCrop.bottom);
    }
    ClampCropRect();
    return true;
}

void OverlayWindow::UpdateCursorForPoint(POINT pt) {
    ScreenshotToolbarCommand toolbarCommand = ScreenshotToolbarCommand::Copy;
    if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Adjust &&
        HitTestScreenshotToolbar(pt, toolbarCommand)) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return;
    }

    if (m_inPlaceOcr.IsActive() && m_state == OverlayState::Adjust) {
        POINT ptLocal = {
            pt.x - ScreenshotEditorScreenRectLeft(m_editorState),
            pt.y - ScreenshotEditorScreenRectTop(m_editorState)
        };
        if (m_inPlaceOcr.IsPointOverText(ptLocal, BuildOverlayInPlaceOcrTransform())) {
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return;
        }
    }

    if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Adjust &&
        ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
        !m_autoMosaicCtrl.HoveredIndices().empty()) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return;
    }

    if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Adjust &&
        UpdateCursorForSelectedScreenshotAnnotation(pt)) {
        return;
    }

    AdjustAction action = HitTestCropRect(pt);
    if (ScreenshotEditorIsScreenshotMode(m_editorState) && action == AdjustAction::None) {
        action = GetCropOuterAdjustActionLocal(ScreenshotEditorCropRect(m_editorState), pt);
    }
    if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Adjust &&
        action != AdjustAction::None && action != AdjustAction::Move) {
        SetCursor(LoadCursorW(nullptr, CursorFromAdjustActionLocal(action)));
        return;
    }

    if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Adjust &&
        ScreenshotEditorHasDrawingTool(m_editorState)) {
        SetCursor(LoadCursorW(nullptr, IDC_CROSS));
        return;
    }

    SetCursor(LoadCursorW(nullptr, CursorFromAdjustActionLocal(action)));
}

void OverlayWindow::DrawCropLabel(int cropLeft, int cropTop, int cropRight, int cropBottom) {
    int cropW = ScreenshotEditorCropRectRight(m_editorState) - ScreenshotEditorCropRectLeft(m_editorState);
    int cropH = ScreenshotEditorCropRectBottom(m_editorState) - ScreenshotEditorCropRectTop(m_editorState);

    // OWN-114: pure crop label via product i18n format (WideStringUtils).
    const std::wstring label = WideFormatCropLabel(
        S::CropLabelFormat(),
        (int)ScreenshotEditorCropRectLeft(m_editorState),
        (int)ScreenshotEditorCropRectTop(m_editorState),
        cropW, cropH);

    zencrop::ScopedHFONT hFont(CreateFontW(-ScaleScreenshotSelectionMetricLocal(15), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
    if (!hFont) return;

    zencrop::ScopedSelectObject oldFont(m_memDc, hFont.get());
    SIZE textSize;
    GetTextExtentPoint32W(m_memDc, label.c_str(), (int)label.size(), &textSize);

    int padX = ScaleScreenshotSelectionMetricLocal(8);
    int padY = ScaleScreenshotSelectionMetricLocal(4);
    int labelW = textSize.cx + padX * 2;
    int labelH = textSize.cy + padY * 2;

    int labelX = cropLeft;
    int labelGap = GetCropSelectionHandleRadiusLocal() + ScaleScreenshotSelectionMetricLocal(4);
    int labelY = cropTop - labelH - labelGap;
    if (labelY < 0) labelY = cropBottom + labelGap;
    {
        int handleRadius = GetCropSelectionHandleRadiusLocal();
        int avoidGap = ScaleScreenshotSelectionMetricLocal(4);
        int handleCy = labelY < cropTop ? cropTop : cropBottom;
        RECT labelRect = { labelX, labelY, labelX + labelW, labelY + labelH };
        RECT handleRect = {
            cropLeft - handleRadius,
            handleCy - handleRadius,
            cropLeft + handleRadius + 1,
            handleCy + handleRadius + 1
        };
        RECT intersection = {};
        if (IntersectRect(&intersection, &labelRect, &handleRect)) {
            labelX = cropLeft + handleRadius + avoidGap;
        }
    }
    if (labelX + labelW > m_bitmapWidth) labelX = m_bitmapWidth - labelW;
    if (labelX < 0) labelX = 0;

    for (int py = labelY; py < labelY + labelH; py++) {
        for (int px = labelX; px < labelX + labelW; px++) {
            if (px >= 0 && px < m_bitmapWidth && py >= 0 && py < m_bitmapHeight) {
                m_pixels[py * m_bitmapWidth + px] = 0xFF000000;
            }
        }
    }

    SetTextColor(m_memDc, RGB(255, 255, 255));
    SetBkMode(m_memDc, TRANSPARENT);
    m_cropLabelRectLocal = { labelX, labelY, labelX + labelW, labelY + labelH };
    RECT textRect = { labelX + padX, labelY + padY, labelX + padX + textSize.cx, labelY + padY + textSize.cy };
    DrawTextW(m_memDc, label.c_str(), -1, &textRect, DT_LEFT | DT_TOP | DT_NOCLIP);

    for (int py = labelY; py < labelY + labelH; py++) {
        for (int px = labelX; px < labelX + labelW; px++) {
            if (px >= 0 && px < m_bitmapWidth && py >= 0 && py < m_bitmapHeight) {
                DWORD& pixel = m_pixels[py * m_bitmapWidth + px];
                if (pixel & 0x00FFFFFF) {
                    pixel = 0xFFFFFFFF;
                } else {
                    pixel = 0xCC000000;
                }
            }
        }
    }
}

void OverlayWindow::DrawHintText() {
    const wchar_t* hint = nullptr;
    if (m_state == OverlayState::Hover) {
        if (!ScreenshotEditorHasSmartRect(m_editorState) && !ScreenshotEditorHasHoveredWindow(m_editorState)) {
            return;
        }
        hint = m_browserWindowFallback ? S::OverlayBrowserFallbackHint() : S::OverlayHoverHint();
    } else if (m_state == OverlayState::Adjust) {
        hint = m_enableSilentOcrCopy ? S::OverlayOcrAdjustHint() : S::OverlayAdjustHint();
    } else {
        return;
    }

    zencrop::ScopedHFONT hFont(CreateFontW(-ScaleScreenshotSelectionMetricLocal(16), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        NONANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
    if (!hFont) return;

    zencrop::ScopedSelectObject oldFont(m_memDc, hFont.get());

    int padX = ScaleScreenshotSelectionMetricLocal(10);
    int padY = ScaleScreenshotSelectionMetricLocal(5);
    // Allow the hint to wrap if a single line would exceed the overlay width.
    int maxTextWidth = std::max(1, m_bitmapWidth - padX * 2);

    RECT measureRect = { 0, 0, maxTextWidth, 0 };
    DrawTextW(m_memDc, hint, -1, &measureRect,
              DT_LEFT | DT_TOP | DT_WORDBREAK | DT_CALCRECT | DT_NOPREFIX | DT_NOCLIP);
    int textW = measureRect.right - measureRect.left;
    int textH = measureRect.bottom - measureRect.top;

    int labelW = textW + padX * 2;
    int labelH = textH + padY * 2;

    int labelX, labelY;
    const int smallGap = ScaleScreenshotSelectionMetricLocal(2);
    const int normalGap = ScaleScreenshotSelectionMetricLocal(4);

    if (m_state == OverlayState::Hover) {
        int cropLeft = ScreenshotEditorHoveredRectLeft(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState);
        int cropTop = ScreenshotEditorHoveredRectTop(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState);
        int cropRight = ScreenshotEditorHoveredRectRight(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState);

        labelX = cropRight - labelW;
        labelY = cropTop - labelH - smallGap;
        if (labelY < 0) labelY = cropTop;
        if (labelX + labelW > m_bitmapWidth) labelX = m_bitmapWidth - labelW;
        if (labelX < cropLeft) labelX = cropLeft;
        if (labelX < 0) labelX = 0;
    } else {
        int cropLeft = ScreenshotEditorCropRectLeft(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState);
        int cropTop = ScreenshotEditorCropRectTop(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState);
        int cropBottom = ScreenshotEditorCropRectBottom(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState);

        labelX = cropLeft;
        int verticalGap = GetCropSelectionHandleRadiusLocal() + normalGap;
        labelY = cropBottom + verticalGap;
        if (labelY + labelH > m_bitmapHeight) {
            labelY = cropTop - labelH - verticalGap;
        }
        if (labelY < 0) labelY = 0;
        {
            int handleRadius = GetCropSelectionHandleRadiusLocal();
            int avoidGap = ScaleScreenshotSelectionMetricLocal(4);
            int handleCy = labelY < cropTop ? cropTop : cropBottom;
            RECT labelRect = { labelX, labelY, labelX + labelW, labelY + labelH };
            RECT handleRect = {
                cropLeft - handleRadius,
                handleCy - handleRadius,
                cropLeft + handleRadius + 1,
                handleCy + handleRadius + 1
            };
            RECT intersection = {};
            if (IntersectRect(&intersection, &labelRect, &handleRect)) {
                labelX = cropLeft + handleRadius + avoidGap;
            }
        }
        if (labelX + labelW > m_bitmapWidth) labelX = m_bitmapWidth - labelW;
        if (labelX < 0) labelX = 0;
    }

    for (int py = labelY; py < labelY + labelH; py++) {
        for (int px = labelX; px < labelX + labelW; px++) {
            if (px >= 0 && px < m_bitmapWidth && py >= 0 && py < m_bitmapHeight) {
                m_pixels[py * m_bitmapWidth + px] = 0xFF000000;
            }
        }
    }

    SetTextColor(m_memDc, RGB(255, 255, 255));
    SetBkMode(m_memDc, TRANSPARENT);
    RECT textRect = { labelX + padX, labelY + padY, labelX + padX + textW, labelY + padY + textH };
    DrawTextW(m_memDc, hint, -1, &textRect,
              DT_LEFT | DT_TOP | DT_WORDBREAK | DT_NOPREFIX | DT_NOCLIP);

    for (int py = labelY; py < labelY + labelH; py++) {
        for (int px = labelX; px < labelX + labelW; px++) {
            if (px >= 0 && px < m_bitmapWidth && py >= 0 && py < m_bitmapHeight) {
                DWORD& pixel = m_pixels[py * m_bitmapWidth + px];
                if (pixel & 0x00FFFFFF) {
                    pixel = 0xFFFFFFFF;
                } else {
                    pixel = 0xCC000000;
                }
            }
        }
    }
}

void OverlayWindow::ShowToast(const std::wstring& text) {
    if (!m_window) return;
    ScreenshotEditorSyncToast(m_editorState, text, static_cast<unsigned int>(GetTickCount()));
    SetTimer(m_window, ToastHideTimerId, ToastDisplayMs, nullptr);
    UpdateOverlay();
}

void OverlayWindow::DrawToast() {
    if (ScreenshotEditorToastText(m_editorState).empty() || !m_memDc || !m_pixels) return;
    DWORD elapsed = GetTickCount() - ScreenshotEditorToastStartTick(m_editorState);
    if (elapsed >= ToastDisplayMs) {
    ScreenshotEditorSyncToast(m_editorState, L"", 0);
        KillTimer(m_window, ToastHideTimerId);
        return;
    }

    zencrop::ScopedHFONT hFont(CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
    if (!hFont) return;

    zencrop::ScopedSelectObject oldFont(m_memDc, hFont.get());
    SIZE textSize = {};
    GetTextExtentPoint32W(m_memDc, ScreenshotEditorToastText(m_editorState).c_str(), (int)ScreenshotEditorToastText(m_editorState).size(), &textSize);

    int padX = 14, padY = 7;
    int boxW = textSize.cx + padX * 2;
    int boxH = textSize.cy + padY * 2;
    int boxX = (m_bitmapWidth - boxW) / 2;
    RECT sharedToastBox = {};
    if (!TryGetActiveScreenshotToastRectLocal(sharedToastBox)) {
        return;
    }
    int boxY = sharedToastBox.top;
    boxX = sharedToastBox.left;
    if (boxX < 0) boxX = 0;
    if (boxY < 0) boxY = 0;

    // Fade out in the last 400ms.
    BYTE alpha = 255;
    if (elapsed > ToastDisplayMs - 400) {
        alpha = (BYTE)((ToastDisplayMs - elapsed) * 255 / 400);
    }

    RECT box = { boxX, boxY, boxX + boxW, boxY + boxH };
    box = ClampRectToBitmapLocal(box, m_bitmapWidth, m_bitmapHeight);
    DWORD bgColor = ((DWORD)alpha << 24) | 0x00000000;
    FillRectPixelsLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, box, bgColor);
    StrokeRectPixelsLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, box, 0xFF3A3A3A, 1);

    SetTextColor(m_memDc, RGB(255, 255, 255));
    SetBkMode(m_memDc, TRANSPARENT);
    RECT textRect = { boxX + padX, boxY + padY, boxX + padX + textSize.cx, boxY + padY + textSize.cy };
    DrawTextW(m_memDc, ScreenshotEditorToastText(m_editorState).c_str(), -1, &textRect, DT_LEFT | DT_TOP | DT_NOCLIP);

    // Post-process: where text was drawn (non-black), keep white; else dim bg.
    for (int py = boxY; py < boxY + boxH; py++) {
        for (int px = boxX; px < boxX + boxW; px++) {
            if (px >= 0 && px < m_bitmapWidth && py >= 0 && py < m_bitmapHeight) {
                DWORD& pixel = m_pixels[py * m_bitmapWidth + px];
                if (pixel & 0x00FFFFFF) {
                    pixel = 0xFF000000 | ((DWORD)alpha << 16) | ((DWORD)alpha << 8) | (DWORD)alpha;
                } else {
                    pixel = ((DWORD)alpha << 24);
                }
            }
        }
    }
}

void OverlayWindow::EnsureBitmap(int width, int height) {
    if (m_memDc && m_bitmap && m_bitmapWidth == width && m_bitmapHeight == height) return;

    FreeBitmap();

    zencrop::ScopedWindowDC hdcScreen(nullptr, GetDC(nullptr));
    if (!hdcScreen) return;
    m_memDc = CreateCompatibleDC(hdcScreen.get());
    if (!m_memDc) return;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* pBits = nullptr;
    m_bitmap = CreateDIBSection(m_memDc, &bmi, DIB_RGB_COLORS, &pBits, nullptr, 0);
    if (!m_bitmap) {
        DeleteDC(m_memDc);
        m_memDc = nullptr;
        return;
    }

    m_oldBitmap = (HBITMAP)SelectObject(m_memDc, m_bitmap);
    m_pixels = (DWORD*)pBits;
    m_bitmapWidth = width;
    m_bitmapHeight = height;
}

void OverlayWindow::FreeBitmap() {
    if (m_memDc) {
        if (m_oldBitmap) {
            SelectObject(m_memDc, m_oldBitmap);
            m_oldBitmap = nullptr;
        }
        if (m_bitmap) {
            DeleteObject(m_bitmap);
            m_bitmap = nullptr;
        }
        DeleteDC(m_memDc);
        m_memDc = nullptr;
    }
    m_pixels = nullptr;
    m_bitmapWidth = 0;
    m_bitmapHeight = 0;
}

// S-H-CLOSE-9: OverlayWindowScreenshot.inl umbrella deleted.
// Screenshot-mode ctor + ColorPicker free helpers are real TUs under src/screenshot/.

void OverlayWindow::UpdateOverlay() {
    if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
        UpdateScreenshotOverlay();
        return;
    }

    int width = ScreenshotEditorScreenRectRight(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState);
    int height = ScreenshotEditorScreenRectBottom(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState);

    if (width <= 0 || height <= 0) return;

    EnsureBitmap(width, height);
    if (!m_pixels) return;

    const DWORD shadePixel = 0x99000000;
    const DWORD clearPixel = 0x01000000;
    COLORREF borderColor = m_overlaySettings.color;
    const DWORD borderPixel = 0xFF000000 | (WideUnpackR(static_cast<unsigned int>(borderColor)) << 16) | (WideUnpackG(static_cast<unsigned int>(borderColor)) << 8) | WideUnpackB(static_cast<unsigned int>(borderColor));
    const int borderThickness = m_overlaySettings.thickness;
    const bool hasFrozenFrame = m_runtime.HasFrozenFrame(width, height);

    auto frozenPixel = [&](size_t index) -> DWORD {
        return m_runtime.FrozenPixelAt(index);
    };

    auto shadedFrozenPixel = [&](size_t index) -> DWORD {
        DWORD src = frozenPixel(index);
        int r = (int)((src >> 16) & 0xFF);
        int g = (int)((src >> 8) & 0xFF);
        int b = (int)(src & 0xFF);
        int factor = 102; // equivalent to the old 0x99 black overlay.
        r = r * factor / 255;
        g = g * factor / 255;
        b = b * factor / 255;
        return 0xFF000000 | (r << 16) | (g << 8) | b;
    };

    auto fillRect = [&](int left, int top, int right, int bottom, DWORD pixel) {
        if (left < 0) left = 0;
        if (top < 0) top = 0;
        if (right > width) right = width;
        if (bottom > height) bottom = height;
        for (int y = top; y < bottom; y++) {
            DWORD* row = m_pixels + (size_t)y * width;
            if (hasFrozenFrame && (pixel == shadePixel || pixel == clearPixel)) {
                for (int x = left; x < right; x++) {
                    size_t index = (size_t)y * width + x;
                    row[x] = (pixel == clearPixel) ? frozenPixel(index) : shadedFrozenPixel(index);
                }
            } else {
                std::fill(row + left, row + right, pixel);
            }
        }
    };

    auto clearRect = [&](int left, int top, int right, int bottom) {
        fillRect(left, top, right, bottom, clearPixel);
    };

    auto drawBorder = [&](int left, int top, int right, int bottom) {
        DrawBorderRectClippedLocal(
            left, top, right, bottom, borderPixel, borderThickness, false, 0, 0, width, height);
    };

    auto drawSelectionMarker = [&](int cx, int cy) {
        Gdiplus::Bitmap bitmap(
            m_bitmapWidth,
            m_bitmapHeight,
            m_bitmapWidth * (INT)sizeof(DWORD),
            PixelFormat32bppARGB,
            reinterpret_cast<BYTE*>(m_pixels));
        Gdiplus::Graphics graphics(&bitmap);
        graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

        auto fillCircle = [&](int radius, DWORD color) {
            Gdiplus::SolidBrush brush(Gdiplus::Color(
                (BYTE)((color >> 24) & 0xFF),
                (BYTE)((color >> 16) & 0xFF),
                (BYTE)((color >> 8) & 0xFF),
                (BYTE)(color & 0xFF)));
            graphics.FillEllipse(
                &brush,
                (Gdiplus::REAL)(cx - radius),
                (Gdiplus::REAL)(cy - radius),
                (Gdiplus::REAL)(radius * 2),
                (Gdiplus::REAL)(radius * 2));
        };

        fillCircle(GetCropSelectionHandleRadiusLocal(), 0xFFFFFFFF);
        fillCircle(GetCropSelectionInnerMarkerRadiusLocal(), borderPixel);
        graphics.Flush(Gdiplus::FlushIntentionFlush);
    };

    if (m_state != OverlayState::Hover) {
    ScreenshotEditorSetNeedFullRedraw(m_editorState, true);
    }

    if (ScreenshotEditorNeedsFullRedraw(m_editorState)) {
    ScreenshotEditorSetNeedFullRedraw(m_editorState, false);
        fillRect(0, 0, width, height, shadePixel);

        if (m_state == OverlayState::Adjust) {
            int cropLeft = ScreenshotEditorCropRectLeft(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState);
            int cropTop = ScreenshotEditorCropRectTop(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState);
            int cropRight = ScreenshotEditorCropRectRight(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState);
            int cropBottom = ScreenshotEditorCropRectBottom(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState);

            clearRect(cropLeft, cropTop, cropRight, cropBottom);
            drawBorder(cropLeft, cropTop, cropRight, cropBottom);

            int midX = (cropLeft + cropRight) / 2;
            int midY = (cropTop + cropBottom) / 2;
            drawSelectionMarker(cropLeft, cropTop);
            drawSelectionMarker(cropRight, cropTop);
            drawSelectionMarker(cropLeft, cropBottom);
            drawSelectionMarker(cropRight, cropBottom);
            drawSelectionMarker(midX, cropTop);
            drawSelectionMarker(midX, cropBottom);
            drawSelectionMarker(cropLeft, midY);
            drawSelectionMarker(cropRight, midY);

            DrawCropLabel(cropLeft, cropTop, cropRight, cropBottom);
        }

        DrawHintText();

        if (m_state != OverlayState::Adjust) {
            RECT lastScreenRect = {};
            bool lastWasSmart = false;
            const HoverBoxLocal hoverBox = ResolveHoverBoxLocal(width, height, &lastScreenRect, &lastWasSmart);
            PaintHoverRegionLocal(0, 0, width, height, hoverBox, false, false);
            ScreenshotEditorSyncLastDrawn(
                m_editorState,
                lastScreenRect.left,
                lastScreenRect.top,
                lastScreenRect.right,
                lastScreenRect.bottom,
                lastWasSmart);

            if (ScreenshotEditorIsCropDragging(m_editorState)) {
                RECT cropRect = ScreenshotEditorCropDragRect(m_editorState);
                if (!IsRectEmpty(&cropRect)) {
                    int cropLeft = cropRect.left - ScreenshotEditorScreenRectLeft(m_editorState);
                    int cropTop = cropRect.top - ScreenshotEditorScreenRectTop(m_editorState);
                    int cropRight = cropRect.right - ScreenshotEditorScreenRectLeft(m_editorState);
                    int cropBottom = cropRect.bottom - ScreenshotEditorScreenRectTop(m_editorState);

                    if (cropLeft < 0) cropLeft = 0;
                    if (cropTop < 0) cropTop = 0;
                    if (cropRight > width) cropRight = width;
                    if (cropBottom > height) cropBottom = height;

                    drawBorder(cropLeft, cropTop, cropRight, cropBottom);
                }
            }
        }
    } else if (m_state == OverlayState::Hover) {
        int oldLeft = ScreenshotEditorLastDrawnRectLeft(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState) - borderThickness;
        int oldTop = ScreenshotEditorLastDrawnRectTop(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState) - borderThickness;
        int oldRight = ScreenshotEditorLastDrawnRectRight(m_editorState) - ScreenshotEditorScreenRectLeft(m_editorState) + borderThickness;
        int oldBottom = ScreenshotEditorLastDrawnRectBottom(m_editorState) - ScreenshotEditorScreenRectTop(m_editorState) + borderThickness;

        if (oldLeft < 0) oldLeft = 0;
        if (oldTop < 0) oldTop = 0;
        if (oldRight > width) oldRight = width;
        if (oldBottom > height) oldBottom = height;

        if (oldRight > oldLeft && oldBottom > oldTop) {
            fillRect(oldLeft, oldTop, oldRight, oldBottom, shadePixel);
        }

        DrawHintText();

        RECT lastScreenRect = {};
        bool lastWasSmart = false;
        const HoverBoxLocal hoverBox = ResolveHoverBoxLocal(width, height, &lastScreenRect, &lastWasSmart);
        PaintHoverRegionLocal(0, 0, width, height, hoverBox, false, false);
        ScreenshotEditorSyncLastDrawn(
            m_editorState,
            lastScreenRect.left,
            lastScreenRect.top,
            lastScreenRect.right,
            lastScreenRect.bottom,
            lastWasSmart);
    }

    CommitOverlay();
}

OverlayWindow::HoverBoxLocal OverlayWindow::ResolveHoverBoxLocal(
    int surfaceWidth,
    int surfaceHeight,
    RECT* outScreenRect,
    bool* outWasSmart) const {
    HoverBoxLocal out;
    if (outScreenRect) *outScreenRect = {};
    if (outWasSmart) *outWasSmart = false;
    if (surfaceWidth <= 0 || surfaceHeight <= 0) return out;

    RECT screenRect = {};
    bool hasSource = false;
    bool dashed = false;
    if (ScreenshotEditorHasSmartRect(m_editorState)) {
        screenRect = m_runtime.IsAnimationActive()
            ? m_runtime.CurrentAnimationRect()
            : ScreenshotEditorSmartRect(m_editorState);
        hasSource = true;
        dashed = true;
    } else if (ScreenshotEditorHasHoveredWindow(m_editorState)) {
        screenRect = ScreenshotEditorHoveredRect(m_editorState);
        hasSource = true;
        dashed = false;
    }
    if (!hasSource) return out;

    if (outScreenRect) *outScreenRect = screenRect;
    if (outWasSmart) *outWasSmart = dashed;

    const int originX = ScreenshotEditorScreenRectLeft(m_editorState);
    const int originY = ScreenshotEditorScreenRectTop(m_editorState);
    int left = static_cast<int>(screenRect.left - originX);
    int top = static_cast<int>(screenRect.top - originY);
    int right = static_cast<int>(screenRect.right - originX);
    int bottom = static_cast<int>(screenRect.bottom - originY);
    left = (std::max)(0, left);
    top = (std::max)(0, top);
    right = (std::min)(surfaceWidth, right);
    bottom = (std::min)(surfaceHeight, bottom);
    if (right > left && bottom > top) {
        out.hasBox = true;
        out.dashed = dashed;
        out.rect = RECT{ left, top, right, bottom };
    }
    return out;
}

void OverlayWindow::DrawBorderRectClippedLocal(
    int left,
    int top,
    int right,
    int bottom,
    DWORD color,
    int thickness,
    bool dashed,
    int clipLeft,
    int clipTop,
    int clipRight,
    int clipBottom) {
    if (!m_pixels || m_bitmapWidth <= 0 || m_bitmapHeight <= 0 || thickness <= 0) return;
    const int width = m_bitmapWidth;
    const int height = m_bitmapHeight;
    const int cLeft = (std::max)(0, clipLeft);
    const int cTop = (std::max)(0, clipTop);
    const int cRight = (std::min)(width, clipRight);
    const int cBottom = (std::min)(height, clipBottom);
    if (cLeft >= cRight || cTop >= cBottom) return;

    constexpr int kDashLen = 8;
    constexpr int kPeriod = 12;

    for (int t = 0; t < thickness; ++t) {
        const int yTop = top + t;
        const int yBot = bottom - 1 - t;
        const int xLeft = left + t;
        const int xRight = right - 1 - t;

        if (dashed) {
            if (yTop >= cTop && yTop < cBottom) {
                int x = (std::max)(xLeft, cLeft);
                const int end = (std::min)(xRight + 1, cRight);
                int pos = x - xLeft;
                while (x < end) {
                    if (pos % kPeriod < kDashLen) m_pixels[static_cast<size_t>(yTop) * width + x] = color;
                    ++x;
                    ++pos;
                }
            }
            if (yBot != yTop && yBot >= cTop && yBot < cBottom) {
                int x = (std::max)(xLeft, cLeft);
                const int end = (std::min)(xRight + 1, cRight);
                int pos = x - xLeft;
                while (x < end) {
                    if (pos % kPeriod < kDashLen) m_pixels[static_cast<size_t>(yBot) * width + x] = color;
                    ++x;
                    ++pos;
                }
            }
            if (xLeft >= cLeft && xLeft < cRight) {
                int y = (std::max)(yTop + 1, cTop);
                const int end = (std::min)(yBot, cBottom);
                int pos = y - yTop;
                while (y < end) {
                    if (pos % kPeriod < kDashLen) m_pixels[static_cast<size_t>(y) * width + xLeft] = color;
                    ++y;
                    ++pos;
                }
            }
            if (xRight != xLeft && xRight >= cLeft && xRight < cRight) {
                int y = (std::max)(yTop + 1, cTop);
                const int end = (std::min)(yBot, cBottom);
                int pos = y - yTop;
                while (y < end) {
                    if (pos % kPeriod < kDashLen) m_pixels[static_cast<size_t>(y) * width + xRight] = color;
                    ++y;
                    ++pos;
                }
            }
        } else {
            if (yTop >= cTop && yTop < cBottom) {
                const int start = (std::max)(left, cLeft);
                const int end = (std::min)(right, cRight);
                for (int x = start; x < end; ++x) {
                    m_pixels[static_cast<size_t>(yTop) * width + x] = color;
                }
            }
            if (yBot != yTop && yBot >= cTop && yBot < cBottom) {
                const int start = (std::max)(left, cLeft);
                const int end = (std::min)(right, cRight);
                for (int x = start; x < end; ++x) {
                    m_pixels[static_cast<size_t>(yBot) * width + x] = color;
                }
            }
            if (xLeft >= cLeft && xLeft < cRight) {
                const int start = (std::max)(top, cTop);
                const int end = (std::min)(bottom, cBottom);
                for (int y = start; y < end; ++y) {
                    m_pixels[static_cast<size_t>(y) * width + xLeft] = color;
                }
            }
            if (xRight != xLeft && xRight >= cLeft && xRight < cRight) {
                const int start = (std::max)(top, cTop);
                const int end = (std::min)(bottom, cBottom);
                for (int y = start; y < end; ++y) {
                    m_pixels[static_cast<size_t>(y) * width + xRight] = color;
                }
            }
        }
    }
}

void OverlayWindow::PaintHoverRegionLocal(
    int dirtyLeft,
    int dirtyTop,
    int dirtyRight,
    int dirtyBottom,
    const HoverBoxLocal& box,
    bool screenshotHover,
    bool paintShadeBackground) {
    if (!m_pixels || m_bitmapWidth <= 0 || m_bitmapHeight <= 0) return;
    const int width = m_bitmapWidth;
    const int height = m_bitmapHeight;
    const int dLeft = (std::max)(0, dirtyLeft);
    const int dTop = (std::max)(0, dirtyTop);
    const int dRight = (std::min)(width, dirtyRight);
    const int dBottom = (std::min)(height, dirtyBottom);
    if (dLeft >= dRight || dTop >= dBottom) return;

    const DWORD shadePixel = screenshotHover ? 0x7F000000u : 0x99000000u;
    const int shadeFactor = screenshotHover ? 128 : 102;
    const DWORD clearPixel = 0x01000000u;
    const COLORREF borderColor = m_overlaySettings.color;
    const DWORD borderPixel = 0xFF000000u |
        (static_cast<DWORD>(WideUnpackR(static_cast<unsigned int>(borderColor))) << 16) |
        (static_cast<DWORD>(WideUnpackG(static_cast<unsigned int>(borderColor))) << 8) |
        static_cast<DWORD>(WideUnpackB(static_cast<unsigned int>(borderColor)));
    const int borderThickness = m_overlaySettings.thickness;
    const bool hasFrozenFrame = m_runtime.HasFrozenFrame(width, height);

    if (paintShadeBackground) {
        for (int y = dTop; y < dBottom; ++y) {
            DWORD* row = m_pixels + static_cast<size_t>(y) * width;
            if (hasFrozenFrame) {
                for (int x = dLeft; x < dRight; ++x) {
                    const DWORD src = m_runtime.FrozenPixelAt(static_cast<size_t>(y) * width + x);
                    const int r = static_cast<int>((src >> 16) & 0xFF) * shadeFactor / 255;
                    const int g = static_cast<int>((src >> 8) & 0xFF) * shadeFactor / 255;
                    const int b = static_cast<int>(src & 0xFF) * shadeFactor / 255;
                    row[x] = 0xFF000000u |
                        (static_cast<DWORD>(r) << 16) |
                        (static_cast<DWORD>(g) << 8) |
                        static_cast<DWORD>(b);
                }
            } else {
                std::fill(row + dLeft, row + dRight, shadePixel);
            }
        }
    }

    if (box.hasBox) {
        RECT dirtyRc = { dLeft, dTop, dRight, dBottom };
        RECT clearRc = {};
        if (IntersectRect(&clearRc, &dirtyRc, &box.rect)) {
            for (int y = clearRc.top; y < clearRc.bottom; ++y) {
                DWORD* row = m_pixels + static_cast<size_t>(y) * width;
                if (hasFrozenFrame) {
                    for (int x = clearRc.left; x < clearRc.right; ++x) {
                        row[x] = m_runtime.FrozenPixelAt(static_cast<size_t>(y) * width + x);
                    }
                } else {
                    std::fill(row + clearRc.left, row + clearRc.right, clearPixel);
                }
            }
        }
        DrawBorderRectClippedLocal(
            box.rect.left, box.rect.top, box.rect.right, box.rect.bottom,
            borderPixel, borderThickness, box.dashed,
            dLeft, dTop, dRight, dBottom);
    }
}

static void BlendAdaptiveGuidePixelLocal(DWORD* pixels, int w, int h, int x, int y) {
    if (!pixels || x < 0 || x >= w || y < 0 || y >= h) return;
    DWORD& px = pixels[static_cast<size_t>(y) * w + x];
    const int r = static_cast<int>((px >> 16) & 0xFF);
    const int g = static_cast<int>((px >> 8) & 0xFF);
    const int b = static_cast<int>(px & 0xFF);
    const int luma = (r * 299 + g * 587 + b * 114) / 1000;
    const int target = luma > 128 ? 24 : 250;
    const int outR = (r * 35 + target * 65) / 100;
    const int outG = (g * 35 + target * 65) / 100;
    const int outB = (b * 35 + target * 65) / 100;
    const DWORD outA = (std::max)(static_cast<DWORD>((px >> 24) & 0xFF), static_cast<DWORD>(210));
    px = (outA << 24) |
        (static_cast<DWORD>(outR) << 16) |
        (static_cast<DWORD>(outG) << 8) |
        static_cast<DWORD>(outB);
}

void OverlayWindow::UpdateOverlayPartial(const RECT& dirtyRect) {
    if (!m_pixels || !ScreenshotEditorHasSmartRect(m_editorState)) return;

    int width = m_bitmapWidth;
    int height = m_bitmapHeight;
    if (width <= 0 || height <= 0) return;

    const bool screenshotHover = ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Hover;

    RECT effectiveDirtyScreen = dirtyRect;
    bool hintIntersects = false;
    if (screenshotHover && m_screenshotHintVisible && !IsRectEmpty(&m_screenshotHintDirtyRectLocal)) {
        const int originX = ScreenshotEditorScreenRectLeft(m_editorState);
        const int originY = ScreenshotEditorScreenRectTop(m_editorState);
        RECT hintDirtyScreen = {
            m_screenshotHintDirtyRectLocal.left + originX,
            m_screenshotHintDirtyRectLocal.top + originY,
            m_screenshotHintDirtyRectLocal.right + originX,
            m_screenshotHintDirtyRectLocal.bottom + originY
        };
        RECT hintInter = {};
        if (IntersectRect(&hintInter, &effectiveDirtyScreen, &hintDirtyScreen)) {
            hintIntersects = true;
            RECT united = {};
            UnionRect(&united, &effectiveDirtyScreen, &hintDirtyScreen);
            effectiveDirtyScreen = united;
        }
    }

    int dLeft = effectiveDirtyScreen.left - ScreenshotEditorScreenRectLeft(m_editorState);
    int dTop = effectiveDirtyScreen.top - ScreenshotEditorScreenRectTop(m_editorState);
    int dRight = effectiveDirtyScreen.right - ScreenshotEditorScreenRectLeft(m_editorState);
    int dBottom = effectiveDirtyScreen.bottom - ScreenshotEditorScreenRectTop(m_editorState);
    if (dLeft < 0) dLeft = 0;
    if (dTop < 0) dTop = 0;
    if (dRight > width) dRight = width;
    if (dBottom > height) dBottom = height;
    if (dLeft >= dRight || dTop >= dBottom) return;

    const RECT dirtyBufferRect = { dLeft, dTop, dRight, dBottom };
    RECT lastScreenRect = {};
    bool lastWasSmart = false;
    const HoverBoxLocal hoverBox = ResolveHoverBoxLocal(width, height, &lastScreenRect, &lastWasSmart);
    PaintHoverRegionLocal(dLeft, dTop, dRight, dBottom, hoverBox, screenshotHover, true);

    if (screenshotHover && m_hoverCrosshairDrawn &&
        ScreenshotEditorIsShowCropGuides(m_editorState)) {
        const int cx = m_hoverCrosshairLocal.x;
        const int cy = m_hoverCrosshairLocal.y;
        if (cy >= dTop && cy < dBottom) {
            for (int x = dLeft; x < dRight; ++x) {
                if (std::abs(x - cx) <= 6) continue;
                BlendAdaptiveGuidePixelLocal(m_pixels, width, height, x, cy);
            }
        }
        if (cx >= dLeft && cx < dRight) {
            for (int y = dTop; y < dBottom; ++y) {
                if (std::abs(y - cy) <= 6) continue;
                BlendAdaptiveGuidePixelLocal(m_pixels, width, height, cx, y);
            }
        }
    }

    // S-B-24: lastDrawn sole on m_editorState.
    ScreenshotEditorSyncLastDrawn(
        m_editorState,
        lastScreenRect.left,
        lastScreenRect.top,
        lastScreenRect.right,
        lastScreenRect.bottom,
        lastWasSmart);

    if (hintIntersects) {
        CompositeScreenshotShortcutHintSprite();
    }
    if (ScreenshotEditorHasToast(m_editorState)) {
        RECT toastLocal = {};
        RECT toastInter = {};
        if (TryGetActiveScreenshotToastRectLocal(toastLocal) &&
            IntersectRect(&toastInter, &dirtyBufferRect, &toastLocal)) {
            DrawToast();
        }
    }

    CommitOverlay(&effectiveDirtyScreen);
}

LRESULT CALLBACK OverlayWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    OverlayWindow* pThis = nullptr;
    if (msg == WM_NCCREATE) {
        CREATESTRUCT* pCreate = (CREATESTRUCT*)lParam;
        pThis = (OverlayWindow*)pCreate->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)pThis);
        pThis->m_window = hwnd;
    } else {
        pThis = (OverlayWindow*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    }

    if (pThis) {
        return pThis->MessageHandler(hwnd, msg, wParam, lParam);
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

bool OverlayWindow::DeliverInPlaceOcrResult(uint64_t requestId, OcrOutput out) {
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (!m_window || !IsWindow(m_window) || m_state != OverlayState::Adjust ||
        !ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !m_inPlaceOcr.AcceptResult(requestId) || !EqualRect(&crop, &m_inPlaceOcrCrop)) {
        return false;
    }
    if (!out.success || (out.textLines.empty() && out.text.empty())) {
        ShowToast(!out.error.empty()
            ? out.error
            : (S::IsChinese() ? L"\u672a\u8bc6\u522b\u5230\u6587\u5b57" : L"No text recognized"));
        UpdateOverlay();
        return true;
    }
    m_inPlaceOcr.SetCallbacks(
        [this]() { UpdateOverlay(); },
        [this](const std::wstring& toast) {
            ShowToast(toast);
            UpdateOverlay();
        },
        [this](const std::wstring& selectedText, const RECT& anchorRect) {
            ReleaseCapture();
            m_inPlaceOcr.Deactivate(false);
            if (m_onTranslateTextRequest && m_onTranslateTextRequest(m_window, anchorRect, selectedText)) {
                ResetHoverMagnifierRefreshCache();
                m_hoverMagnifier.DestroyLayeredWindow();
                DestroyWindow(m_window);
            } else if (m_window && IsWindow(m_window)) {
                SetFocus(m_window);
                SetCapture(m_window);
                UpdateOverlay();
            }
        },
        [this]() { UpdateOverlay(); });
    m_inPlaceOcr.Activate(m_window, crop, std::move(out));
    UpdateCursorForPoint(POINT{ ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) });
    return true;
}

void OverlayWindow::PresentAutoRedactResultSummaryToast(size_t created, bool textScanCompleted) {
    const bool zh = S::IsChinese();
    if (!textScanCompleted) {
        ShowToast(AutoMosaicSessionController::IncompleteTextScanMessage());
        return;
    }
    if (m_autoMosaicCtrl.Regions().empty()) {
        ShowToast(zh ? L"\u672A\u68C0\u6D4B\u5230\u53EF\u8131\u654F\u533A\u57DF" : L"No sensitive regions detected");
        return;
    }
    if (created > 0) {
        ShowToast(zh
            ? std::format(L"\u5DF2\u81EA\u52A8\u8131\u654F {} \u5904\u533A\u57DF", created)
            : std::format(L"Auto-redacted {} region(s)", created));
    } else {
        ShowToast(zh
            ? std::format(L"\u5DF2\u8BC6\u522B {} \u4E2A\u5019\u9009\u533A\u57DF\uFF08\u5355\u51FB\u5207\u6362\u906E\u6321\uFF09", m_autoMosaicCtrl.Regions().size())
            : std::format(L"Detected {} region(s) (click to toggle)", m_autoMosaicCtrl.Regions().size()));
    }
}

void OverlayWindow::DeliverAutoRedactResult(uint64_t generation, AutoRedactOverlayResult payload) {
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (!m_window || !IsWindow(m_window) ||
        m_state != OverlayState::Adjust ||
        !ScreenshotEditorIsScreenshotMode(m_editorState) ||
        generation != m_autoRedactGen || !EqualRect(&crop, &payload.sourceRect)) {
        return;
    }
    if (payload.cancelled) {
        if (m_autoMosaicCtrl.CancelInFlightIfGeneration(generation, payload.sourceRect)) {
            const bool hadPending = m_pendingAutoMosaicExportCommand.has_value() &&
                m_pendingAutoMosaicExportGen == generation;
            m_pendingAutoMosaicExportCommand.reset();
            m_pendingAutoMosaicExportGen = 0;
            KillTimer(m_window, AutoMosaicScanTimerId);
            if (hadPending) {
                ShowToast(S::IsChinese() ? L"\u81EA\u52A8\u8131\u654F\u5DF2\u53D6\u6D88" : L"Auto redact cancelled");
            }
            UpdateOverlay();
        }
        return;
    }
    if (m_pendingAutoMosaicExportCommand.has_value() &&
        m_pendingAutoMosaicExportGen == generation &&
        m_autoMosaicCtrl.IsScanInProgress()) {
        m_autoMosaicCtrl.DeliverResult(
            generation, payload, m_annotationDocument, m_annotationHistory, m_editorState);
        KillTimer(m_window, AutoMosaicScanTimerId);
        const ScreenshotToolbarCommand pendingCmd = *m_pendingAutoMosaicExportCommand;
        m_pendingAutoMosaicExportCommand.reset();
        m_pendingAutoMosaicExportGen = 0;
        if (!payload.textScanCompleted) {
            ShowToast(AutoMosaicSessionController::IncompleteTextScanMessage());
            UpdateOverlay();
            return;
        }
        if (pendingCmd == ScreenshotToolbarCommand::GifShot) {
            HandleScreenshotToolbarCommand(ScreenshotToolbarCommand::GifShot, {});
        } else if (pendingCmd == ScreenshotToolbarCommand::InPlaceOcr) {
            StartOverlayInPlaceOcr();
        } else {
            RunScreenshotCommand(pendingCmd);
        }
        return;
    }
    size_t created = 0;
    const bool textScanCompleted = payload.textScanCompleted;
    if (m_autoMosaicCtrl.QueueOrDeliverResult(
            generation, std::move(payload), m_annotationDocument, m_annotationHistory, m_editorState, created)) {
        KillTimer(m_window, AutoMosaicScanTimerId);
        PresentAutoRedactResultSummaryToast(created, textScanCompleted);
        UpdateOverlay();
    }
}

LRESULT OverlayWindow::MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_APP_SMART_RESULT_READY: {
        // Marshal async detection result from background thread to main thread.
        // pResult is heap-allocated by the OnResultReady callback.
        auto* pResult = reinterpret_cast<SmartDetectorThread::Result*>(lParam);
        if (pResult) {
            ApplySmartDetectionResult(*pResult);
            delete pResult;
        }
        PumpRectAnimationFrame(true);
        return 0;
    }

    case WM_APP_OVERLAY_QR_READY: {
        if (!m_window || !IsWindow(m_window) ||
            m_state != OverlayState::Adjust ||
            !ScreenshotEditorIsScreenshotMode(m_editorState) ||
            !m_qrState) {
            return 0;
        }
        auto ready = m_qrState->TakeReady(m_qrSessionId, m_qrSelectionGen);
        if (ready && ready->result.found && !ready->result.text.empty()) {
            m_qrResult = std::move(ready->result);
            m_qrExpanded = false;
            UpdateOverlay();
        }
        return 0;
    }

    case WM_TIMER:
        if (wParam == RectAnimationTimerId) {
            PumpRectAnimationFrame(true);
            return 0;
        }
        if (wParam == AutoMosaicScanTimerId) {
            bool committed = false;
            size_t created = 0;
            const bool stillScanning = m_autoMosaicCtrl.TickScanAnimationAndCommit(
                m_annotationDocument, m_annotationHistory, m_editorState, committed, created);
            if (committed) {
                KillTimer(hwnd, AutoMosaicScanTimerId);
                PresentAutoRedactResultSummaryToast(created, m_autoMosaicCtrl.LastTextScanCompleted());
                UpdateOverlay();
            } else if (stillScanning) {
                UpdateOverlay();
            } else {
                KillTimer(hwnd, AutoMosaicScanTimerId);
            }
            return 0;
        }
        if (wParam == QrDetectTimerId) {
            KillTimer(hwnd, QrDetectTimerId);
            StartQrDetectionNow();
            return 0;
        }
        if (wParam == ScreenshotRefreshTimerId) {
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsHoldingRefresh(m_editorState) &&
                m_state == OverlayState::Adjust) {
                if (m_hoverMagnifier.IsVisible()) {
                    ResetHoverMagnifierRefreshCache();
                    m_hoverMagnifier.SetVisible(false);
                }
                m_runtime.CaptureFrozenFrame(m_window, ScreenshotEditorScreenRect(m_editorState), LoadScreenshotSettings().includeCursor, ScreenshotEditorIsScreenshotMode(m_editorState));
                UpdateOverlay();
            } else {
    ScreenshotEditorSetHoldingRefresh(m_editorState, false);
                KillTimer(hwnd, ScreenshotRefreshTimerId);
            }
            return 0;
        }
        if (wParam == ScreenshotToolbarTooltipTimerId) {
            KillTimer(hwnd, ScreenshotToolbarTooltipTimerId);
            POINT cursor = {};
            GetCursorPos(&cursor);
            // S-B-15: hovered toolbar chrome sole on m_editorState.
            RECT hoverRc = {
                ScreenshotEditorHoveredToolbarRectLeft(m_editorState),
                ScreenshotEditorHoveredToolbarRectTop(m_editorState),
                ScreenshotEditorHoveredToolbarRectRight(m_editorState),
                ScreenshotEditorHoveredToolbarRectBottom(m_editorState)
            };
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Adjust &&
                ScreenshotEditorHasHoveredToolbarLabel(m_editorState) &&
                PtInRect(&hoverRc, cursor)) {
                ScreenshotEditorSyncHoverToolbar(m_editorState, ScreenshotEditorHoveredToolbarButton(m_editorState), ScreenshotEditorHoveredSideButton(m_editorState), true);
                UpdateOverlay();
            } else if (ScreenshotEditorIsToolbarTooltipVisible(m_editorState)) {
                ScreenshotEditorSyncHoverToolbar(m_editorState, ScreenshotEditorHoveredToolbarButton(m_editorState), ScreenshotEditorHoveredSideButton(m_editorState), false);
                UpdateOverlay();
            }
            return 0;
        }
        if (wParam == ToastHideTimerId) {
            // Toast display duration elapsed: clear the toast and force a
            // redraw so the toast box disappears from the overlay.
            KillTimer(hwnd, ToastHideTimerId);
            m_screenshotHintToastRectLocal = {};
            if (!ScreenshotEditorToastText(m_editorState).empty()) {
    ScreenshotEditorSyncToast(m_editorState, L"", 0);
                UpdateOverlay();
            }
            return 0;
        }
        break;

    case WM_LBUTTONDOWN: {
        m_shiftTapState.Disarm();
        m_hasPendingNudgePoint = false;
        if (m_state == OverlayState::Hover && m_detectorThread) m_detectorThread->EndSession();
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &pt);

        if (m_state == OverlayState::Hover) {
            if (!ScreenshotEditorIsScreenshotMode(m_editorState) && !ScreenshotEditorHasHoveredWindow(m_editorState)) {
                // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
                ScreenshotEditorSyncScreenHoverGeometry(
                    m_editorState,
                    ScreenshotEditorScreenRectLeft(m_editorState),
                    ScreenshotEditorScreenRectTop(m_editorState),
                    ScreenshotEditorScreenRectRight(m_editorState),
                    ScreenshotEditorScreenRectBottom(m_editorState),
                    ScreenshotEditorTargetRectLeft(m_editorState),
                    ScreenshotEditorTargetRectTop(m_editorState),
                    ScreenshotEditorTargetRectRight(m_editorState),
                    ScreenshotEditorTargetRectBottom(m_editorState),
                    ScreenshotEditorHoveredRectLeft(m_editorState),
                    ScreenshotEditorHoveredRectTop(m_editorState),
                    ScreenshotEditorHoveredRectRight(m_editorState),
                    ScreenshotEditorHoveredRectBottom(m_editorState),
                    0,
                    0,
                    0,
                    0,
                    ScreenshotEditorHasHoveredWindow(m_editorState));
                ShowWindow(hwnd, SW_HIDE);
                PostMessage(hwnd, WM_APP, 0, 0);
                return 0;
            }

            if (ScreenshotEditorHasHoveredWindow(m_editorState)) {
                m_targetWindow = m_hoveredWindow;
                // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
                ScreenshotEditorSyncScreenHoverGeometry(
                    m_editorState,
                    ScreenshotEditorScreenRectLeft(m_editorState),
                    ScreenshotEditorScreenRectTop(m_editorState),
                    ScreenshotEditorScreenRectRight(m_editorState),
                    ScreenshotEditorScreenRectBottom(m_editorState),
                    (ScreenshotEditorHoveredRect(m_editorState)).left,
                    (ScreenshotEditorHoveredRect(m_editorState)).top,
                    (ScreenshotEditorHoveredRect(m_editorState)).right,
                    (ScreenshotEditorHoveredRect(m_editorState)).bottom,
                    ScreenshotEditorHoveredRectLeft(m_editorState),
                    ScreenshotEditorHoveredRectTop(m_editorState),
                    ScreenshotEditorHoveredRectRight(m_editorState),
                    ScreenshotEditorHoveredRectBottom(m_editorState),
                    ScreenshotEditorPendingCropRectLeft(m_editorState),
                    ScreenshotEditorPendingCropRectTop(m_editorState),
                    ScreenshotEditorPendingCropRectRight(m_editorState),
                    ScreenshotEditorPendingCropRectBottom(m_editorState),
                    ScreenshotEditorHasHoveredWindow(m_editorState));
            } else if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                m_targetWindow = nullptr;
                // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
                ScreenshotEditorSyncScreenHoverGeometry(
                    m_editorState,
                    ScreenshotEditorScreenRectLeft(m_editorState),
                    ScreenshotEditorScreenRectTop(m_editorState),
                    ScreenshotEditorScreenRectRight(m_editorState),
                    ScreenshotEditorScreenRectBottom(m_editorState),
                    (ScreenshotEditorScreenRect(m_editorState)).left,
                    (ScreenshotEditorScreenRect(m_editorState)).top,
                    (ScreenshotEditorScreenRect(m_editorState)).right,
                    (ScreenshotEditorScreenRect(m_editorState)).bottom,
                    (ScreenshotEditorScreenRect(m_editorState)).left,
                    (ScreenshotEditorScreenRect(m_editorState)).top,
                    (ScreenshotEditorScreenRect(m_editorState)).right,
                    (ScreenshotEditorScreenRect(m_editorState)).bottom,
                    ScreenshotEditorPendingCropRectLeft(m_editorState),
                    ScreenshotEditorPendingCropRectTop(m_editorState),
                    ScreenshotEditorPendingCropRectRight(m_editorState),
                    ScreenshotEditorPendingCropRectBottom(m_editorState),
                    ScreenshotEditorHasHoveredWindow(m_editorState));
            }

            ResetSmartHoverAnimationState();
            m_state = OverlayState::DragCreate;
            // S-B-20: crop-drag session sole on m_editorState.
            ScreenshotEditorSyncCropDragSession(
                m_editorState,
                true,
                (pt).x,
                (pt).y,
                (pt).x,
                (pt).y,
                (pt).x,
                (pt).y,
                ScreenshotEditorAdjustActionOrdinal(m_editorState),
                ScreenshotEditorLastSmartPointX(m_editorState),
                ScreenshotEditorLastSmartPointY(m_editorState));
            UpdateHoverMagnifierForPoint(pt, ScreenshotEditorCropDragRect(m_editorState), true, false);
            UpdateOverlay();
        } else if (m_state == OverlayState::Adjust) {
            if (m_inPlaceOcr.IsActive()) {
                ScreenshotToolbarCommand tbCmd = ScreenshotToolbarCommand::Copy;
                if (!HitTestScreenshotToolbar(pt, tbCmd)) {
                    const RECT cropScreen = ScreenshotEditorCropRect(m_editorState);
                    if (PtInRect(&cropScreen, pt)) {
                        POINT ptLocal = {
                            pt.x - ScreenshotEditorScreenRectLeft(m_editorState),
                            pt.y - ScreenshotEditorScreenRectTop(m_editorState)
                        };
                        m_inPlaceOcr.OnLButtonDown(ptLocal, BuildOverlayInPlaceOcrTransform(),
                            (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0);
                        SetCapture(hwnd);
                        return 0;
                    }
                }
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && !m_inPlaceOcr.IsActive()) {
                ScreenshotToolbarCommand tbCmd = ScreenshotToolbarCommand::Confirm;
                if (!HitTestScreenshotToolbar(pt, tbCmd) && HandleQrBadgeLButtonDown(pt)) {
                    return 0;
                }
            }
            if (HandleScreenshotLButtonDown(hwnd, pt)) {
                return 0;
            }

            AdjustAction action = HitTestCropRect(pt);
            bool expandFromOutside = false;
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && !IsRectEmpty(&m_cropLabelRectLocal)) {
                RECT labelScreen = m_cropLabelRectLocal;
                OffsetRect(&labelScreen,
                    ScreenshotEditorScreenRectLeft(m_editorState),
                    ScreenshotEditorScreenRectTop(m_editorState));
                if (PtInRect(&labelScreen, pt)) {
                    return 0;
                }
            }
            RECT cropRcSb28_1 = ScreenshotEditorCropRect(m_editorState);
            if (action == AdjustAction::None && !PtInRect(&cropRcSb28_1, pt)) {
                action = GetOutsideCropAdjustActionLocal(ScreenshotEditorCropRect(m_editorState), pt);
                expandFromOutside = action != AdjustAction::None;
            }
            if (action == AdjustAction::None) {
                // S-B-20: crop-drag session sole on m_editorState.
                ScreenshotEditorSyncCropDragSession(
                    m_editorState,
                    ScreenshotEditorIsCropDragging(m_editorState),
                    ScreenshotEditorCropStartX(m_editorState),
                    ScreenshotEditorCropStartY(m_editorState),
                    ScreenshotEditorCropCurrentX(m_editorState),
                    ScreenshotEditorCropCurrentY(m_editorState),
                    ScreenshotEditorCropClickStartX(m_editorState),
                    ScreenshotEditorCropClickStartY(m_editorState),
                    static_cast<int>(AdjustAction::None),
                    ScreenshotEditorLastSmartPointX(m_editorState),
                    ScreenshotEditorLastSmartPointY(m_editorState));
                UpdateCursorForPoint(pt);
                UpdateOverlay();
                return 0;
            }

            // S-B-20: crop-drag session sole on m_editorState.
            ScreenshotEditorSyncCropDragSession(
                m_editorState,
                ScreenshotEditorIsCropDragging(m_editorState),
                ScreenshotEditorCropStartX(m_editorState),
                ScreenshotEditorCropStartY(m_editorState),
                ScreenshotEditorCropCurrentX(m_editorState),
                ScreenshotEditorCropCurrentY(m_editorState),
                ScreenshotEditorCropClickStartX(m_editorState),
                ScreenshotEditorCropClickStartY(m_editorState),
                static_cast<int>(action),
                ScreenshotEditorLastSmartPointX(m_editorState),
                ScreenshotEditorLastSmartPointY(m_editorState));
            // S-B-27: adjust session sole on m_editorState.
            const RECT adjustStart = ScreenshotEditorCropRect(m_editorState);
            const POINT adjustAnchor = expandFromOutside
                ? GetResizeDragStartPointLocal(adjustStart, action, pt)
                : pt;
            ScreenshotEditorSyncAdjustSession(
                m_editorState,
                adjustAnchor.x, adjustAnchor.y,
                adjustStart.left, adjustStart.top, adjustStart.right, adjustStart.bottom);

            if (expandFromOutside) {
                // S-B-28: cropRect sole on m_editorState.
                RECT cropAdj = ApplyAdjustActionToRectLocal(
                    ScreenshotEditorAdjustStartRect(m_editorState),
                    static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)),
                    ScreenshotEditorAdjustAnchor(m_editorState), pt, MinCropSize);
                ScreenshotEditorSyncCropRect(
                    m_editorState, cropAdj.left, cropAdj.top, cropAdj.right, cropAdj.bottom);
                if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsKeepAspectRatio(m_editorState) && ScreenshotEditorAspectRatio(m_editorState) > 0.0) {
                    RECT cropAspect = ApplyAspectRatioToRectLocal(
                        ScreenshotEditorCropRect(m_editorState),
                        static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)),
                        ScreenshotEditorAspectRatio(m_editorState), ScreenshotEditorCropBounds(m_editorState), MinCropSize);
                    ScreenshotEditorSyncCropRect(
                        m_editorState, cropAspect.left, cropAspect.top, cropAspect.right, cropAspect.bottom);
                }
                ClampCropRect();
                UpdateCursorForPoint(pt);
                UpdateOverlay();
            }
            SetCapture(hwnd);
        }
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ClientToScreen(hwnd, &pt);
        if (m_hasPendingNudgePoint) {
            const bool isSyntheticDuplicate =
                (pt.x == m_pendingNudgePoint.x && pt.y == m_pendingNudgePoint.y);
            m_hasPendingNudgePoint = false;
            if (isSyntheticDuplicate) {
                return 0;
            }
        }
        // S-B-20: crop-drag session sole on m_editorState.
        ScreenshotEditorSyncCropDragSession(
            m_editorState,
            ScreenshotEditorIsCropDragging(m_editorState),
            ScreenshotEditorCropStartX(m_editorState),
            ScreenshotEditorCropStartY(m_editorState),
            (pt).x,
            (pt).y,
            ScreenshotEditorCropClickStartX(m_editorState),
            ScreenshotEditorCropClickStartY(m_editorState),
            ScreenshotEditorAdjustActionOrdinal(m_editorState),
            ScreenshotEditorLastSmartPointX(m_editorState),
            ScreenshotEditorLastSmartPointY(m_editorState));

        if (m_state == OverlayState::Hover) {
            UpdateHoveredWindow(pt);
            PumpRectAnimationFrame(false);
            if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                UpdateHoverMagnifierForPoint(pt, ResolveActiveMagnifierRect(), true, false);
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                HMONITOR hintMonitor = nullptr;
                bool hintObscured = false;
                POINT hintCursor = {};
                if (GetCursorPos(&hintCursor) &&
                    EvaluateScreenshotHintHoverState(hintCursor, hintMonitor, hintObscured)) {
                    UpdateOverlay();
                } else if (ScreenshotEditorIsShowCropGuides(m_editorState)) {
                    UpdateHoverCrosshairIncremental(hintCursor);
                }
            }
        } else if (m_state == OverlayState::DragCreate) {
            if (ScreenshotEditorIsCropDragging(m_editorState)) {
                RECT bounds = ScreenshotEditorCropBounds(m_editorState);
                if (pt.x < bounds.left) pt.x = bounds.left;
                if (pt.x > bounds.right) pt.x = bounds.right;
                if (pt.y < bounds.top) pt.y = bounds.top;
                if (pt.y > bounds.bottom) pt.y = bounds.bottom;

                // S-B-20: crop-drag session sole on m_editorState.
                ScreenshotEditorSyncCropDragSession(
                    m_editorState,
                    ScreenshotEditorIsCropDragging(m_editorState),
                    ScreenshotEditorCropStartX(m_editorState),
                    ScreenshotEditorCropStartY(m_editorState),
                    (pt).x,
                    (pt).y,
                    ScreenshotEditorCropClickStartX(m_editorState),
                    ScreenshotEditorCropClickStartY(m_editorState),
                    ScreenshotEditorAdjustActionOrdinal(m_editorState),
                    ScreenshotEditorLastSmartPointX(m_editorState),
                    ScreenshotEditorLastSmartPointY(m_editorState));
                UpdateHoverMagnifierForPoint(pt, ScreenshotEditorCropDragRect(m_editorState), true, false);
                UpdateOverlay();
            }
        } else if (m_state == OverlayState::Adjust) {
            if (m_inPlaceOcr.IsActive()) {
                POINT ptLocal = {
                    pt.x - ScreenshotEditorScreenRectLeft(m_editorState),
                    pt.y - ScreenshotEditorScreenRectTop(m_editorState)
                };
                if (m_inPlaceOcr.IsDragging()) {
                    m_inPlaceOcr.OnMouseMove(ptLocal, BuildOverlayInPlaceOcrTransform());
                    return 0;
                }
                ScreenshotToolbarCommand tbCmd = ScreenshotToolbarCommand::Copy;
                if (!HitTestScreenshotToolbar(pt, tbCmd)) {
                    const RECT cropScreen = ScreenshotEditorCropRect(m_editorState);
                    if (PtInRect(&cropScreen, pt)) {
                        UpdateCursorForPoint(pt);
                        return 0;
                    }
                }
            }
            if (HandleScreenshotMouseMove(pt)) {
                return 0;
            }
            if (static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)) != AdjustAction::None) {
                // S-B-28: cropRect sole on m_editorState (adjust session pure).
                RECT cropAdj = ApplyAdjustActionToRectLocal(
                    ScreenshotEditorAdjustStartRect(m_editorState),
                    static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)),
                    ScreenshotEditorAdjustAnchor(m_editorState), pt, MinCropSize);
                ScreenshotEditorSyncCropRect(
                    m_editorState, cropAdj.left, cropAdj.top, cropAdj.right, cropAdj.bottom);
                if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsKeepAspectRatio(m_editorState) && ScreenshotEditorAspectRatio(m_editorState) > 0.0) {
                    RECT cropAspect = ApplyAspectRatioToRectLocal(
                        ScreenshotEditorCropRect(m_editorState),
                        static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)),
                        ScreenshotEditorAspectRatio(m_editorState), ScreenshotEditorCropBounds(m_editorState), MinCropSize);
                    ScreenshotEditorSyncCropRect(
                        m_editorState, cropAspect.left, cropAspect.top, cropAspect.right, cropAspect.bottom);
                }
                ClampCropRect();
                const RECT cropNow = ScreenshotEditorCropRect(m_editorState);
                const POINT samplePt = ScreenshotResolveMagnifierSamplePoint(
                    OverlayState::Adjust,
                    static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)),
                    cropNow, pt);
                UpdateHoverMagnifierForPoint(samplePt, cropNow, true, false);
                UpdateOverlay();
            } else {
                UpdateCursorForPoint(pt);
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    auto isRoundedFloatHit = [](ScreenshotToolbarCommand command) {
                        return command == ScreenshotToolbarCommand::ScreenshotSideRounded ||
                            command == ScreenshotToolbarCommand::ScreenshotRoundedRadiusSet;
                    };
                    auto isShadowPostProcessHit = [](ScreenshotToolbarCommand command) {
                        return command == ScreenshotToolbarCommand::ScreenshotSideShadowBorder ||
                            command == ScreenshotToolbarCommand::ScreenshotPostProcessModeShadow ||
                            command == ScreenshotToolbarCommand::ScreenshotPostProcessModeBorder ||
                            command == ScreenshotToolbarCommand::ScreenshotPostProcessStrengthSet ||
                            command == ScreenshotToolbarCommand::ScreenshotPostProcessEnableEveryScreenshot ||
                            command == ScreenshotToolbarCommand::ScreenshotPostProcessShadowColorPick ||
                            command == ScreenshotToolbarCommand::ScreenshotPostProcessBorderColorPick;
                    };

                    ScreenshotToolbarCommand newHover = ScreenshotToolbarCommand::Confirm;
                    RECT newHoverRect = {};
                    const wchar_t* newHoverLabel = L"";
                    bool overRoundedFloat = false;
                    bool overShadowPostProcessFloat = false;
                    for (auto it = m_screenshotToolbarButtons.rbegin(); it != m_screenshotToolbarButtons.rend(); ++it) {
                        if (!it->enabled || !PtInRect(&it->rect, pt)) {
                            continue;
                        }
                        if (newHover == ScreenshotToolbarCommand::Confirm) {
                            newHover = it->command;
                            newHoverRect = it->rect;
                            newHoverLabel = it->label.c_str();
                        }
                        if (isRoundedFloatHit(it->command) ||
                            (it->command == ScreenshotToolbarCommand::ConfigConsume &&
                             ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::ScreenshotSideRounded) /* OWN-95 pure */)) {
                            overRoundedFloat = true;
                        }
                        if (isShadowPostProcessHit(it->command) ||
                            (it->command == ScreenshotToolbarCommand::ConfigConsume &&
                             ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::ScreenshotSideShadowBorder) /* OWN-95 pure */)) {
                            overShadowPostProcessFloat = true;
                        }
                    }
                    bool needsOverlayUpdate = false;
                    const wchar_t* tooltipLabel = ScreenshotToolbarTooltipTextLocal(newHover, newHoverLabel);
                    const RECT prevHoverRect = {
                        ScreenshotEditorHoveredToolbarRectLeft(m_editorState),
                        ScreenshotEditorHoveredToolbarRectTop(m_editorState),
                        ScreenshotEditorHoveredToolbarRectRight(m_editorState),
                        ScreenshotEditorHoveredToolbarRectBottom(m_editorState)
                    };
                    const bool tooltipChanged =
                        newHover != ScreenshotEditorHoveredToolbarButton(m_editorState) ||
                        !EqualRect(&newHoverRect, &prevHoverRect) ||
                        ScreenshotEditorHoveredToolbarLabel(m_editorState) != (tooltipLabel ? tooltipLabel : L"");
                    if (tooltipChanged) {
                        const bool wasTooltipVisible = ScreenshotEditorIsToolbarTooltipVisible(m_editorState);
                        // S-B-15: hovered toolbar chrome sole on m_editorState.
                        ScreenshotEditorSyncHoverToolbar(m_editorState, newHover, ScreenshotEditorHoveredSideButton(m_editorState), ScreenshotEditorIsToolbarTooltipVisible(m_editorState));
                        ScreenshotEditorSyncHoveredToolbarChrome(
                            m_editorState,
                            newHoverRect.left, newHoverRect.top, newHoverRect.right, newHoverRect.bottom,
                            tooltipLabel ? tooltipLabel : L"");
                        ScreenshotEditorSyncHoverToolbar(m_editorState, ScreenshotEditorHoveredToolbarButton(m_editorState), ScreenshotEditorHoveredSideButton(m_editorState), false);
                        KillTimer(hwnd, ScreenshotToolbarTooltipTimerId);
                        if (ScreenshotEditorHasHoveredToolbarLabel(m_editorState)) {
                            SetTimer(hwnd, ScreenshotToolbarTooltipTimerId, ScreenshotToolbarTooltipDelayMs, nullptr);
                        }
                        if (wasTooltipVisible) {
                            needsOverlayUpdate = true;
                        }
                    }
                    if (newHover != ScreenshotEditorHoveredSideButton(m_editorState)) {
    ScreenshotEditorSyncHoverToolbar(m_editorState, ScreenshotEditorHoveredToolbarButton(m_editorState), newHover, ScreenshotEditorIsToolbarTooltipVisible(m_editorState));
                        needsOverlayUpdate = true;
                    }
                    if (ScreenshotEditorHoveredSideButton(m_editorState) == ScreenshotToolbarCommand::ScreenshotSideRounded &&
                        !ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::ScreenshotSideRounded) /* OWN-95 pure */) {
    ScreenshotEditorSetOpenToolbarPanels(m_editorState, ScreenshotEditorOpenToolGroup(m_editorState), ScreenshotToolbarCommand::ScreenshotSideRounded);
                        needsOverlayUpdate = true;
                    }
                    if (ScreenshotEditorIsPostProcessEnabled(m_editorState) &&
                        ScreenshotEditorHoveredSideButton(m_editorState) == ScreenshotToolbarCommand::ScreenshotSideShadowBorder &&
                        !ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::ScreenshotSideShadowBorder) /* OWN-95 pure */) {
    ScreenshotEditorSetOpenToolbarPanels(m_editorState, ScreenshotEditorOpenToolGroup(m_editorState), ScreenshotToolbarCommand::ScreenshotSideShadowBorder);
                        needsOverlayUpdate = true;
                    }
                    if (ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::ScreenshotSideRounded) /* OWN-95 pure */ &&
                        !overRoundedFloat) {
    ScreenshotEditorCloseTertiaryPanel(m_editorState);
                        needsOverlayUpdate = true;
                    }
                    if (ScreenshotEditorIsOpenTertiary(m_editorState, ScreenshotToolbarCommand::ScreenshotSideShadowBorder) /* OWN-95 pure */ &&
                        !overShadowPostProcessFloat) {
    ScreenshotEditorCloseTertiaryPanel(m_editorState);
                        needsOverlayUpdate = true;
                    }
                    UpdateHoverMagnifierForPoint(pt, ScreenshotEditorCropRect(m_editorState), true, false);
                    HMONITOR hintMonitor = nullptr;
                    bool hintObscured = false;
                    POINT hintCursor = {};
                    if (GetCursorPos(&hintCursor) &&
                        EvaluateScreenshotHintHoverState(hintCursor, hintMonitor, hintObscured)) {
                        needsOverlayUpdate = true;
                    }
                    if (needsOverlayUpdate) {
                        UpdateOverlay();
                    }
                }
                if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                    ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolEraser) &&
                    ScreenshotEditorIsEraserPencilMode(m_editorState)) {
                    UpdateOverlay();
                }
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    // S-E-EXIT E3: selected rounded-geometry check from Document by pure id.
                    std::wstring selectedId = ScreenshotEditorSelectedAnnotationId(m_editorState);
                    if (selectedId.empty()) {
                        if (const ScreenshotAnnotationItem* active = m_annotationDocument.activeItem()) {
                            selectedId = active->id();
                        }
                    }
                    ScreenshotAnnotation ann;
                    if (ScreenshotAnnotationDocumentTryLegacyById(
                            m_annotationDocument, selectedId, ann) &&
                        IsRoundedGeometryScreenshotAnnotationLocal(ann)) {
                        UpdateOverlay();
                    }
                }
            }
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        if (m_state == OverlayState::DragCreate && ScreenshotEditorIsCropDragging(m_editorState)) {
            // S-B-20: crop-drag session sole on m_editorState.
            ScreenshotEditorSyncCropDragSession(
                m_editorState,
                false,
                ScreenshotEditorCropStartX(m_editorState),
                ScreenshotEditorCropStartY(m_editorState),
                ScreenshotEditorCropCurrentX(m_editorState),
                ScreenshotEditorCropCurrentY(m_editorState),
                ScreenshotEditorCropClickStartX(m_editorState),
                ScreenshotEditorCropClickStartY(m_editorState),
                ScreenshotEditorAdjustActionOrdinal(m_editorState),
                ScreenshotEditorLastSmartPointX(m_editorState),
                ScreenshotEditorLastSmartPointY(m_editorState));

            int dx = ScreenshotEditorCropCurrentX(m_editorState) - ScreenshotEditorCropClickStartX(m_editorState);
            int dy = ScreenshotEditorCropCurrentY(m_editorState) - ScreenshotEditorCropClickStartY(m_editorState);
            bool isClick = (dx * dx + dy * dy) < (ClickThreshold * ClickThreshold);

            if (isClick && ScreenshotEditorHasSmartRect(m_editorState)) {
                // S-B-28: cropRect sole on m_editorState.
                ScreenshotEditorSyncCropRect(
                    m_editorState,
                    (ScreenshotEditorSmartRect(m_editorState)).left,
                    (ScreenshotEditorSmartRect(m_editorState)).top,
                    (ScreenshotEditorSmartRect(m_editorState)).right,
                    (ScreenshotEditorSmartRect(m_editorState)).bottom);
                m_state = OverlayState::Adjust;
                if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsKeepAspectRatio(m_editorState)) {
                    ScreenshotEditorSyncAspectRatioFromCropRect(m_editorState);
                }
                ClampCropRect();
                ScheduleQrDetection();
                UpdateCursorForPoint({ ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) });
                UpdateOverlay();
                UpdateHoverMagnifierForPoint(
                    { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) },
                    ScreenshotEditorCropRect(m_editorState), true, true);
            } else if (isClick) {
                // S-B-28: cropRect sole on m_editorState.
                ScreenshotEditorSyncCropRect(
                    m_editorState,
                    (ScreenshotEditorHoveredRect(m_editorState)).left,
                    (ScreenshotEditorHoveredRect(m_editorState)).top,
                    (ScreenshotEditorHoveredRect(m_editorState)).right,
                    (ScreenshotEditorHoveredRect(m_editorState)).bottom);
                m_state = OverlayState::Adjust;
                if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsKeepAspectRatio(m_editorState)) {
                    ScreenshotEditorSyncAspectRatioFromCropRect(m_editorState);
                }
                ClampCropRect();
                ScheduleQrDetection();
                UpdateCursorForPoint({ ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) });
                UpdateOverlay();
                UpdateHoverMagnifierForPoint(
                    { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) },
                    ScreenshotEditorCropRect(m_editorState), true, true);
            } else {
                // S-B-28: cropRect sole on m_editorState.
                ScreenshotEditorSyncCropRect(
                    m_editorState,
                    (ScreenshotEditorCropDragRect(m_editorState)).left,
                    (ScreenshotEditorCropDragRect(m_editorState)).top,
                    (ScreenshotEditorCropDragRect(m_editorState)).right,
                    (ScreenshotEditorCropDragRect(m_editorState)).bottom);

                if (ScreenshotEditorCropRectRight(m_editorState) - ScreenshotEditorCropRectLeft(m_editorState) < MinCropSize ||
                    ScreenshotEditorCropRectBottom(m_editorState) - ScreenshotEditorCropRectTop(m_editorState) < MinCropSize) {
                    m_state = OverlayState::Hover;
                    SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                    UpdateOverlay();
                    UpdateHoverMagnifierForPoint(
                        { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) },
                        ResolveActiveMagnifierRect(), true, true);
                } else {
                    m_state = OverlayState::Adjust;
                    if (ScreenshotEditorIsScreenshotMode(m_editorState) && ScreenshotEditorIsKeepAspectRatio(m_editorState)) {
                        ScreenshotEditorSyncAspectRatioFromCropRect(m_editorState);
                    }
                    ClampCropRect();
                    ScheduleQrDetection();
                    UpdateCursorForPoint({ ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) });
                    UpdateOverlay();
                    UpdateHoverMagnifierForPoint(
                        { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) },
                        ScreenshotEditorCropRect(m_editorState), true, true);
                }
            }
        } else if (m_state == OverlayState::Adjust && m_inPlaceOcr.IsDragging()) {
            POINT ptUp = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &ptUp);
            POINT ptLocal = {
                ptUp.x - ScreenshotEditorScreenRectLeft(m_editorState),
                ptUp.y - ScreenshotEditorScreenRectTop(m_editorState)
            };
            m_inPlaceOcr.OnLButtonUp(ptLocal, BuildOverlayInPlaceOcrTransform());
            return 0;
        } else if (HandleScreenshotLButtonUp(hwnd)) {
            return 0;
        } else if (m_state == OverlayState::Adjust &&
                   static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)) != AdjustAction::None) {
            // S-B-20: crop-drag session sole on m_editorState.
            ScreenshotEditorSyncCropDragSession(
                m_editorState,
                ScreenshotEditorIsCropDragging(m_editorState),
                ScreenshotEditorCropStartX(m_editorState),
                ScreenshotEditorCropStartY(m_editorState),
                ScreenshotEditorCropCurrentX(m_editorState),
                ScreenshotEditorCropCurrentY(m_editorState),
                ScreenshotEditorCropClickStartX(m_editorState),
                ScreenshotEditorCropClickStartY(m_editorState),
                static_cast<int>(AdjustAction::None),
                ScreenshotEditorLastSmartPointX(m_editorState),
                ScreenshotEditorLastSmartPointY(m_editorState));
            ScheduleQrDetection();
            ReleaseCapture();
            SetCapture(hwnd);
            POINT curPt = {};
            if (GetCursorPos(&curPt)) {
                UpdateHoverMagnifierForPoint(curPt, ScreenshotEditorCropRect(m_editorState), true, true);
            }
        }
        return 0;
    }

    case WM_LBUTTONDBLCLK: {
        if (m_state == OverlayState::Adjust) {
            if (ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
                CommitScreenshotBrokenLinePath();
                ReleaseCapture();
                SetCapture(hwnd);
                return 0;
            }
            CommitScreenshotTextEdit(true);
            POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            ClientToScreen(hwnd, &pt);

            if (m_inPlaceOcr.IsActive()) {
                const RECT cropScreen = ScreenshotEditorCropRect(m_editorState);
                if (PtInRect(&cropScreen, pt)) {
                    POINT ptLocal = {
                        pt.x - ScreenshotEditorScreenRectLeft(m_editorState),
                        pt.y - ScreenshotEditorScreenRectTop(m_editorState)
                    };
                    m_inPlaceOcr.OnLButtonDown(ptLocal, BuildOverlayInPlaceOcrTransform(), false);
                    return 0;
                }
            }

            if (ScreenshotEditorIsScreenshotMode(m_editorState) && !IsRectEmpty(&m_cropLabelRectLocal)) {
                RECT labelScreen = m_cropLabelRectLocal;
                OffsetRect(&labelScreen,
                    ScreenshotEditorScreenRectLeft(m_editorState),
                    ScreenshotEditorScreenRectTop(m_editorState));
                if (PtInRect(&labelScreen, pt)) {
                    OpenCropBoundsDialog();
                    return 0;
                }
            }

            AdjustAction action = HitTestCropRect(pt);
            if (action != AdjustAction::None) {
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    switch (m_screenshotDoubleClickAction) {
                    case 0:
                        break;
                    case 2:
                        RunScreenshotCommand(ScreenshotToolbarCommand::Pin);
                        break;
                    case 3:
                        RunScreenshotCommand(ScreenshotToolbarCommand::CopyOcrText);
                        break;
                    case 1:
                    default:
                        RunScreenshotCommand(ScreenshotToolbarCommand::Copy);
                        break;
                    }
                } else {
                    ConfirmNonScreenshotCrop(hwnd, /*copyOnly=*/false);
                }
            }
        }
        return 0;
    }

    case WM_RBUTTONDOWN:
        m_shiftTapState.Disarm();
        if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
            m_state == OverlayState::Adjust &&
            ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
            return 0;
        }
        break;

    case WM_RBUTTONUP:
        if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
            m_state == OverlayState::Adjust &&
            ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
            CommitScreenshotBrokenLinePath();
            ReleaseCapture();
            SetCapture(hwnd);
            return 0;
        }
        break;

    case WM_UNICHAR:
        if (wParam == UNICODE_NOCHAR) {
            return TRUE;
        }
        if (ScreenshotEditorIsScreenshotMode(m_editorState) && HandleScreenshotTextChar(wParam)) {
            return 0;
        }
        break;

    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
        if (ScreenshotEditorIsScreenshotMode(m_editorState) && IsEditingScreenshotText()) {
            UpdateScreenshotTextImePosition();
        }
        break;

    case WM_IME_CHAR:
        break;

    case WM_CHAR:
        if (ScreenshotEditorIsScreenshotMode(m_editorState) && HandleScreenshotTextChar(wParam)) {
            return 0;
        }
        break;

    case WM_KEYDOWN: {
        if (ScreenshotEditorIsScreenshotMode(m_editorState) && IsEditingScreenshotText()) {
            m_shiftTapState.Disarm();
            HandleScreenshotTextKeyDown(wParam);
            return 0;
        }
        const bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
        const bool isRepeat = (lParam & (static_cast<LPARAM>(1) << 30)) != 0;
        const unsigned int vk = static_cast<unsigned int>(wParam);

        m_shiftTapState.OnKeyDown(vk, isRepeat, ctrl, alt, IsShiftColorFormatTapEligible());

        if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
            ScreenshotIsToggleShortcutHintsShortcut(vk, ctrl, shift, alt)) {
            m_screenshotHintUserHidden = !m_screenshotHintUserHidden;
            UpdateOverlay();
            return 0;
        }

        if (wParam == VK_ESCAPE) {
            m_cursorNudgeState.Reset();
            m_shiftTapState.Disarm();
            m_hasPendingNudgePoint = false;
            if (m_state == OverlayState::Adjust && (m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending())) {
                m_inPlaceOcr.Deactivate(true);
                return 0;
            }
            if (m_state == OverlayState::Adjust && ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
    ScreenshotEditorSetDrawingBrokenLinePath(m_editorState, false);
                m_screenshotBrokenLinePoints.clear();
    // S-B-18: path counts sole on m_editorState.
    ScreenshotEditorSyncPathPointCounts(
        m_editorState,
        static_cast<int>(m_screenshotFreehandPoints.size()),
        static_cast<int>(m_screenshotBrokenLinePoints.size()));
                // S-H residual: geometry scratch full re-sync no-op deleted (thin setters).
                UpdateOverlay();
                return 0;
            }
            if (m_state == OverlayState::Adjust && ScreenshotEditorIsDrawingAnnotation(m_editorState)) {
    ScreenshotEditorSetDrawingAnnotation(m_editorState, false);
                UpdateOverlay();
                return 0;
            }
            if (m_state == OverlayState::Adjust &&
                (ScreenshotEditorIsMorePanelOpen(m_editorState) ||
                 ScreenshotEditorOpenToolGroup(m_editorState) != ScreenshotToolbarCommand::Confirm ||
                 ScreenshotEditorOpenTertiary(m_editorState) != ScreenshotToolbarCommand::Confirm)) {
                ScreenshotEditorCloseAllToolbarPanels(m_editorState);
                UpdateOverlay();
                return 0;
            }
            if (m_state == OverlayState::Adjust && ScreenshotEditorHasDrawingTool(m_editorState) &&
                ScreenshotApplyToolbarToolSession(
                    m_editorState,
                    ScreenshotEditorActiveTool(m_editorState),
                    m_annotationHistory.canUndo(),
                    m_annotationHistory.canRedo()) ==
                    ScreenshotToolbarToolSessionAction::ToolDeactivated) {
                // Match clicking the active tool a second time: keep the crop and
                // completed annotations, but leave the sticky drawing tool.
                UpdateOverlay();
                return 0;
            }
            if (m_state == OverlayState::DragCreate && ScreenshotEditorIsCropDragging(m_editorState)) {
                // S-B-20: crop-drag session sole on m_editorState.
                ScreenshotEditorSyncCropDragSession(
                    m_editorState,
                    false,
                    ScreenshotEditorCropStartX(m_editorState),
                    ScreenshotEditorCropStartY(m_editorState),
                    ScreenshotEditorCropCurrentX(m_editorState),
                    ScreenshotEditorCropCurrentY(m_editorState),
                    ScreenshotEditorCropClickStartX(m_editorState),
                    ScreenshotEditorCropClickStartY(m_editorState),
                    ScreenshotEditorAdjustActionOrdinal(m_editorState),
                    ScreenshotEditorLastSmartPointX(m_editorState),
                    ScreenshotEditorLastSmartPointY(m_editorState));
                m_state = OverlayState::Hover;
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                UpdateOverlay();
                POINT curPt = {};
                if (GetCursorPos(&curPt)) {
                    UpdateHoverMagnifierForPoint(curPt, ResolveActiveMagnifierRect(), true, true);
                }
            } else if (m_state == OverlayState::Adjust) {
                m_state = OverlayState::Hover;
                // S-B-28: cropRect sole on m_editorState.
                ScreenshotEditorSyncCropRect(
                    m_editorState,
                    0,
                    0,
                    0,
                    0);
                // S-B-20: crop-drag session sole on m_editorState.
                ScreenshotEditorSyncCropDragSession(
                    m_editorState,
                    false,
                    ScreenshotEditorCropStartX(m_editorState),
                    ScreenshotEditorCropStartY(m_editorState),
                    ScreenshotEditorCropCurrentX(m_editorState),
                    ScreenshotEditorCropCurrentY(m_editorState),
                    ScreenshotEditorCropClickStartX(m_editorState),
                    ScreenshotEditorCropClickStartY(m_editorState),
                    static_cast<int>(AdjustAction::None),
                    ScreenshotEditorLastSmartPointX(m_editorState),
                    ScreenshotEditorLastSmartPointY(m_editorState));
                ResetSmartHoverAnimationState();
                // Hide the magnifier window before returning to Hover; UpdateHoverMagnifierForPoint re-syncs it.
                if (m_hoverMagnifier.IsVisible()) {
                    ResetHoverMagnifierRefreshCache();
                    m_hoverMagnifier.SetVisible(false);
                }
                m_screenshotToolbarAvoidRectsLocal.clear();
                m_cropLabelRectLocal = {};
                m_inPlaceOcr.Deactivate(false);
                ++m_qrSessionId;
                CancelAutoRedactScanState();
                m_autoMosaicCtrl.Clear();
                CancelQrDetection();
                SetCursor(LoadCursorW(nullptr, IDC_CROSS));
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    FreeBitmap();
                }
                UpdateOverlay();
                POINT curPt = {};
                if (GetCursorPos(&curPt)) {
                    UpdateHoverMagnifierForPoint(curPt, ResolveActiveMagnifierRect(), true, true);
                }
            } else if (m_state == OverlayState::Hover) {
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    ResetHoverMagnifierRefreshCache();
                    m_hoverMagnifier.DestroyLayeredWindow();
                    ReleaseCapture();
                    DestroyWindow(hwnd);
                } else {
                    // S-B-21: screen-hover geometry sole on m_editorState (HWND Host remains).
                    ScreenshotEditorSyncScreenHoverGeometry(
                        m_editorState,
                        ScreenshotEditorScreenRectLeft(m_editorState),
                        ScreenshotEditorScreenRectTop(m_editorState),
                        ScreenshotEditorScreenRectRight(m_editorState),
                        ScreenshotEditorScreenRectBottom(m_editorState),
                        ScreenshotEditorTargetRectLeft(m_editorState),
                        ScreenshotEditorTargetRectTop(m_editorState),
                        ScreenshotEditorTargetRectRight(m_editorState),
                        ScreenshotEditorTargetRectBottom(m_editorState),
                        ScreenshotEditorHoveredRectLeft(m_editorState),
                        ScreenshotEditorHoveredRectTop(m_editorState),
                        ScreenshotEditorHoveredRectRight(m_editorState),
                        ScreenshotEditorHoveredRectBottom(m_editorState),
                        0,
                        0,
                        0,
                        0,
                        ScreenshotEditorHasHoveredWindow(m_editorState));
                    ReleaseCapture();
                    ShowWindow(hwnd, SW_HIDE);
                    PostMessage(hwnd, WM_APP, 0, 0);
                }
            }
        } else if (wParam == VK_RETURN && ScreenshotEditorIsScreenshotMode(m_editorState) &&
                   m_state == OverlayState::Adjust && ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
            CommitScreenshotBrokenLinePath();
            return 0;
        } else if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                   ScreenshotEditorIsHoverMagnifierEnabled(m_editorState) &&
                   (m_state == OverlayState::Hover || m_state == OverlayState::Adjust) &&
                   ScreenshotIsToggleColorCoordModeShortcut(vk, ctrl, shift, alt)) {
            ToggleHoverMagnifierCoordMode();
            return 0;
        } else if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                   (m_state == OverlayState::Hover || m_state == OverlayState::Adjust) &&
                   !ScreenshotEditorIsHoldingRefresh(m_editorState) &&
                   !m_inPlaceOcr.IsActive() && !m_inPlaceOcr.IsPending() &&
                   !ScreenshotEditorHasDrawingTool(m_editorState) &&
                   !ScreenshotEditorIsDrawingAnnotation(m_editorState) &&
                   !ctrl && !shift && !alt && !isRepeat && wParam == 'M') {
            ToggleHoverMagnifierVisibility();
            return 0;
        } else if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                   ScreenshotEditorIsHoverMagnifierEnabled(m_editorState) &&
                   !ctrl && !shift && !alt && wParam == 'C') {
            const bool copyAllowed =
                !ScreenshotEditorIsHoldingRefresh(m_editorState) &&
                !m_inPlaceOcr.IsActive() &&
                !ScreenshotEditorHasDrawingTool(m_editorState) &&
                !ScreenshotEditorIsDrawingAnnotation(m_editorState) &&
                m_hoverMagnifier.HasColor();
            const std::wstring copiedText = copyAllowed ? m_hoverMagnifier.CurrentColorText() : L"";
            const bool copiedColor = copyAllowed && !copiedText.empty() && m_hoverMagnifier.CopyColor(m_window);
            if (!copiedColor) {
                return 0;
            }
            const std::wstring toastText = S::IsChinese()
                ? (L"\u5DF2\u590D\u5236 " + copiedText)
                : (L"Copied " + copiedText);
            if (m_state == OverlayState::Hover) {
                ClearSmartHoverSelection({ ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) });
                ResetHoverMagnifierRefreshCache();
                m_hoverMagnifier.DestroyLayeredWindow();
                ReleaseCapture();
                DestroyWindow(hwnd);
                ShowAppCopyToast(toastText);
                return 0;
            }
            if (m_state == OverlayState::Adjust) {
                ShowToast(toastText);
                UpdateOverlay();
            }
            return 0;
        } else if (m_state == OverlayState::Adjust) {
            // Shift+C invokes "Detect Text And Copy".
            // Screenshot mode: route through the toolbar handler so active
            // annotation drafts are committed exactly as when the OCR button
            // is clicked. OCR crop mode (m_enableSilentOcrCopy): same shortcut
            // → silent copy (no result window / history). Other crop modes
            // ignore Shift+C so reparent/thumbnail/viewport stay unaffected.
            if (ScreenshotIsCopyOcrShortcut(vk, ctrl, shift, alt)) {
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    HandleScreenshotToolbarCommand(ScreenshotToolbarCommand::CopyOcrText, {});
                    return 0;
                }
                if (m_enableSilentOcrCopy) {
                    ConfirmNonScreenshotCrop(hwnd, /*copyOnly=*/true);
                    return 0;
                }
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                ScreenshotIsPinShortcut(vk, ctrl, shift, alt)) {
                HandleScreenshotToolbarCommand(ScreenshotToolbarCommand::Pin, {});
                return 0;
            }

            if (ScreenshotEditorIsScreenshotMode(m_editorState) && m_inPlaceOcr.IsActive()) {
                if (m_inPlaceOcr.OnKeyDown(vk, ctrl, shift, alt)) {
                    return 0;
                }
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                if (!ctrl && !shift && !alt && wParam == 'O') {
                    StartOverlayInPlaceOcr();
                    return 0;
                }
                if (!ctrl && !shift && !alt && wParam == VK_TAB) {
                    if (ScreenshotCycleActiveToolOption(m_editorState)) {
                        ApplyActiveScreenshotStyleToSelection();
                        FlushScreenshotToolSettingsIfDirty();
                        UpdateOverlay();
                    }
                    return 0;
                }
                if (!ctrl && !shift && !alt && wParam == 'G') {
                    m_editorState.cropPrefs.showCropGuides = !m_editorState.cropPrefs.showCropGuides;
                    ScreenshotEditorSyncToolSettingsDirty(m_editorState, true);
                    FlushScreenshotToolSettingsIfDirty();
                    const bool zh = S::IsChinese();
                    ShowToast(m_editorState.cropPrefs.showCropGuides
                        ? (zh ? L"\u5DF2\u5F00\u542F\u8F85\u52A9\u7F51\u683C/\u5341\u5B57\u7EBF" : L"Crop guides & crosshair ON")
                        : (zh ? L"\u5DF2\u5173\u95ED\u8F85\u52A9\u7F51\u683C/\u5341\u5B57\u7EBF" : L"Crop guides & crosshair OFF"));
                    UpdateOverlay();
                    return 0;
                }
                if (ScreenshotIsUndoShortcut(vk, ctrl, shift, alt)) {
                    HandleScreenshotToolbarCommand(ScreenshotToolbarCommand::Undo, {});
                    return 0;
                }
                if (ScreenshotIsRedoShortcut(vk, ctrl, shift, alt)) {
                    HandleScreenshotToolbarCommand(ScreenshotToolbarCommand::Redo, {});
                    return 0;
                }
                if (!ctrl && !shift && !alt && !m_inPlaceOcr.IsActive() &&
                    ScreenshotCursorNudgeState::IsWasdKey(vk)) {
                    const auto nudge = m_cursorNudgeState.OnKeyDown(vk, /*allowArrows=*/false, /*allowWasd=*/true);
                    if (nudge.handled) {
                        NudgePhysicalCursor(nudge.dx, nudge.dy);
                        return 0;
                    }
                }
            }

            if (ScreenshotEditorIsScreenshotMode(m_editorState) && ctrl && !shift && !alt && wParam == 'C') {
                RunScreenshotCommand(ScreenshotToolbarCommand::Copy);
                return 0;
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && wParam == VK_DELETE) {
                if (DeleteSelectedScreenshotAnnotation()) {
                    return 0;
                }
            }
            if (wParam == VK_RETURN) {
                if (ScreenshotEditorIsScreenshotMode(m_editorState)) {
                    RunScreenshotCommand(ScreenshotToolbarCommand::Copy);
                } else {
                    ConfirmNonScreenshotCrop(hwnd, /*copyOnly=*/false);
                }
            } else if (wParam == VK_UP || wParam == VK_DOWN || wParam == VK_LEFT || wParam == VK_RIGHT) {
                bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;

                // S-B-28: cropRect sole on m_editorState — local mutate then pure Sync.
                RECT cropKb = ScreenshotEditorCropRect(m_editorState);
                if (ctrl) {
                    if (wParam == VK_UP) cropKb.top -= 1;
                    else if (wParam == VK_DOWN) cropKb.bottom += 1;
                    else if (wParam == VK_LEFT) cropKb.left -= 1;
                    else if (wParam == VK_RIGHT) cropKb.right += 1;
                } else if (shift) {
                    if (wParam == VK_UP && cropKb.bottom - cropKb.top > MinCropSize) cropKb.top += 1;
                    else if (wParam == VK_DOWN && cropKb.bottom - cropKb.top > MinCropSize) cropKb.bottom -= 1;
                    else if (wParam == VK_LEFT && cropKb.right - cropKb.left > MinCropSize) cropKb.left += 1;
                    else if (wParam == VK_RIGHT && cropKb.right - cropKb.left > MinCropSize) cropKb.right -= 1;
                } else {
                    if (wParam == VK_UP) { cropKb.top -= 1; cropKb.bottom -= 1; }
                    else if (wParam == VK_DOWN) { cropKb.top += 1; cropKb.bottom += 1; }
                    else if (wParam == VK_LEFT) { cropKb.left -= 1; cropKb.right -= 1; }
                    else if (wParam == VK_RIGHT) { cropKb.left += 1; cropKb.right += 1; }
                }

                if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                    ScreenshotEditorIsKeepAspectRatio(m_editorState) &&
                    ScreenshotEditorAspectRatio(m_editorState) > 0.0) {
                    cropKb = ApplyCenteredAspectRatioToRectLocal(
                        cropKb, ScreenshotEditorAspectRatio(m_editorState), ScreenshotEditorCropBounds(m_editorState), MinCropSize);
                }
                ScreenshotEditorSyncCropRect(
                    m_editorState, cropKb.left, cropKb.top, cropKb.right, cropKb.bottom);
                ClampCropRect();
                ScheduleQrDetection();
                POINT curPt = {};
                if (GetCursorPos(&curPt)) {
                    UpdateHoverMagnifierForPoint(curPt, ScreenshotEditorCropRect(m_editorState), true, true);
                }
                UpdateOverlay();
            }
        } else if (m_state == OverlayState::DragCreate) {
            if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                ScreenshotEditorIsCropDragging(m_editorState)) {
                if (!ctrl && !shift && !alt && ScreenshotCursorNudgeState::IsWasdKey(vk)) {
                    const auto nudge = m_cursorNudgeState.OnKeyDown(vk, /*allowArrows=*/false, /*allowWasd=*/true);
                    if (nudge.handled) {
                        NudgePhysicalCursor(nudge.dx, nudge.dy);
                        return 0;
                    }
                }
                if (ScreenshotCursorNudgeState::IsArrowKey(vk)) {
                    POINT startPt = { ScreenshotEditorCropStartX(m_editorState), ScreenshotEditorCropStartY(m_editorState) };
                    POINT curPt = { ScreenshotEditorCropCurrentX(m_editorState), ScreenshotEditorCropCurrentY(m_editorState) };
                    if (ScreenshotApplyDragCreateArrowAdjust(
                            startPt, curPt, vk, ctrl, shift, ScreenshotEditorCropBounds(m_editorState), 1)) {
                        ScreenshotEditorSyncCropDragSession(
                            m_editorState,
                            true,
                            startPt.x, startPt.y,
                            curPt.x, curPt.y,
                            ScreenshotEditorCropClickStartX(m_editorState),
                            ScreenshotEditorCropClickStartY(m_editorState),
                            ScreenshotEditorAdjustActionOrdinal(m_editorState),
                            ScreenshotEditorLastSmartPointX(m_editorState),
                            ScreenshotEditorLastSmartPointY(m_editorState));
                        UpdateHoverMagnifierForPoint(curPt, ScreenshotEditorCropDragRect(m_editorState), true, true);
                        UpdateOverlay();
                        return 0;
                    }
                }
            }
        } else if (m_state == OverlayState::Hover) {
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && !ctrl && !shift && !alt) {
                const auto nudge = m_cursorNudgeState.OnKeyDown(vk, /*allowArrows=*/true, /*allowWasd=*/true);
                if (nudge.handled) {
                    NudgePhysicalCursor(nudge.dx, nudge.dy);
                    return 0;
                }
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState) && !ctrl && !shift && !alt && wParam == 'G') {
                m_editorState.cropPrefs.showCropGuides = !m_editorState.cropPrefs.showCropGuides;
                ScreenshotEditorSyncToolSettingsDirty(m_editorState, true);
                FlushScreenshotToolSettingsIfDirty();
                UpdateOverlay();
                return 0;
            }
            if (ScreenshotEditorIsScreenshotMode(m_editorState) &&
                ScreenshotIsRepeatSelectionShortcut(vk, ctrl, shift, alt)) {
                ApplyRepeatLastSelectionShortcut();
                return 0;
            }
        }
        return 0;
    }

    case WM_KEYUP: {
        const unsigned int vk = static_cast<unsigned int>(wParam);
        m_cursorNudgeState.OnKeyUp(vk);
        if (m_shiftTapState.OnKeyUp(vk, IsShiftColorFormatTapEligible())) {
            CycleHoverMagnifierColorFormat();
            return 0;
        }
        return 0;
    }

    case WM_MOUSEWHEEL: {
        int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (HandleScreenshotMouseWheel(pt, delta)) {
            return 0;
        }
        if (m_state == OverlayState::Adjust &&
            static_cast<AdjustAction>(ScreenshotEditorAdjustActionOrdinal(m_editorState)) == AdjustAction::None) {
            if (ResizeCropRectByWheel(delta)) {
                ScheduleQrDetection();
                UpdateCursorForPoint(pt);
                UpdateOverlay();
            }
            return 0;
        }
        // The wheel navigates the current detector candidate path.
        if (m_state == OverlayState::Hover && ScreenshotEditorHasSmartRect(m_editorState) && ScreenshotEditorHasHoveredWindow(m_editorState)) {
            POINT pt = {};
            GetCursorPos(&pt);
            if (delta > 0) {
                // Scroll up: navigate to parent (zoom out)
                m_detectorThread->AsyncNavigateParent(
                    pt, m_hoveredWindow, m_window, ScreenshotEditorHoveredRect(m_editorState));
            } else {
                // Scroll down: navigate to child (zoom in)
                m_detectorThread->AsyncNavigateChild(
                    pt, m_hoveredWindow, m_window, ScreenshotEditorHoveredRect(m_editorState));
            }
            return 0;
        }
        break;
    }

    case WM_KILLFOCUS:
        m_cursorNudgeState.Reset();
        m_shiftTapState.Disarm();
        m_hasPendingNudgePoint = false;
        if (ScreenshotEditorIsHoldingRefresh(m_editorState)) {
    ScreenshotEditorSetHoldingRefresh(m_editorState, false);
            KillTimer(hwnd, ScreenshotRefreshTimerId);
        }
        if (ScreenshotEditorIsScreenshotMode(m_editorState) && IsEditingScreenshotText()) {
            CommitScreenshotTextEdit(true);
        }
        break;

    case WM_DESTROY:
        m_cursorNudgeState.Reset();
        m_shiftTapState.Disarm();
        m_hasPendingNudgePoint = false;
        ResetHoverMagnifierRefreshCache();
        m_hoverMagnifier.DestroyLayeredWindow();
        m_inPlaceOcr.Deactivate(false);
    m_runtime.ClearFrozenFrame();
        m_screenshotHintSpriteCache.pixels.clear();
        m_screenshotHintSpriteCache.pixels.shrink_to_fit();
        m_screenshotColorPickerSvCache.pixels.clear();
        m_screenshotColorPickerSvCache.pixels.shrink_to_fit();
        FreeBitmap();
        if (auto onClosed = std::exchange(m_onClosed, {})) {
            onClosed();
        }
        return 0;

    case WM_APP: {
        // wParam: 0 = normal crop confirm; 1 = OCR silent copy (Shift+C).
        if (!ScreenshotEditorIsScreenshotMode(m_editorState) && m_onCropped) {
            const bool copyOnly = (wParam != 0);
            zencrop::ScopedHBITMAP frozenCrop(m_runtime.CreateFrozenCropBitmap(
                ScreenshotEditorPendingCropRect(m_editorState),
                ScreenshotEditorScreenRect(m_editorState)));
            m_onCropped(
                m_targetWindow,
                ScreenshotEditorPendingCropRect(m_editorState),
                frozenCrop.get(),
                copyOnly);
        }
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OverlayWindow::ConfirmNonScreenshotCrop(HWND hwnd, bool copyOnly) {
    // Shared path for Enter / double-click (copyOnly=false) and Shift+C
    // silent OCR copy (copyOnly=true). Sets pending crop from the live crop
    // rect, hides the overlay, then posts WM_APP so the crop bitmap is built
    // after the window is no longer visible.
    ScreenshotEditorSyncScreenHoverGeometry(
        m_editorState,
        ScreenshotEditorScreenRectLeft(m_editorState),
        ScreenshotEditorScreenRectTop(m_editorState),
        ScreenshotEditorScreenRectRight(m_editorState),
        ScreenshotEditorScreenRectBottom(m_editorState),
        ScreenshotEditorTargetRectLeft(m_editorState),
        ScreenshotEditorTargetRectTop(m_editorState),
        ScreenshotEditorTargetRectRight(m_editorState),
        ScreenshotEditorTargetRectBottom(m_editorState),
        ScreenshotEditorHoveredRectLeft(m_editorState),
        ScreenshotEditorHoveredRectTop(m_editorState),
        ScreenshotEditorHoveredRectRight(m_editorState),
        ScreenshotEditorHoveredRectBottom(m_editorState),
        (ScreenshotEditorCropRect(m_editorState)).left,
        (ScreenshotEditorCropRect(m_editorState)).top,
        (ScreenshotEditorCropRect(m_editorState)).right,
        (ScreenshotEditorCropRect(m_editorState)).bottom,
        ScreenshotEditorHasHoveredWindow(m_editorState));
    ReleaseCapture();
    ShowWindow(hwnd, SW_HIDE);
    PostMessage(hwnd, WM_APP, copyOnly ? 1 : 0, 0);
}

void OverlayWindow::ApplyRepeatLastSelectionShortcut() {
    if (!m_window || !IsWindow(m_window) || m_state != OverlayState::Hover ||
        !ScreenshotEditorIsScreenshotMode(m_editorState)) {
        return;
    }
    if (!m_hasLastSelectionRect) {
        ShowToast(S::IsChinese() ? L"\u6682\u65e0\u4e0a\u6b21\u9009\u533a" : L"No previous selection");
        UpdateOverlay();
        return;
    }

    RECT clamped = {};
    if (!ScreenshotClampRepeatSelectionRect(
            m_lastSelectionRect,
            ScreenshotEditorScreenRect(m_editorState),
            MinCropSize,
            &clamped)) {
        ShowToast(S::IsChinese() ? L"\u6682\u65e0\u4e0a\u6b21\u9009\u533a" : L"No previous selection");
        UpdateOverlay();
        return;
    }

    KillTimer(m_window, RectAnimationTimerId);
    m_runtime.StopAnimation();
    ResetSmartHoverAnimationState();
    m_hoveredWindow = nullptr;
    m_state = OverlayState::Adjust;
    ScreenshotEditorSyncCropDragSession(
        m_editorState,
        false,
        clamped.left, clamped.top, clamped.right, clamped.bottom,
        clamped.left, clamped.top,
        static_cast<int>(AdjustAction::None),
        clamped.left, clamped.top);
    ScreenshotEditorSyncCropRect(m_editorState, clamped.left, clamped.top, clamped.right, clamped.bottom);
    ClampCropRect();

    POINT curPt = {};
    GetCursorPos(&curPt);
    UpdateCursorForPoint(curPt);
    if (ScreenshotEditorIsHoverMagnifierEnabled(m_editorState)) {
        const bool suppressed = ScreenshotEditorHasDrawingTool(m_editorState) ||
                                ScreenshotEditorIsDrawingAnnotation(m_editorState) ||
                                IsEditingScreenshotText();
        UpdateHoverMagnifierForPoint(curPt, ScreenshotEditorCropRect(m_editorState), !suppressed);
    }
    ScheduleQrDetection();
    UpdateOverlay();
}

InPlaceOcrDisplayTransform OverlayWindow::BuildOverlayInPlaceOcrTransform() const {
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    const int left = crop.left - ScreenshotEditorScreenRectLeft(m_editorState);
    const int top = crop.top - ScreenshotEditorScreenRectTop(m_editorState);
    const int w = crop.right - crop.left;
    const int h = crop.bottom - crop.top;
    return { w, h, left, top, w, h, 0, false, false };
}

void OverlayWindow::StartOverlayInPlaceOcr() {
    if (!m_window || !IsWindow(m_window) || m_state != OverlayState::Adjust ||
        ScreenshotEditorIsHoldingRefresh(m_editorState) ||
        !ScreenshotEditorIsScreenshotMode(m_editorState)) {
        return;
    }
    if (m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending()) {
        m_inPlaceOcr.Deactivate(true);
        return;
    }
    const RECT rect = ScreenshotEditorCropRect(m_editorState);
    if (rect.right - rect.left < MinCropSize || rect.bottom - rect.top < MinCropSize) return;
    CommitScreenshotBrokenLinePath();
    CommitScreenshotTextEdit(true);
    ScreenshotEditorCloseAllToolbarPanels(m_editorState);
    if (!PrepareAutoMosaicOutput(ScreenshotToolbarCommand::InPlaceOcr)) return;

    zencrop::ScopedHBITMAP crop(CreateScreenshotResultBitmap(rect, nullptr));
    m_inPlaceOcrCrop = rect;
    if (!crop || !m_onInPlaceOcrRequest ||
        !m_onInPlaceOcrRequest(m_window, rect, crop.get(), m_inPlaceOcr.BeginRequest())) {
        m_inPlaceOcr.Deactivate(false);
        ShowToast(S::IsChinese() ? L"OCR \u5f15\u64ce\u4e0d\u53ef\u7528" : L"OCR engine unavailable");
        UpdateOverlay();
        return;
    }
    ShowToast(S::IsChinese() ? L"\u6b63\u5728\u8bc6\u522b\u6587\u5b57..." : L"Recognizing text...");
    UpdateOverlay();
}

void OverlayWindow::CancelQrDetection() {
    if (m_window && IsWindow(m_window)) {
        KillTimer(m_window, QrDetectTimerId);
    }
    ++m_qrSelectionGen;
    if (m_qrState) {
        m_qrState->CancelPending();
    }
    m_qrResult = {};
    m_qrExpanded = false;
    m_qrBadgeRectLocal = {};
    m_qrCardRectLocal = {};
    m_qrCopyRectLocal = {};
    m_qrOpenRectLocal = {};
}

void OverlayWindow::ScheduleQrDetection() {
    if (!m_window || !IsWindow(m_window) ||
        m_state != OverlayState::Adjust || ScreenshotEditorIsHoldingRefresh(m_editorState) ||
        !ScreenshotEditorIsScreenshotMode(m_editorState)) {
        return;
    }
    CancelQrDetection();
    ++m_qrSelectionGen;
    SetTimer(m_window, QrDetectTimerId, QrDetectDebounceMs, nullptr);
}

HBITMAP OverlayWindow::CreateCleanCropBitmap(const RECT& cropScreen) const {
    if (cropScreen.right <= cropScreen.left || cropScreen.bottom <= cropScreen.top) {
        return nullptr;
    }
    const RECT screenRect = ScreenshotEditorScreenRect(m_editorState);
    if (HBITMAP frozen = m_runtime.CreateFrozenCropBitmap(cropScreen, screenRect)) {
        return frozen;
    }
    return CreateScreenshotResultBitmap(cropScreen, nullptr);
}

bool OverlayWindow::TryExtractCleanCropBgra(
    const RECT& cropScreen, std::vector<DWORD>& outPixels, int& outW, int& outH) const {
    outPixels.clear();
    outW = 0;
    outH = 0;
    zencrop::ScopedHBITMAP bmp(CreateCleanCropBitmap(cropScreen));
    if (!bmp) return false;

    BITMAP bm = {};
    if (GetObject(bmp.get(), sizeof(bm), &bm) != sizeof(bm) ||
        bm.bmWidth <= 0 || bm.bmHeight == 0) {
        return false;
    }
    outW = bm.bmWidth;
    outH = std::abs(bm.bmHeight);
    outPixels.resize(static_cast<size_t>(outW) * outH, 0);

    zencrop::ScopedWindowDC screenDc(nullptr, GetDC(nullptr));
    zencrop::ScopedDC memDc(CreateCompatibleDC(screenDc.get()));
    if (!memDc) return false;
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = outW;
    bmi.bmiHeader.biHeight = -outH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    return GetDIBits(memDc.get(), bmp.get(), 0, static_cast<UINT>(outH),
        outPixels.data(), &bmi, DIB_RGB_COLORS) != 0;
}

void OverlayWindow::StartQrDetectionNow() {
    if (!m_window || !IsWindow(m_window) ||
        m_state != OverlayState::Adjust ||
        !ScreenshotEditorIsScreenshotMode(m_editorState)) {
        return;
    }
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (crop.right - crop.left < 32 || crop.bottom - crop.top < 32) {
        return;
    }

    std::vector<DWORD> pixels;
    int w = 0;
    int h = 0;
    if (!TryExtractCleanCropBgra(crop, pixels, w, h)) {
        return;
    }

    if (!m_qrState) {
        m_qrState = std::make_shared<OverlayQrWorkerState>();
    }
    QrWorkerJob job;
    job.hwnd = m_window;
    job.sessionId = m_qrSessionId;
    job.selectionGen = m_qrSelectionGen;
    job.width = w;
    job.height = h;
    job.pixels = std::move(pixels);
    m_qrState->Enqueue(m_qrState, std::move(job));
}

void OverlayWindow::CancelAutoRedactScanState() {
    m_pendingAutoMosaicExportCommand.reset();
    m_pendingAutoMosaicExportGen = 0;
    const bool wasScanning = m_autoMosaicCtrl.IsScanInProgress();
    m_autoMosaicCtrl.CancelInFlight();
    ++m_autoRedactGen;
    if (m_window && IsWindow(m_window)) {
        KillTimer(m_window, AutoMosaicScanTimerId);
    }
    if (wasScanning && m_onAutoRedactCancel && m_window) {
        m_onAutoRedactCancel(m_window);
    }
}

bool OverlayWindow::PrepareAutoMosaicOutput(ScreenshotToolbarCommand command) {
    size_t created = 0;
    if (m_autoMosaicCtrl.FlushPendingResult(m_annotationDocument, m_annotationHistory, m_editorState, created)) {
        KillTimer(m_window, AutoMosaicScanTimerId);
        UpdateOverlay();
    }
    if (!m_autoMosaicCtrl.IsScanInProgress()) {
        if (!m_autoMosaicCtrl.HasIncompleteTextScan()) return true;
        const HWND owner = m_window;
        ReleaseCapture();
        const bool confirmed = m_autoMosaicCtrl.ConfirmOutput(owner);
        if (!owner || m_window != owner || !IsWindow(owner)) return false;
        SetFocus(owner);
        SetCapture(owner);
        return confirmed;
    }

    m_pendingAutoMosaicExportCommand = command;
    m_pendingAutoMosaicExportGen = m_autoRedactGen;
    ShowToast(S::IsChinese()
        ? L"\u6B63\u5728\u7B49\u5F85\u81EA\u52A8\u8131\u654F\u626B\u63CF\u5B8C\u6210..."
        : L"Waiting for auto-redact scan to finish...");
    UpdateOverlay();
    return false;
}

void OverlayWindow::StartAutoRedactScan() {
    if (!m_window || !IsWindow(m_window) ||
        m_state != OverlayState::Adjust || ScreenshotEditorIsHoldingRefresh(m_editorState) ||
        !ScreenshotEditorIsScreenshotMode(m_editorState)) {
        return;
    }
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (crop.right - crop.left < MinCropSize || crop.bottom - crop.top < MinCropSize) {
        return;
    }

    const bool zh = S::IsChinese();
    zencrop::ScopedHBITMAP cleanCrop(CreateCleanCropBitmap(crop));
    if (!cleanCrop || !m_onAutoRedactRequest) {
        ShowToast(zh ? L"\u81EA\u52A8\u8131\u654F\u4E0D\u53EF\u7528" : L"Auto redact unavailable");
        return;
    }

    m_pendingAutoMosaicExportCommand.reset();
    m_pendingAutoMosaicExportGen = 0;
    const int scanDpi = m_window ? static_cast<int>(GetDpiForWindow(m_window)) : 96;
    m_autoRedactGen = m_autoMosaicCtrl.BeginScan(crop, scanDpi);
    const bool wholeLine = ScreenshotEditorIsAutoMosaicWholeLine(m_editorState);
    const int mosaicMode = ScreenshotEditorMosaicMode(m_editorState);
    if (!m_onAutoRedactRequest(
            m_window, WM_APP_OVERLAY_AUTOMOSAIC_READY, m_autoRedactGen,
            crop, cleanCrop.get(), wholeLine, mosaicMode)) {
        m_autoMosaicCtrl.CancelInFlight();
        KillTimer(m_window, AutoMosaicScanTimerId);
        ShowToast(zh ? L"\u81EA\u52A8\u8131\u654F\u542F\u52A8\u5931\u8D25" : L"Failed to start auto redact");
        return;
    }
    SetTimer(m_window, AutoMosaicScanTimerId, 16, nullptr);
    UpdateOverlay();
}

bool OverlayWindow::HandleQrBadgeLButtonDown(POINT pt) {
    if (!m_qrResult.found || m_qrResult.text.empty()) {
        return false;
    }
    const POINT localPt = {
        pt.x - ScreenshotEditorScreenRectLeft(m_editorState),
        pt.y - ScreenshotEditorScreenRectTop(m_editorState)
    };
    const bool zh = S::IsChinese();
    if (m_qrExpanded) {
        if (!IsRectEmpty(&m_qrCopyRectLocal) && PtInRect(&m_qrCopyRectLocal, localPt)) {
            Screenshot::CopyTextToClipboard(m_window, m_qrResult.text);
            ShowToast(zh ? L"\u5DF2\u590D\u5236\u4E8C\u7EF4\u7801\u5185\u5BB9" : L"QR content copied");
            UpdateOverlay();
            return true;
        }
        if (!IsRectEmpty(&m_qrOpenRectLocal) && PtInRect(&m_qrOpenRectLocal, localPt)) {
            if (!m_qrResult.isSafeHttpUrl || !IsSafeHttpUrl(m_qrResult.text)) {
                return true;
            }
            const std::wstring url = m_qrResult.text;
            ReleaseCapture();
            const std::wstring prompt = std::format(
                L"{}\n{}",
                zh ? L"\u786E\u8BA4\u5728\u9ED8\u8BA4\u6D4F\u89C8\u5668\u4E2D\u6253\u5F00\u6B64\u94FE\u63A5\uFF1F" : L"Open this URL in your default browser?",
                url);
            const wchar_t* title = zh ? L"\u6253\u5F00\u4E8C\u7EF4\u7801\u94FE\u63A5" : L"Open QR Link";
            if (MessageBoxW(m_window, prompt.c_str(), title, MB_YESNO | MB_ICONQUESTION) == IDYES) {
                ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            if (m_window && IsWindow(m_window)) {
                SetFocus(m_window);
                SetCapture(m_window);
            }
            return true;
        }
        if (!IsRectEmpty(&m_qrCardRectLocal) && PtInRect(&m_qrCardRectLocal, localPt)) {
            return true;
        }
    }
    if (!IsRectEmpty(&m_qrBadgeRectLocal) && PtInRect(&m_qrBadgeRectLocal, localPt)) {
        m_qrExpanded = !m_qrExpanded;
        UpdateOverlay();
        return true;
    }
    if (m_qrExpanded) {
        m_qrExpanded = false;
    }
    return false;
}

void OverlayWindow::DrawCropGuidesLocal(int cropLeft, int cropTop, int cropRight, int cropBottom) {
    if (!m_pixels || !ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !ScreenshotEditorIsShowCropGuides(m_editorState)) {
        return;
    }
    const int left = (std::max)(0, cropLeft);
    const int top = (std::max)(0, cropTop);
    const int right = (std::min)(m_bitmapWidth, cropRight);
    const int bottom = (std::min)(m_bitmapHeight, cropBottom);
    const int w = right - left;
    const int h = bottom - top;
    if (w < 24 || h < 24) return;

    const int x1 = left + w / 3;
    const int x2 = left + (w * 2) / 3;
    const int y1 = top + h / 3;
    const int y2 = top + (h * 2) / 3;

    for (int y = top; y < bottom; ++y) {
        if ((y - top) % 6 < 4) {
            BlendAdaptiveGuidePixelLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, x1, y);
            BlendAdaptiveGuidePixelLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, x2, y);
        }
    }
    for (int x = left; x < right; ++x) {
        if ((x - left) % 6 < 4) {
            BlendAdaptiveGuidePixelLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, x, y1);
            BlendAdaptiveGuidePixelLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, x, y2);
        }
    }
}

void OverlayWindow::DrawHoverCrosshairLocal(POINT cursorScreen) {
    if (!m_pixels || !ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !ScreenshotEditorIsShowCropGuides(m_editorState)) {
        m_hoverCrosshairDrawn = false;
        return;
    }
    const int cx = cursorScreen.x - ScreenshotEditorScreenRectLeft(m_editorState);
    const int cy = cursorScreen.y - ScreenshotEditorScreenRectTop(m_editorState);
    if (cx < 0 || cx >= m_bitmapWidth || cy < 0 || cy >= m_bitmapHeight) {
        m_hoverCrosshairDrawn = false;
        return;
    }

    for (int x = 0; x < m_bitmapWidth; ++x) {
        if (std::abs(x - cx) <= 6) continue;
        BlendAdaptiveGuidePixelLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, x, cy);
    }
    for (int y = 0; y < m_bitmapHeight; ++y) {
        if (std::abs(y - cy) <= 6) continue;
        BlendAdaptiveGuidePixelLocal(m_pixels, m_bitmapWidth, m_bitmapHeight, cx, y);
    }
    m_hoverCrosshairLocal = { cx, cy };
    m_hoverCrosshairDrawn = true;
}

void OverlayWindow::UpdateHoverCrosshairIncremental(POINT cursorScreen) {
    if (!m_window || !m_memDc || !m_pixels || m_bitmapWidth <= 0 || m_bitmapHeight <= 0 ||
        m_state != OverlayState::Hover || !ScreenshotEditorIsScreenshotMode(m_editorState) ||
        !ScreenshotEditorIsShowCropGuides(m_editorState)) {
        return;
    }
    const int originX = ScreenshotEditorScreenRectLeft(m_editorState);
    const int originY = ScreenshotEditorScreenRectTop(m_editorState);
    const int newCx = cursorScreen.x - originX;
    const int newCy = cursorScreen.y - originY;
    const bool newValid = newCx >= 0 && newCx < m_bitmapWidth && newCy >= 0 && newCy < m_bitmapHeight;

    if (!m_hoverCrosshairDrawn && !newValid) return;
    if (m_hoverCrosshairDrawn && newValid &&
        m_hoverCrosshairLocal.x == newCx && m_hoverCrosshairLocal.y == newCy) {
        return;
    }

    const int width = m_bitmapWidth;
    const int height = m_bitmapHeight;
    const HoverBoxLocal hoverBox = ResolveHoverBoxLocal(width, height);

    std::vector<RECT> dirtyLocal;
    dirtyLocal.reserve(4);
    auto restoreStripe = [&](RECT rc) {
        rc.left = (std::max)(0, static_cast<int>(rc.left));
        rc.top = (std::max)(0, static_cast<int>(rc.top));
        rc.right = (std::min)(width, static_cast<int>(rc.right));
        rc.bottom = (std::min)(height, static_cast<int>(rc.bottom));
        if (rc.right <= rc.left || rc.bottom <= rc.top) return;
        PaintHoverRegionLocal(rc.left, rc.top, rc.right, rc.bottom, hoverBox, true, true);
        dirtyLocal.push_back(rc);
    };

    if (m_hoverCrosshairDrawn) {
        const int ox = m_hoverCrosshairLocal.x;
        const int oy = m_hoverCrosshairLocal.y;
        if (oy >= 0 && oy < height) restoreStripe({ 0, oy, width, oy + 1 });
        if (ox >= 0 && ox < width) restoreStripe({ ox, 0, ox + 1, height });
    }

    if (newValid) {
        if (!m_hoverCrosshairDrawn || m_hoverCrosshairLocal.y != newCy) {
            dirtyLocal.push_back({ 0, newCy, width, newCy + 1 });
        }
        if (!m_hoverCrosshairDrawn || m_hoverCrosshairLocal.x != newCx) {
            dirtyLocal.push_back({ newCx, 0, newCx + 1, height });
        }
        DrawHoverCrosshairLocal(cursorScreen);
    } else {
        m_hoverCrosshairDrawn = false;
    }

    if (m_screenshotHintVisible) {
        for (const RECT& rc : dirtyLocal) {
            CompositeScreenshotShortcutHintSprite(&rc);
        }
    }
    if (ScreenshotEditorHasToast(m_editorState)) {
        RECT toastLocal = {};
        if (TryGetActiveScreenshotToastRectLocal(toastLocal)) {
            for (const RECT& rc : dirtyLocal) {
                RECT inter = {};
                if (IntersectRect(&inter, &rc, &toastLocal)) {
                    DrawToast();
                    break;
                }
            }
        }
    }
    for (const RECT& rc : dirtyLocal) {
        RECT screenRc = { rc.left + originX, rc.top + originY, rc.right + originX, rc.bottom + originY };
        CommitOverlay(&screenRc);
    }
}

void OverlayWindow::DrawQrDetectionOverlayLocal(int cropLeft, int cropTop, int cropRight, int cropBottom) {
    m_qrBadgeRectLocal = {};
    m_qrCardRectLocal = {};
    m_qrCopyRectLocal = {};
    m_qrOpenRectLocal = {};
    if (!m_pixels || !m_qrResult.found || m_qrResult.text.empty() ||
        m_state != OverlayState::Adjust ||
        !ScreenshotEditorIsScreenshotMode(m_editorState)) {
        return;
    }

    const int cropW = cropRight - cropLeft;
    const int cropH = cropBottom - cropTop;
    const int minW = ScaleScreenshotSelectionMetricLocal(72);
    const int minH = ScaleScreenshotSelectionMetricLocal(36);
    if (cropW < minW || cropH < minH) return;

    const int pad = ScaleScreenshotSelectionMetricLocal(8);
    const int badgeW = ScaleScreenshotSelectionMetricLocal(58);
    const int badgeH = ScaleScreenshotSelectionMetricLocal(24);
    int bx = (std::max)(0, (std::min)(cropLeft + pad, m_bitmapWidth - badgeW));
    int by = (std::max)(0, (std::min)(cropBottom - pad - badgeH, m_bitmapHeight - badgeH));
    m_qrBadgeRectLocal = { bx, by, bx + badgeW, by + badgeH };

    Gdiplus::Bitmap canvas(
        m_bitmapWidth,
        m_bitmapHeight,
        m_bitmapWidth * 4,
        PixelFormat32bppARGB,
        reinterpret_cast<BYTE*>(m_pixels));
    Gdiplus::Graphics graphics(&canvas);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

    auto drawRoundedBox = [&](RECT rc, Gdiplus::REAL r, Gdiplus::Color fill, Gdiplus::Color stroke) {
        Gdiplus::GraphicsPath path;
        const Gdiplus::REAL d = r * 2.0f;
        const Gdiplus::REAL x = static_cast<Gdiplus::REAL>(rc.left);
        const Gdiplus::REAL y = static_cast<Gdiplus::REAL>(rc.top);
        const Gdiplus::REAL w = static_cast<Gdiplus::REAL>(rc.right - rc.left);
        const Gdiplus::REAL h = static_cast<Gdiplus::REAL>(rc.bottom - rc.top);
        path.AddArc(x, y, d, d, 180, 90);
        path.AddArc(x + w - d, y, d, d, 270, 90);
        path.AddArc(x + w - d, y + h - d, d, d, 0, 90);
        path.AddArc(x, y + h - d, d, d, 90, 90);
        path.CloseFigure();
        Gdiplus::SolidBrush fillBrush(fill);
        Gdiplus::Pen strokePen(stroke, 1.25f);
        graphics.FillPath(&fillBrush, &path);
        graphics.DrawPath(&strokePen, &path);
    };

    Gdiplus::FontFamily segoe(L"Segoe UI");
    const Gdiplus::FontFamily* fam = segoe.IsAvailable() ? &segoe : Gdiplus::FontFamily::GenericSansSerif();
    Gdiplus::Font badgeFont(fam, static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(12)), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    Gdiplus::Font textFont(fam, static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(12)), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat centerFmt;
    centerFmt.SetAlignment(Gdiplus::StringAlignmentCenter);
    centerFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    drawRoundedBox(m_qrBadgeRectLocal, static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(6)),
        Gdiplus::Color(242, 24, 24, 27), Gdiplus::Color(255, 51, 136, 255));
    {
        Gdiplus::SolidBrush whiteText(Gdiplus::Color(255, 250, 250, 250));
        Gdiplus::RectF bf(
            static_cast<Gdiplus::REAL>(m_qrBadgeRectLocal.left),
            static_cast<Gdiplus::REAL>(m_qrBadgeRectLocal.top),
            static_cast<Gdiplus::REAL>(badgeW),
            static_cast<Gdiplus::REAL>(badgeH));
        graphics.DrawString(L"QR", -1, &badgeFont, bf, &centerFmt, &whiteText);
    }

    if (m_qrExpanded) {
        const bool zh = S::IsChinese();
        const int cardW = (std::min)(ScaleScreenshotSelectionMetricLocal(290), (std::max)(ScaleScreenshotSelectionMetricLocal(180), m_bitmapWidth - 16));
        const int cardH = ScaleScreenshotSelectionMetricLocal(96);
        int cx = (std::max)(0, (std::min)(bx, m_bitmapWidth - cardW));
        int cy = by - cardH - ScaleScreenshotSelectionMetricLocal(6);
        if (cy < 0) cy = (std::min)(by + badgeH + ScaleScreenshotSelectionMetricLocal(6), m_bitmapHeight - cardH);
        m_qrCardRectLocal = { cx, cy, cx + cardW, cy + cardH };

        drawRoundedBox(m_qrCardRectLocal, static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(8)),
            Gdiplus::Color(248, 24, 24, 27), Gdiplus::Color(255, 82, 82, 91));

        std::wstring previewText = m_qrResult.text;
        if (previewText.size() > 140) {
            previewText = previewText.substr(0, 137) + L"...";
        }
        const int cPad = ScaleScreenshotSelectionMetricLocal(10);
        Gdiplus::StringFormat leftFmt;
        leftFmt.SetAlignment(Gdiplus::StringAlignmentNear);
        leftFmt.SetLineAlignment(Gdiplus::StringAlignmentNear);
        leftFmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
        Gdiplus::SolidBrush previewBrush(Gdiplus::Color(255, 244, 244, 245));
        Gdiplus::RectF tf(
            static_cast<Gdiplus::REAL>(cx + cPad),
            static_cast<Gdiplus::REAL>(cy + cPad),
            static_cast<Gdiplus::REAL>(cardW - cPad * 2),
            static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(42)));
        graphics.DrawString(previewText.c_str(), -1, &textFont, tf, &leftFmt, &previewBrush);

        const int btnH = ScaleScreenshotSelectionMetricLocal(26);
        const int btnY = m_qrCardRectLocal.bottom - cPad - btnH;
        const int copyW = ScaleScreenshotSelectionMetricLocal(72);
        m_qrCopyRectLocal = { cx + cPad, btnY, cx + cPad + copyW, btnY + btnH };
        drawRoundedBox(m_qrCopyRectLocal, static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(5)),
            Gdiplus::Color(255, 51, 136, 255), Gdiplus::Color(255, 51, 136, 255));
        const wchar_t* copyText = zh ? L"\u590D\u5236" : L"Copy";
        Gdiplus::RectF cf(
            static_cast<Gdiplus::REAL>(m_qrCopyRectLocal.left),
            static_cast<Gdiplus::REAL>(m_qrCopyRectLocal.top),
            static_cast<Gdiplus::REAL>(copyW),
            static_cast<Gdiplus::REAL>(btnH));
        Gdiplus::SolidBrush btnText(Gdiplus::Color(255, 255, 255, 255));
        graphics.DrawString(copyText, -1, &badgeFont, cf, &centerFmt, &btnText);

        if (m_qrResult.isSafeHttpUrl) {
            const int openW = ScaleScreenshotSelectionMetricLocal(96);
            const int ox = m_qrCopyRectLocal.right + ScaleScreenshotSelectionMetricLocal(8);
            m_qrOpenRectLocal = { ox, btnY, ox + openW, btnY + btnH };
            drawRoundedBox(m_qrOpenRectLocal, static_cast<Gdiplus::REAL>(ScaleScreenshotSelectionMetricLocal(5)),
                Gdiplus::Color(255, 39, 39, 42), Gdiplus::Color(255, 82, 82, 91));
            const wchar_t* openText = zh ? L"\u6253\u5F00\u94FE\u63A5" : L"Open Link";
            Gdiplus::RectF of(
                static_cast<Gdiplus::REAL>(m_qrOpenRectLocal.left),
                static_cast<Gdiplus::REAL>(m_qrOpenRectLocal.top),
                static_cast<Gdiplus::REAL>(openW),
                static_cast<Gdiplus::REAL>(btnH));
            graphics.DrawString(openText, -1, &badgeFont, of, &centerFmt, &btnText);
        }
    }
    graphics.Flush(Gdiplus::FlushIntentionFlush);
}
