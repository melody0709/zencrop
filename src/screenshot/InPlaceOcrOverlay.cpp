#include "screenshot/InPlaceOcrOverlay.h"

#include "core/GdiHandles.h"
#include "core/Language.h"
#include "screenshot/ScreenshotUtils.h"
#include "window/WindowCapturePrivacy.h"

#include <algorithm>
#include <cmath>
#include <gdiplus.h>
#include <mutex>
#include <windowsx.h>

namespace {

constexpr wchar_t kInPlaceBarClassName[] = L"ZenCrop.InPlaceOcrActionBar";
std::once_flag s_inPlaceBarClassReg;

int NormalizedQuarterTurns(int turns) {
    int r = turns % 4;
    if (r < 0) r += 4;
    return r;
}

bool HasEffectiveTransform(const InPlaceOcrDisplayTransform& tx) {
    return tx.imageWidth > 0 && tx.imageHeight > 0 &&
           tx.drawWidth > 0 && tx.drawHeight > 0;
}

void MapNormalizedForward(
    double nx,
    double ny,
    int quarterTurns,
    bool flipH,
    bool flipV,
    double& outX,
    double& outY)
{
    if (flipH) nx = 1.0 - nx;
    if (flipV) ny = 1.0 - ny;
    switch (quarterTurns) {
    case 1:
        outX = 1.0 - ny;
        outY = nx;
        break;
    case 2:
        outX = 1.0 - nx;
        outY = 1.0 - ny;
        break;
    case 3:
        outX = ny;
        outY = 1.0 - nx;
        break;
    case 0:
    default:
        outX = nx;
        outY = ny;
        break;
    }
}

void MapNormalizedInverse(
    double dx,
    double dy,
    int quarterTurns,
    bool flipH,
    bool flipV,
    double& outX,
    double& outY)
{
    double nx = dx;
    double ny = dy;
    switch (quarterTurns) {
    case 1:
        nx = dy;
        ny = 1.0 - dx;
        break;
    case 2:
        nx = 1.0 - dx;
        ny = 1.0 - dy;
        break;
    case 3:
        nx = 1.0 - dy;
        ny = dx;
        break;
    case 0:
    default:
        break;
    }
    if (flipH) nx = 1.0 - nx;
    if (flipV) ny = 1.0 - ny;
    outX = nx;
    outY = ny;
}

} // namespace

POINT InPlaceOcrClientToImagePoint(POINT localPt, const InPlaceOcrDisplayTransform& tx) {
    if (!HasEffectiveTransform(tx)) return {};
    const double dx = static_cast<double>(localPt.x - tx.drawLeft) / static_cast<double>(tx.drawWidth);
    const double dy = static_cast<double>(localPt.y - tx.drawTop) / static_cast<double>(tx.drawHeight);
    double nx = 0.0;
    double ny = 0.0;
    MapNormalizedInverse(dx, dy, NormalizedQuarterTurns(tx.rotationQuarterTurns), tx.flipH, tx.flipV, nx, ny);
    const int ix = (std::clamp)(static_cast<int>(std::lround(nx * tx.imageWidth)), 0, tx.imageWidth);
    const int iy = (std::clamp)(static_cast<int>(std::lround(ny * tx.imageHeight)), 0, tx.imageHeight);
    return { ix, iy };
}

RECT InPlaceOcrImageToClientRect(const RECT& imgRect, const InPlaceOcrDisplayTransform& tx) {
    if (!HasEffectiveTransform(tx)) return {};
    const int turns = NormalizedQuarterTurns(tx.rotationQuarterTurns);
    const double x0 = static_cast<double>(imgRect.left) / static_cast<double>(tx.imageWidth);
    const double y0 = static_cast<double>(imgRect.top) / static_cast<double>(tx.imageHeight);
    const double x1 = static_cast<double>(imgRect.right) / static_cast<double>(tx.imageWidth);
    const double y1 = static_cast<double>(imgRect.bottom) / static_cast<double>(tx.imageHeight);

    double ax = 0.0, ay = 0.0, bx = 0.0, by = 0.0;
    MapNormalizedForward(x0, y0, turns, tx.flipH, tx.flipV, ax, ay);
    MapNormalizedForward(x1, y1, turns, tx.flipH, tx.flipV, bx, by);
    if (ax > bx) std::swap(ax, bx);
    if (ay > by) std::swap(ay, by);

    const LONG left = tx.drawLeft + static_cast<LONG>(std::floor(ax * tx.drawWidth));
    const LONG top = tx.drawTop + static_cast<LONG>(std::floor(ay * tx.drawHeight));
    const LONG right = tx.drawLeft + static_cast<LONG>(std::ceil(bx * tx.drawWidth));
    const LONG bottom = tx.drawTop + static_cast<LONG>(std::ceil(by * tx.drawHeight));
    return { left, top, (std::max)(left + 1, right), (std::max)(top + 1, bottom) };
}

InPlaceOcrOverlay::~InPlaceOcrOverlay() {
    Deactivate(false);
}

void InPlaceOcrOverlay::SetCallbacks(
    std::function<void()> onInvalidate,
    std::function<void(const std::wstring&)> onCopiedToast,
    std::function<void(const std::wstring&, const RECT&)> onTranslateText,
    std::function<void()> onClosed)
{
    m_onInvalidate = std::move(onInvalidate);
    m_onCopiedToast = std::move(onCopiedToast);
    m_onTranslateText = std::move(onTranslateText);
    m_onClosed = std::move(onClosed);
}

bool InPlaceOcrOverlay::AcceptResult(uint64_t requestId) {
    if (!m_requestPending || requestId != m_requestId) return false;
    m_requestPending = false;
    return true;
}

void InPlaceOcrOverlay::Activate(HWND ownerWindow, const RECT& anchorScreenRect, OcrOutput output) {
    Deactivate(false);
    m_ownerWindow = ownerWindow;
    m_anchorScreenRect = anchorScreenRect;
    m_lastClickTick = 0;
    m_clickStreak = 0;

    int imgW = output.rasterWidth;
    int imgH = output.rasterHeight;
    if (imgW <= 0 || imgH <= 0) {
        imgW = (std::max)(1L, anchorScreenRect.right - anchorScreenRect.left);
        imgH = (std::max)(1L, anchorScreenRect.bottom - anchorScreenRect.top);
    }
    m_model.SetLines(std::move(output.textLines), imgW, imgH, output.text);
    m_active = !m_model.IsEmpty();
    if (m_active) {
        CreateActionBar();
    }
    if (m_onInvalidate) m_onInvalidate();
}

void InPlaceOcrOverlay::Deactivate(bool notifyClosed) {
    m_requestPending = false;
    const bool wasActive = m_active;
    m_active = false;
    m_model.Reset();
    m_lastClickTick = 0;
    m_clickStreak = 0;
    m_barHoverIndex = -1;
    DestroyActionBar();
    if (wasActive && m_onInvalidate) m_onInvalidate();
    if (notifyClosed && wasActive && m_onClosed) m_onClosed();
}

void InPlaceOcrOverlay::UpdateAnchorRect(const RECT& anchorScreenRect) {
    m_anchorScreenRect = anchorScreenRect;
    if (m_active) {
        RepositionActionBar();
    }
}

void InPlaceOcrOverlay::SetPreserveLineBreaks(bool preserve) {
    m_preserveLineBreaks = preserve;
    if (m_active && m_barHwnd && IsWindow(m_barHwnd)) {
        RebuildActionBarButtons();
        RepositionActionBar();
        InvalidateRect(m_barHwnd, nullptr, TRUE);
    }
}

bool InPlaceOcrOverlay::OnLButtonDown(POINT localPt, const InPlaceOcrDisplayTransform& tx, bool extendSelection) {
    if (!m_active || !HasEffectiveTransform(tx)) return false;
    const RECT displayRc = { tx.drawLeft, tx.drawTop, tx.drawLeft + tx.drawWidth, tx.drawTop + tx.drawHeight };
    if (!PtInRect(&displayRc, localPt)) {
        return false;
    }

    const DWORD now = GetTickCount();
    const DWORD dblTime = GetDoubleClickTime();
    const int tolX = (std::max)(4, GetSystemMetrics(SM_CXDOUBLECLK) / 2);
    const int tolY = (std::max)(4, GetSystemMetrics(SM_CYDOUBLECLK) / 2);
    if (!extendSelection &&
        m_lastClickTick != 0 &&
        (now - m_lastClickTick) <= dblTime &&
        std::abs(localPt.x - m_lastClickLocalPt.x) <= tolX &&
        std::abs(localPt.y - m_lastClickLocalPt.y) <= tolY) {
        ++m_clickStreak;
    } else {
        m_clickStreak = 1;
    }
    m_lastClickTick = now;
    m_lastClickLocalPt = localPt;

    const POINT imgPt = InPlaceOcrClientToImagePoint(localPt, tx);
    if (m_clickStreak >= 3) {
        m_model.TripleClickAt(imgPt.x, imgPt.y);
        m_clickStreak = 0;
    } else if (m_clickStreak == 2) {
        m_model.DoubleClickAt(imgPt.x, imgPt.y);
    } else {
        m_model.BeginDrag(imgPt.x, imgPt.y, extendSelection);
    }
    if (m_onInvalidate) m_onInvalidate();
    return true;
}

bool InPlaceOcrOverlay::OnMouseMove(POINT localPt, const InPlaceOcrDisplayTransform& tx) {
    if (!m_active || !m_model.IsDragging()) return false;
    const POINT imgPt = InPlaceOcrClientToImagePoint(localPt, tx);
    m_model.UpdateDrag(imgPt.x, imgPt.y);
    if (m_onInvalidate) m_onInvalidate();
    return true;
}

bool InPlaceOcrOverlay::OnLButtonUp(POINT localPt, const InPlaceOcrDisplayTransform& tx) {
    if (!m_active || !m_model.IsDragging()) return false;
    const POINT imgPt = InPlaceOcrClientToImagePoint(localPt, tx);
    m_model.UpdateDrag(imgPt.x, imgPt.y);
    m_model.EndDrag();
    if (m_onInvalidate) m_onInvalidate();
    return true;
}

bool InPlaceOcrOverlay::OnKeyDown(unsigned int vk, bool ctrl, bool /*shift*/, bool alt) {
    if (!m_active) return false;
    if (vk == VK_ESCAPE && !ctrl && !alt) {
        Deactivate(true);
        return true;
    }
    if (ctrl && !alt && vk == 'A') {
        m_model.SelectAll();
        if (m_onInvalidate) m_onInvalidate();
        return true;
    }
    if (ctrl && !alt && vk == 'C') {
        CopySelectionToClipboard();
        return true;
    }
    return false;
}

bool InPlaceOcrOverlay::IsPointOverText(POINT localPt, const InPlaceOcrDisplayTransform& tx) const {
    if (!m_active || !HasEffectiveTransform(tx)) return false;
    const RECT displayRc = { tx.drawLeft, tx.drawTop, tx.drawLeft + tx.drawWidth, tx.drawTop + tx.drawHeight };
    if (!PtInRect(&displayRc, localPt)) return false;
    const POINT imgPt = InPlaceOcrClientToImagePoint(localPt, tx);
    return m_model.IsPointOverText(imgPt.x, imgPt.y);
}

std::wstring InPlaceOcrOverlay::SelectedOrAllText() const {
    if (m_model.HasSelection()) {
        return m_model.GetSelectedText(m_preserveLineBreaks);
    }
    return m_model.GetAllText(m_preserveLineBreaks);
}

void InPlaceOcrOverlay::PaintOnBuffer(
    DWORD* pixels,
    int bitmapWidth,
    int bitmapHeight,
    const InPlaceOcrDisplayTransform& tx) const
{
    if (!m_active || !pixels || bitmapWidth <= 0 || bitmapHeight <= 0 || !HasEffectiveTransform(tx)) {
        return;
    }

    Gdiplus::Bitmap surface(
        bitmapWidth,
        bitmapHeight,
        bitmapWidth * static_cast<INT>(sizeof(DWORD)),
        PixelFormat32bppPARGB,
        reinterpret_cast<BYTE*>(pixels));
    Gdiplus::Graphics graphics(&surface);
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeNone);

    // Faint text-line affordance so user sees interactive text zones.
    Gdiplus::SolidBrush lineHintFill(Gdiplus::Color(22, 59, 130, 246));
    Gdiplus::Pen lineHintBorder(Gdiplus::Color(70, 96, 165, 250), 1.0f);
    for (const auto& line : m_model.Lines()) {
        const RECT rc = InPlaceOcrImageToClientRect(line.bounds, tx);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) continue;
        Gdiplus::Rect gr(rc.left, rc.top, w, h);
        graphics.FillRectangle(&lineHintFill, gr);
        graphics.DrawRectangle(&lineHintBorder, gr);
    }

    // Active drag/word/line highlight boxes.
    Gdiplus::SolidBrush selectFill(Gdiplus::Color(115, 37, 99, 235));
    Gdiplus::Pen selectBorder(Gdiplus::Color(210, 147, 197, 253), 1.0f);
    for (const RECT& imgSel : m_model.GetSelectionHighlightRects()) {
        const RECT rc = InPlaceOcrImageToClientRect(imgSel, tx);
        const int w = rc.right - rc.left;
        const int h = rc.bottom - rc.top;
        if (w <= 0 || h <= 0) continue;
        Gdiplus::Rect gr(rc.left, rc.top, w, h);
        graphics.FillRectangle(&selectFill, gr);
        graphics.DrawRectangle(&selectBorder, gr);
    }
    graphics.Flush(Gdiplus::FlushIntentionFlush);
}

void InPlaceOcrOverlay::CopySelectionToClipboard() {
    const std::wstring text = SelectedOrAllText();
    if (text.empty()) return;
    if (Screenshot::CopyTextToClipboard(m_ownerWindow, text) && m_onCopiedToast) {
        m_onCopiedToast(S::IsChinese() ? L"\u5df2\u590d\u5236\u9009\u4e2d\u6587\u5b57" : L"Selected text copied");
    }
}

void InPlaceOcrOverlay::ExecuteBarCommand(BarCommand cmd) {
    switch (cmd) {
    case BarCommand::Copy:
        CopySelectionToClipboard();
        break;
    case BarCommand::SelectAll:
        m_model.SelectAll();
        if (m_onInvalidate) m_onInvalidate();
        break;
    case BarCommand::ToggleLineBreaks:
        SetPreserveLineBreaks(!m_preserveLineBreaks);
        break;
    case BarCommand::Translate: {
        const std::wstring text = SelectedOrAllText();
        if (!text.empty() && m_onTranslateText) {
            m_onTranslateText(text, m_anchorScreenRect);
        }
        break;
    }
    case BarCommand::Close:
        Deactivate(true);
        break;
    }
}

void InPlaceOcrOverlay::RebuildActionBarButtons() {
    m_barButtons.clear();
    const bool zh = S::IsChinese();
    const UINT dpi = m_ownerWindow && IsWindow(m_ownerWindow) ? (std::max)(96u, GetDpiForWindow(m_ownerWindow)) : 96u;
    const auto S = [dpi](int px) { return MulDiv(px, static_cast<int>(dpi), 96); };

    struct ItemSpec {
        BarCommand cmd;
        const wchar_t* label;
        int minWidth;
    };
    const ItemSpec specs[] = {
        { BarCommand::Copy, zh ? L"\u590d\u5236" : L"Copy", S(58) },
        { BarCommand::SelectAll, zh ? L"\u5168\u9009" : L"All", S(48) },
        { BarCommand::ToggleLineBreaks,
          m_preserveLineBreaks ? (zh ? L"\u4fdd\u7559\u6362\u884c" : L"Keep lines") : (zh ? L"\u5408\u5e76\u6bb5\u843d" : L"Merge"),
          S(78) },
        { BarCommand::Translate, zh ? L"\u7ffb\u8bd1" : L"Translate", S(64) },
        { BarCommand::Close, zh ? L"\u9000\u51fa" : L"Close", S(54) },
    };

    zencrop::ScopedWindowDC screenDc(nullptr, GetDC(nullptr));
    zencrop::ScopedDC memDc(CreateCompatibleDC(screenDc.get()));
    zencrop::ScopedHFONT font(CreateFontW(-S(12), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
    zencrop::ScopedSelectObject oldFont(memDc.get(), font.get());

    const int padX = S(6);
    const int padY = S(6);
    const int btnGap = S(4);
    const int btnH = S(26);
    int x = padX;
    for (const auto& spec : specs) {
        SIZE sz = {};
        GetTextExtentPoint32W(memDc.get(), spec.label, static_cast<int>(wcslen(spec.label)), &sz);
        const int w = (std::max)(spec.minWidth, static_cast<int>(sz.cx) + S(18));
        m_barButtons.push_back({ spec.cmd, { x, padY, x + w, padY + btnH }, spec.label });
        x += w + btnGap;
    }
    m_barWidth = x - btnGap + padX;
    m_barHeight = btnH + padY * 2;
}

void InPlaceOcrOverlay::CreateActionBar() {
    DestroyActionBar();
    std::call_once(s_inPlaceBarClassReg, []() {
        WNDCLASSEXW wcex = { sizeof(wcex) };
        wcex.style = CS_HREDRAW | CS_VREDRAW;
        wcex.lpfnWndProc = BarWndProc;
        wcex.hInstance = GetModuleHandleW(nullptr);
        wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wcex.hbrBackground = nullptr;
        wcex.lpszClassName = kInPlaceBarClassName;
        RegisterClassExW(&wcex);
    });

    RebuildActionBarButtons();
    m_barHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kInPlaceBarClassName,
        L"",
        WS_POPUP,
        0, 0, m_barWidth, m_barHeight,
        m_ownerWindow,
        nullptr,
        GetModuleHandleW(nullptr),
        this);
    if (m_barHwnd) {
        SetWindowExcludeFromCapture(m_barHwnd, true);
        RepositionActionBar();
        ShowWindow(m_barHwnd, SW_SHOWNOACTIVATE);
    }
}

void InPlaceOcrOverlay::DestroyActionBar() {
    if (m_barHwnd && IsWindow(m_barHwnd)) {
        HWND h = m_barHwnd;
        m_barHwnd = nullptr;
        DestroyWindow(h);
    }
    m_barHwnd = nullptr;
    m_barButtons.clear();
}

void InPlaceOcrOverlay::RepositionActionBar() {
    if (!m_barHwnd || !IsWindow(m_barHwnd)) return;
    const UINT dpi = m_ownerWindow && IsWindow(m_ownerWindow) ? (std::max)(96u, GetDpiForWindow(m_ownerWindow)) : 96u;
    const int gap = MulDiv(8, static_cast<int>(dpi), 96);

    POINT center = {
        (m_anchorScreenRect.left + m_anchorScreenRect.right) / 2,
        (m_anchorScreenRect.top + m_anchorScreenRect.bottom) / 2
    };
    HMONITOR mon = MonitorFromPoint(center, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (GetMonitorInfoW(mon, &mi)) {
        work = mi.rcWork;
    }

    int x = (m_anchorScreenRect.left + m_anchorScreenRect.right - m_barWidth) / 2;
    int y = m_anchorScreenRect.top - m_barHeight - gap;
    if (y < work.top + gap) {
        y = m_anchorScreenRect.bottom + gap;
    }
    if (y + m_barHeight > work.bottom - gap) {
        y = (std::max)(static_cast<int>(work.top) + gap, static_cast<int>(m_anchorScreenRect.top) + gap);
    }
    x = (std::clamp)(x, static_cast<int>(work.left) + gap, (std::max)(static_cast<int>(work.left) + gap, static_cast<int>(work.right) - m_barWidth - gap));
    SetWindowPos(m_barHwnd, HWND_TOPMOST, x, y, m_barWidth, m_barHeight, SWP_NOACTIVATE);
}

void InPlaceOcrOverlay::PaintActionBar(HWND hwnd) {
    PAINTSTRUCT ps = {};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w > 0 && h > 0) {
        Gdiplus::Bitmap back(w, h, PixelFormat32bppARGB);
        Gdiplus::Graphics g(&back);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::SolidBrush bgBrush(Gdiplus::Color(255, 24, 24, 27));
        g.FillRectangle(&bgBrush, 0, 0, w, h);
        Gdiplus::Pen borderPen(Gdiplus::Color(255, 63, 63, 70), 1.0f);
        g.DrawRectangle(&borderPen, 0, 0, w - 1, h - 1);

        const UINT dpi = m_ownerWindow && IsWindow(m_ownerWindow) ? (std::max)(96u, GetDpiForWindow(m_ownerWindow)) : 96u;
        const Gdiplus::REAL fontSize = static_cast<Gdiplus::REAL>(MulDiv(12, static_cast<int>(dpi), 96));
        Gdiplus::FontFamily segoe(L"Segoe UI");
        const Gdiplus::FontFamily* family = segoe.IsAvailable() ? &segoe : Gdiplus::FontFamily::GenericSansSerif();
        Gdiplus::Font font(family, fontSize, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
        fmt.SetAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

        for (size_t i = 0; i < m_barButtons.size(); ++i) {
            const auto& btn = m_barButtons[i];
            const bool hovered = (static_cast<int>(i) == m_barHoverIndex);
            const bool primary = (btn.cmd == BarCommand::Copy);
            Gdiplus::Color btnColor = primary
                ? (hovered ? Gdiplus::Color(255, 37, 99, 235) : Gdiplus::Color(255, 59, 130, 246))
                : (hovered ? Gdiplus::Color(255, 63, 63, 70) : Gdiplus::Color(255, 39, 39, 42));
            Gdiplus::SolidBrush btnBrush(btnColor);
            Gdiplus::Rect br(btn.rect.left, btn.rect.top, btn.rect.right - btn.rect.left, btn.rect.bottom - btn.rect.top);
            g.FillRectangle(&btnBrush, br);

            Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 250, 250, 250));
            Gdiplus::RectF tr(
                static_cast<Gdiplus::REAL>(br.X),
                static_cast<Gdiplus::REAL>(br.Y),
                static_cast<Gdiplus::REAL>(br.Width),
                static_cast<Gdiplus::REAL>(br.Height));
            g.DrawString(btn.label.c_str(), -1, &font, tr, &fmt, &textBrush);
        }

        Gdiplus::Graphics screenG(hdc);
        screenG.DrawImage(&back, 0, 0);
    }
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK InPlaceOcrOverlay::BarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    InPlaceOcrOverlay* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<InPlaceOcrOverlay*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<InPlaceOcrOverlay*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->BarMessageHandler(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT InPlaceOcrOverlay::BarMessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        PaintActionBar(hwnd);
        return 0;
    case WM_MOUSEMOVE: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        int hit = -1;
        for (size_t i = 0; i < m_barButtons.size(); ++i) {
            if (PtInRect(&m_barButtons[i].rect, pt)) {
                hit = static_cast<int>(i);
                break;
            }
        }
        if (hit != m_barHoverIndex) {
            m_barHoverIndex = hit;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        TRACKMOUSEEVENT tme = { sizeof(tme), TME_LEAVE, hwnd, 0 };
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE:
        if (m_barHoverIndex != -1) {
            m_barHoverIndex = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONUP: {
        POINT pt = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        for (const auto& btn : m_barButtons) {
            if (PtInRect(&btn.rect, pt)) {
                ExecuteBarCommand(btn.cmd);
                break;
            }
        }
        return 0;
    }
    case WM_NCDESTROY:
        if (m_barHwnd == hwnd) {
            m_barHwnd = nullptr;
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
