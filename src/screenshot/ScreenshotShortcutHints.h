#pragma once

#include <windows.h>
#include <span>
#include <vector>

enum class ScreenshotHintStage {
    Hidden,
    Hover,
    DragCreate,
    Adjust,
    AdjustTool,
    InPlaceOcr,
};

enum class ScreenshotHintDoubleClickAction {
    None,
    ConfirmCopy,
    ConfirmPin,
    ConfirmOcr,
};

struct ScreenshotHintContext {
    ScreenshotHintStage stage = ScreenshotHintStage::Hidden;
    bool hasHoveredWindow = false;
    bool hasSmartRect = false;
    bool browserFallback = false;
    bool colorPickerEnabled = false;
    bool colorPickerUserEnabled = true;
    bool colorPickerShowCoord = true;
    bool annotationSelected = false;
    bool drawingBrokenLinePath = false;
    bool keepAspectRatio = false;
    ScreenshotHintDoubleClickAction doubleClickAction = ScreenshotHintDoubleClickAction::ConfirmCopy;
    bool undoRedoShortcutEnabled = false;
    bool hasLastSelection = false;

    bool operator==(const ScreenshotHintContext&) const = default;
};

struct ScreenshotHintRow {
    const wchar_t* label = L"";
    std::vector<const wchar_t*> chips;
};

struct ScreenshotHintMetrics {
    int margin = 16;
    int paddingX = 16;
    int paddingY = 12;
    int radius = 10;
    int shadowRadius = 8;
    int rowGap = 8;
    int lineHeight = 24;
    int labelChipGap = 14;
    int chipPadX = 8;
    int chipPadY = 2;
    int chipGap = 6;
    int chipRadius = 5;
    int chipBorder = 0;
    int footerHeight = 28;
};

enum class ScreenshotHintAnchorCorner {
    BottomLeft = 0,
    BottomRight = 1,
    TopLeft = 2,
    TopRight = 3,
};

struct ScreenshotHintPlacementResult {
    ScreenshotHintAnchorCorner corner = ScreenshotHintAnchorCorner::BottomLeft;
    RECT panelRect = {};
    RECT dirtyRect = {};
    bool visible = false;
};

ScreenshotHintMetrics ScreenshotHintMetricsForDpi(int dpi);
std::vector<ScreenshotHintRow> ScreenshotBuildHintRows(const ScreenshotHintContext& context);
const wchar_t* ScreenshotHintFooterText();
int ScreenshotHintMaxVisibleRows(int availableHeightPx, const ScreenshotHintMetrics& metrics);
RECT ScreenshotHintPanelRectLocal(const RECT& workAreaLocal, int panelWidth, int panelHeight, int marginPx);
RECT ScreenshotHintPanelRectForCornerLocal(
    const RECT& workAreaLocal,
    int panelWidth,
    int panelHeight,
    int marginPx,
    ScreenshotHintAnchorCorner corner);
bool ScreenshotHintAreaIsObscured(
    const RECT& hintDirtyLocal,
    const RECT& hintPanelLocal,
    const RECT& selectionLocal,
    std::span<const RECT> toolbarAvoidRectsLocal,
    POINT cursorLocal);
ScreenshotHintPlacementResult ScreenshotResolveHintPlacementLocal(
    const RECT& workAreaLocal,
    const RECT& bitmapBoundsLocal,
    int panelWidth,
    int panelHeight,
    const ScreenshotHintMetrics& metrics,
    const RECT& selectionLocal,
    std::span<const RECT> toolbarAvoidRectsLocal,
    POINT cursorLocal,
    ScreenshotHintAnchorCorner previousCorner,
    bool wasVisible,
    int hysteresisMarginPx = 12);

RECT ScreenshotCalcToastRectLocal(
    int bitmapWidth,
    int bitmapHeight,
    int textWidthPx,
    int textHeightPx,
    int padX,
    int padY,
    int bottomOffsetPx);
