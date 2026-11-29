#pragma once

#include <windows.h>

enum class PinDoubleClickAction : int {
    Close = 0,
    EditAnnotations = 1,
    ResetZoom = 2,
};

enum class PinMiddleClickAction : int {
    ToggleThumbnail = 0,
    Close = 1,
    EditAnnotations = 2,
};

struct PinnedImageOptions {
    PinDoubleClickAction doubleClickAction = PinDoubleClickAction::Close;
    PinMiddleClickAction middleClickAction = PinMiddleClickAction::ToggleThumbnail;
    bool keepEditableAnnotations = true;
};

struct PinnedImageState {
    int imageWidth = 0;
    int imageHeight = 0;
    double zoom = 1.0;
    int opacityPercent = 100;
    int rotationQuarterTurns = 0; // 0, 1 (90 CW), 2 (180), 3 (270 CW)
    bool flipHorizontal = false;
    bool flipVertical = false;
    bool showBorderShadow = true;
    bool showCheckerboard = false;
    bool thumbnailMode = false;
    bool collapsedToEdge = false;
    bool edgeExpanded = false;
    bool locked = false;
    bool clickThrough = false;

    RECT restoreRectBeforeThumbnail = {};
    double restoreZoomBeforeThumbnail = 1.0;
    bool hasRestoreThumbnail = false;

    RECT restoreRectBeforeCollapse = {};
    bool hasRestoreCollapse = false;
};

int PinFrameMarginPx(const PinnedImageState& state, UINT dpi);
int PinEffectiveWidth(const PinnedImageState& state);
int PinEffectiveHeight(const PinnedImageState& state);
double PinClampZoom(double zoom);
double PinNextWheelZoom(double currentZoom, int wheelDelta, bool fineStep);
int PinAdjustOpacityPercent(int currentPercent, int deltaPercent);
BYTE PinOpacityAlphaByte(int opacityPercent);
SIZE PinComputeWindowSizeForZoom(const PinnedImageState& state, double zoom, int frameMargin);
RECT PinComputeCursorAnchoredZoomRect(
    const RECT& currentWindowRect,
    POINT cursorScreen,
    int oldMargin,
    int newMargin,
    double newZoom,
    const PinnedImageState& state);
RECT PinComputeTopEdgeCollapsedRect(
    const RECT& anchorWindowRect,
    const RECT& monitorWorkRect,
    int stripHeightPx);
RECT PinComputeExpandedFromEdgeRect(
    const RECT& stripRect,
    SIZE targetSize,
    const RECT& monitorWorkRect);
RECT PinComputeThumbnailRect(
    const RECT& anchorRect,
    int sidePx,
    const RECT& monitorWorkRect);
RECT PinComputeAspectSizedRect(
    const RECT& dragRect,
    WPARAM sizingEdge,
    int frameMargin,
    int effImgW,
    int effImgH,
    int minContentPx);
bool PinAllowEdgeResize(const PinnedImageState& state);
bool PinAllowMove(const PinnedImageState& state);
LRESULT PinHitTestWindow(
    const RECT& windowRect,
    POINT ptScreen,
    int gripPx,
    const PinnedImageState& state);
SIZE PinMinimumTrackSize(const PinnedImageState& state, UINT dpi);

void PinRotateLeft90(PinnedImageState& state);
void PinRotateRight90(PinnedImageState& state);
void PinFlipHorizontal(PinnedImageState& state);
void PinFlipVertical(PinnedImageState& state);
void PinResetTransform(PinnedImageState& state);

POINT PinMapClientToBaseImage(
    const PinnedImageState& state,
    int marginPx,
    int surfaceW,
    int surfaceH,
    POINT clientPt);
POINT PinMapBaseImageToClient(
    const PinnedImageState& state,
    int marginPx,
    int surfaceW,
    int surfaceH,
    POINT basePt);
RECT PinMapBaseRectToClientRect(
    const PinnedImageState& state,
    int marginPx,
    int surfaceW,
    int surfaceH,
    RECT baseRect);
