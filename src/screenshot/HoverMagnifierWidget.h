#pragma once
#include <windows.h>
#include <string>
#include <vector>

// HoverMagnifierWidget
//
// Floating color picker / pixel magnifier panel rendered into an owned layered
// tool window (32bpp PARGB, rounded card with soft shadow, uniform 15x9 pixel
// grid, adaptive center crosshair, collapsible global/relative coordinate row,
// full-width sampled color bar with automatic contrast text, and shortcut hint).
//
// Sampling is decoupled from preview rendering so hidden-outside-selection
// states can keep a 1px color sample fresh for 'C' copy without resampling the
// 15x9 grid, and format/coordinate toggles can repaint without resampling.
class HoverMagnifierWidget {
public:
    HoverMagnifierWidget() = default;
    ~HoverMagnifierWidget();

    // ---- Configuration (set by OverlayWindow from ScreenshotSettings) ----
    void SetPower(int power);
    void SetFormatIndex(int index);
    void SetShowCoord(bool show);
    void SetRelativeCoord(bool relative);
    // Set the current overlay DPI. Render and positioning use this value for
    // all logical-to-device pixel scaling.
    void SetDpi(int dpi);

    // ---- Visibility & Lifecycle ----
    void PrepareLayeredWindow(HWND owner);
    void SetVisible(bool visible);
    bool IsVisible() const;
    void ClearSample();
    bool HasColor() const;

    // ---- State update ----
    // Update only the center 1px color sample (fast path for hidden background sampling).
    void UpdateColorSample(POINT screenPt, const DWORD* pixels, int width, int height,
                           RECT screenRect, RECT cropRect);

    // Rebuild the 15x9 zoomed pixel grid when dirty.
    void UpdatePreview(const DWORD* pixels, int width, int height, RECT screenRect);

    // Convenience: update both center sample and 15x9 preview grid.
    void OnMouseMove(POINT screenPt, const DWORD* pixels, int width, int height,
                     RECT screenRect, RECT cropRect);

    // ---- Rendering ----
    // Draws the panel into an owned layered tool window, positioned within
    // `monitorBounds` (the active monitor's rect) relative to `m_currentPoint`.
    bool RenderLayeredWindow(HWND owner, RECT monitorBounds, RECT cropRect);
    void HideLayeredWindow();
    void DestroyLayeredWindow();

    // ---- Actions ----
    // Copy current color to clipboard. Returns false if no color has been sampled.
    bool CopyColor(HWND owner) const;

    // Cycle to the next color format preset (0..3).
    void SwitchFormat();

    // Current sampled color (only meaningful when HasColor() is true).
    COLORREF CurrentColor() const;

    // Current formatted color string (empty when HasColor() is false).
    std::wstring CurrentColorText() const;

    // Screen-coordinate bounding rect of the visible card (empty when hidden).
    RECT LastCardScreenRect() const;

private:
    // Preserved 15x9 aspect ratio with uniform square cells at every DPI.
    static constexpr int kGridCols = 15;
    static constexpr int kGridRows = 9;

    static constexpr int kCellSizeLogical = 12;      // 15*12=180, 9*12=108
    static constexpr int kCardPadLogical = 5;
    static constexpr int kCardRadiusLogical = 8;
    static constexpr int kGridRadiusLogical = 5;
    static constexpr int kGapLogical = 4;
    static constexpr int kCoordRowLogical = 20;
    static constexpr int kColorBarLogical = 24;
    static constexpr int kHintRowLogical = 18;
    static constexpr int kShadowMarginLogical = 8;
    static constexpr int kCursorGapLogical = 16;

    bool m_visible = false;
    int m_power = 11;
    int m_formatIndex = 0;
    bool m_showCoord = true;
    bool m_relativeCoord = false;
    int m_dpi = 96;

    POINT m_currentPoint = {};        // screen coords
    COLORREF m_currentColor = RGB(0, 0, 0);
    bool m_hasColor = false;
    bool m_gridValid = false;
    bool m_previewDirty = true;
    RECT m_cropRect = {};

    HWND m_layeredWindow = nullptr;
    HDC m_layeredDc = nullptr;
    HBITMAP m_layeredBitmap = nullptr;
    HBITMAP m_layeredOldBitmap = nullptr;
    DWORD* m_layeredPixels = nullptr;
    int m_layeredWidth = 0;
    int m_layeredHeight = 0;
    bool m_layeredShown = false;

    // Pre-sampled 15x9 grid cache (opaque 0xFFRRGGBB pixels).
    DWORD m_gridSamples[kGridRows][kGridCols] = {};

    // Screen rect of the currently displayed card (for hint-panel avoidance).
    RECT m_lastCardScreenRect = {};

    // Static chrome cache (shadow + rounded dark card + borders), rebuilt only
    // when DPI, showCoord, or surface dimensions change.
    struct ChromeSpriteCache {
        int dpi = 0;
        bool showCoord = true;
        int width = 0;
        int height = 0;
        std::vector<DWORD> pixels;
    };
    mutable ChromeSpriteCache m_chromeCache;

    void EnsureChromeSprite(int width, int height) const;

    int Scale(int logicalValue) const;
    int CellSize() const { return Scale(kCellSizeLogical); }
    int GridWidth() const { return kGridCols * CellSize(); }
    int GridHeight() const { return kGridRows * CellSize(); }
    int CardWidth() const { return GridWidth() + Scale(kCardPadLogical) * 2; }
    int CardHeight() const;
    int ShadowMargin() const { return Scale(kShadowMarginLogical); }
    int SurfaceWidth() const { return CardWidth() + ShadowMargin() * 2; }
    int SurfaceHeight() const { return CardHeight() + ShadowMargin() * 2; }

    bool EnsureLayeredWindow(HWND owner);
    bool EnsureLayeredBitmap(int width, int height);
    void FreeLayeredBitmap();
    std::wstring FormatCoordText() const;
    void RenderCardSurface(DWORD* pixels, int width, int height) const;
};
