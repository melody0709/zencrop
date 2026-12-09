#include "HoverMagnifierWidget.h"
#include "ScreenshotColorFormat.h"
#include "ScreenshotColorPickerPolicy.h"
#include "ScreenshotImageUtils.h"
#include "ScreenshotPixelUtils.h"
#include "ScreenshotUtils.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <format>
#include <gdiplus.h>
#include "core/WideColorUtils.h"
#include "core/GdiHandles.h"
#include "core/Language.h"

namespace {
const wchar_t* kHoverMagnifierWindowClass = L"ZenCrop.HoverMagnifierWindow";

LRESULT CALLBACK HoverMagnifierWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void RegisterHoverMagnifierWindowClass() {
    WNDCLASSEXW wc = { sizeof(wc) };
    wc.lpfnWndProc = HoverMagnifierWndProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHoverMagnifierWindowClass;
    RegisterClassExW(&wc);
}

void BuildRoundedRectPath(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& r, float radius) {
    const float maxR = (std::min)(r.Width, r.Height) * 0.5f;
    const float rad = (std::min)(radius, maxR);
    if (rad <= 0.5f) {
        path.AddRectangle(r);
        return;
    }
    const float d = rad * 2.0f;
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

} // namespace

HoverMagnifierWidget::~HoverMagnifierWidget() {
    DestroyLayeredWindow();
}

void HoverMagnifierWidget::SetPower(int power) {
    const int clamped = (std::min)((std::max)(power, 1), 100);
    if (clamped != m_power) {
        m_power = clamped;
        m_previewDirty = true;
    }
}

void HoverMagnifierWidget::SetFormatIndex(int index) {
    m_formatIndex = (std::min)((std::max)(index, 0), kHoverColorFormatCount - 1);
}

void HoverMagnifierWidget::SetShowCoord(bool show) {
    m_showCoord = show;
}

void HoverMagnifierWidget::SetRelativeCoord(bool relative) {
    m_relativeCoord = relative;
}

void HoverMagnifierWidget::SetDpi(int dpi) {
    m_dpi = (std::min)((std::max)(dpi, 96), 480);
}

void HoverMagnifierWidget::PrepareLayeredWindow(HWND owner) {
    if (!owner || !IsWindow(owner)) {
        return;
    }
    const int w = SurfaceWidth();
    const int h = SurfaceHeight();
    if (w <= 0 || h <= 0) {
        return;
    }
    if (!EnsureLayeredWindow(owner) || !EnsureLayeredBitmap(w, h)) {
        return;
    }
    if (!m_layeredShown && m_layeredPixels) {
        std::memset(m_layeredPixels, 0, static_cast<size_t>(w) * static_cast<size_t>(h) * sizeof(DWORD));
    }
}

void HoverMagnifierWidget::SetVisible(bool visible) {
    m_visible = visible;
    if (!visible) {
        HideLayeredWindow();
    }
}

bool HoverMagnifierWidget::IsVisible() const {
    return m_visible;
}

void HoverMagnifierWidget::ClearSample() {
    m_hasColor = false;
    m_gridValid = false;
    m_previewDirty = true;
}

bool HoverMagnifierWidget::HasColor() const {
    return m_hasColor;
}

int HoverMagnifierWidget::Scale(int logicalValue) const {
    if (logicalValue <= 0) return 0;
    return (std::max)(1, MulDiv(logicalValue, m_dpi, 96));
}

int HoverMagnifierWidget::CardHeight() const {
    const int pad = Scale(kCardPadLogical);
    const int gap = Scale(kGapLogical);
    int h = pad + GridHeight();
    if (m_showCoord) {
        h += gap + Scale(kCoordRowLogical);
    }
    h += gap + Scale(kColorBarLogical);
    h += gap + Scale(kHintRowLogical);
    h += pad;
    return h;
}

void HoverMagnifierWidget::UpdateColorSample(POINT screenPt, const DWORD* pixels,
                                             int width, int height,
                                             RECT screenRect, RECT cropRect) {
    const bool pointChanged = !m_hasColor ||
        m_currentPoint.x != screenPt.x || m_currentPoint.y != screenPt.y;
    m_currentPoint = screenPt;
    m_cropRect = cropRect;

    if (pixels && width > 0 && height > 0) {
        int srcX = screenPt.x - screenRect.left;
        int srcY = screenPt.y - screenRect.top;
        srcX = (std::min)((std::max)(srcX, 0), width - 1);
        srcY = (std::min)((std::max)(srcY, 0), height - 1);
        const DWORD pixel = pixels[static_cast<size_t>(srcY) * width + srcX];
        const COLORREF nextColor = PixelToColorRefLocal(pixel);
        if (pointChanged || nextColor != m_currentColor) {
            m_previewDirty = true;
        }
        m_currentColor = nextColor;
        m_hasColor = true;
    } else {
        m_hasColor = false;
        m_gridValid = false;
        m_previewDirty = true;
    }
}

void HoverMagnifierWidget::UpdatePreview(const DWORD* pixels, int width, int height,
                                         RECT screenRect) {
    if (!m_hasColor || !pixels || width <= 0 || height <= 0) {
        return;
    }
    if (!m_previewDirty && m_gridValid) {
        return;
    }

    int srcX = m_currentPoint.x - screenRect.left;
    int srcY = m_currentPoint.y - screenRect.top;
    srcX = (std::min)((std::max)(srcX, 0), width - 1);
    srcY = (std::min)((std::max)(srcY, 0), height - 1);

    // Sample window scales inversely with power; Power=11 keeps 1:1 source-pixel sampling
    // across the preserved 15x9 grid.
    constexpr double kSampleScale = 11.0;
    const double sampleW = static_cast<double>(kGridCols) * kSampleScale / m_power;
    const double sampleH = static_cast<double>(kGridRows) * kSampleScale / m_power;
    for (int row = 0; row < kGridRows; row++) {
        for (int col = 0; col < kGridCols; col++) {
            const double fx = srcX + (col - (kGridCols - 1) / 2.0) * sampleW / kGridCols;
            const double fy = srcY + (row - (kGridRows - 1) / 2.0) * sampleH / kGridRows;
            int gx = static_cast<int>(std::lround(fx));
            int gy = static_cast<int>(std::lround(fy));
            gx = (std::min)((std::max)(gx, 0), width - 1);
            gy = (std::min)((std::max)(gy, 0), height - 1);
            const DWORD src = pixels[static_cast<size_t>(gy) * width + gx];
            m_gridSamples[row][col] = 0xFF000000u | (src & 0x00FFFFFFu);
        }
    }
    m_gridValid = true;
    m_previewDirty = false;
}

void HoverMagnifierWidget::OnMouseMove(POINT screenPt, const DWORD* pixels,
                                       int width, int height,
                                       RECT screenRect, RECT cropRect) {
    UpdateColorSample(screenPt, pixels, width, height, screenRect, cropRect);
    UpdatePreview(pixels, width, height, screenRect);
}

COLORREF HoverMagnifierWidget::CurrentColor() const {
    return m_currentColor;
}

std::wstring HoverMagnifierWidget::CurrentColorText() const {
    if (!m_hasColor) {
        return {};
    }
    return FormatHoverColorByIndex(
        m_currentColor, m_formatIndex, m_currentPoint, m_cropRect);
}

RECT HoverMagnifierWidget::LastCardScreenRect() const {
    if (!m_visible || !m_layeredShown) {
        return {};
    }
    return m_lastCardScreenRect;
}

void HoverMagnifierWidget::SwitchFormat() {
    m_formatIndex = GetNextHoverColorFormat(m_formatIndex);
}

bool HoverMagnifierWidget::CopyColor(HWND owner) const {
    const std::wstring text = CurrentColorText();
    if (text.empty()) return false;
    return Screenshot::CopyTextToClipboard(owner, text);
}

bool HoverMagnifierWidget::RenderLayeredWindow(HWND owner, RECT monitorBounds, RECT cropRect) {
    if (!m_visible) {
        HideLayeredWindow();
        return false;
    }

    const int surfW = SurfaceWidth();
    const int surfH = SurfaceHeight();
    if (surfW <= 0 || surfH <= 0) {
        HideLayeredWindow();
        return false;
    }

    if (!EnsureLayeredWindow(owner) || !EnsureLayeredBitmap(surfW, surfH)) {
        HideLayeredWindow();
        return false;
    }

    m_cropRect = cropRect;
    RenderCardSurface(m_layeredPixels, m_layeredWidth, m_layeredHeight);

    const int shadow = ShadowMargin();
    const int cardW = CardWidth();
    const int cardH = CardHeight();
    const POINT cardPos = ScreenshotComputeMagnifierPanelPos(
        m_currentPoint, cardW, cardH, Scale(kCursorGapLogical), monitorBounds);
    POINT origin = { cardPos.x - shadow, cardPos.y - shadow };

    zencrop::ScopedWindowDC hdcScreen(nullptr, GetDC(nullptr));
    if (!hdcScreen) return false;

    POINT ptSrc = { 0, 0 };
    SIZE sizeWnd = { surfW, surfH };
    BLENDFUNCTION blend = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    const BOOL ok = UpdateLayeredWindow(m_layeredWindow, hdcScreen.get(), &origin, &sizeWnd,
                                        m_layeredDc, &ptSrc, 0, &blend, ULW_ALPHA);
    if (!ok) {
        return false;
    }

    if (!m_layeredShown) {
        ShowWindow(m_layeredWindow, SW_SHOWNOACTIVATE);
        SetWindowPos(m_layeredWindow, HWND_TOPMOST, 0, 0, 0, 0,
                     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        m_layeredShown = true;
    }
    m_lastCardScreenRect = {
        cardPos.x,
        cardPos.y,
        cardPos.x + cardW,
        cardPos.y + cardH
    };

    return true;
}

void HoverMagnifierWidget::HideLayeredWindow() {
    if (m_layeredWindow) {
        ShowWindow(m_layeredWindow, SW_HIDE);
    }
    m_layeredShown = false;
    m_lastCardScreenRect = {};
}

void HoverMagnifierWidget::DestroyLayeredWindow() {
    m_visible = false;
    ClearSample();
    HideLayeredWindow();
    FreeLayeredBitmap();
    m_chromeCache.pixels.clear();
    m_chromeCache.pixels.shrink_to_fit();
    m_chromeCache.width = 0;
    m_chromeCache.height = 0;
    if (m_layeredWindow) {
        DestroyWindow(m_layeredWindow);
        m_layeredWindow = nullptr;
    }
    m_layeredShown = false;
}

bool HoverMagnifierWidget::EnsureLayeredWindow(HWND owner) {
    if (m_layeredWindow && IsWindow(m_layeredWindow)) {
        return true;
    }

    m_layeredWindow = nullptr;
    m_layeredShown = false;

    RegisterHoverMagnifierWindowClass();
    const DWORD exStyle = WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW |
        WS_EX_NOACTIVATE | WS_EX_TRANSPARENT;
    m_layeredWindow = CreateWindowExW(
        exStyle,
        kHoverMagnifierWindowClass,
        L"",
        WS_POPUP,
        0,
        0,
        SurfaceWidth(),
        SurfaceHeight(),
        owner,
        nullptr,
        GetModuleHandleW(nullptr),
        nullptr);
    return m_layeredWindow != nullptr;
}

bool HoverMagnifierWidget::EnsureLayeredBitmap(int width, int height) {
    if (m_layeredDc && m_layeredBitmap &&
        m_layeredWidth == width && m_layeredHeight == height && m_layeredPixels) {
        return true;
    }

    FreeLayeredBitmap();

    {
        zencrop::ScopedWindowDC hdcScreen(nullptr, GetDC(nullptr));
        if (!hdcScreen) return false;
        m_layeredDc = CreateCompatibleDC(hdcScreen.get());
    }
    if (!m_layeredDc) return false;

    BITMAPINFO bmi = {};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = width;
    bmi.bmiHeader.biHeight = -height;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    void* bits = nullptr;
    m_layeredBitmap = CreateDIBSection(m_layeredDc, &bmi, DIB_RGB_COLORS,
                                       &bits, nullptr, 0);
    if (!m_layeredBitmap || !bits) {
        FreeLayeredBitmap();
        return false;
    }

    m_layeredOldBitmap = static_cast<HBITMAP>(SelectObject(m_layeredDc, m_layeredBitmap));
    m_layeredPixels = reinterpret_cast<DWORD*>(bits);
    m_layeredWidth = width;
    m_layeredHeight = height;
    return true;
}

void HoverMagnifierWidget::FreeLayeredBitmap() {
    if (m_layeredDc) {
        if (m_layeredOldBitmap) {
            SelectObject(m_layeredDc, m_layeredOldBitmap);
            m_layeredOldBitmap = nullptr;
        }
        zencrop::ScopedHBITMAP bmp(m_layeredBitmap);
        m_layeredBitmap = nullptr;
        zencrop::ScopedDC dc(m_layeredDc);
        m_layeredDc = nullptr;
    }
    m_layeredPixels = nullptr;
    m_layeredWidth = 0;
    m_layeredHeight = 0;
}

std::wstring HoverMagnifierWidget::FormatCoordText() const {
    const bool hasSelection =
        m_cropRect.right > m_cropRect.left && m_cropRect.bottom > m_cropRect.top;
    if (m_relativeCoord && hasSelection) {
        const long relX = m_currentPoint.x - m_cropRect.left;
        const long relY = m_currentPoint.y - m_cropRect.top;
        return std::format(L"( {} , {} )  {}",
            relX, relY, S::IsChinese() ? L"\u76F8\u5BF9" : L"Rel");
    }
    return std::format(L"( {} , {} )",
        static_cast<long>(m_currentPoint.x), static_cast<long>(m_currentPoint.y));
}

void HoverMagnifierWidget::EnsureChromeSprite(int width, int height) const {
    const size_t expectedPixels = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (m_chromeCache.dpi == m_dpi &&
        m_chromeCache.showCoord == m_showCoord &&
        m_chromeCache.width == width &&
        m_chromeCache.height == height &&
        m_chromeCache.pixels.size() == expectedPixels) {
        return;
    }

    m_chromeCache.pixels.assign(expectedPixels, 0u);
    m_chromeCache.dpi = m_dpi;
    m_chromeCache.showCoord = m_showCoord;
    m_chromeCache.width = width;
    m_chromeCache.height = height;

    Gdiplus::Bitmap chromeBmp(
        width, height, width * 4, PixelFormat32bppPARGB,
        reinterpret_cast<BYTE*>(m_chromeCache.pixels.data()));
    Gdiplus::Graphics g(&chromeBmp);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

    const float shadow = static_cast<float>(ShadowMargin());
    const float cardW = static_cast<float>(CardWidth());
    const float cardH = static_cast<float>(CardHeight());
    const float cardR = static_cast<float>(Scale(kCardRadiusLogical));
    const Gdiplus::RectF cardRect(shadow, shadow, cardW, cardH);

    // 1. Soft multi-step drop shadow (cached once per DPI / showCoord).
    const int shadowSteps = (std::max)(2, ShadowMargin());
    const float shadowOffsetY = static_cast<float>((std::max)(1, Scale(2)));
    for (int step = shadowSteps; step >= 1; --step) {
        const float progress = static_cast<float>(shadowSteps - step + 1) /
                               static_cast<float>(shadowSteps);
        const BYTE alpha = static_cast<BYTE>(
            std::clamp(std::lround(32.0f * std::pow(progress, 1.55f)), 1L, 48L));
        const float expand = static_cast<float>(step);
        Gdiplus::RectF sRect(
            cardRect.X - expand,
            cardRect.Y - expand + shadowOffsetY,
            cardRect.Width + expand * 2.0f,
            cardRect.Height + expand * 2.0f);
        Gdiplus::GraphicsPath sPath;
        BuildRoundedRectPath(sPath, sRect, cardR + expand * 0.65f);
        Gdiplus::Pen sPen(Gdiplus::Color(alpha, 0, 0, 0), 1.25f);
        g.DrawPath(&sPen, &sPath);
    }

    // 2. Rounded deep-dark card background & crisp outer hairline border.
    Gdiplus::GraphicsPath cardPath;
    BuildRoundedRectPath(cardPath, cardRect, cardR);
    Gdiplus::SolidBrush cardBrush(Gdiplus::Color(248, 20, 21, 24));
    g.FillPath(&cardBrush, &cardPath);
    Gdiplus::Pen cardBorderPen(Gdiplus::Color(60, 255, 255, 255), 1.0f);
    g.DrawPath(&cardBorderPen, &cardPath);
}

void HoverMagnifierWidget::RenderCardSurface(DWORD* pixels, int width, int height) const {
    if (!pixels || width <= 0 || height <= 0) {
        return;
    }

    EnsureChromeSprite(width, height);
    std::memcpy(pixels, m_chromeCache.pixels.data(),
                static_cast<size_t>(width) * static_cast<size_t>(height) * sizeof(DWORD));

    Gdiplus::Bitmap surface(
        width, height, width * 4, PixelFormat32bppPARGB, reinterpret_cast<BYTE*>(pixels));
    Gdiplus::Graphics g(&surface);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
    g.SetCompositingMode(Gdiplus::CompositingModeSourceOver);

    const float shadow = static_cast<float>(ShadowMargin());
    const float cardW = static_cast<float>(CardWidth());
    const float cardH = static_cast<float>(CardHeight());
    const Gdiplus::RectF cardRect(shadow, shadow, cardW, cardH);

    // 3. Zoomed 15x9 pixel grid (nearest-neighbor into rounded clip rect, single grid pass).
    const float pad = static_cast<float>(Scale(kCardPadLogical));
    const int cellPx = CellSize();
    const float gridW = static_cast<float>(GridWidth());
    const float gridH = static_cast<float>(GridHeight());
    const Gdiplus::RectF gridRect(cardRect.X + pad, cardRect.Y + pad, gridW, gridH);
    const float gridR = static_cast<float>(Scale(kGridRadiusLogical));

    Gdiplus::GraphicsPath gridPath;
    BuildRoundedRectPath(gridPath, gridRect, gridR);
    {
        const Gdiplus::GraphicsState saved = g.Save();
        g.SetClip(&gridPath);

        if (m_gridValid) {
            Gdiplus::Bitmap sampleBmp(
                kGridCols, kGridRows, kGridCols * 4, PixelFormat32bppPARGB,
                reinterpret_cast<BYTE*>(const_cast<DWORD*>(&m_gridSamples[0][0])));
            g.SetInterpolationMode(Gdiplus::InterpolationModeNearestNeighbor);
            g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHalf);
            g.DrawImage(&sampleBmp, gridRect);
        } else {
            Gdiplus::SolidBrush fallbackBrush(Gdiplus::Color(255, 20, 21, 24));
            g.FillRectangle(&fallbackBrush, gridRect);
        }

        // ZenCrop signature translucent blue center-row / center-column highlight band
        // (leaves the center sampled pixel untouched so its true color stays visible).
        g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeDefault);
        const int centerCol = kGridCols / 2;
        const int centerRow = kGridRows / 2;
        const float cx = gridRect.X + static_cast<float>(centerCol * cellPx);
        const float cy = gridRect.Y + static_cast<float>(centerRow * cellPx);
        const float cSize = static_cast<float>(cellPx);

        Gdiplus::SolidBrush crossBandBrush(Gdiplus::Color(132, 106, 175, 255));
        g.FillRectangle(&crossBandBrush, gridRect.X, cy, cx - gridRect.X, cSize);
        g.FillRectangle(&crossBandBrush, cx + cSize, cy, (gridRect.X + gridW) - (cx + cSize), cSize);
        g.FillRectangle(&crossBandBrush, cx, gridRect.Y, cSize, cy - gridRect.Y);
        g.FillRectangle(&crossBandBrush, cx, cy + cSize, cSize, (gridRect.Y + gridH) - (cy + cSize));

        // Single clean grid overlay (1px lines between cells, drawn once over pixels + cross band).
        Gdiplus::Pen gridPen(Gdiplus::Color(120, 58, 58, 62), 1.0f);
        for (int col = 1; col < kGridCols; ++col) {
            const float x = gridRect.X + static_cast<float>(col * cellPx);
            g.DrawLine(&gridPen, x, gridRect.Y, x, gridRect.Y + gridH);
        }
        for (int row = 1; row < kGridRows; ++row) {
            const float y = gridRect.Y + static_cast<float>(row * cellPx);
            g.DrawLine(&gridPen, gridRect.X, y, gridRect.X + gridW, y);
        }

        // Symmetrical 1px pixel-aligned dual-ring center pixel frame:
        // outer dark sits right on the flanking cell gridlines; inner white sits 1px inside.
        Gdiplus::Pen outerPen(Gdiplus::Color(245, 16, 16, 18), 1.0f);
        Gdiplus::Pen innerPen(Gdiplus::Color(255, 255, 255, 255), 1.0f);
        g.DrawRectangle(&outerPen, cx, cy, cSize, cSize);
        if (cSize >= 4.0f) {
            g.DrawRectangle(&innerPen, cx + 1.0f, cy + 1.0f, cSize - 2.0f, cSize - 2.0f);
        }

        g.Restore(saved);
    }

    // Crisp subtle border around pixel preview.
    Gdiplus::Pen previewBorderPen(Gdiplus::Color(115, 210, 214, 222), 1.0f);
    g.DrawPath(&previewBorderPen, &gridPath);

    // 4. Text rows below preview.
    const float gap = static_cast<float>(Scale(kGapLogical));
    float cursorY = gridRect.Y + gridH + gap;

    Gdiplus::StringFormat centerFormat;
    centerFormat.SetAlignment(Gdiplus::StringAlignmentCenter);
    centerFormat.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    centerFormat.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    centerFormat.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

    Gdiplus::FontFamily yaHeiFamily(L"Microsoft YaHei UI");
    Gdiplus::FontFamily segoeFamily(L"Segoe UI");
    Gdiplus::FontFamily consolasFamily(L"Consolas");
    const Gdiplus::FontFamily* uiFamily = yaHeiFamily.IsAvailable()
        ? &yaHeiFamily
        : (segoeFamily.IsAvailable() ? &segoeFamily : Gdiplus::FontFamily::GenericSansSerif());
    const Gdiplus::FontFamily* monoFamily = consolasFamily.IsAvailable()
        ? &consolasFamily
        : uiFamily;

    // 4a. Collapsible coordinate row in vibrant green "( x , y )" style.
    if (m_showCoord) {
        const float coordH = static_cast<float>(Scale(kCoordRowLogical));
        const Gdiplus::RectF coordRect(gridRect.X, cursorY, gridW, coordH);
        const std::wstring coordText = FormatCoordText();
        Gdiplus::Font coordFont(uiFamily, static_cast<float>(Scale(12)),
                                Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush coordBrush(Gdiplus::Color(255, 86, 214, 90));
        g.DrawString(coordText.c_str(), -1, &coordFont, coordRect, &centerFormat, &coordBrush);
        cursorY += coordH + gap;
    }

    // 4b. Classic ZenCrop color row: crisp bordered square swatch + white color text, centered as a group.
    const float barH = static_cast<float>(Scale(kColorBarLogical));
    const BYTE cr = static_cast<BYTE>(WideUnpackR(static_cast<unsigned int>(m_currentColor)));
    const BYTE cg = static_cast<BYTE>(WideUnpackG(static_cast<unsigned int>(m_currentColor)));
    const BYTE cb = static_cast<BYTE>(WideUnpackB(static_cast<unsigned int>(m_currentColor)));

    if (m_hasColor) {
        const std::wstring colorText = FormatHoverColorByIndex(
            m_currentColor, m_formatIndex, m_currentPoint, m_cropRect);
        const float swatchSize = static_cast<float>(Scale(14));
        const float swatchGap = static_cast<float>(Scale(7));
        const float maxTextW = (std::max)(1.0f, gridW - swatchSize - swatchGap - static_cast<float>(Scale(4)));

        Gdiplus::StringFormat measureFmt(Gdiplus::StringFormat::GenericTypographic());
        measureFmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsMeasureTrailingSpaces);

        float fontPx = static_cast<float>(Scale(13));
        Gdiplus::RectF measuredBounds;
        {
            Gdiplus::Font probeFont(monoFamily, fontPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
            g.MeasureString(colorText.c_str(), -1, &probeFont, Gdiplus::PointF(0.0f, 0.0f), &measureFmt, &measuredBounds);
            if (measuredBounds.Width > maxTextW) {
                const float minFontPx = static_cast<float>(Scale(10));
                fontPx = (std::max)(minFontPx, fontPx * (maxTextW / measuredBounds.Width));
                Gdiplus::Font shrunkFont(monoFamily, fontPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
                g.MeasureString(colorText.c_str(), -1, &shrunkFont, Gdiplus::PointF(0.0f, 0.0f), &measureFmt, &measuredBounds);
            }
        }

        const float textW = (std::min)(measuredBounds.Width + static_cast<float>(Scale(2)), maxTextW);
        const float groupW = swatchSize + swatchGap + textW;
        const float groupX = gridRect.X + (std::max)(0.0f, (gridW - groupW) * 0.5f);
        const float swatchY = cursorY + (barH - swatchSize) * 0.5f;

        // Crisp square swatch with white inner border (ensures dark colors like #070708 stay clear).
        g.SetSmoothingMode(Gdiplus::SmoothingModeNone);
        const Gdiplus::RectF swatchRect(std::floor(groupX), std::floor(swatchY), swatchSize, swatchSize);
        Gdiplus::SolidBrush swatchBrush(Gdiplus::Color(255, cr, cg, cb));
        g.FillRectangle(&swatchBrush, swatchRect);
        Gdiplus::Pen swatchBorderPen(Gdiplus::Color(230, 240, 242, 246), 1.0f);
        g.DrawRectangle(&swatchBorderPen, swatchRect);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);

        Gdiplus::StringFormat leftCenterFmt;
        leftCenterFmt.SetAlignment(Gdiplus::StringAlignmentNear);
        leftCenterFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        leftCenterFmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
        leftCenterFmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);

        Gdiplus::Font colorFont(monoFamily, fontPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush colorTextBrush(Gdiplus::Color(255, 242, 244, 248));
        const Gdiplus::RectF textRect(
            swatchRect.X + swatchSize + swatchGap, cursorY,
            (std::max)(1.0f, gridRect.X + gridW - (swatchRect.X + swatchSize + swatchGap)), barH);
        g.DrawString(colorText.c_str(), -1, &colorFont, textRect, &leftCenterFmt, &colorTextBrush);
    }
    cursorY += barH + gap;

    // 4c. Compact bilingual shortcut hint strip.
    const float hintH = static_cast<float>(Scale(kHintRowLogical));
    const Gdiplus::RectF hintRect(gridRect.X, cursorY, gridW, hintH);
    const wchar_t* hintText = S::IsChinese()
        ? L"C \u590D\u5236 \u00B7 Shift \u5207\u683C\u5F0F"
        : L"C Copy \u00B7 Shift Format";
    Gdiplus::Font hintFont(uiFamily, static_cast<float>(Scale(11)),
                           Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::SolidBrush hintBrush(Gdiplus::Color(205, 168, 174, 184));
    g.DrawString(hintText, -1, &hintFont, hintRect, &centerFormat, &hintBrush);
}
