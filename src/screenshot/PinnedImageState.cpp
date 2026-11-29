#include "screenshot/PinnedImageState.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace {

constexpr std::array<double, 20> kPinZoomPresets = {
    0.10, 0.15, 0.20, 0.25, 0.33, 0.50, 0.67, 0.75, 0.80, 0.90,
    1.00, 1.10, 1.25, 1.50, 1.75, 2.00, 2.50, 3.00, 4.00, 5.00
};

int NormalizedQuarterTurnsLocal(int turns) {
    int r = turns % 4;
    if (r < 0) r += 4;
    return r;
}

} // namespace

int PinFrameMarginPx(const PinnedImageState& state, UINT dpi) {
    if (!state.showBorderShadow || state.thumbnailMode || (state.collapsedToEdge && !state.edgeExpanded)) {
        return 0;
    }
    const UINT safeDpi = dpi == 0 ? 96u : dpi;
    return (std::max)(4, MulDiv(6, static_cast<int>(safeDpi), 96));
}

int PinEffectiveWidth(const PinnedImageState& state) {
    if (state.imageWidth <= 0 || state.imageHeight <= 0) return 0;
    return (NormalizedQuarterTurnsLocal(state.rotationQuarterTurns) % 2) != 0
        ? state.imageHeight
        : state.imageWidth;
}

int PinEffectiveHeight(const PinnedImageState& state) {
    if (state.imageWidth <= 0 || state.imageHeight <= 0) return 0;
    return (NormalizedQuarterTurnsLocal(state.rotationQuarterTurns) % 2) != 0
        ? state.imageWidth
        : state.imageHeight;
}

double PinClampZoom(double zoom) {
    if (!std::isfinite(zoom)) return 1.0;
    return (std::clamp)(zoom, 0.10, 5.00);
}

double PinNextWheelZoom(double currentZoom, int wheelDelta, bool fineStep) {
    const double cur = PinClampZoom(currentZoom);
    if (wheelDelta == 0) return cur;

    int notches = 1;
    const int absDelta = std::abs(wheelDelta);
    if (absDelta >= WHEEL_DELTA) {
        notches = (std::min)(8, absDelta / WHEEL_DELTA);
    }
    const bool zoomIn = wheelDelta > 0;

    if (fineStep) {
        double next = cur;
        for (int i = 0; i < notches; ++i) {
            double step = 0.02;
            if (next < 0.50 - 1e-6) step = 0.01;
            else if (next >= 1.50 - 1e-6) step = 0.05;
            next = PinClampZoom(next + (zoomIn ? step : -step));
        }
        return std::round(next * 100.0) / 100.0;
    }

    double next = cur;
    for (int step = 0; step < notches; ++step) {
        if (zoomIn) {
            double found = kPinZoomPresets.back();
            for (double preset : kPinZoomPresets) {
                if (preset > next + 1e-4) {
                    found = preset;
                    break;
                }
            }
            next = found;
        } else {
            double found = kPinZoomPresets.front();
            for (auto it = kPinZoomPresets.rbegin(); it != kPinZoomPresets.rend(); ++it) {
                if (*it < next - 1e-4) {
                    found = *it;
                    break;
                }
            }
            next = found;
        }
    }
    return PinClampZoom(next);
}

int PinAdjustOpacityPercent(int currentPercent, int deltaPercent) {
    return (std::clamp)(currentPercent + deltaPercent, 10, 100);
}

BYTE PinOpacityAlphaByte(int opacityPercent) {
    const int clamped = (std::clamp)(opacityPercent, 10, 100);
    return static_cast<BYTE>((std::clamp)((clamped * 255 + 50) / 100, 25, 255));
}

SIZE PinComputeWindowSizeForZoom(const PinnedImageState& state, double zoom, int frameMargin) {
    const int effW = (std::max)(1, PinEffectiveWidth(state));
    const int effH = (std::max)(1, PinEffectiveHeight(state));
    const double z = PinClampZoom(zoom);
    const int drawW = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(effW) * z)));
    const int drawH = (std::max)(1, static_cast<int>(std::lround(static_cast<double>(effH) * z)));
    const int m = (std::max)(0, frameMargin);
    return { drawW + m * 2, drawH + m * 2 };
}

RECT PinComputeCursorAnchoredZoomRect(
    const RECT& currentWindowRect,
    POINT cursorScreen,
    int oldMargin,
    int newMargin,
    double newZoom,
    const PinnedImageState& state) {
    const int oldW = (std::max)(1, static_cast<int>(currentWindowRect.right - currentWindowRect.left));
    const int oldH = (std::max)(1, static_cast<int>(currentWindowRect.bottom - currentWindowRect.top));
    const int safeOldMargin = (std::max)(0, oldMargin);
    const int safeNewMargin = (std::max)(0, newMargin);

    const double oldContentX = static_cast<double>(currentWindowRect.left + safeOldMargin);
    const double oldContentY = static_cast<double>(currentWindowRect.top + safeOldMargin);
    const double oldContentW = static_cast<double>((std::max)(1, oldW - safeOldMargin * 2));
    const double oldContentH = static_cast<double>((std::max)(1, oldH - safeOldMargin * 2));

    const double fracX = (std::clamp)((static_cast<double>(cursorScreen.x) - oldContentX) / oldContentW, 0.0, 1.0);
    const double fracY = (std::clamp)((static_cast<double>(cursorScreen.y) - oldContentY) / oldContentH, 0.0, 1.0);

    const SIZE nextSize = PinComputeWindowSizeForZoom(state, newZoom, safeNewMargin);
    const double nextContentW = static_cast<double>((std::max)(1, static_cast<int>(nextSize.cx) - safeNewMargin * 2));
    const double nextContentH = static_cast<double>((std::max)(1, static_cast<int>(nextSize.cy) - safeNewMargin * 2));

    const LONG left = static_cast<LONG>(std::lround(static_cast<double>(cursorScreen.x) - fracX * nextContentW)) - safeNewMargin;
    const LONG top = static_cast<LONG>(std::lround(static_cast<double>(cursorScreen.y) - fracY * nextContentH)) - safeNewMargin;
    return { left, top, left + nextSize.cx, top + nextSize.cy };
}

RECT PinComputeTopEdgeCollapsedRect(
    const RECT& anchorWindowRect,
    const RECT& monitorWorkRect,
    int stripHeightPx) {
    const int stripH = (std::max)(4, stripHeightPx);
    const int workW = (std::max)(48, static_cast<int>(monitorWorkRect.right - monitorWorkRect.left));
    const int desiredW = (std::clamp)(static_cast<int>(anchorWindowRect.right - anchorWindowRect.left), 72, workW);
    const LONG maxLeft = monitorWorkRect.right - desiredW;
    const LONG left = (std::clamp)(anchorWindowRect.left, monitorWorkRect.left, (std::max)(monitorWorkRect.left, maxLeft));
    const LONG top = monitorWorkRect.top;
    return { left, top, left + desiredW, top + stripH };
}

RECT PinComputeExpandedFromEdgeRect(
    const RECT& stripRect,
    SIZE targetSize,
    const RECT& monitorWorkRect) {
    const int workW = (std::max)(48, static_cast<int>(monitorWorkRect.right - monitorWorkRect.left));
    const int workH = (std::max)(48, static_cast<int>(monitorWorkRect.bottom - monitorWorkRect.top));
    const int w = (std::clamp)(static_cast<int>(targetSize.cx), 24, workW);
    const int h = (std::clamp)(static_cast<int>(targetSize.cy), 24, workH);
    const int stripCenterX = static_cast<int>((stripRect.left + stripRect.right) / 2);
    const LONG idealLeft = static_cast<LONG>(stripCenterX - w / 2);
    const LONG left = (std::clamp)(idealLeft, monitorWorkRect.left, (std::max)(monitorWorkRect.left, monitorWorkRect.right - w));
    const LONG top = monitorWorkRect.top;
    return { left, top, left + w, top + h };
}

RECT PinComputeThumbnailRect(
    const RECT& anchorRect,
    int sidePx,
    const RECT& monitorWorkRect) {
    const int side = (std::max)(32, sidePx);
    const int cx = static_cast<int>((anchorRect.left + anchorRect.right) / 2);
    const int cy = static_cast<int>((anchorRect.top + anchorRect.bottom) / 2);
    const LONG maxLeft = (std::max)(monitorWorkRect.left, monitorWorkRect.right - side);
    const LONG maxTop = (std::max)(monitorWorkRect.top, monitorWorkRect.bottom - side);
    const LONG left = (std::clamp)(static_cast<LONG>(cx - side / 2), monitorWorkRect.left, maxLeft);
    const LONG top = (std::clamp)(static_cast<LONG>(cy - side / 2), monitorWorkRect.top, maxTop);
    return { left, top, left + side, top + side };
}

RECT PinComputeAspectSizedRect(
    const RECT& dragRect,
    WPARAM sizingEdge,
    int frameMargin,
    int effImgW,
    int effImgH,
    int minContentPx) {
    if (effImgW <= 0 || effImgH <= 0) return dragRect;
    RECT out = dragRect;
    const int m = (std::max)(0, frameMargin);
    const int minC = (std::max)(16, minContentPx);
    const double aspect = static_cast<double>(effImgW) / static_cast<double>(effImgH);

    int rawContentW = (std::max)(minC, static_cast<int>((out.right - out.left) - m * 2));
    int rawContentH = (std::max)(minC, static_cast<int>((out.bottom - out.top) - m * 2));

    const bool adjustByWidth =
        sizingEdge == WMSZ_LEFT || sizingEdge == WMSZ_RIGHT ||
        sizingEdge == WMSZ_TOPLEFT || sizingEdge == WMSZ_TOPRIGHT ||
        sizingEdge == WMSZ_BOTTOMLEFT || sizingEdge == WMSZ_BOTTOMRIGHT;

    int finalContentW = rawContentW;
    int finalContentH = rawContentH;
    if (adjustByWidth) {
        finalContentW = rawContentW;
        finalContentH = (std::max)(minC, static_cast<int>(std::lround(static_cast<double>(finalContentW) / aspect)));
        finalContentW = (std::max)(minC, static_cast<int>(std::lround(static_cast<double>(finalContentH) * aspect)));
    } else {
        finalContentH = rawContentH;
        finalContentW = (std::max)(minC, static_cast<int>(std::lround(static_cast<double>(finalContentH) * aspect)));
    }

    const int finalW = finalContentW + m * 2;
    const int finalH = finalContentH + m * 2;

    if (sizingEdge == WMSZ_LEFT || sizingEdge == WMSZ_TOPLEFT || sizingEdge == WMSZ_BOTTOMLEFT) {
        out.left = out.right - finalW;
    } else {
        out.right = out.left + finalW;
    }

    if (sizingEdge == WMSZ_TOP || sizingEdge == WMSZ_TOPLEFT || sizingEdge == WMSZ_TOPRIGHT) {
        out.top = out.bottom - finalH;
    } else {
        out.bottom = out.top + finalH;
    }
    return out;
}

bool PinAllowEdgeResize(const PinnedImageState& state) {
    return !(state.locked || state.thumbnailMode || (state.collapsedToEdge && !state.edgeExpanded));
}

bool PinAllowMove(const PinnedImageState& state) {
    return !(state.locked || state.clickThrough || (state.collapsedToEdge && !state.edgeExpanded));
}

LRESULT PinHitTestWindow(
    const RECT& windowRect,
    POINT ptScreen,
    int gripPx,
    const PinnedImageState& state) {
    if (!PinAllowEdgeResize(state)) {
        return HTCLIENT;
    }
    const int grip = (std::max)(4, gripPx);
    const bool left = ptScreen.x >= windowRect.left && ptScreen.x < windowRect.left + grip;
    const bool right = ptScreen.x <= windowRect.right && ptScreen.x > windowRect.right - grip;
    const bool top = ptScreen.y >= windowRect.top && ptScreen.y < windowRect.top + grip;
    const bool bottom = ptScreen.y <= windowRect.bottom && ptScreen.y > windowRect.bottom - grip;

    if (left && top) return HTTOPLEFT;
    if (right && top) return HTTOPRIGHT;
    if (left && bottom) return HTBOTTOMLEFT;
    if (right && bottom) return HTBOTTOMRIGHT;
    if (left) return HTLEFT;
    if (right) return HTRIGHT;
    if (top) return HTTOP;
    if (bottom) return HTBOTTOM;
    return HTCLIENT;
}

SIZE PinMinimumTrackSize(const PinnedImageState& state, UINT dpi) {
    const UINT safeDpi = dpi == 0 ? 96u : dpi;
    if (state.collapsedToEdge && !state.edgeExpanded) {
        return {
            (std::max)(48, MulDiv(48, static_cast<int>(safeDpi), 96)),
            (std::max)(4, MulDiv(4, static_cast<int>(safeDpi), 96))
        };
    }
    if (state.thumbnailMode) {
        const int side = (std::max)(32, MulDiv(56, static_cast<int>(safeDpi), 96));
        return { side, side };
    }
    const int minSide = (std::max)(24, MulDiv(24, static_cast<int>(safeDpi), 96));
    return { minSide, minSide };
}

void PinRotateLeft90(PinnedImageState& state) {
    state.rotationQuarterTurns = NormalizedQuarterTurnsLocal(state.rotationQuarterTurns + 3);
}

void PinRotateRight90(PinnedImageState& state) {
    state.rotationQuarterTurns = NormalizedQuarterTurnsLocal(state.rotationQuarterTurns + 1);
}

void PinFlipHorizontal(PinnedImageState& state) {
    state.flipHorizontal = !state.flipHorizontal;
}

void PinFlipVertical(PinnedImageState& state) {
    state.flipVertical = !state.flipVertical;
}

void PinResetTransform(PinnedImageState& state) {
    state.rotationQuarterTurns = 0;
    state.flipHorizontal = false;
    state.flipVertical = false;
}

POINT PinMapClientToBaseImage(
    const PinnedImageState& state,
    int marginPx,
    int surfaceW,
    int surfaceH,
    POINT clientPt) {
    if (state.imageWidth <= 0 || state.imageHeight <= 0) {
        return { 0, 0 };
    }
    const int srcW = state.imageWidth;
    const int srcH = state.imageHeight;
    const int turns = NormalizedQuarterTurnsLocal(state.rotationQuarterTurns);
    const int dstW = (turns % 2) != 0 ? srcH : srcW;
    const int dstH = (turns % 2) != 0 ? srcW : srcH;
    const int drawW = (std::max)(1, surfaceW - marginPx * 2);
    const int drawH = (std::max)(1, surfaceH - marginPx * 2);

    const double dx = static_cast<double>(clientPt.x - marginPx) * static_cast<double>(dstW) / static_cast<double>(drawW);
    const double dy = static_cast<double>(clientPt.y - marginPx) * static_cast<double>(dstH) / static_cast<double>(drawH);

    const double tx = state.flipHorizontal ? (static_cast<double>(dstW) - dx) : dx;
    const double ty = state.flipVertical ? (static_cast<double>(dstH) - dy) : dy;

    double bx = tx;
    double by = ty;
    if (turns == 1) {
        bx = ty;
        by = static_cast<double>(srcH) - tx;
    } else if (turns == 2) {
        bx = static_cast<double>(srcW) - tx;
        by = static_cast<double>(srcH) - ty;
    } else if (turns == 3) {
        bx = static_cast<double>(srcW) - ty;
        by = tx;
    }
    return {
        static_cast<LONG>(std::lround(bx)),
        static_cast<LONG>(std::lround(by))
    };
}

POINT PinMapBaseImageToClient(
    const PinnedImageState& state,
    int marginPx,
    int surfaceW,
    int surfaceH,
    POINT basePt) {
    if (state.imageWidth <= 0 || state.imageHeight <= 0) {
        return { marginPx, marginPx };
    }
    const int srcW = state.imageWidth;
    const int srcH = state.imageHeight;
    const int turns = NormalizedQuarterTurnsLocal(state.rotationQuarterTurns);
    const int dstW = (turns % 2) != 0 ? srcH : srcW;
    const int dstH = (turns % 2) != 0 ? srcW : srcH;
    const int drawW = (std::max)(1, surfaceW - marginPx * 2);
    const int drawH = (std::max)(1, surfaceH - marginPx * 2);

    const double bx = static_cast<double>(basePt.x);
    const double by = static_cast<double>(basePt.y);

    double tx = bx;
    double ty = by;
    if (turns == 1) {
        tx = static_cast<double>(srcH) - by;
        ty = bx;
    } else if (turns == 2) {
        tx = static_cast<double>(srcW) - bx;
        ty = static_cast<double>(srcH) - by;
    } else if (turns == 3) {
        tx = by;
        ty = static_cast<double>(srcW) - bx;
    }

    const double dx = state.flipHorizontal ? (static_cast<double>(dstW) - tx) : tx;
    const double dy = state.flipVertical ? (static_cast<double>(dstH) - ty) : ty;

    return {
        marginPx + static_cast<LONG>(std::lround(dx * static_cast<double>(drawW) / static_cast<double>(dstW))),
        marginPx + static_cast<LONG>(std::lround(dy * static_cast<double>(drawH) / static_cast<double>(dstH)))
    };
}

RECT PinMapBaseRectToClientRect(
    const PinnedImageState& state,
    int marginPx,
    int surfaceW,
    int surfaceH,
    RECT baseRect) {
    const POINT a = PinMapBaseImageToClient(state, marginPx, surfaceW, surfaceH, { baseRect.left, baseRect.top });
    const POINT b = PinMapBaseImageToClient(state, marginPx, surfaceW, surfaceH, { baseRect.right, baseRect.bottom });
    return {
        (std::min)(a.x, b.x),
        (std::min)(a.y, b.y),
        (std::max)(a.x, b.x),
        (std::max)(a.y, b.y)
    };
}
