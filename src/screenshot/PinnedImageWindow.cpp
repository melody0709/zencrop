#include "screenshot/PinnedImageWindow.h"

#include "core/AppMessages.h"
#include "core/GdiHandles.h"
#include "core/Language.h"
#include "screenshot/AnnotationEditController.h"
#include "screenshot/PinnedAnnotationToolbarWindow.h"
#include "screenshot/PinnedImageMenu.h"
#include "screenshot/ScreenshotUtils.h"
#include "Utils.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <format>
#include <gdiplus.h>
#include <imm.h>
#include <limits>
#include <memory>
#include <shellapi.h>
#include <utility>
#include <windowsx.h>

struct PinPersistentSurface {
    zencrop::ScopedDC memDc;
    zencrop::ScopedHBITMAP dibBitmap;
    HBITMAP oldBitmap = nullptr;
    void* dibBits = nullptr;
    int dibW = 0;
    int dibH = 0;

    uint64_t cachedRevision = 0;
    int cachedW = 0;
    int cachedH = 0;
    UINT cachedDpi = 0;
    int cachedMargin = 0;
    bool cachedCheckerboard = false;
    bool cachedBorderShadow = false;
    bool cachedLocked = false;
    std::vector<DWORD> cachedBasePixels;

    ~PinPersistentSurface() { ResetAll(); }

    void ReleaseDib() {
        if (memDc && oldBitmap) {
            SelectObject(memDc.get(), oldBitmap);
            oldBitmap = nullptr;
        }
        dibBitmap.reset();
        memDc.reset();
        dibBits = nullptr;
        dibW = 0;
        dibH = 0;
    }

    void ResetAll() {
        ReleaseDib();
        cachedBasePixels.clear();
        cachedBasePixels.shrink_to_fit();
        cachedRevision = 0;
    }

    bool EnsureDib(HDC screenDc, int w, int h) {
        if (memDc && dibBitmap && dibBits && dibW == w && dibH == h) {
            return true;
        }
        ReleaseDib();
        if (!screenDc || w <= 0 || h <= 0) return false;
        memDc.reset(CreateCompatibleDC(screenDc));
        if (!memDc) return false;

        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h;
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        dibBitmap.reset(CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
        if (!dibBitmap || !bits) {
            ReleaseDib();
            return false;
        }
        oldBitmap = static_cast<HBITMAP>(SelectObject(memDc.get(), dibBitmap.get()));
        dibBits = bits;
        dibW = w;
        dibH = h;
        return true;
    }
};

namespace {

constexpr UINT_PTR kPinEdgeCollapseTimerId = 0x5B01;
constexpr UINT_PTR kPinAutoMosaicScanTimerId = 0x5B02;
constexpr UINT kPinEdgeCollapseDelayMs = 340;
std::once_flag s_pinnedImageClassReg;
std::atomic<bool> s_shownClickThroughToast{false};

void NormalizeSourceAlphaLocal(std::vector<DWORD>& pixels) {
    bool anyAlpha = false;
    for (DWORD pixel : pixels) {
        if (((pixel >> 24) & 0xFF) != 0) {
            anyAlpha = true;
            break;
        }
    }
    if (!anyAlpha) {
        for (DWORD& pixel : pixels) {
            pixel = 0xFF000000u | (pixel & 0x00FFFFFFu);
        }
    }
}

void PremultiplyLayeredPixelsLocal(DWORD* pixels, size_t count) {
    if (!pixels) return;
    for (size_t i = 0; i < count; ++i) {
        const DWORD pixel = pixels[i];
        const BYTE alpha = static_cast<BYTE>((pixel >> 24) & 0xFF);
        if (alpha == 0) {
            pixels[i] = 0;
            continue;
        }
        if (alpha == 255) {
            continue;
        }
        BYTE red = static_cast<BYTE>((pixel >> 16) & 0xFF);
        BYTE green = static_cast<BYTE>((pixel >> 8) & 0xFF);
        BYTE blue = static_cast<BYTE>(pixel & 0xFF);
        red = static_cast<BYTE>((red * alpha + 127) / 255);
        green = static_cast<BYTE>((green * alpha + 127) / 255);
        blue = static_cast<BYTE>((blue * alpha + 127) / 255);
        pixels[i] = (static_cast<DWORD>(alpha) << 24) |
                    (static_cast<DWORD>(red) << 16) |
                    (static_cast<DWORD>(green) << 8) |
                    static_cast<DWORD>(blue);
    }
}

void DrawCheckerboardPixels(DWORD* pixels, int surfaceW, int surfaceH, RECT contentRc, int cellPx) {
    const int safeCell = (std::max)(4, cellPx);
    const int x0 = (std::max)(0, static_cast<int>(contentRc.left));
    const int y0 = (std::max)(0, static_cast<int>(contentRc.top));
    const int x1 = (std::min)(surfaceW, static_cast<int>(contentRc.right));
    const int y1 = (std::min)(surfaceH, static_cast<int>(contentRc.bottom));
    for (int y = y0; y < y1; ++y) {
        const int cy = (y - y0) / safeCell;
        DWORD* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(surfaceW);
        for (int x = x0; x < x1; ++x) {
            const int cx = (x - x0) / safeCell;
            const bool light = ((cx + cy) & 1) == 0;
            row[x] = light ? 0xFFF4F4F5u : 0xFFD4D4D8u;
        }
    }
}

void TransformPixelsBuffer(
    const std::vector<DWORD>& src,
    int srcW,
    int srcH,
    const PinnedImageState& state,
    std::vector<DWORD>& dst,
    int& dstW,
    int& dstH) {
    if (srcW <= 0 || srcH <= 0 || src.size() < static_cast<size_t>(srcW) * static_cast<size_t>(srcH)) {
        dst.clear();
        dstW = 0;
        dstH = 0;
        return;
    }

    const int turns = ((state.rotationQuarterTurns % 4) + 4) % 4;
    dstW = (turns % 2) != 0 ? srcH : srcW;
    dstH = (turns % 2) != 0 ? srcW : srcH;
    dst.assign(static_cast<size_t>(dstW) * static_cast<size_t>(dstH), 0);

    for (int dy = 0; dy < dstH; ++dy) {
        DWORD* dstRow = dst.data() + static_cast<size_t>(dy) * static_cast<size_t>(dstW);
        for (int dx = 0; dx < dstW; ++dx) {
            const int tx = state.flipHorizontal ? (dstW - 1 - dx) : dx;
            const int ty = state.flipVertical ? (dstH - 1 - dy) : dy;
            int sx = tx;
            int sy = ty;
            if (turns == 1) {
                sx = ty;
                sy = srcH - 1 - tx;
            } else if (turns == 2) {
                sx = srcW - 1 - tx;
                sy = srcH - 1 - ty;
            } else if (turns == 3) {
                sx = srcW - 1 - ty;
                sy = tx;
            }
            dstRow[dx] = src[static_cast<size_t>(sy) * static_cast<size_t>(srcW) + static_cast<size_t>(sx)];
        }
    }
}

} // namespace

const wchar_t* PinnedImageWindow::ClassName = L"ZenCrop.ScreenshotPin";

void PinnedImageWindow::RegisterWindowClass() {
    WNDCLASSEXW wcex = { sizeof(wcex) };
    wcex.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = GetModuleHandleW(nullptr);
    wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcex.hbrBackground = nullptr;
    wcex.lpszClassName = ClassName;
    wcex.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCE(1));
    RegisterClassExW(&wcex);
}

PinnedImageWindow::PinnedImageWindow(
    HBITMAP hBitmap,
    const RECT& sourceRect,
    PinnedImageOptions options,
    PinnedImageCallbacks callbacks)
    : PinnedImageWindow(hBitmap, sourceRect, options, std::move(callbacks), nullptr) {}

PinnedImageWindow::PinnedImageWindow(
    HBITMAP hBitmap,
    const RECT& sourceRect,
    PinnedImageOptions options,
    PinnedImageCallbacks callbacks,
    std::unique_ptr<PinnedAnnotationSessionPayload> annotationPayload)
    : m_options(options), m_callbacks(std::move(callbacks)) {
    zencrop::ScopedHBITMAP ownedBitmap(hBitmap);
    if (!ownedBitmap || !LoadSourcePixelsFromBitmap(ownedBitmap.get())) {
        return;
    }
    InitAnnotationController(std::move(annotationPayload));
    InitWindowAtRect(sourceRect);
}

PinnedImageWindow::PinnedImageWindow(
    std::vector<DWORD> pixelsTopDown,
    int width,
    int height,
    const RECT& anchorRect,
    PinnedImageOptions options,
    PinnedImageCallbacks callbacks)
    : m_options(options), m_callbacks(std::move(callbacks)) {
    if (width <= 0 || height <= 0 ||
        pixelsTopDown.size() < static_cast<size_t>(width) * static_cast<size_t>(height)) {
        return;
    }
    SetPixelsInternal(std::move(pixelsTopDown), width, height, true);
    InitAnnotationController(nullptr);
    InitWindowAtRect(anchorRect);
}

PinnedImageWindow::~PinnedImageWindow() {
    m_annotationEditActive = false;
    m_annotationToolbar.reset();
    if (m_annotationCtrl) {
        m_annotationCtrl->CancelAutoMosaicScan();
    }
    m_annotationCtrl.reset();
    ClearInPlaceOcr();
    if (m_window && IsWindow(m_window)) {
        DestroyWindow(m_window);
    }
    if (m_surfaceCache) {
        m_surfaceCache->ResetAll();
        m_surfaceCache.reset();
    }
    m_sourcePixels.clear();
    m_sourcePixels.shrink_to_fit();
    m_rawBasePixels.clear();
    m_rawBasePixels.shrink_to_fit();
    m_transformedPixels.clear();
    m_transformedPixels.shrink_to_fit();
}

void PinnedImageWindow::InitWindowAtRect(const RECT& sourceRect) {
    if (m_imageWidth <= 0 || m_imageHeight <= 0 || m_transformedPixels.empty()) return;

    std::call_once(s_pinnedImageClassReg, []() { RegisterWindowClass(); });

    POINT anchorPt = {
        (sourceRect.left + sourceRect.right) / 2,
        (sourceRect.top + sourceRect.bottom) / 2
    };
    HMONITOR hMon = MonitorFromPoint(anchorPt, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    RECT work = GetVirtualScreenRect();
    UINT dpi = 96;
    if (GetMonitorInfoW(hMon, &mi)) {
        work = mi.rcWork;
    }
    HMODULE hShcore = GetModuleHandleW(L"Shcore.dll");
    if (!hShcore) hShcore = LoadLibraryW(L"Shcore.dll");
    if (hShcore) {
        using GetDpiForMonitorFn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        auto pfn = reinterpret_cast<GetDpiForMonitorFn>(GetProcAddress(hShcore, "GetDpiForMonitor"));
        UINT dx = 96, dy = 96;
        if (pfn && SUCCEEDED(pfn(hMon, 0 /*MDT_EFFECTIVE_DPI*/, &dx, &dy)) && dx > 0) {
            dpi = dx;
        }
    }

    const int margin = PinFrameMarginPx(m_state, dpi);
    const SIZE initSize = PinComputeWindowSizeForZoom(m_state, m_state.zoom, margin);
    const int width = static_cast<int>(initSize.cx);
    const int height = static_cast<int>(initSize.cy);

    int x = sourceRect.left - margin + 24;
    int y = sourceRect.top - margin + 24;
    if (x + width > work.right) x = work.right - width;
    if (y + height > work.bottom) y = work.bottom - height;
    if (x < work.left) x = work.left;
    if (y < work.top) y = work.top;

    m_window = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
        ClassName,
        S::IsChinese() ? L"ZenCrop \u8D34\u56FE" : L"ZenCrop Pin",
        WS_POPUP | WS_THICKFRAME,
        x, y, width, height,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);

    if (m_window) {
        DragAcceptFiles(m_window, TRUE);
        if (!UpdateLayeredSurface()) {
            DestroyWindow(m_window);
            m_window = nullptr;
            return;
        }
        ShowWindow(m_window, SW_SHOWNOACTIVATE);
    }
}

bool PinnedImageWindow::LoadSourcePixelsFromBitmap(HBITMAP hBitmap) {
    const auto size = Screenshot::GetBitmapSize(hBitmap);
    if (size.width <= 0 || size.height <= 0) return false;
    const size_t pixelCount = static_cast<size_t>(size.width) * static_cast<size_t>(size.height);
    if (pixelCount > (std::numeric_limits<size_t>::max)() / sizeof(DWORD)) return false;

    std::vector<DWORD> pixels(pixelCount, 0);
    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = size.width;
    bmi.bmiHeader.biHeight = -size.height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    zencrop::ScopedWindowDC hdc(nullptr, GetDC(nullptr));
    if (!hdc) return false;
    const int lines = GetDIBits(hdc.get(), hBitmap, 0, size.height, pixels.data(), &bmi, DIB_RGB_COLORS);
    if (lines != size.height) return false;

    NormalizeSourceAlphaLocal(pixels);
    SetPixelsInternal(std::move(pixels), size.width, size.height, true);
    return true;
}

void PinnedImageWindow::SetPixelsInternal(
    std::vector<DWORD> pixelsTopDown,
    int width,
    int height,
    bool resetRawBase) {
    m_imageWidth = width;
    m_imageHeight = height;
    m_state.imageWidth = width;
    m_state.imageHeight = height;
    m_sourcePixels = std::move(pixelsTopDown);
    if (resetRawBase) {
        m_rawBasePixels = m_sourcePixels;
        m_rawBaseWidth = width;
        m_rawBaseHeight = height;
    }
    RebuildTransformedPixels();
}

void PinnedImageWindow::RebuildTransformedPixels() {
    TransformPixelsBuffer(
        m_sourcePixels,
        m_imageWidth,
        m_imageHeight,
        m_state,
        m_transformedPixels,
        m_transformedWidth,
        m_transformedHeight);
    ++m_surfaceContentRevision;
}

void PinnedImageWindow::InitAnnotationController(
    std::unique_ptr<PinnedAnnotationSessionPayload> payload) {
    if (m_imageWidth <= 0 || m_imageHeight <= 0 || m_rawBasePixels.empty()) {
        return;
    }
    m_annotationToolbar.reset();
    m_annotationCtrl = std::make_unique<AnnotationEditController>();
    AnnotationEditHostCallbacks cb;
    cb.getHostHwnd = [this]() { return m_window; };
    cb.invalidateCanvas = [this]() { RebuildCompositeFromAnnotations(m_annotationEditActive); };
    cb.updateImePosition = [this]() { UpdateAnnotationImePosition(); };
    cb.onStateChanged = [this]() {
        if (m_annotationToolbar) m_annotationToolbar->Refresh();
    };
    cb.onRequestCopy = [this]() { CopyTransformedImage(); };
    cb.onRequestSave = [this]() { SaveImageAs(); };
    cb.onRequestInPlaceOcr = [this]() { StartInPlaceOcr(); };
    cb.onRequestExitEdit = [this]() { SetAnnotationEditMode(false); };
    cb.onShowToast = m_callbacks.onShowToast;
    cb.onCancelAutoMosaicScan = [this]() {
        if (m_window && IsWindow(m_window)) {
            KillTimer(m_window, kPinAutoMosaicScanTimerId);
        }
        if (m_callbacks.onCancelAutoMosaicScan) {
            m_callbacks.onCancelAutoMosaicScan(m_window);
        }
    };
    cb.onRequestAutoMosaicScan = [this](uint64_t generation, RECT sourceRect, bool wholeLine, int mosaicMode) {
        if (!IsValid() || !m_callbacks.onRequestAutoMosaicScan ||
            m_rawBasePixels.empty() || m_rawBaseWidth <= 0 || m_rawBaseHeight <= 0) {
            return false;
        }
        zencrop::ScopedHBITMAP hBmp(BuildHBitmapFromPixels(m_rawBasePixels, m_rawBaseWidth, m_rawBaseHeight));
        if (!hBmp) return false;
        if (m_callbacks.onRequestAutoMosaicScan(
                m_window, WM_APP_PIN_AUTOMOSAIC_READY, generation, sourceRect, hBmp.get(), wholeLine, mosaicMode)) {
            if (m_window && IsWindow(m_window)) {
                SetTimer(m_window, kPinAutoMosaicScanTimerId, 16, nullptr);
            }
            return true;
        }
        if (m_callbacks.onShowToast) {
            m_callbacks.onShowToast(S::IsChinese() ? L"\u81EA\u52A8\u8131\u654F\u4E0D\u53EF\u7528" : L"Auto redact unavailable");
        }
        return false;
    };
    m_annotationCtrl->SetCallbacks(std::move(cb));

    const RECT canvas = { 0, 0, m_imageWidth, m_imageHeight };
    if (payload) {
        m_annotationCtrl->LoadFromPayload(std::move(*payload), canvas, 96);
        RebuildCompositeFromAnnotations(false);
    } else {
        m_annotationCtrl->InitializeBlank(canvas, 96);
    }
}

void PinnedImageWindow::RebuildCompositeFromAnnotations(bool includeSelectionOverlay) {
    if (!m_annotationCtrl || m_rawBasePixels.empty() || m_rawBaseWidth <= 0 || m_rawBaseHeight <= 0) {
        return;
    }
    const size_t count = static_cast<size_t>(m_rawBaseWidth) * static_cast<size_t>(m_rawBaseHeight);
    m_sourcePixels.resize(count);
    m_annotationCtrl->RenderComposite(
        m_sourcePixels.data(),
        m_rawBaseWidth,
        m_rawBaseHeight,
        m_rawBasePixels.data(),
        includeSelectionOverlay,
        m_window ? static_cast<int>(GetDpiForWindow(m_window)) : 96,
        m_lastPointerCanvas,
        /*includeAutoMosaicScanOverlay=*/false);
    RebuildTransformedPixels();
    if (m_window && IsWindow(m_window)) {
        UpdateLayeredSurface();
    }
}

HBITMAP PinnedImageWindow::BuildCleanExportHBitmap() const {
    if (m_annotationCtrl && !m_rawBasePixels.empty() && m_rawBaseWidth > 0 && m_rawBaseHeight > 0 &&
        (m_annotationCtrl->HasAnnotations() || m_annotationEditActive)) {
        std::vector<DWORD> cleanComposite(
            static_cast<size_t>(m_rawBaseWidth) * static_cast<size_t>(m_rawBaseHeight), 0);
        if (m_annotationCtrl->RenderComposite(
                cleanComposite.data(),
                m_rawBaseWidth,
                m_rawBaseHeight,
                m_rawBasePixels.data(),
                false,
                m_window ? static_cast<int>(GetDpiForWindow(m_window)) : 96,
                POINT{})) {
            std::vector<DWORD> cleanTransformed;
            int outW = 0;
            int outH = 0;
            TransformPixelsBuffer(
                cleanComposite,
                m_rawBaseWidth,
                m_rawBaseHeight,
                m_state,
                cleanTransformed,
                outW,
                outH);
            return BuildHBitmapFromPixels(cleanTransformed, outW, outH);
        }
        return nullptr;
    }
    return BuildHBitmapFromPixels(m_transformedPixels, m_transformedWidth, m_transformedHeight);
}

POINT PinnedImageWindow::ClientPointToCanvas(POINT clientPt) const {
    if (!m_window || !IsWindow(m_window)) return { 0, 0 };
    RECT wr = {};
    GetWindowRect(m_window, &wr);
    const int surfaceW = static_cast<int>(wr.right - wr.left);
    const int surfaceH = static_cast<int>(wr.bottom - wr.top);
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    return PinMapClientToBaseImage(m_state, PinFrameMarginPx(m_state, dpi), surfaceW, surfaceH, clientPt);
}

void PinnedImageWindow::UpdateAnnotationImePosition() {
    if (!m_window || !IsWindow(m_window) || !m_annotationCtrl || !m_annotationCtrl->IsEditingText()) {
        return;
    }
    HIMC imc = ImmGetContext(m_window);
    if (!imc) return;
    const RECT caretCanvas = m_annotationCtrl->TextCaretCanvasRect();
    RECT wr = {};
    GetWindowRect(m_window, &wr);
    const int surfaceW = static_cast<int>(wr.right - wr.left);
    const int surfaceH = static_cast<int>(wr.bottom - wr.top);
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const RECT caretClient = PinMapBaseRectToClientRect(
        m_state, PinFrameMarginPx(m_state, dpi), surfaceW, surfaceH, caretCanvas);

    COMPOSITIONFORM cf = {};
    cf.dwStyle = CFS_POINT;
    cf.ptCurrentPos = { caretClient.left, caretClient.bottom };
    ImmSetCompositionWindow(imc, &cf);

    CANDIDATEFORM cand = {};
    cand.dwIndex = 0;
    cand.dwStyle = CFS_EXCLUDE;
    cand.ptCurrentPos = { caretClient.left, caretClient.bottom };
    cand.rcArea = caretClient;
    ImmSetCandidateWindow(imc, &cand);
    ImmReleaseContext(m_window, imc);
}

bool PinnedImageWindow::CanAnnotate() const {
    return m_options.keepEditableAnnotations && !m_rawBasePixels.empty() && m_imageWidth > 0 && m_imageHeight > 0;
}

void PinnedImageWindow::SetAnnotationEditMode(bool enabled) {
    if (enabled == m_annotationEditActive) return;
    if (enabled) {
        if (!CanAnnotate()) return;
        if (m_state.locked) {
            CloseSelfOrNotifyLocked();
            return;
        }
        if (m_state.clickThrough) return;
        if (m_state.thumbnailMode) ToggleThumbnailMode();
        if (m_state.collapsedToEdge) ToggleCollapseToEdge();
        ClearInPlaceOcr();
        if (!m_annotationCtrl) {
            InitAnnotationController(nullptr);
        }
        if (!m_annotationCtrl) return;

        m_annotationEditActive = true;
        if (!m_annotationToolbar) {
            PinnedAnnotationToolbarWindow::Callbacks tbCb;
            tbCb.onCommand = [this](ScreenshotToolbarCommand cmd, POINT anchor) {
                if (m_annotationCtrl) {
                    m_annotationCtrl->ApplyToolbarCommand(cmd, m_window, anchor);
                }
            };
            tbCb.onSliderDrag = [this](ScreenshotToolbarCommand cmd, POINT pt, const RECT& rc) {
                return m_annotationCtrl && m_annotationCtrl->ApplySliderDrag(cmd, pt, rc);
            };
            tbCb.onColorPickerDrag = [this](ScreenshotToolbarCommand cmd, POINT pt, const RECT& rc) {
                return m_annotationCtrl && m_annotationCtrl->ApplyColorPickerDrag(cmd, pt, rc);
            };
            tbCb.onEndDrag = [this]() {
                if (m_annotationCtrl) m_annotationCtrl->EndSliderOrColorDrag();
            };
            m_annotationToolbar = std::make_unique<PinnedAnnotationToolbarWindow>(
                m_window,
                m_annotationCtrl->State(),
                m_annotationCtrl->Document(),
                m_annotationCtrl->EditSession(),
                std::move(tbCb));
        }
        if (m_annotationToolbar) {
            m_annotationToolbar->Show();
        }
        SetForegroundWindow(m_window);
        SetFocus(m_window);
        ImmAssociateContextEx(m_window, nullptr, IACE_DEFAULT);
        RebuildCompositeFromAnnotations(true);
    } else {
        if (m_annotationCtrl) {
            m_annotationCtrl->ExitToolbarEditSession();
        }
        if (m_window && IsWindow(m_window)) {
            ImmAssociateContextEx(m_window, nullptr, 0);
        }
        m_annotationConsumingDrag = false;
        m_annotationEditActive = false;
        if (m_annotationToolbar) {
            m_annotationToolbar->Hide();
        }
        RebuildCompositeFromAnnotations(false);
    }
}

void PinnedImageWindow::ToggleAnnotationEditMode() {
    SetAnnotationEditMode(!m_annotationEditActive);
}

HBITMAP PinnedImageWindow::BuildHBitmapFromPixels(
    const std::vector<DWORD>& pixels,
    int width,
    int height) const {
    if (width <= 0 || height <= 0 ||
        pixels.size() < static_cast<size_t>(width) * static_cast<size_t>(height)) {
        return nullptr;
    }
    zencrop::ScopedWindowDC screenDc(nullptr, GetDC(nullptr));
    if (!screenDc) return nullptr;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    zencrop::ScopedHBITMAP hBmp(CreateDIBSection(screenDc.get(), &bmi, DIB_RGB_COLORS, &bits, nullptr, 0));
    if (!hBmp || !bits) return nullptr;

    std::memcpy(bits, pixels.data(), static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(DWORD));
    return hBmp.release();
}

InPlaceOcrDisplayTransform PinnedImageWindow::CurrentOcrDisplayTransform() const {
    InPlaceOcrDisplayTransform tx;
    if (!m_window || !IsWindow(m_window)) return tx;
    RECT wndRc = {};
    GetWindowRect(m_window, &wndRc);
    const int surfaceW = static_cast<int>(wndRc.right - wndRc.left);
    const int surfaceH = static_cast<int>(wndRc.bottom - wndRc.top);
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const int margin = PinFrameMarginPx(m_state, dpi);

    tx.imageWidth = (std::max)(1, m_transformedWidth);
    tx.imageHeight = (std::max)(1, m_transformedHeight);
    tx.drawLeft = margin;
    tx.drawTop = margin;
    tx.drawWidth = (std::max)(1, surfaceW - margin * 2);
    tx.drawHeight = (std::max)(1, surfaceH - margin * 2);
    return tx;
}

bool PinnedImageWindow::UpdateLayeredSurface() {
    if (!m_window || m_transformedPixels.empty() || m_transformedWidth <= 0 || m_transformedHeight <= 0) {
        return false;
    }

    RECT windowRect = {};
    GetWindowRect(m_window, &windowRect);
    const int surfaceW = static_cast<int>(windowRect.right - windowRect.left);
    const int surfaceH = static_cast<int>(windowRect.bottom - windowRect.top);
    if (surfaceW <= 0 || surfaceH <= 0) return false;

    zencrop::ScopedWindowDC screenDc(nullptr, GetDC(nullptr));
    if (!screenDc) return false;
    if (!m_surfaceCache) {
        m_surfaceCache = std::make_unique<PinPersistentSurface>();
    }
    if (!m_surfaceCache->EnsureDib(screenDc.get(), surfaceW, surfaceH)) {
        return false;
    }
    HDC memDc = m_surfaceCache->memDc.get();
    void* bits = m_surfaceCache->dibBits;

    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const size_t surfacePixelCount = static_cast<size_t>(surfaceW) * static_cast<size_t>(surfaceH);
    bool rendered = false;

    if (m_state.collapsedToEdge && !m_state.edgeExpanded) {
        std::memset(bits, 0, surfacePixelCount * sizeof(DWORD));
        Gdiplus::Bitmap targetBitmap(
            surfaceW, surfaceH, surfaceW * static_cast<INT>(sizeof(DWORD)),
            PixelFormat32bppARGB, static_cast<BYTE*>(bits));
        Gdiplus::Graphics g(&targetBitmap);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        Gdiplus::SolidBrush stripBrush(Gdiplus::Color(235, 24, 24, 27));
        g.FillRectangle(&stripBrush, 0, 0, surfaceW, surfaceH);

        const int pillW = (std::min)(surfaceW - 8, MulDiv(56, static_cast<int>(dpi), 96));
        if (pillW > 8) {
            const int pillX = (surfaceW - pillW) / 2;
            const Gdiplus::Color pillColor = m_state.locked
                ? Gdiplus::Color(255, 245, 158, 11)
                : Gdiplus::Color(255, 56, 189, 248);
            Gdiplus::SolidBrush pillBrush(pillColor);
            g.FillRectangle(&pillBrush, pillX, (std::max)(1, surfaceH / 3), pillW, (std::max)(2, surfaceH / 2));
        }
        g.Flush(Gdiplus::FlushIntentionFlush);
        rendered = true;
    } else if (m_state.thumbnailMode) {
        std::memset(bits, 0, surfacePixelCount * sizeof(DWORD));
        Gdiplus::Bitmap sourceBitmap(
            m_transformedWidth, m_transformedHeight, m_transformedWidth * static_cast<INT>(sizeof(DWORD)),
            PixelFormat32bppARGB, reinterpret_cast<BYTE*>(m_transformedPixels.data()));
        Gdiplus::Bitmap targetBitmap(
            surfaceW, surfaceH, surfaceW * static_cast<INT>(sizeof(DWORD)),
            PixelFormat32bppARGB, static_cast<BYTE*>(bits));
        Gdiplus::Graphics g(&targetBitmap);
        g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

        Gdiplus::SolidBrush bg(Gdiplus::Color(240, 24, 24, 27));
        g.FillRectangle(&bg, 1, 1, surfaceW - 2, surfaceH - 2);

        const int cropSide = (std::min)(m_transformedWidth, m_transformedHeight);
        const int srcX = (m_transformedWidth - cropSide) / 2;
        const int srcY = (m_transformedHeight - cropSide) / 2;
        const int pad = 3;
        g.DrawImage(&sourceBitmap,
            Gdiplus::Rect(pad, pad, (std::max)(1, surfaceW - pad * 2), (std::max)(1, surfaceH - pad * 2)),
            srcX, srcY, cropSide, cropSide, Gdiplus::UnitPixel);

        const Gdiplus::Color borderColor = m_state.locked
            ? Gdiplus::Color(255, 245, 158, 11)
            : Gdiplus::Color(255, 56, 189, 248);
        Gdiplus::Pen borderPen(borderColor, 2.0f);
        g.DrawRectangle(&borderPen, 1.0f, 1.0f, static_cast<Gdiplus::REAL>(surfaceW - 2), static_cast<Gdiplus::REAL>(surfaceH - 2));
        g.Flush(Gdiplus::FlushIntentionFlush);
        rendered = true;
    } else {
        const int margin = PinFrameMarginPx(m_state, dpi);
        const bool baseCacheHit =
            m_surfaceCache->cachedRevision == m_surfaceContentRevision &&
            m_surfaceCache->cachedW == surfaceW &&
            m_surfaceCache->cachedH == surfaceH &&
            m_surfaceCache->cachedDpi == dpi &&
            m_surfaceCache->cachedMargin == margin &&
            m_surfaceCache->cachedCheckerboard == m_state.showCheckerboard &&
            m_surfaceCache->cachedBorderShadow == m_state.showBorderShadow &&
            m_surfaceCache->cachedLocked == m_state.locked &&
            m_surfaceCache->cachedBasePixels.size() == surfacePixelCount;

        if (baseCacheHit) {
            std::memcpy(bits, m_surfaceCache->cachedBasePixels.data(), surfacePixelCount * sizeof(DWORD));
            rendered = true;
        } else {
            std::memset(bits, 0, surfacePixelCount * sizeof(DWORD));
            const int drawW = (std::max)(1, surfaceW - margin * 2);
            const int drawH = (std::max)(1, surfaceH - margin * 2);
            const RECT contentRc = { margin, margin, margin + drawW, margin + drawH };

            if (m_state.showCheckerboard) {
                DrawCheckerboardPixels(
                    static_cast<DWORD*>(bits), surfaceW, surfaceH, contentRc,
                    MulDiv(8, static_cast<int>(dpi), 96));
            }

            Gdiplus::Bitmap sourceBitmap(
                m_transformedWidth, m_transformedHeight, m_transformedWidth * static_cast<INT>(sizeof(DWORD)),
                PixelFormat32bppARGB, reinterpret_cast<BYTE*>(m_transformedPixels.data()));
            Gdiplus::Bitmap targetBitmap(
                surfaceW, surfaceH, surfaceW * static_cast<INT>(sizeof(DWORD)),
                PixelFormat32bppARGB, static_cast<BYTE*>(bits));
            Gdiplus::Graphics g(&targetBitmap);
            g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
            g.SetCompositingQuality(Gdiplus::CompositingQualityHighQuality);
            g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

            if (margin > 0) {
                for (int ring = margin; ring >= 1; --ring) {
                    const int alpha = (std::max)(6, 48 - ring * 7);
                    Gdiplus::Pen shadowPen(Gdiplus::Color(static_cast<BYTE>(alpha), 0, 0, 0), 1.0f);
                    g.DrawRectangle(&shadowPen,
                        static_cast<Gdiplus::REAL>(margin - ring),
                        static_cast<Gdiplus::REAL>(margin - ring),
                        static_cast<Gdiplus::REAL>(drawW + ring * 2 - 1),
                        static_cast<Gdiplus::REAL>(drawH + ring * 2 - 1));
                }
            }

            Gdiplus::ImageAttributes attrs;
            attrs.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
            const Gdiplus::Status status = g.DrawImage(
                &sourceBitmap,
                Gdiplus::Rect(margin, margin, drawW, drawH),
                0, 0, m_transformedWidth, m_transformedHeight,
                Gdiplus::UnitPixel, &attrs);

            if (m_state.locked) {
                Gdiplus::Pen lockPen(Gdiplus::Color(255, 245, 158, 11), 2.0f);
                g.DrawRectangle(&lockPen,
                    static_cast<Gdiplus::REAL>(margin),
                    static_cast<Gdiplus::REAL>(margin),
                    static_cast<Gdiplus::REAL>((std::max)(1, drawW - 1)),
                    static_cast<Gdiplus::REAL>((std::max)(1, drawH - 1)));
            } else if (m_state.showBorderShadow) {
                Gdiplus::Pen borderPen(Gdiplus::Color(220, 63, 63, 70), 1.0f);
                g.DrawRectangle(&borderPen,
                    static_cast<Gdiplus::REAL>(margin),
                    static_cast<Gdiplus::REAL>(margin),
                    static_cast<Gdiplus::REAL>((std::max)(1, drawW - 1)),
                    static_cast<Gdiplus::REAL>((std::max)(1, drawH - 1)));
            }

            g.Flush(Gdiplus::FlushIntentionFlush);
            rendered = (status == Gdiplus::Ok);
            if (rendered) {
                m_surfaceCache->cachedRevision = m_surfaceContentRevision;
                m_surfaceCache->cachedW = surfaceW;
                m_surfaceCache->cachedH = surfaceH;
                m_surfaceCache->cachedDpi = dpi;
                m_surfaceCache->cachedMargin = margin;
                m_surfaceCache->cachedCheckerboard = m_state.showCheckerboard;
                m_surfaceCache->cachedBorderShadow = m_state.showBorderShadow;
                m_surfaceCache->cachedLocked = m_state.locked;
                m_surfaceCache->cachedBasePixels.assign(
                    static_cast<const DWORD*>(bits),
                    static_cast<const DWORD*>(bits) + surfacePixelCount);
            }
        }

        if (rendered && m_inPlaceOcr.IsActive()) {
            const InPlaceOcrDisplayTransform tx = CurrentOcrDisplayTransform();
            m_inPlaceOcr.PaintOnBuffer(static_cast<DWORD*>(bits), surfaceW, surfaceH, tx);
        }
        if (rendered && m_annotationCtrl && m_annotationCtrl->IsAutoMosaicScanning()) {
            const int scanDrawW = (std::max)(1, surfaceW - margin * 2);
            const int scanDrawH = (std::max)(1, surfaceH - margin * 2);
            const RECT contentRc = { margin, margin, margin + scanDrawW, margin + scanDrawH };
            m_annotationCtrl->RenderAutoMosaicScanOverlay(
                static_cast<DWORD*>(bits),
                surfaceW,
                surfaceH,
                contentRc,
                static_cast<int>(dpi),
                S::IsChinese());
        }
    }

    if (rendered) {
        PremultiplyLayeredPixelsLocal(
            static_cast<DWORD*>(bits),
            surfacePixelCount);
        m_lastSurfaceWidth = surfaceW;
        m_lastSurfaceHeight = surfaceH;

        // Third-party window managers (e.g. AltSnap MoveTrans) may call
        // SetLayeredWindowAttributes or strip WS_EX_LAYERED, which switches the
        // HWND out of UpdateLayeredWindow mode and makes subsequent ULW calls fail
        // with ERROR_INVALID_PARAMETER while GDI leaves the new rect black.
        EnsureUlwLayeredMode();

        POINT ptSrc = { 0, 0 };
        SIZE sizeWnd = { surfaceW, surfaceH };
        BLENDFUNCTION blend = { AC_SRC_OVER, 0, PinOpacityAlphaByte(m_state.opacityPercent), AC_SRC_ALPHA };
        SetLastError(0);
        rendered = UpdateLayeredWindow(
            m_window, screenDc.get(), nullptr, &sizeWnd, memDc, &ptSrc, 0, &blend, ULW_ALPHA) != FALSE;
        if (!rendered && GetLastError() == ERROR_INVALID_PARAMETER) {
            ResetLayeredExStyle();
            rendered = UpdateLayeredWindow(
                m_window, screenDc.get(), nullptr, &sizeWnd, memDc, &ptSrc, 0, &blend, ULW_ALPHA) != FALSE;
        }
    }

    if (m_inPlaceOcr.IsActive()) {
        m_inPlaceOcr.UpdateAnchorRect(windowRect);
    }
    return rendered;
}

void PinnedImageWindow::ResetLayeredExStyle() {
    if (!m_window || !IsWindow(m_window)) return;
    const LONG_PTR ex = GetWindowLongPtrW(m_window, GWL_EXSTYLE);
    m_restoringLayeredStyle = true;
    if ((ex & WS_EX_LAYERED) != 0) {
        SetWindowLongPtrW(m_window, GWL_EXSTYLE, ex & ~WS_EX_LAYERED);
    }
    SetWindowLongPtrW(m_window, GWL_EXSTYLE, ex | WS_EX_LAYERED);
    m_restoringLayeredStyle = false;
}

void PinnedImageWindow::EnsureUlwLayeredMode() {
    if (!m_window || !IsWindow(m_window)) return;
    const LONG_PTR ex = GetWindowLongPtrW(m_window, GWL_EXSTYLE);
    const bool hasLayeredAttr =
        GetLayeredWindowAttributes(m_window, nullptr, nullptr, nullptr) != FALSE;
    if ((ex & WS_EX_LAYERED) == 0 || hasLayeredAttr) {
        ResetLayeredExStyle();
    }
}

void PinnedImageWindow::ScheduleLayeredRecovery() {
    if (!m_window || !IsWindow(m_window) || m_layeredRecoveryPosted) return;
    m_layeredRecoveryPosted = true;
    if (!PostMessageW(m_window, WM_APP_PIN_RECOVER_LAYERED, 0, 0)) {
        m_layeredRecoveryPosted = false;
    }
}

void PinnedImageWindow::PaintGdiFallback(HDC paintDc) const {
    if (!paintDc || !m_window || !m_surfaceCache || !m_surfaceCache->memDc ||
        m_lastSurfaceWidth <= 0 || m_lastSurfaceHeight <= 0) {
        return;
    }
    RECT cr = {};
    GetClientRect(m_window, &cr);
    const int cw = (std::max)(1, static_cast<int>(cr.right - cr.left));
    const int ch = (std::max)(1, static_cast<int>(cr.bottom - cr.top));
    HDC srcDc = m_surfaceCache->memDc.get();
    if (cw == m_lastSurfaceWidth && ch == m_lastSurfaceHeight) {
        BitBlt(paintDc, 0, 0, cw, ch, srcDc, 0, 0, SRCCOPY);
    } else {
        const int prevMode = SetStretchBltMode(paintDc, HALFTONE);
        StretchBlt(paintDc, 0, 0, cw, ch, srcDc, 0, 0, m_lastSurfaceWidth, m_lastSurfaceHeight, SRCCOPY);
        SetStretchBltMode(paintDc, prevMode);
    }
}

LRESULT PinnedImageWindow::HitTest(POINT ptScreen) const {
    RECT rc = {};
    GetWindowRect(m_window, &rc);
    const UINT dpi = m_window ? (std::max)(96u, GetDpiForWindow(m_window)) : 96u;
    const int grip = (std::max)(6, MulDiv(8, static_cast<int>(dpi), 96));
    return PinHitTestWindow(rc, ptScreen, grip, m_state);
}

bool PinnedImageWindow::IsVisibleForCapture() const {
    return IsValid() && IsWindowVisible(m_window) != FALSE;
}

void PinnedImageWindow::SetHiddenForCapture(bool hidden) {
    if (!IsValid()) return;
    if (m_annotationToolbar) {
        if (hidden) m_annotationToolbar->Hide();
        else if (m_annotationEditActive) m_annotationToolbar->Show();
    }
    ShowWindow(m_window, hidden ? SW_HIDE : SW_SHOWNOACTIVATE);
}

void PinnedImageWindow::SetClickThrough(bool enabled) {
    if (!IsValid()) return;
    if (m_state.clickThrough == enabled) return;
    if (enabled && m_annotationEditActive) {
        SetAnnotationEditMode(false);
    }
    if (enabled) ClearInPlaceOcr();
    m_state.clickThrough = enabled;
    LONG_PTR exStyle = GetWindowLongPtrW(m_window, GWL_EXSTYLE);
    if (enabled) {
        exStyle |= WS_EX_TRANSPARENT;
    } else {
        exStyle &= ~static_cast<LONG_PTR>(WS_EX_TRANSPARENT);
    }
    SetWindowLongPtrW(m_window, GWL_EXSTYLE, exStyle);
    SetWindowPos(m_window, HWND_TOPMOST, 0, 0, 0, 0,
        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);

    if (enabled && !s_shownClickThroughToast.exchange(true, std::memory_order_relaxed)) {
        if (m_callbacks.onShowToast) {
            m_callbacks.onShowToast(S::IsChinese()
                ? L"\u8D34\u56FE\u5DF2\u8FDB\u5165\u9F20\u6807\u7A7F\u900F\uFF0C\u53EF\u4ECE\u6258\u76D8\u53F3\u952E\u6216\u70ED\u952E\u6062\u590D"
                : L"Pin click-through enabled. Restore via tray menu or hotkey.");
        }
    }
}

void PinnedImageWindow::ToggleClickThrough() {
    SetClickThrough(!m_state.clickThrough);
}

void PinnedImageWindow::ApplyOptions(const PinnedImageOptions& options) {
    m_options = options;
    if (!CanAnnotate() && m_annotationEditActive) {
        SetAnnotationEditMode(false);
    }
}

void PinnedImageWindow::ReplaceImageFromFileAsync(const std::wstring& path) {
    if (!IsValid() || m_state.locked || !IsSupportedPinImageFileExtension(path) ||
        !m_callbacks.onReplaceImage) return;
    m_callbacks.onReplaceImage(m_window, ++m_loadGeneration, path);
}

void PinnedImageWindow::DeliverFileReplacement(uint64_t generation, PinnedRasterData raster) {
    if (!IsValid() || m_state.locked || generation != m_loadGeneration) return;
    if (raster.width <= 0 || raster.height <= 0 || raster.pixelsTopDown.empty()) {
        if (m_callbacks.onShowToast && !raster.error.empty()) {
            m_callbacks.onShowToast(raster.error);
        }
        return;
    }

    ClearInPlaceOcr();
    SetAnnotationEditMode(false);
    PinResetTransform(m_state);
    m_state.thumbnailMode = false;
    m_state.collapsedToEdge = false;
    m_state.edgeExpanded = false;
    m_state.zoom = 1.0;
    SetPixelsInternal(std::move(raster.pixelsTopDown), raster.width, raster.height, true);
    InitAnnotationController(nullptr);
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const SIZE sz = PinComputeWindowSizeForZoom(m_state, m_state.zoom, PinFrameMarginPx(m_state, dpi));
    SetWindowPos(m_window, nullptr, 0, 0, sz.cx, sz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
    UpdateLayeredSurface();
}

void PinnedImageWindow::DeliverAutoMosaicResult(uint64_t generation, AutoRedactOverlayResult result) {
    if (!IsValid() || !m_annotationCtrl) return;
    m_annotationCtrl->DeliverAutoMosaicResult(generation, result);
    if (IsValid() && m_annotationCtrl && !m_annotationCtrl->IsAutoMosaicScanning()) {
        KillTimer(m_window, kPinAutoMosaicScanTimerId);
    }
}

void PinnedImageWindow::DeliverInPlaceOcrResult(uint64_t requestId, OcrOutput out) {
    if (!IsValid() || !m_inPlaceOcr.AcceptResult(requestId)) return;
    if (!out.success || (out.textLines.empty() && out.text.empty())) {
        if (m_callbacks.onShowToast) {
            m_callbacks.onShowToast(!out.error.empty()
                ? out.error
                : (S::IsChinese() ? L"\u672A\u8BC6\u522B\u5230\u6587\u5B57" : L"No text recognized"));
        }
        return;
    }
    m_inPlaceOcr.SetCallbacks(
        [this]() { UpdateLayeredSurface(); },
        [this](const std::wstring& toast) {
            if (m_callbacks.onShowToast) m_callbacks.onShowToast(toast);
        },
        [this](const std::wstring& selectedText, const RECT& anchorRect) {
            ClearInPlaceOcr();
            UpdateLayeredSurface();
            if (m_callbacks.onRequestTranslateText) {
                m_callbacks.onRequestTranslateText(m_window, anchorRect, selectedText);
            }
        },
        [this]() { UpdateLayeredSurface(); });
    RECT wr = {};
    GetWindowRect(m_window, &wr);
    m_inPlaceOcr.Activate(m_window, wr, std::move(out));
    UpdateLayeredSurface();
}

void PinnedImageWindow::RequestClose() {
    if (IsValid()) {
        DestroyWindow(m_window);
    }
}

RECT PinnedImageWindow::MonitorWorkRectForWindow() const {
    MONITORINFO mi = { sizeof(mi) };
    HMONITOR hMon = m_window ? MonitorFromWindow(m_window, MONITOR_DEFAULTTONEAREST) : nullptr;
    if (hMon && GetMonitorInfoW(hMon, &mi)) {
        return mi.rcWork;
    }
    return GetVirtualScreenRect();
}

void PinnedImageWindow::ClearInPlaceOcr() {
    m_inPlaceOcr.Deactivate(false);
}

void PinnedImageWindow::CopyTransformedImage() {
    zencrop::ScopedHBITMAP hBmp(BuildCleanExportHBitmap());
    if (!hBmp) return;
    if (Screenshot::CopyBitmapToClipboard(m_window, hBmp.get(), false) && m_callbacks.onShowToast) {
        m_callbacks.onShowToast(S::IsChinese() ? L"\u5DF2\u590D\u5236\u8D34\u56FE" : L"Pin image copied");
    }
}

void PinnedImageWindow::CopyRawBaseImage() {
    zencrop::ScopedHBITMAP hBmp(BuildHBitmapFromPixels(m_rawBasePixels, m_rawBaseWidth, m_rawBaseHeight));
    if (!hBmp) return;
    if (Screenshot::CopyBitmapToClipboard(m_window, hBmp.get(), false) && m_callbacks.onShowToast) {
        m_callbacks.onShowToast(S::IsChinese() ? L"\u5DF2\u590D\u5236\u539F\u59CB\u5E95\u56FE" : L"Raw base image copied");
    }
}

void PinnedImageWindow::SaveImageAs() {
    if (!m_callbacks.onSaveImageAs) return;
    zencrop::ScopedHBITMAP hBmp(BuildCleanExportHBitmap());
    if (!hBmp) return;
    m_callbacks.onSaveImageAs(m_window, hBmp.get(), false);
}

void PinnedImageWindow::StartInPlaceOcr() {
    if (!IsValid() || m_state.thumbnailMode || (m_state.collapsedToEdge && !m_state.edgeExpanded)) return;
    if (m_annotationEditActive) {
        SetAnnotationEditMode(false);
    }
    if (m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending()) {
        ClearInPlaceOcr();
        UpdateLayeredSurface();
        return;
    }
    if (!m_callbacks.onRequestInPlaceOcr) return;
    zencrop::ScopedHBITMAP hBmp(BuildCleanExportHBitmap());
    if (!hBmp) return;
    RECT wndRc = {};
    GetWindowRect(m_window, &wndRc);
    if (m_callbacks.onRequestInPlaceOcr(m_window, WM_APP_PIN_INPLACE_OCR_READY, wndRc, hBmp.get(),
            m_inPlaceOcr.BeginRequest())) return;
    ClearInPlaceOcr();
    if (m_callbacks.onShowToast) {
        m_callbacks.onShowToast(S::IsChinese() ? L"OCR \u5F15\u64CE\u4E0D\u53EF\u7528" : L"OCR engine unavailable");
    }
}

void PinnedImageWindow::ApplyZoomAtCursor(double newZoom, POINT cursorScreen) {
    if (!IsValid()) return;
    if (m_state.thumbnailMode) {
        ToggleThumbnailMode();
    }
    if (m_state.collapsedToEdge) return;

    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const int oldMargin = PinFrameMarginPx(m_state, dpi);
    m_state.zoom = PinClampZoom(newZoom);
    const int newMargin = PinFrameMarginPx(m_state, dpi);

    RECT curRc = {};
    GetWindowRect(m_window, &curRc);
    const RECT nextRc = PinComputeCursorAnchoredZoomRect(
        curRc, cursorScreen, oldMargin, newMargin, m_state.zoom, m_state);
    const int expectedW = static_cast<int>(nextRc.right - nextRc.left);
    const int expectedH = static_cast<int>(nextRc.bottom - nextRc.top);
    m_expectedZoomWndWidth = expectedW;
    m_expectedZoomWndHeight = expectedH;
    m_programmaticZoomHandledSize = false;
    m_applyingProgrammaticZoom = true;
    SetWindowPos(m_window, nullptr, nextRc.left, nextRc.top,
        expectedW, expectedH,
        SWP_NOZORDER | SWP_NOACTIVATE);
    m_applyingProgrammaticZoom = false;
    m_expectedZoomWndWidth = 0;
    m_expectedZoomWndHeight = 0;

    RECT actualRc = {};
    if (GetWindowRect(m_window, &actualRc) != FALSE &&
        m_transformedWidth > 0 &&
        ((actualRc.right - actualRc.left) != expectedW ||
         (actualRc.bottom - actualRc.top) != expectedH)) {
        const int actualCw = (std::max)(1, static_cast<int>((actualRc.right - actualRc.left) - newMargin * 2));
        m_state.zoom = PinClampZoom(static_cast<double>(actualCw) / static_cast<double>(m_transformedWidth));
    }

    if (!m_programmaticZoomHandledSize) {
        UpdateLayeredSurface();
        if (m_annotationEditActive && m_annotationToolbar) {
            m_annotationToolbar->RepositionAroundOwner();
        }
    }
    m_programmaticZoomHandledSize = false;
}

void PinnedImageWindow::ResetZoomTo100() {
    RECT rc = {};
    GetWindowRect(m_window, &rc);
    POINT center = { (rc.left + rc.right) / 2, (rc.top + rc.bottom) / 2 };
    ApplyZoomAtCursor(1.0, center);
}

void PinnedImageWindow::AdjustOpacity(int deltaPercent) {
    SetOpacity(PinAdjustOpacityPercent(m_state.opacityPercent, deltaPercent));
}

void PinnedImageWindow::SetOpacity(int percent) {
    m_state.opacityPercent = (std::clamp)(percent, 10, 100);
    UpdateLayeredSurface();
}

void PinnedImageWindow::ToggleThumbnailMode() {
    if (!IsValid()) return;
    if (!m_state.thumbnailMode && m_annotationEditActive) {
        SetAnnotationEditMode(false);
    }
    if (m_state.collapsedToEdge) {
        ToggleCollapseToEdge();
    }
    ClearInPlaceOcr();
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    if (!m_state.thumbnailMode) {
        GetWindowRect(m_window, &m_state.restoreRectBeforeThumbnail);
        m_state.restoreZoomBeforeThumbnail = m_state.zoom;
        m_state.hasRestoreThumbnail = true;
        m_state.thumbnailMode = true;

        const int side = (std::max)(32, MulDiv(56, static_cast<int>(dpi), 96));
        const RECT thumbRc = PinComputeThumbnailRect(
            m_state.restoreRectBeforeThumbnail, side, MonitorWorkRectForWindow());
        SetWindowPos(m_window, nullptr, thumbRc.left, thumbRc.top,
            thumbRc.right - thumbRc.left, thumbRc.bottom - thumbRc.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        RECT curRc = {};
        GetWindowRect(m_window, &curRc);
        m_state.thumbnailMode = false;
        if (m_state.hasRestoreThumbnail) {
            m_state.zoom = m_state.restoreZoomBeforeThumbnail;
        }
        const int margin = PinFrameMarginPx(m_state, dpi);
        const SIZE size = PinComputeWindowSizeForZoom(m_state, m_state.zoom, margin);
        const int cx = static_cast<int>((curRc.left + curRc.right) / 2);
        const int cy = static_cast<int>((curRc.top + curRc.bottom) / 2);
        const RECT work = MonitorWorkRectForWindow();
        const LONG workMaxX = (std::max)(work.left, work.right - size.cx);
        const LONG workMaxY = (std::max)(work.top, work.bottom - size.cy);
        const LONG left = m_state.hasRestoreThumbnail
            ? (std::clamp)(static_cast<LONG>(cx - size.cx / 2), work.left, workMaxX)
            : curRc.left;
        const LONG top = m_state.hasRestoreThumbnail
            ? (std::clamp)(static_cast<LONG>(cy - size.cy / 2), work.top, workMaxY)
            : curRc.top;
        m_state.hasRestoreThumbnail = false;
        SetWindowPos(m_window, nullptr, left, top,
            size.cx, size.cy,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }
    UpdateLayeredSurface();
}

void PinnedImageWindow::ToggleCollapseToEdge() {
    if (!IsValid()) return;
    if (!m_state.collapsedToEdge && m_annotationEditActive) {
        SetAnnotationEditMode(false);
    }
    CancelEdgeCollapseTimer();
    ClearInPlaceOcr();
    if (m_state.thumbnailMode) {
        ToggleThumbnailMode();
    }
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const RECT work = MonitorWorkRectForWindow();
    if (!m_state.collapsedToEdge) {
        GetWindowRect(m_window, &m_state.restoreRectBeforeCollapse);
        m_state.hasRestoreCollapse = true;
        m_state.collapsedToEdge = true;
        m_state.edgeExpanded = false;
        const RECT stripRc = PinComputeTopEdgeCollapsedRect(
            m_state.restoreRectBeforeCollapse, work, MulDiv(5, static_cast<int>(dpi), 96));
        SetWindowPos(m_window, nullptr, stripRc.left, stripRc.top,
            stripRc.right - stripRc.left, stripRc.bottom - stripRc.top,
            SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        m_state.collapsedToEdge = false;
        m_state.edgeExpanded = false;
        const int margin = PinFrameMarginPx(m_state, dpi);
        const SIZE sz = PinComputeWindowSizeForZoom(m_state, m_state.zoom, margin);
        RECT restore = m_state.hasRestoreCollapse
            ? m_state.restoreRectBeforeCollapse
            : PinComputeExpandedFromEdgeRect(work, sz, work);
        restore.right = restore.left + sz.cx;
        restore.bottom = restore.top + sz.cy;
        m_state.hasRestoreCollapse = false;
        SetWindowPos(m_window, nullptr, restore.left, restore.top, sz.cx, sz.cy,
            SWP_NOZORDER | SWP_NOACTIVATE);
    }
    UpdateLayeredSurface();
}

void PinnedImageWindow::ExpandFromEdgeForHover() {
    if (!IsValid() || !m_state.collapsedToEdge || m_state.edgeExpanded) return;
    CancelEdgeCollapseTimer();
    RECT stripRc = {};
    GetWindowRect(m_window, &stripRc);
    m_state.edgeExpanded = true;
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
    const int margin = PinFrameMarginPx(m_state, dpi);
    const SIZE sz = PinComputeWindowSizeForZoom(m_state, m_state.zoom, margin);
    const RECT expandedRc = PinComputeExpandedFromEdgeRect(stripRc, sz, MonitorWorkRectForWindow());
    SetWindowPos(m_window, nullptr, expandedRc.left, expandedRc.top,
        expandedRc.right - expandedRc.left, expandedRc.bottom - expandedRc.top,
        SWP_NOZORDER | SWP_NOACTIVATE);
    UpdateLayeredSurface();
}

void PinnedImageWindow::ScheduleEdgeCollapse() {
    if (!IsValid() || !m_state.collapsedToEdge || !m_state.edgeExpanded) return;
    SetTimer(m_window, kPinEdgeCollapseTimerId, kPinEdgeCollapseDelayMs, nullptr);
}

void PinnedImageWindow::CancelEdgeCollapseTimer() {
    if (m_window && IsWindow(m_window)) {
        KillTimer(m_window, kPinEdgeCollapseTimerId);
    }
}

void PinnedImageWindow::ToggleLockWindow() {
    m_state.locked = !m_state.locked;
    if (m_state.locked && m_annotationEditActive) {
        SetAnnotationEditMode(false);
    }
    UpdateLayeredSurface();
}

void PinnedImageWindow::CloseSelfOrNotifyLocked() {
    if (m_state.locked) {
        if (m_callbacks.onShowToast) {
            m_callbacks.onShowToast(S::IsChinese()
                ? L"\u8D34\u56FE\u5DF2\u9501\u5B9A\uFF0C\u8BF7\u5148\u53F3\u952E\u89E3\u9501"
                : L"Pin is locked — unlock from context menu first");
        }
        return;
    }
    if (m_window && IsWindow(m_window)) {
        PostMessage(m_window, WM_CLOSE, 0, 0);
    }
}

void PinnedImageWindow::PerformDoubleClickAction() {
    switch (m_options.doubleClickAction) {
    case PinDoubleClickAction::ResetZoom:
        ResetZoomTo100();
        break;
    case PinDoubleClickAction::EditAnnotations:
        if (CanAnnotate()) {
            ToggleAnnotationEditMode();
        } else if (m_callbacks.onShowToast) {
            m_callbacks.onShowToast(S::IsChinese()
                ? L"\u5F53\u524D\u8D34\u56FE\u672A\u542F\u7528\u6807\u6CE8\u7F16\u8F91"
                : L"Editable annotations disabled in settings");
        }
        break;
    case PinDoubleClickAction::Close:
    default:
        CloseSelfOrNotifyLocked();
        break;
    }
}

void PinnedImageWindow::PerformMiddleClickAction() {
    switch (m_options.middleClickAction) {
    case PinMiddleClickAction::Close:
        CloseSelfOrNotifyLocked();
        break;
    case PinMiddleClickAction::EditAnnotations:
        if (CanAnnotate()) {
            ToggleAnnotationEditMode();
        }
        break;
    case PinMiddleClickAction::ToggleThumbnail:
    default:
        ToggleThumbnailMode();
        break;
    }
}

void PinnedImageWindow::HandleContextMenu(POINT screenPt) {
    if (!IsValid()) return;
    HMENU hMenu = BuildPinnedImageContextMenu(
        m_state, m_inPlaceOcr.IsActive(), CanAnnotate(), m_annotationEditActive);
    if (!hMenu) return;

    m_menuOpen = true;
    CancelEdgeCollapseTimer();
    SetForegroundWindow(m_window);
    const UINT cmd = TrackPopupMenuEx(
        hMenu,
        TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN | TPM_TOPALIGN,
        screenPt.x, screenPt.y,
        m_window,
        nullptr);
    DestroyMenu(hMenu);
    m_menuOpen = false;
    if (cmd != 0) {
        ExecuteMenuCommand(cmd);
    }
}

void PinnedImageWindow::ExecuteMenuCommand(UINT cmdId) {
    switch (cmdId) {
    case IDM_PIN_COPY:
        if (m_annotationCtrl) m_annotationCtrl->ApplyToolbarCommand(ScreenshotToolbarCommand::Copy, m_window, {});
        else CopyTransformedImage();
        break;
    case IDM_PIN_COPY_RAW:
        CopyRawBaseImage();
        break;
    case IDM_PIN_SAVE_AS:
        if (m_annotationCtrl) m_annotationCtrl->ApplyToolbarCommand(ScreenshotToolbarCommand::Save, m_window, {});
        else SaveImageAs();
        break;
    case IDM_PIN_INPLACE_OCR:
        if (m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending() || !m_annotationCtrl) StartInPlaceOcr();
        else m_annotationCtrl->ApplyToolbarCommand(ScreenshotToolbarCommand::InPlaceOcr, m_window, {});
        break;
    case IDM_PIN_ANNOTATE:
        ToggleAnnotationEditMode();
        break;
    case IDM_PIN_RESET_ZOOM_100:
        ResetZoomTo100();
        break;
    case IDM_PIN_TOGGLE_BORDER:
        m_state.showBorderShadow = !m_state.showBorderShadow;
        if (!m_state.thumbnailMode && !m_state.collapsedToEdge) {
            const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
            const SIZE sz = PinComputeWindowSizeForZoom(m_state, m_state.zoom, PinFrameMarginPx(m_state, dpi));
            RECT rc = {};
            GetWindowRect(m_window, &rc);
            SetWindowPos(m_window, nullptr, rc.left, rc.top, sz.cx, sz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        UpdateLayeredSurface();
        if (m_annotationEditActive && m_annotationToolbar) {
            m_annotationToolbar->RepositionAroundOwner();
        }
        break;
    case IDM_PIN_TOGGLE_CHECKERBOARD:
        m_state.showCheckerboard = !m_state.showCheckerboard;
        UpdateLayeredSurface();
        break;
    case IDM_PIN_ROTATE_LEFT:
    case IDM_PIN_ROTATE_RIGHT:
    case IDM_PIN_FLIP_H:
    case IDM_PIN_FLIP_V:
    case IDM_PIN_RESET_TRANSFORM: {
        ClearInPlaceOcr();
        if (m_annotationCtrl) {
            m_annotationCtrl->CommitAllActiveEdits();
        }
        if (cmdId == IDM_PIN_ROTATE_LEFT) PinRotateLeft90(m_state);
        else if (cmdId == IDM_PIN_ROTATE_RIGHT) PinRotateRight90(m_state);
        else if (cmdId == IDM_PIN_FLIP_H) PinFlipHorizontal(m_state);
        else if (cmdId == IDM_PIN_FLIP_V) PinFlipVertical(m_state);
        else PinResetTransform(m_state);
        RebuildTransformedPixels();
        if (!m_state.thumbnailMode && !m_state.collapsedToEdge) {
            const UINT dpi = (std::max)(96u, GetDpiForWindow(m_window));
            const SIZE sz = PinComputeWindowSizeForZoom(m_state, m_state.zoom, PinFrameMarginPx(m_state, dpi));
            SetWindowPos(m_window, nullptr, 0, 0, sz.cx, sz.cy, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        UpdateLayeredSurface();
        if (m_annotationEditActive && m_annotationToolbar) {
            m_annotationToolbar->RepositionAroundOwner();
        }
        break;
    }
    case IDM_PIN_OPACITY_100: SetOpacity(100); break;
    case IDM_PIN_OPACITY_75: SetOpacity(75); break;
    case IDM_PIN_OPACITY_50: SetOpacity(50); break;
    case IDM_PIN_OPACITY_25: SetOpacity(25); break;
    case IDM_PIN_TOGGLE_THUMBNAIL:
        ToggleThumbnailMode();
        break;
    case IDM_PIN_TOGGLE_COLLAPSE:
        ToggleCollapseToEdge();
        break;
    case IDM_PIN_TOGGLE_LOCK:
        ToggleLockWindow();
        break;
    case IDM_PIN_TOGGLE_CLICK_THROUGH:
        ToggleClickThrough();
        break;
    case IDM_PIN_CLOSE:
        CloseSelfOrNotifyLocked();
        break;
    case IDM_PIN_CLOSE_ALL:
        if (m_callbacks.onCloseAllPins) {
            m_callbacks.onCloseAllPins();
        } else if (m_window && IsWindow(m_window)) {
            PostMessage(m_window, WM_CLOSE, 0, 0);
        }
        break;
    default:
        break;
    }
}

LRESULT CALLBACK PinnedImageWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    PinnedImageWindow* pThis = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        pThis = reinterpret_cast<PinnedImageWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pThis));
        pThis->m_window = hwnd;
    } else {
        pThis = reinterpret_cast<PinnedImageWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (pThis) return pThis->MessageHandler(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT PinnedImageWindow::MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_NCCALCSIZE:
        return 0;

    case WM_NCHITTEST: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        return HitTest(pt);
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_SETCURSOR:
        if (LOWORD(lParam) == HTCLIENT) {
            if (m_inPlaceOcr.IsActive()) {
                POINT pt = {};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (m_inPlaceOcr.IsPointOverText(pt, CurrentOcrDisplayTransform())) {
                    SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
                    return TRUE;
                }
            }
            if (m_annotationEditActive && m_annotationCtrl) {
                POINT pt = {};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                LPCWSTR cursorId = m_annotationCtrl->ResolveCursorForPoint(ClientPointToCanvas(pt));
                if (cursorId) {
                    SetCursor(LoadCursorW(nullptr, cursorId));
                    return TRUE;
                }
            }
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);

    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        const UINT dpi = hwnd ? (std::max)(96u, GetDpiForWindow(hwnd)) : 96u;
        const SIZE minSz = PinMinimumTrackSize(m_state, dpi);
        mmi->ptMinTrackSize.x = minSz.cx;
        mmi->ptMinTrackSize.y = minSz.cy;
        return 0;
    }

    case WM_SIZING: {
        auto* dragRc = reinterpret_cast<RECT*>(lParam);
        if (!dragRc || !PinAllowEdgeResize(m_state)) return TRUE;
        const UINT dpi = (std::max)(96u, GetDpiForWindow(hwnd));
        const int margin = PinFrameMarginPx(m_state, dpi);
        const int minContent = (std::max)(24, MulDiv(24, static_cast<int>(dpi), 96));
        *dragRc = PinComputeAspectSizedRect(
            *dragRc, wParam, margin, m_transformedWidth, m_transformedHeight, minContent);
        return TRUE;
    }

    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            if (!m_state.thumbnailMode && !(m_state.collapsedToEdge && !m_state.edgeExpanded) && m_transformedWidth > 0) {
                RECT rc = {};
                GetWindowRect(hwnd, &rc);
                const int wndW = static_cast<int>(rc.right - rc.left);
                const int wndH = static_cast<int>(rc.bottom - rc.top);
                const bool matchesProgrammaticZoom =
                    m_applyingProgrammaticZoom &&
                    wndW == m_expectedZoomWndWidth &&
                    wndH == m_expectedZoomWndHeight;
                if (!matchesProgrammaticZoom) {
                    const UINT dpi = (std::max)(96u, GetDpiForWindow(hwnd));
                    const int margin = PinFrameMarginPx(m_state, dpi);
                    const int cw = (std::max)(1, wndW - margin * 2);
                    m_state.zoom = PinClampZoom(static_cast<double>(cw) / static_cast<double>(m_transformedWidth));
                }
            }
            if (m_applyingProgrammaticZoom) {
                m_programmaticZoomHandledSize = true;
            }
            UpdateLayeredSurface();
            if (m_annotationEditActive && m_annotationToolbar) {
                m_annotationToolbar->RepositionAroundOwner();
            }
        }
        return 0;

    case WM_PAINT: {
        PAINTSTRUCT ps = {};
        HDC paintDc = BeginPaint(hwnd, &ps);
        const LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
        const bool hasLayeredAttr =
            GetLayeredWindowAttributes(hwnd, nullptr, nullptr, nullptr) != FALSE;
        if ((ex & WS_EX_LAYERED) == 0 || hasLayeredAttr) {
            PaintGdiFallback(paintDc);
            ScheduleLayeredRecovery();
        }
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_STYLECHANGED:
        if (!m_restoringLayeredStyle && wParam == GWL_EXSTYLE && lParam != 0) {
            const auto* ss = reinterpret_cast<const STYLESTRUCT*>(lParam);
            if ((ss->styleNew & WS_EX_LAYERED) == 0) {
                ScheduleLayeredRecovery();
            }
        }
        return 0;

    case WM_EXITSIZEMOVE:
        ScheduleLayeredRecovery();
        return 0;

    case WM_APP_PIN_RECOVER_LAYERED:
        m_layeredRecoveryPosted = false;
        UpdateLayeredSurface();
        return 0;

    case WM_DISPLAYCHANGE:
    case WM_DPICHANGED:
        UpdateLayeredSurface();
        if (m_annotationEditActive && m_annotationToolbar) {
            m_annotationToolbar->RepositionAroundOwner();
        }
        return 0;

    case WM_LBUTTONDOWN: {
        SetFocus(hwnd);
        POINT clientPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        POINT screenPt = clientPt;
        ClientToScreen(hwnd, &screenPt);
        if (m_inPlaceOcr.IsActive()) {
            const InPlaceOcrDisplayTransform tx = CurrentOcrDisplayTransform();
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            if (m_inPlaceOcr.IsPointOverText(clientPt, tx) || shiftDown) {
                if (m_inPlaceOcr.OnLButtonDown(clientPt, tx, shiftDown)) {
                    SetCapture(hwnd);
                    m_leftButtonDown = true;
                    return 0;
                }
            }
        }
        if (m_annotationEditActive && m_annotationCtrl) {
            const POINT canvasPt = ClientPointToCanvas(clientPt);
            m_lastPointerCanvas = canvasPt;
            const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            bool consumed = false;
            if (m_annotationCtrl->HandleLButtonDown(canvasPt, shiftDown, &consumed) && consumed) {
                m_annotationConsumingDrag = true;
                SetCapture(hwnd);
                return 0;
            }
        }
        RECT rc = {};
        GetWindowRect(hwnd, &rc);
        m_leftButtonDown = true;
        m_dragging = false;
        m_leftDownScreen = screenPt;
        m_dragStartWndTopLeft = { rc.left, rc.top };
        SetCapture(hwnd);
        return 0;
    }

    case WM_MOUSEMOVE: {
        if (!m_trackingMouseLeave) {
            TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
            m_trackingMouseLeave = TrackMouseEvent(&tme) != FALSE;
        }
        if (m_state.collapsedToEdge && !m_state.edgeExpanded) {
            ExpandFromEdgeForHover();
            return 0;
        }
        if (m_state.collapsedToEdge && m_state.edgeExpanded) {
            CancelEdgeCollapseTimer();
        }
        POINT clientPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (m_inPlaceOcr.IsActive() && m_inPlaceOcr.IsDragging()) {
            m_inPlaceOcr.OnMouseMove(clientPt, CurrentOcrDisplayTransform());
            return 0;
        }
        if (m_annotationEditActive && m_annotationCtrl && m_annotationConsumingDrag) {
            const POINT canvasPt = ClientPointToCanvas(clientPt);
            m_lastPointerCanvas = canvasPt;
            m_annotationCtrl->HandleMouseMove(canvasPt);
            return 0;
        }
        if (m_annotationEditActive && m_annotationCtrl && m_annotationCtrl->IsDrawingBrokenLine()) {
            const POINT canvasPt = ClientPointToCanvas(clientPt);
            m_lastPointerCanvas = canvasPt;
            m_annotationCtrl->HandleMouseMove(canvasPt);
            return 0;
        }
        if (m_annotationEditActive && m_annotationCtrl && m_annotationCtrl->IsAutoMosaicTracking() && !m_leftButtonDown) {
            const POINT canvasPt = ClientPointToCanvas(clientPt);
            m_lastPointerCanvas = canvasPt;
            bool redraw = false;
            m_annotationCtrl->HandleMouseMove(canvasPt, &redraw);
            return 0;
        }
        if (m_leftButtonDown && PinAllowMove(m_state)) {
            POINT screenPt = clientPt;
            ClientToScreen(hwnd, &screenPt);
            const int dragThreshold = (std::max)(4, GetSystemMetrics(SM_CXDRAG));
            if (!m_dragging &&
                (std::abs(screenPt.x - m_leftDownScreen.x) >= dragThreshold ||
                 std::abs(screenPt.y - m_leftDownScreen.y) >= dragThreshold)) {
                m_dragging = true;
                if (m_state.collapsedToEdge && m_state.edgeExpanded) {
                    m_state.collapsedToEdge = false;
                    m_state.edgeExpanded = false;
                    m_state.hasRestoreCollapse = false;
                }
            }
            if (m_dragging) {
                const int nx = m_dragStartWndTopLeft.x + (screenPt.x - m_leftDownScreen.x);
                const int ny = m_dragStartWndTopLeft.y + (screenPt.y - m_leftDownScreen.y);
                SetWindowPos(hwnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                if (m_inPlaceOcr.IsActive()) {
                    RECT wr = {};
                    GetWindowRect(hwnd, &wr);
                    m_inPlaceOcr.UpdateAnchorRect(wr);
                }
                if (m_annotationEditActive && m_annotationToolbar) {
                    m_annotationToolbar->RepositionAroundOwner();
                }
            }
        }
        return 0;
    }

    case WM_LBUTTONUP: {
        POINT clientPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (GetCapture() == hwnd) {
            ReleaseCapture();
        }
        const bool wasDraggingWindow = m_dragging;
        const bool wasAnnotationDrag = m_annotationConsumingDrag;
        m_leftButtonDown = false;
        m_dragging = false;
        m_annotationConsumingDrag = false;
        if (m_inPlaceOcr.IsActive() && m_inPlaceOcr.IsDragging()) {
            m_inPlaceOcr.OnLButtonUp(clientPt, CurrentOcrDisplayTransform());
            return 0;
        }
        if (m_annotationEditActive && m_annotationCtrl && wasAnnotationDrag) {
            const POINT canvasPt = ClientPointToCanvas(clientPt);
            m_lastPointerCanvas = canvasPt;
            m_annotationCtrl->HandleLButtonUp(canvasPt);
            return 0;
        }
        if (!wasDraggingWindow && m_state.collapsedToEdge && !m_state.locked) {
            ToggleCollapseToEdge();
        }
        return 0;
    }

    case WM_CAPTURECHANGED:
        m_leftButtonDown = false;
        m_dragging = false;
        m_annotationConsumingDrag = false;
        return 0;

    case WM_LBUTTONDBLCLK: {
        POINT clientPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (m_inPlaceOcr.IsActive()) {
            const InPlaceOcrDisplayTransform tx = CurrentOcrDisplayTransform();
            if (m_inPlaceOcr.IsPointOverText(clientPt, tx) &&
                m_inPlaceOcr.OnLButtonDown(clientPt, tx, false)) {
                if (m_inPlaceOcr.IsDragging()) {
                    SetCapture(hwnd);
                    m_leftButtonDown = true;
                }
                return 0;
            }
        }
        if (m_annotationEditActive && m_annotationCtrl &&
            m_annotationCtrl->HandleLButtonDblClk(ClientPointToCanvas(clientPt))) {
            return 0;
        }
        PerformDoubleClickAction();
        return 0;
    }

    case WM_MBUTTONUP:
        PerformMiddleClickAction();
        return 0;

    case WM_RBUTTONUP: {
        POINT clientPt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (m_annotationEditActive && m_annotationCtrl &&
            m_annotationCtrl->HandleRButtonUp(ClientPointToCanvas(clientPt))) {
            return 0;
        }
        POINT screenPt = clientPt;
        ClientToScreen(hwnd, &screenPt);
        HandleContextMenu(screenPt);
        return 0;
    }

    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const bool ctrl = (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0 || (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GET_KEYSTATE_WPARAM(wParam) & MK_SHIFT) != 0 || (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (shift) {
            if ((delta > 0 && m_wheelOpacityAccum < 0) || (delta < 0 && m_wheelOpacityAccum > 0)) {
                m_wheelOpacityAccum = 0;
            }
            m_wheelOpacityAccum += delta;
            const int steps = m_wheelOpacityAccum / WHEEL_DELTA;
            if (steps != 0) {
                m_wheelOpacityAccum -= steps * WHEEL_DELTA;
                AdjustOpacity(steps * 5);
            }
            return 0;
        }
        m_wheelOpacityAccum = 0;
        if (m_state.locked) return 0;
        POINT ptScreen = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        const double nextZoom = PinNextWheelZoom(m_state.zoom, delta, ctrl);
        ApplyZoomAtCursor(nextZoom, ptScreen);
        return 0;
    }

    case WM_MOUSELEAVE:
        m_trackingMouseLeave = false;
        if (m_state.collapsedToEdge && m_state.edgeExpanded && !m_menuOpen && !m_annotationEditActive) {
            ScheduleEdgeCollapse();
        }
        return 0;

    case WM_TIMER:
        if (wParam == kPinAutoMosaicScanTimerId) {
            if (m_annotationCtrl && m_annotationCtrl->TickAutoMosaicScanAnimation()) {
                UpdateLayeredSurface();
                return 0;
            }
            KillTimer(hwnd, kPinAutoMosaicScanTimerId);
            return 0;
        }
        if (wParam == kPinEdgeCollapseTimerId) {
            CancelEdgeCollapseTimer();
            if (m_state.collapsedToEdge && m_state.edgeExpanded && !m_menuOpen && !m_dragging && !m_inPlaceOcr.IsActive() && !m_annotationEditActive) {
                POINT pt = {};
                GetCursorPos(&pt);
                RECT wr = {};
                GetWindowRect(hwnd, &wr);
                if (!PtInRect(&wr, pt)) {
                    m_state.edgeExpanded = false;
                    const UINT dpi = (std::max)(96u, GetDpiForWindow(hwnd));
                    const RECT stripRc = PinComputeTopEdgeCollapsedRect(
                        wr, MonitorWorkRectForWindow(), MulDiv(5, static_cast<int>(dpi), 96));
                    SetWindowPos(hwnd, nullptr, stripRc.left, stripRc.top,
                        stripRc.right - stripRc.left, stripRc.bottom - stripRc.top,
                        SWP_NOZORDER | SWP_NOACTIVATE);
                    UpdateLayeredSurface();
                }
            }
            return 0;
        }
        break;

    case WM_SYSKEYDOWN: {
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0 || (lParam & (1 << 29)) != 0;
        if (alt && wParam == VK_UP) {
            AdjustOpacity(10);
            return 0;
        }
        if (alt && wParam == VK_DOWN) {
            AdjustOpacity(-10);
            return 0;
        }
        break;
    }

    case WM_UNICHAR:
        if (wParam == UNICODE_NOCHAR) {
            return TRUE;
        }
        if (m_annotationEditActive && m_annotationCtrl && m_annotationCtrl->HandleChar(wParam)) {
            return 0;
        }
        break;

    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
        if (m_annotationEditActive && m_annotationCtrl && m_annotationCtrl->IsEditingText()) {
            UpdateAnnotationImePosition();
        }
        break;

    case WM_IME_CHAR:
        break;

    case WM_CHAR:
        if (m_annotationEditActive && m_annotationCtrl && m_annotationCtrl->HandleChar(wParam)) {
            return 0;
        }
        break;

    case WM_KEYDOWN: {
        const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool alt = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if (m_inPlaceOcr.IsActive() || m_inPlaceOcr.IsPending()) {
            if (wParam == VK_ESCAPE) {
                ClearInPlaceOcr();
                UpdateLayeredSurface();
                return 0;
            }
            if (m_inPlaceOcr.OnKeyDown(static_cast<unsigned int>(wParam), ctrl, shift, alt)) {
                return 0;
            }
        }
        if (m_annotationEditActive && m_annotationCtrl) {
            if (m_annotationCtrl->HandleKeyDown(wParam, ctrl, shift, alt)) {
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                SetAnnotationEditMode(false);
                return 0;
            }
        }
        if (ctrl && (wParam == 'C' || wParam == 'c')) {
            ExecuteMenuCommand(IDM_PIN_COPY);
            return 0;
        }
        if (ctrl && (wParam == '0' || wParam == VK_NUMPAD0)) {
            ResetZoomTo100();
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            CloseSelfOrNotifyLocked();
            return 0;
        }
        break;
    }

    case WM_DROPFILES: {
        HDROP hDrop = reinterpret_cast<HDROP>(wParam);
        if (hDrop) {
            const UINT len = DragQueryFileW(hDrop, 0, nullptr, 0);
            std::wstring path;
            if (len > 0 && len <= 32767) {
                path.resize(len + 1);
                const UINT copied = DragQueryFileW(hDrop, 0, path.data(), len + 1);
                path.resize(copied);
            }
            DragFinish(hDrop);
            if (!path.empty()) {
                ReplaceImageFromFileAsync(path);
            }
        }
        return 0;
    }

    case WM_NCDESTROY:
        CancelEdgeCollapseTimer();
        m_annotationEditActive = false;
        m_annotationToolbar.reset();
        m_restoringLayeredStyle = false;
        m_layeredRecoveryPosted = false;
        ClearInPlaceOcr();
        m_window = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
