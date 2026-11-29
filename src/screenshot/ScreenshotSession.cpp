#include "ScreenshotSession.h"
#include "screenshot/AnnotationEditController.h"
#include "screenshot/PinnedImageMenu.h"
#include "core/Language.h"
#include "OcrEngine.h"
#include "ScreenshotUtils.h"
#include "core/GdiHandles.h"
#include "window/WindowCapturePrivacy.h"
#include <dwmapi.h>
#include <format>
#include <utility>
#include "ocr/LocalRaster.h"
#include "ocr/ScreenshotTableLatexService.h"
#include "ocr/AutoRedactDetector.h"
#include "AppMessages.h"
#include "screenshot/longshot/LongShotSession.h"
#include "translation/TranslationCoordinator.h"
// Stage3 3-F: no OcrProgressWindow / OcrDashboardWindow includes (composition-root facade).
#include <algorithm>
#include <commdlg.h>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <shlwapi.h>

namespace {
class ScopedWaitCursor {
public:
    ScopedWaitCursor() : m_previous(SetCursor(LoadCursorW(nullptr, IDC_WAIT))) {}
    ~ScopedWaitCursor() { SetCursor(m_previous ? m_previous : LoadCursorW(nullptr, IDC_ARROW)); }

private:
    HCURSOR m_previous = nullptr;
};

constexpr wchar_t kDelayCountdownClass[] = L"ZenCrop.ScreenshotDelayCountdown";
constexpr UINT_PTR kDelayCountdownTimerId = 1;
std::once_flag s_delayCountdownClassReg;
HWND g_delayCountdownHwnd = nullptr;
int g_delayCountdownSecondsLeft = 0;

void PaintDelayCountdownWindow(HWND hwnd) {
    PAINTSTRUCT ps = {};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    zencrop::ScopedHBRUSH bgBrush(CreateSolidBrush(RGB(24, 24, 27)));
    FillRect(hdc, &rc, bgBrush.get());
    zencrop::ScopedHPEN borderPen(CreatePen(PS_SOLID, 1, RGB(82, 82, 91)));
    zencrop::ScopedSelectObject oldPen(hdc, borderPen.get());
    zencrop::ScopedSelectObject oldBrush(hdc, GetStockObject(NULL_BRUSH));
    Rectangle(hdc, 0, 0, rc.right, rc.bottom);

    UINT dpi = GetDpiForWindow(hwnd);
    if (dpi == 0) dpi = 96;
    zencrop::ScopedHFONT font(CreateFontW(-MulDiv(15, static_cast<int>(dpi), 96), 0, 0, 0, FW_SEMIBOLD,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
    zencrop::ScopedSelectObject oldFont(hdc, font.get());
    SetBkMode(hdc, TRANSPARENT);
    SetTextColor(hdc, RGB(250, 250, 250));
    const std::wstring text = S::IsChinese()
        ? std::format(L"\u5ef6\u65f6\u622a\u56fe: {} \u79d2...", g_delayCountdownSecondsLeft)
        : std::format(L"Capture in {} s...", g_delayCountdownSecondsLeft);
    DrawTextW(hdc, text.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK DelayCountdownWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_PAINT:
        PaintDelayCountdownWindow(hwnd);
        return 0;
    case WM_TIMER:
        if (wParam == kDelayCountdownTimerId) {
            if (g_delayCountdownSecondsLeft > 1) {
                --g_delayCountdownSecondsLeft;
                InvalidateRect(hwnd, nullptr, TRUE);
                UpdateWindow(hwnd);
            } else {
                KillTimer(hwnd, kDelayCountdownTimerId);
                if (g_delayCountdownHwnd == hwnd) {
                    g_delayCountdownHwnd = nullptr;
                }
                DestroyWindow(hwnd);
                ScreenshotSession::Instance().StartInteractive();
            }
            return 0;
        }
        break;
    case WM_NCDESTROY:
        if (g_delayCountdownHwnd == hwnd) {
            g_delayCountdownHwnd = nullptr;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

RECT ResolveFocusedCaptureRect(HWND mainHwnd) {
    HWND fg = GetForegroundWindow();
    if (fg && fg != mainHwnd && IsWindowVisible(fg) && !IsIconic(fg)) {
        HWND root = GetAncestor(fg, GA_ROOT);
        if (root && IsWindowVisible(root) && !IsIconic(root)) {
            fg = root;
        }
        wchar_t cn[64] = {};
        GetClassNameW(fg, cn, 64);
        if (wcscmp(cn, L"ZenCrop.OverlayWindow") != 0 &&
            wcscmp(cn, L"ZenCrop.Overlay") != 0 &&
            wcscmp(cn, kDelayCountdownClass) != 0) {
            RECT rc = {};
            HRESULT hr = DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &rc, sizeof(rc));
            if (FAILED(hr) || rc.right <= rc.left || rc.bottom <= rc.top) {
                GetWindowRect(fg, &rc);
            }
            const RECT virt = GetVirtualScreenRect();
            RECT clamped = {};
            if (IntersectRect(&clamped, &rc, &virt) &&
                (clamped.right - clamped.left) > 0 &&
                (clamped.bottom - clamped.top) > 0) {
                return clamped;
            }
        }
    }

    POINT pt = {};
    GetCursorPos(&pt);
    HMONITOR mon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    if (GetMonitorInfoW(mon, &mi)) {
        return mi.rcMonitor;
    }
    return GetVirtualScreenRect();
}
}

ScreenshotSession& ScreenshotSession::Instance() {
    static ScreenshotSession instance;
    return instance;
}

ScreenshotSession::~ScreenshotSession() {
    Shutdown();
}

void ScreenshotSession::HideVisiblePinsForCapture() {
    m_hiddenPinsForCapture.clear();
    if (!LoadScreenshotSettings().excludePinsDuringCapture) {
        return;
    }
    for (const auto& pin : m_pins) {
        if (pin && pin->IsVisibleForCapture()) {
            pin->SetHiddenForCapture(true);
            m_hiddenPinsForCapture.push_back(pin);
        }
    }
    if (!m_hiddenPinsForCapture.empty()) {
        DwmFlush();
    }
}

void ScreenshotSession::RestoreHiddenPinsAfterCapture() {
    if (m_hiddenPinsForCapture.empty()) {
        return;
    }
    for (const auto& weakPin : m_hiddenPinsForCapture) {
        if (auto pin = weakPin.lock()) {
            pin->SetHiddenForCapture(false);
        }
    }
    m_hiddenPinsForCapture.clear();
}

void ScreenshotSession::CancelDelayedCapture() {
    if (g_delayCountdownHwnd && IsWindow(g_delayCountdownHwnd)) {
        KillTimer(g_delayCountdownHwnd, kDelayCountdownTimerId);
        HWND hwnd = g_delayCountdownHwnd;
        g_delayCountdownHwnd = nullptr;
        DestroyWindow(hwnd);
    }
    g_delayCountdownSecondsLeft = 0;
}

bool ScreenshotSession::ExportDirectCaptureRect(
    const RECT& captureRect,
    bool includeCursor,
    const std::wstring& toastText) {
    if (captureRect.right <= captureRect.left || captureRect.bottom <= captureRect.top) {
        return false;
    }
    HideVisiblePinsForCapture();
    zencrop::ScopedHBITMAP hBitmap(Screenshot::CaptureScreenRect(captureRect, includeCursor));
    RestoreHiddenPinsAfterCapture();
    if (!hBitmap) {
        return false;
    }
    if (!Screenshot::CopyBitmapToClipboard(GetAppMainHwnd(), hBitmap.get(), false)) {
        return false;
    }
    m_lastSelectionRect = captureRect;
    m_hasLastSelectionRect = true;
    ShowAppCopyToast(toastText);
    return true;
}

bool ScreenshotSession::CaptureFocusedWindowDirect() {
    CleanupInvalid();
    if (m_longShot || (m_overlay && m_overlay->IsValid())) {
        return false;
    }
    CancelDelayedCapture();
    const ScreenshotSettings settings = LoadScreenshotSettings();
    const RECT rc = ResolveFocusedCaptureRect(GetAppMainHwnd());
    return ExportDirectCaptureRect(
        rc,
        settings.includeCursor,
        S::IsChinese() ? L"\u5df2\u622a\u53d6\u805a\u7126\u7a97\u53e3\u5e76\u590d\u5236" : L"Focused window copied");
}

bool ScreenshotSession::CaptureFullscreenDirect() {
    CleanupInvalid();
    if (m_longShot || (m_overlay && m_overlay->IsValid())) {
        return false;
    }
    CancelDelayedCapture();
    const ScreenshotSettings settings = LoadScreenshotSettings();
    POINT cursor = {};
    GetCursorPos(&cursor);
    HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    RECT monitorRc = GetVirtualScreenRect();
    if (GetMonitorInfoW(mon, &mi)) {
        monitorRc = mi.rcMonitor;
    }
    return ExportDirectCaptureRect(
        monitorRc,
        settings.includeCursor,
        S::IsChinese() ? L"\u5df2\u622a\u53d6\u5f53\u524d\u5168\u5c4f\u5e76\u590d\u5236" : L"Fullscreen copied");
}

void ScreenshotSession::StartDelayed(int delayMsOverride) {
    CleanupInvalid();
    if (m_longShot || (m_overlay && m_overlay->IsValid())) {
        return;
    }
    if (g_delayCountdownHwnd && IsWindow(g_delayCountdownHwnd)) {
        CancelDelayedCapture();
        return;
    }

    int delayMs = delayMsOverride > 0 ? delayMsOverride : LoadScreenshotSettings().captureDelayMs;
    if (delayMs <= 0) {
        StartInteractive();
        return;
    }

    std::call_once(s_delayCountdownClassReg, []() {
        WNDCLASSEXW wcex = { sizeof(wcex) };
        wcex.lpfnWndProc = DelayCountdownWndProc;
        wcex.hInstance = GetModuleHandleW(nullptr);
        wcex.lpszClassName = kDelayCountdownClass;
        RegisterClassExW(&wcex);
    });

    POINT cursor = {};
    GetCursorPos(&cursor);
    HMONITOR mon = MonitorFromPoint(cursor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (GetMonitorInfoW(mon, &mi)) {
        work = mi.rcWork;
    }
    UINT dpi = 96;
    if (HWND mainHwnd = GetAppMainHwnd()) {
        dpi = GetDpiForWindow(mainHwnd);
        if (dpi == 0) dpi = 96;
    }
    const int width = MulDiv(210, static_cast<int>(dpi), 96);
    const int height = MulDiv(44, static_cast<int>(dpi), 96);
    const int x = work.left + ((work.right - work.left) - width) / 2;
    const int y = work.top + MulDiv(24, static_cast<int>(dpi), 96);

    g_delayCountdownSecondsLeft = (std::max)(1, (delayMs + 999) / 1000);
    g_delayCountdownHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
        kDelayCountdownClass,
        L"",
        WS_POPUP,
        x, y, width, height,
        nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g_delayCountdownHwnd) {
        g_delayCountdownSecondsLeft = 0;
        StartInteractive();
        return;
    }
    SetLayeredWindowAttributes(g_delayCountdownHwnd, 0, 232, LWA_ALPHA);
    SetWindowExcludeFromCapture(g_delayCountdownHwnd, true);
    ShowWindow(g_delayCountdownHwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(g_delayCountdownHwnd);
    SetTimer(g_delayCountdownHwnd, kDelayCountdownTimerId, 1000, nullptr);
}

void ScreenshotSession::StartInteractive() {
    CleanupInvalid();
    // Refuse a new screenshot while a LongShot session is active.
    if (m_longShot) return;
    if (m_overlay && m_overlay->IsValid()) {
        return;
    }
    CancelDelayedCapture();
    HideVisiblePinsForCapture();

    m_overlay = std::make_shared<OverlayWindow>(
        [this](ScreenshotToolbarCommand command, HWND owner, RECT sourceRect, HBITMAP hBitmap,
               bool alphaPremultiplied) {
            return OnOverlayCommand(command, owner, sourceRect, hBitmap, alphaPremultiplied);
        });
    if (m_overlay && m_overlay->IsValid()) {
        if (m_hasLastSelectionRect) {
            m_overlay->SetLastSelectionRect(m_lastSelectionRect);
        }
        m_overlay->SetClosedCallback([this]() {
            RestoreHiddenPinsAfterCapture();
        });
        m_overlay->SetInPlaceOcrCallbacks(
            [this](HWND overlayHwnd, RECT sourceRect, HBITMAP hBitmap) {
                return StartInPlaceOcr(overlayHwnd, WM_APP_OVERLAY_INPLACE_OCR_READY, sourceRect, hBitmap);
            },
            [this](HWND overlayHwnd, RECT sourceRect, const std::wstring& selectedText) {
                return StartTextTranslation(overlayHwnd, sourceRect, selectedText);
            });
        m_overlay->SetAutoRedactCallback(
            [this](HWND overlayHwnd, UINT msg, uint64_t gen, RECT sourceRect, HBITMAP croppedBitmap, bool wholeLine, int mosaicMode) {
                return StartAutoRedactScan(overlayHwnd, msg, gen, sourceRect, croppedBitmap, wholeLine, mosaicMode);
            });
        if (MakePinOptions().keepEditableAnnotations) {
            m_overlay->SetPinPayloadCallback(
                [this](HWND owner, RECT sourceRect, HBITMAP cleanBaseBitmap, bool alphaPremultiplied,
                       std::unique_ptr<PinnedAnnotationSessionPayload> payload) {
                    if (!cleanBaseBitmap) return false;
                    HBITMAP copy = Screenshot::DuplicateBitmap(cleanBaseBitmap);
                    if (!copy) {
                        MessageBoxW(owner,
                            S::IsChinese() ? L"\u521b\u5efa\u8d34\u56fe\u5931\u8d25\u3002" : L"Failed to create pinned image.",
                            S::IsChinese() ? L"\u8d34\u56fe" : L"Pin", MB_OK | MB_ICONERROR);
                        return false;
                    }
                    (void)alphaPremultiplied;
                    m_lastSelectionRect = sourceRect;
                    m_hasLastSelectionRect = true;
                    OnPinRequestedWithPayload(copy, sourceRect, std::move(payload));
                    return true;
                });
        }
        m_overlay->Show();
    } else {
        m_overlay.reset();
        RestoreHiddenPinsAfterCapture();
    }
}

bool ScreenshotSession::StartLongShot(RECT captureRect) {
    if (m_longShot && (m_longShot->IsFinished() || !m_longShot->IsValid())) {
        m_longShot->CloseAndWait();
        m_longShot.reset();
    }
    if (m_longShot) return false;

    longshot::LongShotSession::HostCallbacks callbacks;
    callbacks.onPin = [this](HBITMAP bitmap, RECT sourceRect) {
        OnPinRequested(bitmap, sourceRect);
    };
    callbacks.onEdit = [this](HBITMAP bitmap, RECT sourceRect) {
        OnLongShotEditRequested(bitmap, sourceRect);
    };
    m_longShot = longshot::LongShotSession::Create(captureRect, std::move(callbacks));
    return m_longShot != nullptr;
}

void ScreenshotSession::CleanupInvalid() {
    if (m_overlay && !m_overlay->IsValid()) {
        m_overlay.reset();
        RestoreHiddenPinsAfterCapture();
    }

    if (m_longShot && (m_longShot->IsFinished() || !m_longShot->IsValid())) {
        m_longShot->CloseAndWait();
        m_longShot.reset();
    }

    m_editors.erase(
        std::remove_if(m_editors.begin(), m_editors.end(),
            [](const std::shared_ptr<ScreenshotEditorWindow>& editor) {
                return !editor || !editor->IsValid();
            }),
        m_editors.end());

    m_pins.erase(
        std::remove_if(m_pins.begin(), m_pins.end(),
            [](const std::shared_ptr<PinnedImageWindow>& pin) {
                return !pin || !pin->IsValid();
            }),
        m_pins.end());

    if (m_translation) m_translation->CleanupInvalid();
    if (!m_overlay || !m_overlay->IsValid()) {
        RestoreHiddenPinsAfterCapture();
    }
}

struct ClipboardPinFilePayload {
    uint64_t generation = 0;
    PinnedRasterData raster;
    RECT anchorRect = {};
};

struct InPlaceOcrResultPayload {
    std::weak_ptr<OverlayWindow> overlay;
    std::weak_ptr<PinnedImageWindow> pin;
    OcrOutput output;
};

struct AutoRedactMainPayload {
    std::weak_ptr<OverlayWindow> overlay;
    AutoRedactOverlayResult result;
};

struct AutoRedactJob {
    std::weak_ptr<OverlayWindow> targetOverlay;
    UINT completionMessage = WM_APP_OVERLAY_AUTOMOSAIC_READY;
    uint64_t seq = 0;
    uint64_t generation = 0;
    RECT sourceRect = {};
    bool wholeLine = false;
    int mosaicMode = 0;
    int width = 0;
    int height = 0;
    std::vector<DWORD> pixelsTopDown;
    zencrop::ScopedHBITMAP ocrBitmap;
    std::shared_ptr<IOcrEngine> ocrEngine;
    std::wstring ocrLabel;
    LocalRasterLimits limits;
};

struct ScreenshotSession::AutoRedactWorkerState {
    ~AutoRedactWorkerState() {
        std::stop_source toStop;
        {
            std::lock_guard<std::mutex> lock(mtx);
            stopping = true;
            ++latestSeq;
            pending.reset();
            toStop = activeStop;
        }
        toStop.request_stop();
        cv.notify_all();
    }

    std::mutex mtx;
    std::condition_variable_any cv;
    std::stop_source activeStop;
    std::optional<AutoRedactJob> pending;
    uint64_t latestSeq = 0;
    bool stopping = false;
    std::jthread worker;
};

struct ScreenshotSession::ClipboardPinWorkerState {
    ~ClipboardPinWorkerState() {
        {
            std::lock_guard<std::mutex> lock(mtx);
            stopping = true;
            hasPending = false;
        }
        cv.notify_all();
    }

    std::mutex mtx;
    std::condition_variable_any cv;
    std::vector<std::wstring> pendingPaths;
    RECT pendingAnchor = {};
    uint64_t generation = 0;
    bool hasPending = false;
    bool stopping = false;
    std::jthread worker;
};

static UINT GetMonitorDpiAtPoint(POINT pt) {
    HMONITOR monitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!monitor) return 96;
    HMODULE shcore = GetModuleHandleW(L"shcore.dll");
    HMODULE loadedShcore = shcore ? nullptr : LoadLibraryW(L"shcore.dll");
    HMODULE mod = shcore ? shcore : loadedShcore;
    UINT dpi = 96;
    if (mod) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        auto pfn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(mod, "GetDpiForMonitor"));
        if (pfn) {
            UINT dpiX = 96;
            UINT dpiY = 96;
            if (SUCCEEDED(pfn(monitor, 0 /* MDT_EFFECTIVE_DPI */, &dpiX, &dpiY)) && dpiX > 0) {
                dpi = dpiX;
            }
        }
    }
    if (loadedShcore) {
        FreeLibrary(loadedShcore);
    }
    return dpi;
}

void ScreenshotSession::Shutdown() {
    if (m_clipboardPinState) {
        {
            std::lock_guard<std::mutex> lock(m_clipboardPinState->mtx);
            m_clipboardPinState->stopping = true;
            ++m_clipboardPinState->generation;
            m_clipboardPinState->hasPending = false;
            m_clipboardPinState->pendingPaths.clear();
        }
        m_clipboardPinState->cv.notify_all();
        m_clipboardPinState->worker.request_stop();
        if (m_clipboardPinState->worker.joinable()) {
            m_clipboardPinState->worker.join();
        }
    }
    if (m_autoRedactState) {
        std::stop_source toStop;
        {
            std::lock_guard<std::mutex> lock(m_autoRedactState->mtx);
            m_autoRedactState->stopping = true;
            ++m_autoRedactState->latestSeq;
            m_autoRedactState->pending.reset();
            toStop = m_autoRedactState->activeStop;
        }
        toStop.request_stop();
        m_autoRedactState->cv.notify_all();
        m_autoRedactState->worker.request_stop();
        if (m_autoRedactState->worker.joinable()) {
            m_autoRedactState->worker.join();
        }
    }
    if (m_longShot) {
        m_longShot->CloseAndWait();
        m_longShot.reset();
    }
    CancelDelayedCapture();
    m_overlay.reset();
    RestoreHiddenPinsAfterCapture();
    m_editors.clear();
    m_pins.clear();
    if (m_translation) {
        m_translation->Shutdown();
        m_translation.reset();
    }
}

bool ScreenshotSession::OnOverlayCommand(
    ScreenshotToolbarCommand command,
    HWND owner,
    RECT sourceRect,
    HBITMAP hBitmap,
    bool alphaPremultiplied) {
    if (!hBitmap) return false;

    switch (command) {
    case ScreenshotToolbarCommand::Confirm:
    case ScreenshotToolbarCommand::Copy:
        if (!Screenshot::CopyBitmapToClipboard(owner, hBitmap, alphaPremultiplied)) {
            MessageBoxW(owner,
        S::IsChinese() ? L"复制图像失败。" : L"Failed to copy image.",
        S::IsChinese() ? L"截图" : L"Screenshot", MB_OK | MB_ICONERROR);
        } else {
            m_lastSelectionRect = sourceRect;
            m_hasLastSelectionRect = true;
        }
        return true;
    case ScreenshotToolbarCommand::Save:
        if (SaveImageAs(owner, hBitmap, alphaPremultiplied)) {
            m_lastSelectionRect = sourceRect;
            m_hasLastSelectionRect = true;
        }
        return true;
    case ScreenshotToolbarCommand::QuickSave:
        if (QuickSaveImage(owner, hBitmap, alphaPremultiplied)) {
            m_lastSelectionRect = sourceRect;
            m_hasLastSelectionRect = true;
        }
        return true;
    case ScreenshotToolbarCommand::Pin: {
        HBITMAP copy = Screenshot::DuplicateBitmap(hBitmap);
        if (!copy) {
            MessageBoxW(owner,
        S::IsChinese() ? L"创建贴图失败。" : L"Failed to create pinned image.",
        S::IsChinese() ? L"贴图" : L"Pin", MB_OK | MB_ICONERROR);
            return false;
        }
        m_lastSelectionRect = sourceRect;
        m_hasLastSelectionRect = true;
        OnPinRequested(copy, sourceRect);
        return true;
    }
    case ScreenshotToolbarCommand::CopyOcrText:
        m_lastSelectionRect = sourceRect;
        m_hasLastSelectionRect = true;
        StartCopyOcrText(owner, sourceRect, hBitmap);
        return true;
    case ScreenshotToolbarCommand::OcrTable:
        m_lastSelectionRect = sourceRect;
        m_hasLastSelectionRect = true;
        StartTableOrLatexOcr(owner, sourceRect, hBitmap, ocr::VisionOcrTask::TableMarkdown);
        return true;
    case ScreenshotToolbarCommand::LatexRecognition:
        m_lastSelectionRect = sourceRect;
        m_hasLastSelectionRect = true;
        StartTableOrLatexOcr(owner, sourceRect, hBitmap, ocr::VisionOcrTask::LatexFormula);
        return true;
    case ScreenshotToolbarCommand::Translate:
        if (StartTranslation(owner, sourceRect, hBitmap)) {
            m_lastSelectionRect = sourceRect;
            m_hasLastSelectionRect = true;
            return true;
        }
        return false;
    default:
        return true;
    }
}

bool ScreenshotSession::StartTranslation(HWND owner, RECT sourceRect, HBITMAP hBitmap) {
    if (!hBitmap) return false;
    if (!m_translation) {
        m_translation = std::make_unique<translation::TranslationCoordinator>();
    }
    return m_translation->Start(owner, sourceRect, hBitmap);
}

bool ScreenshotSession::StartTextTranslation(
    HWND owner,
    RECT sourceRect,
    const std::wstring& selectedText) {
    if (selectedText.empty()) return false;
    if (!m_translation) {
        m_translation = std::make_unique<translation::TranslationCoordinator>();
    }
    translation::TranslationLaunchContext ctx;
    ctx.mode = translation::TranslationSourceMode::SelectedText;
    ctx.anchorRect = sourceRect;
    ctx.routeToScreenshotSession = true;
    const auto res = m_translation->StartText(owner, ctx, selectedText);
    if (!res.started) {
        std::wstring msg = S::IsChinese()
            ? L"\u8bf7\u5148\u5728\u8bbe\u7f6e\u4e2d\u914d\u7f6e\u5e76\u542f\u7528\u7ffb\u8bd1 Provider\u3002"
            : L"Configure and enable a translation provider in Settings first.";
        MessageBoxW(owner, msg.c_str(), S::IsChinese() ? L"\u7ffb\u8bd1" : L"Translate", MB_OK | MB_ICONINFORMATION);
        return false;
    }
    return true;
}

void ScreenshotSession::HandleTranslationOcrDone(uint64_t generation, OcrOutput* result) {
    if (m_translation) {
        m_translation->HandleOcrDone(generation, result);
    } else {
        delete result;
    }
}

void ScreenshotSession::HandleTranslationDone(
    uint64_t generation, translation::TranslationResult* result) {
    if (m_translation) {
        m_translation->HandleTranslationDone(generation, result);
    } else {
        delete result;
    }
}

bool ScreenshotSession::SaveImageAs(HWND owner, HBITMAP hBitmap, bool alphaPremultiplied) {
    ScreenshotSettings settings = LoadScreenshotSettings();
    ScreenshotFormat selectedFormat = settings.format;

    DWORD filterIndex = 1;
    if (selectedFormat == ScreenshotFormat::Jpeg) filterIndex = 2;
    else if (selectedFormat == ScreenshotFormat::Bmp) filterIndex = 3;
    else if (selectedFormat == ScreenshotFormat::WebP) filterIndex = 4;
    else if (selectedFormat == ScreenshotFormat::Avif) filterIndex = 5;

    wchar_t fileName[MAX_PATH] = L"ZenCrop_capture";
    wcscat_s(fileName, Screenshot::FormatExtension(selectedFormat));

    OPENFILENAMEW ofn = { sizeof(ofn) };
    ofn.hwndOwner = owner;
    ofn.lpstrFile = fileName;
    ofn.nMaxFile = MAX_PATH;
    ofn.lpstrFilter = S::IsChinese()
        ? L"PNG \u56FE\u50CF (*.png)\0*.png\0"
          L"JPEG \u56FE\u50CF (*.jpg)\0*.jpg\0"
          L"BMP \u56FE\u50CF (*.bmp)\0*.bmp\0"
          L"WebP \u56FE\u50CF (*.webp)\0*.webp\0"
          L"AVIF \u56FE\u50CF (*.avif)\0*.avif\0"
        : L"PNG Image (*.png)\0*.png\0"
          L"JPEG Image (*.jpg)\0*.jpg\0"
          L"Bitmap Image (*.bmp)\0*.bmp\0"
          L"WebP Image (*.webp)\0*.webp\0"
          L"AVIF Image (*.avif)\0*.avif\0";
    ofn.nFilterIndex = filterIndex;
    ofn.lpstrTitle = S::IsChinese() ? L"\u4FDD\u5B58\u622A\u56FE" : L"Save Screenshot";
    ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

    if (!GetSaveFileNameW(&ofn)) return false;

    if (ofn.nFilterIndex == 2) selectedFormat = ScreenshotFormat::Jpeg;
    else if (ofn.nFilterIndex == 3) selectedFormat = ScreenshotFormat::Bmp;
    else if (ofn.nFilterIndex == 4) selectedFormat = ScreenshotFormat::WebP;
    else if (ofn.nFilterIndex == 5) selectedFormat = ScreenshotFormat::Avif;
    else selectedFormat = ScreenshotFormat::Png;

    std::wstring path = fileName;
    selectedFormat = Screenshot::FormatFromPathOrDefault(path, selectedFormat);
    path = Screenshot::EnsureExtensionForFormat(path, selectedFormat);

    if (settings.warnAlphaLossForJpegBmp &&
        (selectedFormat == ScreenshotFormat::Jpeg || selectedFormat == ScreenshotFormat::Bmp) &&
        Screenshot::BitmapHasTransparentPixels(hBitmap)) {
        if (MessageBoxW(owner,
            S::IsChinese()
                ? L"所选格式无法保留透明度，仍要继续保存吗？"
                : L"The selected format cannot preserve transparency. Continue saving anyway?",
            S::IsChinese() ? L"保存截图" : L"Save Screenshot", MB_YESNO | MB_ICONWARNING) != IDYES) {
            return false;
        }
    }

    std::wstring error;
    bool saved = false;
    {
        ScopedWaitCursor waitCursor;
        saved = Screenshot::SaveBitmapToFile(
            hBitmap,
            path,
            selectedFormat,
            settings.jpegQuality,
            &error,
            alphaPremultiplied);
    }
    if (!saved) {
        MessageBoxW(owner, error.c_str(), S::IsChinese() ? L"保存截图" : L"Save Screenshot",
        MB_OK | MB_ICONERROR);
    }
    return saved;
}

bool ScreenshotSession::QuickSaveImage(HWND owner, HBITMAP hBitmap, bool alphaPremultiplied) {
    ScreenshotSettings settings = LoadScreenshotSettings();
    std::wstring path = Screenshot::BuildQuickSavePath(settings);

    if (settings.warnAlphaLossForJpegBmp &&
        (settings.format == ScreenshotFormat::Jpeg || settings.format == ScreenshotFormat::Bmp) &&
        Screenshot::BitmapHasTransparentPixels(hBitmap)) {
        if (MessageBoxW(owner,
            S::IsChinese()
                ? L"所选格式无法保留透明度，仍要继续保存吗？"
                : L"The selected format cannot preserve transparency. Continue saving anyway?",
            S::IsChinese() ? L"快速保存" : L"Quick Save",
            MB_YESNO | MB_ICONWARNING) != IDYES) {
            return false;
        }
    }

    std::wstring error;
    bool saved = false;
    {
        ScopedWaitCursor waitCursor;
        saved = Screenshot::SaveBitmapToFile(
            hBitmap,
            path,
            settings.format,
            settings.jpegQuality,
            &error,
            alphaPremultiplied);
    }
    if (saved) {
        std::wstring msg = (S::IsChinese() ? L"已保存到：\n" : L"Saved to:\n") + path;
        MessageBoxW(owner, msg.c_str(), S::IsChinese() ? L"快速保存" : L"Quick Save",
            MB_OK | MB_ICONINFORMATION);
    } else {
        MessageBoxW(owner, error.c_str(), S::IsChinese() ? L"快速保存" : L"Quick Save",
        MB_OK | MB_ICONERROR);
    }
    return saved;
}

void ScreenshotSession::StartCopyOcrText(
    HWND owner,
    RECT sourceRect,
    HBITMAP hBitmap,
    const std::wstring& route) {
    HBITMAP copy = Screenshot::DuplicateBitmap(hBitmap);
    if (!copy) {
        MessageBoxW(owner,
        S::IsChinese() ? L"无法为 OCR 准备图像。" : L"Failed to prepare image for OCR.",
        S::IsChinese() ? L"复制 OCR 文本" : L"Copy OCR Text", MB_OK | MB_ICONERROR);
        return;
    }

    OcrSettings ocrSettings = LoadOcrSettings();
    // Resolve fallback before deciding whether this bitmap follows the Local
    // raster contract. A configured Cloud engine can resolve to `local`.
    // route is the OCR-session route (current for primary hotkey / screenshot,
    // altHotkeyRoute for Shift+Alt+X). Screenshot toolbar keeps default "current".
    auto selection = SelectOcrEngineForRoute(ocrSettings, NormalizeOcrRoute(route));
    auto engine = selection.engine;
    // Check the resolved engine before doing any potentially expensive bitmap work.
    const bool resolvedEngineAvailable = engine &&
        (engine->IsAvailable() || selection.displayLabel == L"ppocrv6_onnx");
    if (!resolvedEngineAvailable) {
        DeleteObject(copy);
        MessageBoxW(owner,
        S::IsChinese() ? L"OCR 引擎不可用。" : L"OCR engine is not available.",
        S::IsChinese() ? L"复制 OCR 文本" : L"Copy OCR Text", MB_OK | MB_ICONERROR);
        return;
    }
    LocalRasterInfo rasterInfo;
    if (selection.displayLabel != L"paddle_cloud") {
        LocalRasterLimits limits;
        limits.maxPixelEdge = ocrSettings.localRasterMaxPixelEdge;
        limits.maxMegapixels = ocrSettings.localRasterMaxMegapixels;
        std::wstring rasterError;
        if (!CanonicalizeLocalRaster(copy, limits, &rasterInfo, &rasterError)) {
            DeleteObject(copy);
            MessageBoxW(owner, rasterError.c_str(), S::IsChinese() ? L"复制 OCR 文本" : L"Copy OCR Text",
        MB_OK | MB_ICONERROR);
            return;
        }
    } else {
        BITMAP bm = {};
        if (GetObject(copy, sizeof(bm), &bm) == sizeof(bm)) {
            rasterInfo.sourceWidth = bm.bmWidth;
            rasterInfo.sourceHeight = std::abs(bm.bmHeight);
            rasterInfo.canonicalWidth = rasterInfo.sourceWidth;
            rasterInfo.canonicalHeight = rasterInfo.sourceHeight;
        }
    }
    // Stage3 3-F: composition-root OCR progress facade (no OCR UI includes here).
    // Dashboard open → ActiveWorkStrip; else floating progress; fast engines skip UI.
    // Owner HWND is GetAppMainHwnd() inside facade (Overlay may be destroyed).
    const uint64_t progressId = ShowAppOcrProgress(
        selection.displayLabel,
        &sourceRect,
        ocrSettings.ocrFontSize);

    // H3 硬约束：copy 所有权归 engine（engine 内部 DeleteObject），调用方不要再释放。
    // H4 线程安全：回调在工作线程触发，禁止直接调 UI，改走 PostMessage 到主线程。
    // 生命周期：必须捕获 engine 保持 shared_ptr 引用，直到 Recognize 回调完成。
    engine->Recognize(copy, [engine, progressId, rasterInfo](OcrOutput result) {
        ScaleOcrOutputToOriginalRaster(
            result,
            rasterInfo.sourceWidth,
            rasterInfo.sourceHeight,
            rasterInfo.canonicalWidth,
            rasterInfo.canonicalHeight);
        OcrOutput* heapResult = new OcrOutput(std::move(result));
        if (!PostMessage(GetAppMainHwnd(), WM_APP_SCREENSHOT_OCR_DONE, (WPARAM)progressId, (LPARAM)heapResult)) {
            delete heapResult;
        }
    });
}

bool ScreenshotSession::StartInPlaceOcr(
    HWND targetWindow,
    UINT completionMessage,
    RECT sourceRect,
    HBITMAP hBitmap,
    const std::wstring& route) {
    if (!targetWindow || !IsWindow(targetWindow) || !hBitmap) return false;

    const UINT mainMsg = (completionMessage == WM_APP_PIN_INPLACE_OCR_READY)
        ? WM_APP_PIN_INPLACE_OCR_READY
        : WM_APP_OVERLAY_INPLACE_OCR_READY;
    std::weak_ptr<OverlayWindow> weakOverlay;
    std::weak_ptr<PinnedImageWindow> weakPin;
    if (mainMsg == WM_APP_OVERLAY_INPLACE_OCR_READY) {
        if (!m_overlay || !m_overlay->IsValid() || m_overlay->GetHwnd() != targetWindow) {
            return false;
        }
        weakOverlay = m_overlay;
    } else {
        CleanupInvalid();
        for (const auto& pin : m_pins) {
            if (pin && pin->IsValid() && pin->GetHwnd() == targetWindow) {
                weakPin = pin;
                break;
            }
        }
        if (weakPin.expired()) return false;
    }

    HBITMAP copy = Screenshot::DuplicateBitmap(hBitmap);
    if (!copy) return false;

    OcrSettings ocrSettings = LoadOcrSettings();
    auto selection = SelectOcrEngineForRoute(ocrSettings, NormalizeOcrRoute(route));
    auto engine = selection.engine;
    const bool resolvedEngineAvailable = engine &&
        (engine->IsAvailable() || selection.displayLabel == L"ppocrv6_onnx");
    if (!resolvedEngineAvailable) {
        DeleteObject(copy);
        return false;
    }

    LocalRasterInfo rasterInfo;
    if (selection.displayLabel != L"paddle_cloud") {
        LocalRasterLimits limits;
        limits.maxPixelEdge = ocrSettings.localRasterMaxPixelEdge;
        limits.maxMegapixels = ocrSettings.localRasterMaxMegapixels;
        std::wstring rasterError;
        if (!CanonicalizeLocalRaster(copy, limits, &rasterInfo, &rasterError)) {
            DeleteObject(copy);
            return false;
        }
    } else {
        BITMAP bm = {};
        if (GetObject(copy, sizeof(bm), &bm) == sizeof(bm)) {
            rasterInfo.sourceWidth = bm.bmWidth;
            rasterInfo.sourceHeight = std::abs(bm.bmHeight);
            rasterInfo.canonicalWidth = rasterInfo.sourceWidth;
            rasterInfo.canonicalHeight = rasterInfo.sourceHeight;
        }
    }

    const uint64_t progressId = ShowAppOcrProgress(
        selection.displayLabel,
        &sourceRect,
        ocrSettings.ocrFontSize);

    engine->Recognize(copy, [engine, progressId, rasterInfo, weakOverlay, weakPin, mainMsg](OcrOutput result) {
        ScaleOcrOutputToOriginalRaster(
            result,
            rasterInfo.sourceWidth,
            rasterInfo.sourceHeight,
            rasterInfo.canonicalWidth,
            rasterInfo.canonicalHeight);
        auto* heapResult = new InPlaceOcrResultPayload{ weakOverlay, weakPin, std::move(result) };
        HWND mainHwnd = GetAppMainHwnd();
        if (!mainHwnd || !PostMessage(mainHwnd, mainMsg,
                static_cast<WPARAM>(progressId), reinterpret_cast<LPARAM>(heapResult))) {
            delete heapResult;
            if (mainHwnd) {
                PostMessage(mainHwnd, WM_APP_CLOSE_OCR_PROGRESS, static_cast<WPARAM>(progressId), 0);
            }
        }
    });
    return true;
}

void ScreenshotSession::HandleInPlaceOcrReady(UINT completionMessage, LPARAM lParam) {
    std::unique_ptr<InPlaceOcrResultPayload> payload(
        reinterpret_cast<InPlaceOcrResultPayload*>(lParam));
    if (!payload) return;

    if (completionMessage == WM_APP_OVERLAY_INPLACE_OCR_READY) {
        auto overlay = payload->overlay.lock();
        if (overlay && overlay->IsValid() && m_overlay == overlay) {
            overlay->DeliverInPlaceOcrResult(0, std::move(payload->output));
        }
        return;
    }

    if (completionMessage == WM_APP_PIN_INPLACE_OCR_READY) {
        CleanupInvalid();
        auto pin = payload->pin.lock();
        if (pin && pin->IsValid()) {
            pin->DeliverInPlaceOcrResult(std::move(payload->output));
        }
    }
}

namespace {

class OcrEngineVisionPortAdapter final : public ocr::IVisionOcrPort {
public:
    OcrEngineVisionPortAdapter(
        std::shared_ptr<IOcrEngine> engine,
        std::wstring label,
        LocalRasterLimits limits,
        bool available,
        bool tableClusterFallback)
        : m_engine(std::move(engine)),
          m_label(std::move(label)),
          m_limits(limits),
          m_available(available),
          m_tableClusterFallback(tableClusterFallback) {}

    bool IsAvailable() const override {
        return m_available && m_engine != nullptr;
    }

    void RecognizeVision(
        HBITMAP hBitmap,
        ocr::VisionOcrTask task,
        std::function<void(ocr::VisionOcrResult)> callback) override {
        if (!m_engine || !hBitmap) {
            if (callback) {
                ocr::VisionOcrResult r;
                r.error = S::IsChinese() ? L"\u51C6\u5907\u56FE\u50CF\u5931\u8D25\u3002" : L"Failed to prepare image.";
                callback(std::move(r));
            }
            return;
        }
        zencrop::ScopedHBITMAP copy(Screenshot::DuplicateBitmap(hBitmap));
        if (!copy) {
            if (callback) {
                ocr::VisionOcrResult r;
                r.error = S::IsChinese() ? L"\u51C6\u5907\u56FE\u50CF\u5931\u8D25\u3002" : L"Failed to prepare image.";
                callback(std::move(r));
            }
            return;
        }

        LocalRasterInfo rasterInfo;
        const bool needsCanon = m_tableClusterFallback && m_label != L"paddle_cloud";
        if (needsCanon) {
            std::wstring err;
            HBITMAP mut = copy.release();
            if (!CanonicalizeLocalRaster(mut, m_limits, &rasterInfo, &err)) {
                zencrop::ScopedHBITMAP cleanup(mut);
                if (callback) {
                    ocr::VisionOcrResult r;
                    r.error = err.empty()
                        ? (S::IsChinese() ? L"\u56FE\u50CF\u89C4\u8303\u5316\u5931\u8D25\u3002" : L"Raster canonicalization failed.")
                        : err;
                    callback(std::move(r));
                }
                return;
            }
            copy.reset(mut);
        } else {
            BITMAP bm = {};
            if (GetObject(copy.get(), sizeof(bm), &bm) == sizeof(bm)) {
                rasterInfo.sourceWidth = bm.bmWidth;
                rasterInfo.sourceHeight = std::abs(bm.bmHeight);
                rasterInfo.canonicalWidth = rasterInfo.sourceWidth;
                rasterInfo.canonicalHeight = rasterInfo.sourceHeight;
            }
        }

        HBITMAP engineBmp = copy.release();
        auto engine = m_engine;
        const bool clusterFallback = m_tableClusterFallback;
        engine->Recognize(engineBmp, [engine, task, rasterInfo, clusterFallback, cb = std::move(callback)](OcrOutput out) mutable {
            if (clusterFallback) {
                ScaleOcrOutputToOriginalRaster(
                    out,
                    rasterInfo.sourceWidth, rasterInfo.sourceHeight,
                    rasterInfo.canonicalWidth, rasterInfo.canonicalHeight);
            }
            ocr::VisionOcrResult res = BuildVisionOcrResultFromOcrOutput(
                task, out.success, out.text, out.textLines, out.error, clusterFallback);
            if (cb) cb(std::move(res));
        });
    }

private:
    std::shared_ptr<IOcrEngine> m_engine;
    std::wstring m_label;
    LocalRasterLimits m_limits;
    bool m_available = false;
    bool m_tableClusterFallback = false;
};

} // namespace

void ScreenshotSession::StartTableOrLatexOcr(
    HWND owner,
    RECT sourceRect,
    HBITMAP hBitmap,
    ocr::VisionOcrTask task) {
    HBITMAP copy = Screenshot::DuplicateBitmap(hBitmap);
    if (!copy) {
        MessageBoxW(owner,
            S::IsChinese() ? L"\u65E0\u6CD5\u4E3A OCR \u51C6\u5907\u56FE\u50CF\u3002" : L"Failed to prepare image for OCR.",
            task == ocr::VisionOcrTask::LatexFormula
                ? (S::IsChinese() ? L"LaTeX \u8BC6\u522B" : L"LaTeX Recognition")
                : (S::IsChinese() ? L"\u8868\u683C\u8BC6\u522B" : L"Table Recognition"),
            MB_OK | MB_ICONERROR);
        return;
    }

    OcrSettings ocrSettings = LoadOcrSettings();
    auto selection = SelectOcrEngineForRoute(ocrSettings, L"current");
    auto engine = selection.engine;
    LocalRasterLimits limits;
    limits.maxPixelEdge = ocrSettings.localRasterMaxPixelEdge;
    limits.maxMegapixels = ocrSettings.localRasterMaxMegapixels;
    const bool isDocOrCloud = engine && engine->IsAvailable() &&
        (selection.displayLabel == L"paddle_local_doc" || selection.displayLabel == L"paddle_cloud");
    const bool fallbackAvailable = engine &&
        (engine->IsAvailable() || selection.displayLabel == L"ppocrv6_onnx");
    std::shared_ptr<ocr::IVisionOcrPort> docOrCloudPort = isDocOrCloud
        ? std::make_shared<OcrEngineVisionPortAdapter>(engine, selection.displayLabel, limits, true, false)
        : nullptr;
    std::shared_ptr<ocr::IVisionOcrPort> fallbackPort = fallbackAvailable
        ? std::make_shared<OcrEngineVisionPortAdapter>(engine, selection.displayLabel, limits, true, true)
        : nullptr;

    std::wstring progressLabel = selection.displayLabel;
    if (!docOrCloudPort && ScreenshotTableLatexService::HasVisionOcrPort()) {
        progressLabel = L"vision_ocr";
    }
    const uint64_t progressId = ShowAppOcrProgress(
        progressLabel,
        &sourceRect,
        ocrSettings.ocrFontSize);

    ScreenshotTableLatexService::ExecuteAsync(
        task,
        copy,
        std::move(docOrCloudPort),
        std::move(fallbackPort),
        [progressId, task, sourceRect](ocr::VisionOcrResult result) {
            auto* payload = new ocr::VisionOcrCompletionPayload{
                task, std::move(result), sourceRect
            };
            if (!PostMessage(GetAppMainHwnd(), WM_APP_TABLE_LATEX_DONE,
                    static_cast<WPARAM>(progressId), reinterpret_cast<LPARAM>(payload))) {
                delete payload;
                PostMessage(GetAppMainHwnd(), WM_APP_CLOSE_OCR_PROGRESS,
                    static_cast<WPARAM>(progressId), 0);
            }
        });
}

PinnedImageOptions ScreenshotSession::MakePinOptions() const {
    const ScreenshotSettings s = LoadScreenshotSettings();
    PinnedImageOptions opt;
    opt.doubleClickAction = static_cast<PinDoubleClickAction>((std::clamp)(s.pinDoubleClickAction, 0, 2));
    opt.middleClickAction = static_cast<PinMiddleClickAction>((std::clamp)(s.pinMiddleClickAction, 0, 2));
    opt.keepEditableAnnotations = s.pinKeepEditableAnnotations;
    return opt;
}

PinnedImageCallbacks ScreenshotSession::MakePinCallbacks() {
    PinnedImageCallbacks cb;
    cb.onCloseAllPins = [this]() {
        CloseAllPins();
    };
    cb.onShowToast = [](const std::wstring& toastText) {
        ShowAppCopyToast(toastText);
    };
    cb.onRequestInPlaceOcr = [this](HWND targetWindow, UINT completionMsg, RECT anchorRect, HBITMAP bitmap) {
        return StartInPlaceOcr(targetWindow, completionMsg, anchorRect, bitmap);
    };
    cb.onRequestTranslateText = [this](HWND owner, RECT anchorRect, const std::wstring& text) {
        return StartTextTranslation(owner, anchorRect, text);
    };
    cb.onSaveImageAs = [this](HWND owner, HBITMAP bitmap, bool alphaPremultiplied) {
        return SaveImageAs(owner, bitmap, alphaPremultiplied);
    };
    return cb;
}

void ScreenshotSession::OnPinRequested(HBITMAP hBitmap, RECT sourceRect) {
    OnPinRequestedWithPayload(hBitmap, sourceRect, nullptr);
}

void ScreenshotSession::OnPinRequestedWithPayload(
    HBITMAP hBitmap,
    RECT sourceRect,
    std::unique_ptr<PinnedAnnotationSessionPayload> payload) {
    if (!hBitmap) return;
    CleanupInvalid();

    auto pin = std::make_shared<PinnedImageWindow>(
        hBitmap, sourceRect, MakePinOptions(), MakePinCallbacks(), std::move(payload));
    if (pin->IsValid()) {
        m_pins.push_back(std::move(pin));
    }
}

bool ScreenshotSession::PinFromClipboard() {
    CleanupInvalid();
    POINT cursor = {};
    GetCursorPos(&cursor);
    RECT anchorRect = { cursor.x - 16, cursor.y - 16, cursor.x + 16, cursor.y + 16 };
    ClipboardPinInput clip = ReadClipboardForPin(GetAppMainHwnd(), GetMonitorDpiAtPoint(cursor));
    if (clip.kind == ClipboardPinKind::Pixels || clip.kind == ClipboardPinKind::TextCard) {
        if (clip.raster.width > 0 && clip.raster.height > 0 && !clip.raster.pixelsTopDown.empty()) {
            auto pin = std::make_shared<PinnedImageWindow>(
                std::move(clip.raster.pixelsTopDown),
                clip.raster.width,
                clip.raster.height,
                anchorRect,
                MakePinOptions(),
                MakePinCallbacks());
            if (pin->IsValid()) {
                m_pins.push_back(std::move(pin));
                return true;
            }
        }
        return false;
    }

    if (clip.kind == ClipboardPinKind::FilePaths && !clip.filePaths.empty()) {
        std::vector<std::wstring> paths = std::move(clip.filePaths);
        if (paths.size() > 8) paths.resize(8);
        if (!m_clipboardPinState) {
            m_clipboardPinState = std::make_shared<ClipboardPinWorkerState>();
        }
        auto state = m_clipboardPinState;
        std::lock_guard<std::mutex> lock(state->mtx);
        state->stopping = false;
        ++state->generation;
        state->pendingPaths = std::move(paths);
        state->pendingAnchor = anchorRect;
        state->hasPending = true;
        if (!state->worker.joinable()) {
            state->worker = std::jthread([state](std::stop_token st) {
                while (!st.stop_requested()) {
                    std::vector<std::wstring> batchPaths;
                    RECT batchAnchor = {};
                    uint64_t myGen = 0;
                    {
                        std::unique_lock<std::mutex> waitLock(state->mtx);
                        state->cv.wait(waitLock, st, [&state]() {
                            return state->stopping || state->hasPending;
                        });
                        if (st.stop_requested() || state->stopping) break;
                        if (!state->hasPending) continue;
                        batchPaths = std::move(state->pendingPaths);
                        batchAnchor = state->pendingAnchor;
                        myGen = state->generation;
                        state->hasPending = false;
                    }

                    for (size_t i = 0; i < batchPaths.size(); ++i) {
                        if (st.stop_requested()) return;
                        {
                            std::lock_guard<std::mutex> checkLock(state->mtx);
                            if (state->stopping || state->generation != myGen) break;
                        }
                        PinnedRasterData decoded = DecodeImageFileToPixels(batchPaths[i]);
                        if (st.stop_requested()) return;
                        {
                            std::lock_guard<std::mutex> checkLock(state->mtx);
                            if (state->stopping || state->generation != myGen) break;
                        }
                        if (decoded.width <= 0 || decoded.height <= 0 || decoded.pixelsTopDown.empty()) {
                            continue;
                        }
                        auto* payload = new ClipboardPinFilePayload{
                            myGen,
                            std::move(decoded),
                            RECT{
                                batchAnchor.left + static_cast<LONG>(i * 20),
                                batchAnchor.top + static_cast<LONG>(i * 20),
                                batchAnchor.right + static_cast<LONG>(i * 20),
                                batchAnchor.bottom + static_cast<LONG>(i * 20)
                            }
                        };
                        HWND mainHwnd = GetAppMainHwnd();
                        if (!mainHwnd || !PostMessage(mainHwnd, WM_APP_CLIPBOARD_PIN_FILE_LOADED,
                                static_cast<WPARAM>(myGen), reinterpret_cast<LPARAM>(payload))) {
                            delete payload;
                        }
                    }
                }
            });
        }
        state->cv.notify_all();
        return true;
    }

    ShowAppCopyToast(S::IsChinese()
        ? L"\u526A\u8D34\u677F\u4E2D\u6CA1\u6709\u53EF\u8D34\u56FE\u7684\u56FE\u50CF\u6216\u6587\u672C"
        : L"No image or text in clipboard to pin");
    return false;
}

void ScreenshotSession::HandleClipboardPinFileLoaded(WPARAM wParam, LPARAM lParam) {
    std::unique_ptr<ClipboardPinFilePayload> payload(
        reinterpret_cast<ClipboardPinFilePayload*>(lParam));
    if (!payload) return;
    if (m_clipboardPinState) {
        std::lock_guard<std::mutex> lock(m_clipboardPinState->mtx);
        if (m_clipboardPinState->stopping ||
            static_cast<uint64_t>(wParam) != m_clipboardPinState->generation ||
            payload->generation != m_clipboardPinState->generation) {
            return;
        }
    }
    CleanupInvalid();
    if (payload->raster.width <= 0 || payload->raster.height <= 0 || payload->raster.pixelsTopDown.empty()) {
        return;
    }
    auto pin = std::make_shared<PinnedImageWindow>(
        std::move(payload->raster.pixelsTopDown),
        payload->raster.width,
        payload->raster.height,
        payload->anchorRect,
        MakePinOptions(),
        MakePinCallbacks());
    if (pin->IsValid()) {
        m_pins.push_back(std::move(pin));
    }
}

int ScreenshotSession::RestoreAllClickThroughPins() {
    CleanupInvalid();
    int restored = 0;
    for (const auto& pin : m_pins) {
        if (pin && pin->IsValid() && pin->IsClickThrough()) {
            pin->SetClickThrough(false);
            ++restored;
        }
    }
    if (restored > 0) {
        ShowAppCopyToast(S::IsChinese()
            ? L"\u5DF2\u6062\u590D\u6240\u6709\u7A7F\u900F\u8D34\u56FE\u4EA4\u4E92"
            : L"Restored interaction for all click-through pins");
    }
    return restored;
}

int ScreenshotSession::ToggleAllPinsClickThrough() {
    CleanupInvalid();
    bool anyClickThrough = false;
    for (const auto& pin : m_pins) {
        if (pin && pin->IsValid() && pin->IsClickThrough()) {
            anyClickThrough = true;
            break;
        }
    }
    const bool nextState = !anyClickThrough;
    int changed = 0;
    for (const auto& pin : m_pins) {
        if (pin && pin->IsValid()) {
            if (pin->IsClickThrough() != nextState) {
                pin->SetClickThrough(nextState);
                ++changed;
            }
        }
    }
    if (changed > 0 && !nextState) {
        ShowAppCopyToast(S::IsChinese()
            ? L"\u5DF2\u6062\u590D\u6240\u6709\u7A7F\u900F\u8D34\u56FE\u4EA4\u4E92"
            : L"Restored interaction for all click-through pins");
    }
    return changed;
}

void ScreenshotSession::CloseAllPins() {
    m_hiddenPinsForCapture.clear();
    auto pins = std::move(m_pins);
    m_pins.clear();
    for (const auto& pin : pins) {
        if (pin && pin->IsValid()) {
            pin->RequestClose();
        }
    }
}

bool ScreenshotSession::HasAnyClickThroughPins() const {
    for (const auto& pin : m_pins) {
        if (pin && pin->IsValid() && pin->IsClickThrough()) return true;
    }
    return false;
}

bool ScreenshotSession::HasAnyPins() const {
    for (const auto& pin : m_pins) {
        if (pin && pin->IsValid()) return true;
    }
    return false;
}

void ScreenshotSession::OnLongShotEditRequested(HBITMAP hBitmap, RECT sourceRect) {
    if (!hBitmap) return;
    auto editor = std::make_shared<ScreenshotEditorWindow>(
        hBitmap,
        sourceRect,
        [this](HBITMAP pinBitmap, RECT pinSourceRect) {
            OnPinRequested(pinBitmap, pinSourceRect);
        });
    if (editor->IsValid()) {
        m_editors.push_back(std::move(editor));
    }
}

bool ScreenshotSession::StartAutoRedactScan(
    HWND targetWindow,
    UINT completionMessage,
    uint64_t generation,
    RECT sourceRect,
    HBITMAP croppedBitmap,
    bool wholeLine,
    int mosaicMode) {
    if (!targetWindow || !IsWindow(targetWindow) || !croppedBitmap ||
        !m_overlay || !m_overlay->IsValid() || m_overlay->GetHwnd() != targetWindow) {
        return false;
    }
    std::weak_ptr<OverlayWindow> weakOverlay = m_overlay;

    BITMAP bm = {};
    if (GetObject(croppedBitmap, sizeof(bm), &bm) != sizeof(bm) ||
        bm.bmWidth <= 0 || bm.bmHeight == 0) {
        return false;
    }
    const int width = bm.bmWidth;
    const int height = std::abs(bm.bmHeight);

    std::vector<DWORD> pixelsTopDown(static_cast<size_t>(width) * height, 0);
    {
        zencrop::ScopedWindowDC screenDc(nullptr, GetDC(nullptr));
        zencrop::ScopedDC memDc(CreateCompatibleDC(screenDc.get()));
        if (!memDc) return false;
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = width;
        bmi.bmiHeader.biHeight = -height;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        if (!GetDIBits(memDc.get(), croppedBitmap, 0, static_cast<UINT>(height),
                pixelsTopDown.data(), &bmi, DIB_RGB_COLORS)) {
            return false;
        }
    }

    zencrop::ScopedHBITMAP ocrBitmap(Screenshot::DuplicateBitmap(croppedBitmap));

    OcrSettings ocrSettings = LoadOcrSettings();
    auto selection = SelectOcrEngineForRoute(ocrSettings, L"current");
    std::shared_ptr<IOcrEngine> ocrEngine = selection.engine;
    const std::wstring ocrLabel = selection.displayLabel;
    const bool ocrAvailable = ocrEngine &&
        (ocrEngine->IsAvailable() || ocrLabel == L"ppocrv6_onnx");
    LocalRasterLimits limits;
    limits.maxPixelEdge = ocrSettings.localRasterMaxPixelEdge;
    limits.maxMegapixels = ocrSettings.localRasterMaxMegapixels;

    if (!m_autoRedactState) {
        m_autoRedactState = std::make_shared<AutoRedactWorkerState>();
    }
    auto state = m_autoRedactState;

    AutoRedactJob job;
    job.targetOverlay = weakOverlay;
    job.completionMessage = (completionMessage != 0) ? completionMessage : WM_APP_OVERLAY_AUTOMOSAIC_READY;
    job.generation = generation;
    job.sourceRect = sourceRect;
    job.wholeLine = wholeLine;
    job.mosaicMode = mosaicMode;
    job.width = width;
    job.height = height;
    job.pixelsTopDown = std::move(pixelsTopDown);
    if (ocrAvailable) {
        job.ocrBitmap = std::move(ocrBitmap);
        job.ocrEngine = std::move(ocrEngine);
        job.ocrLabel = ocrLabel;
        job.limits = limits;
    }

    std::stop_source toStop;
    {
        std::lock_guard<std::mutex> lock(state->mtx);
        state->stopping = false;
        toStop = state->activeStop;
        state->activeStop = std::stop_source{};
        job.seq = ++state->latestSeq;
        state->pending = std::move(job);
        if (!state->worker.joinable()) {
            state->worker = std::jthread([state](std::stop_token workerSt) {
                while (!workerSt.stop_requested()) {
                    AutoRedactJob current;
                    std::stop_token jobStop;
                    {
                        std::unique_lock<std::mutex> waitLock(state->mtx);
                        state->cv.wait(waitLock, workerSt, [&state]() {
                            return state->stopping || state->pending.has_value();
                        });
                        if (workerSt.stop_requested() || state->stopping) return;
                        if (!state->pending.has_value()) continue;
                        current = std::move(*state->pending);
                        state->pending.reset();
                        jobStop = state->activeStop.get_token();
                    }

                    auto isSuperseded = [&]() -> bool {
                        if (workerSt.stop_requested() || jobStop.stop_requested() || current.targetOverlay.expired()) {
                            return true;
                        }
                        std::lock_guard<std::mutex> g(state->mtx);
                        return state->stopping || state->latestSeq != current.seq;
                    };

                    if (isSuperseded()) continue;

                    std::vector<AutoRedactCandidate> candidates = DetectVisualRedactRegions(
                        current.pixelsTopDown.data(), current.width, current.height, jobStop);
                    current.pixelsTopDown.clear();
                    current.pixelsTopDown.shrink_to_fit();

                    if (isSuperseded()) continue;

                    if (current.ocrEngine && current.ocrBitmap) {
                        LocalRasterInfo rasterInfo;
                        bool prepared = true;
                        if (current.ocrLabel != L"paddle_cloud") {
                            std::wstring err;
                            HBITMAP rawMut = current.ocrBitmap.release();
                            if (!CanonicalizeLocalRaster(rawMut, current.limits, &rasterInfo, &err)) {
                                zencrop::ScopedHBITMAP cleanup(rawMut);
                                prepared = false;
                            } else {
                                current.ocrBitmap.reset(rawMut);
                            }
                        } else {
                            rasterInfo.sourceWidth = current.width;
                            rasterInfo.sourceHeight = current.height;
                            rasterInfo.canonicalWidth = current.width;
                            rasterInfo.canonicalHeight = current.height;
                        }

                        if (prepared && !isSuperseded()) {
                            struct SyncState {
                                std::mutex mtx;
                                std::condition_variable_any cv;
                                bool done = false;
                                OcrOutput output;
                            };
                            auto syncState = std::make_shared<SyncState>();
                            HBITMAP engineBmp = current.ocrBitmap.release();
                            auto ocrEngineRef = current.ocrEngine;
                            ocrEngineRef->Recognize(engineBmp, [ocrEngineRef, syncState](OcrOutput out) {
                                std::lock_guard<std::mutex> lock(syncState->mtx);
                                syncState->output = std::move(out);
                                syncState->done = true;
                                syncState->cv.notify_all();
                            });

                            std::unique_lock<std::mutex> lock(syncState->mtx);
                            syncState->cv.wait(lock, jobStop, [&syncState]() { return syncState->done; });
                            if (!isSuperseded() && syncState->done && syncState->output.success) {
                                OcrOutput out = std::move(syncState->output);
                                ScaleOcrOutputToOriginalRaster(
                                    out,
                                    rasterInfo.sourceWidth,
                                    rasterInfo.sourceHeight,
                                    rasterInfo.canonicalWidth,
                                    rasterInfo.canonicalHeight);
                                auto pii = DetectPiiInOcrLines(
                                    out.textLines, current.width, current.height, 6, current.wholeLine);
                                for (auto& item : pii) {
                                    candidates.push_back(std::move(item));
                                }
                            }
                        }
                    }

                    if (isSuperseded()) continue;

                    std::vector<AutoRedactCandidate> deduped;
                    deduped.reserve(candidates.size());
                    for (auto& c : candidates) {
                        RECT rc = c.bounds;
                        OffsetRect(&rc, current.sourceRect.left, current.sourceRect.top);
                        rc.left = (std::max)(current.sourceRect.left, (std::min)(rc.left, current.sourceRect.right));
                        rc.top = (std::max)(current.sourceRect.top, (std::min)(rc.top, current.sourceRect.bottom));
                        rc.right = (std::max)(current.sourceRect.left, (std::min)(rc.right, current.sourceRect.right));
                        rc.bottom = (std::max)(current.sourceRect.top, (std::min)(rc.bottom, current.sourceRect.bottom));
                        if (rc.right - rc.left < 4 || rc.bottom - rc.top < 4) continue;
                        c.bounds = rc;
                        OffsetRect(&c.fullLineBounds, current.sourceRect.left, current.sourceRect.top);

                        bool duplicate = false;
                        const long long area = static_cast<long long>(rc.right - rc.left) * (rc.bottom - rc.top);
                        for (const auto& existing : deduped) {
                            RECT inter = {};
                            if (IntersectRect(&inter, &rc, &existing.bounds)) {
                                const long long interArea =
                                    static_cast<long long>(inter.right - inter.left) * (inter.bottom - inter.top);
                                const long long exArea =
                                    static_cast<long long>(existing.bounds.right - existing.bounds.left) *
                                    (existing.bounds.bottom - existing.bounds.top);
                                const long long minArea = (std::min)(area, exArea);
                                if (minArea > 0 && interArea * 100 >= minArea * 80) {
                                    duplicate = true;
                                    break;
                                }
                            }
                        }
                        if (!duplicate) {
                            deduped.push_back(std::move(c));
                        }
                    }

                    if (isSuperseded()) continue;

                    auto* payload = new AutoRedactMainPayload{
                        current.targetOverlay,
                        AutoRedactOverlayResult{ current.generation, current.sourceRect, current.mosaicMode, std::move(deduped) }
                    };
                    HWND mainHwnd = GetAppMainHwnd();
                    if (!mainHwnd || !PostMessage(mainHwnd, current.completionMessage,
                            static_cast<WPARAM>(current.generation), reinterpret_cast<LPARAM>(payload))) {
                        delete payload;
                    }
                }
            });
        }
    }
    toStop.request_stop();
    state->cv.notify_one();
    return true;
}

void ScreenshotSession::HandleOverlayAutoRedactReady(uint64_t generation, LPARAM lParam) {
    std::unique_ptr<AutoRedactMainPayload> payload(
        reinterpret_cast<AutoRedactMainPayload*>(lParam));
    if (!payload) return;
    auto overlay = payload->overlay.lock();
    if (overlay && overlay->IsValid() && m_overlay == overlay) {
        overlay->DeliverAutoRedactResult(generation, std::move(payload->result));
    }
}
