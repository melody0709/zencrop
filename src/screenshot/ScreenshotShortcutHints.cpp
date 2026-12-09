#include "screenshot/ScreenshotShortcutHints.h"

#include "core/Language.h"

#include <algorithm>

namespace {

int NormalizeHintDpiLocal(int dpi) {
    return dpi > 0 ? dpi : 96;
}

int ScaleHintMetricLocal(int logicalPx, int dpi) {
    if (logicalPx <= 0) {
        return 0;
    }
    return (std::max)(1, MulDiv(logicalPx, dpi, 96));
}

bool IsRectEmptyOrInvalidLocal(const RECT& rect) {
    return rect.right <= rect.left || rect.bottom <= rect.top;
}

bool RectsIntersectLocal(const RECT& a, const RECT& b) {
    if (IsRectEmptyOrInvalidLocal(a) || IsRectEmptyOrInvalidLocal(b)) {
        return false;
    }
    RECT intersection = {};
    return IntersectRect(&intersection, &a, &b) != FALSE;
}

const wchar_t* ChipClick() { return S::IsChinese() ? L"单击" : L"Click"; }
const wchar_t* ChipDrag() { return S::IsChinese() ? L"拖拽" : L"Drag"; }
const wchar_t* ChipWheel() { return S::IsChinese() ? L"滚轮" : L"Wheel"; }
const wchar_t* ChipRelease() { return S::IsChinese() ? L"松开" : L"Release"; }
const wchar_t* ChipDoubleClick() { return S::IsChinese() ? L"双击" : L"Double-click"; }
const wchar_t* ChipEnterDoubleClick() { return S::IsChinese() ? L"Enter / 双击" : L"Enter / Double-click"; }
const wchar_t* ChipArrows() { return S::IsChinese() ? L"方向键" : L"Arrows"; }
const wchar_t* ChipWasdArrows() { return S::IsChinese() ? L"WASD / 方向键" : L"WASD / Arrows"; }
const wchar_t* ChipDragArrows() { return S::IsChinese() ? L"拖拽 / 方向键" : L"Drag / Arrows"; }
const wchar_t* ChipShiftCtrlArrows() { return S::IsChinese() ? L"Shift / Ctrl + 方向键" : L"Shift / Ctrl + Arrows"; }
const wchar_t* ChipRightClick() { return S::IsChinese() ? L"右键" : L"Right-click"; }
const wchar_t* ChipEnterRightClick() { return S::IsChinese() ? L"Enter / 右键" : L"Enter / Right-click"; }

}  // namespace

ScreenshotHintMetrics ScreenshotHintMetricsForDpi(int dpi) {
    const int effectiveDpi = NormalizeHintDpiLocal(dpi);
    return ScreenshotHintMetrics{
        .margin = ScaleHintMetricLocal(16, effectiveDpi),
        .paddingX = ScaleHintMetricLocal(16, effectiveDpi),
        .paddingY = ScaleHintMetricLocal(12, effectiveDpi),
        .radius = ScaleHintMetricLocal(10, effectiveDpi),
        .shadowRadius = ScaleHintMetricLocal(8, effectiveDpi),
        .rowGap = ScaleHintMetricLocal(8, effectiveDpi),
        .lineHeight = ScaleHintMetricLocal(24, effectiveDpi),
        .labelChipGap = ScaleHintMetricLocal(14, effectiveDpi),
        .chipPadX = ScaleHintMetricLocal(8, effectiveDpi),
        .chipPadY = ScaleHintMetricLocal(2, effectiveDpi),
        .chipGap = ScaleHintMetricLocal(6, effectiveDpi),
        .chipRadius = ScaleHintMetricLocal(5, effectiveDpi),
        .chipBorder = 0,
        .footerHeight = ScaleHintMetricLocal(28, effectiveDpi),
    };
}

const wchar_t* ScreenshotHintFooterText() {
    return S::IsChinese() ? L"F1: 显示/隐藏快捷键提示" : L"F1: Show/hide shortcut hints";
}

std::vector<ScreenshotHintRow> ScreenshotBuildHintRows(const ScreenshotHintContext& context) {
    std::vector<ScreenshotHintRow> rows;
    switch (context.stage) {
    case ScreenshotHintStage::Hidden:
        return rows;

    case ScreenshotHintStage::Hover:
        if (context.hasHoveredWindow) {
            rows.push_back({ S::IsChinese() ? L"选择窗口" : L"Select window", { ChipClick() } });
        }
        rows.push_back({ S::IsChinese() ? L"框选区域" : L"Select area", { ChipDrag() } });
        rows.push_back({ S::IsChinese() ? L"移动光标" : L"Move cursor", { ChipWasdArrows() } });
        if (context.hasSmartRect && context.hasHoveredWindow && !context.browserFallback) {
            rows.push_back({ S::IsChinese() ? L"切换元素层级" : L"Switch element level", { ChipWheel() } });
        }
        if (context.hasLastSelection) {
            rows.push_back({ S::IsChinese() ? L"复现上次选区" : L"Repeat selection", { L"R" } });
        }
        rows.push_back({ S::IsChinese() ? L"辅助线开关" : L"Toggle crop guides", { L"G" } });
        if (context.colorPickerEnabled && context.colorPickerUserEnabled) {
            rows.push_back({ S::IsChinese() ? L"复制颜色" : L"Copy color", { L"C" } });
            rows.push_back({ S::IsChinese() ? L"切换颜色格式" : L"Switch color format", { L"Shift" } });
        }
        if (context.colorPickerEnabled) {
            rows.push_back({ S::IsChinese() ? L"开关取色器" : L"Toggle color picker", { L"M" } });
        }
        rows.push_back({ S::IsChinese() ? L"取消" : L"Cancel", { L"Esc" } });
        if (context.browserFallback) {
            rows.push_back({ S::IsChinese() ? L"网页选框不可用" : L"Webpage selection unavailable", {} });
        }
        return rows;

    case ScreenshotHintStage::DragCreate:
        rows.push_back({ S::IsChinese() ? L"调整选框" : L"Resize selection", { ChipDragArrows() } });
        rows.push_back({ S::IsChinese() ? L"移动光标" : L"Move cursor", { L"WASD" } });
        rows.push_back({ S::IsChinese() ? L"完成选框" : L"Finish selection", { ChipRelease() } });
        rows.push_back({ S::IsChinese() ? L"取消" : L"Cancel", { L"Esc" } });
        return rows;

    case ScreenshotHintStage::Adjust:
        if (context.doubleClickAction == ScreenshotHintDoubleClickAction::ConfirmCopy) {
            rows.push_back({ S::IsChinese() ? L"确认并复制" : L"Confirm and copy", { ChipEnterDoubleClick() } });
        } else {
            rows.push_back({ S::IsChinese() ? L"确认" : L"Confirm", { L"Enter" } });
            if (context.doubleClickAction == ScreenshotHintDoubleClickAction::ConfirmPin) {
                rows.push_back({ S::IsChinese() ? L"确认并贴图" : L"Pin selection", { ChipDoubleClick() } });
            } else if (context.doubleClickAction == ScreenshotHintDoubleClickAction::ConfirmOcr) {
                rows.push_back({ S::IsChinese() ? L"确认并识别" : L"Confirm and OCR", { ChipDoubleClick() } });
            }
        }
        rows.push_back({ S::IsChinese() ? L"取消" : L"Cancel", { L"Esc" } });
        rows.push_back({ S::IsChinese() ? L"移动选框" : L"Move selection", { ChipArrows() } });
        rows.push_back({ S::IsChinese() ? L"单边内缩 / 外扩" : L"Shrink / expand edge", { ChipShiftCtrlArrows() } });
        rows.push_back({
            context.keepAspectRatio
                ? (S::IsChinese() ? L"等比缩放" : L"Proportional scale")
                : (S::IsChinese() ? L"对称扩缩" : L"Symmetric resize"),
            { ChipWheel() }
        });
        rows.push_back({ S::IsChinese() ? L"复制图片" : L"Copy image", { L"Ctrl+C" } });
        rows.push_back({ S::IsChinese() ? L"OCR 复制" : L"OCR copy", { L"Shift+C" } });
        rows.push_back({ S::IsChinese() ? L"贴图" : L"Pin to screen", { L"Shift+D" } });
        if (context.undoRedoShortcutEnabled) {
            rows.push_back({ S::IsChinese() ? L"撤销 / 重做" : L"Undo / redo", { L"Ctrl+Z / Y" } });
        }
        if (context.annotationSelected) {
            rows.push_back({ S::IsChinese() ? L"删除所选" : L"Delete selected", { L"Delete" } });
        }
        if (context.colorPickerEnabled && context.colorPickerUserEnabled) {
            rows.push_back({ S::IsChinese() ? L"复制颜色" : L"Copy color", { L"C" } });
            rows.push_back({ S::IsChinese() ? L"移动光标" : L"Move cursor", { L"WASD" } });
            rows.push_back({ S::IsChinese() ? L"切换颜色格式" : L"Switch color format", { L"Shift" } });
            if (context.colorPickerShowCoord) {
                rows.push_back({ S::IsChinese() ? L"切换坐标模式" : L"Toggle coord mode", { L"Shift+P" } });
            }
        }
        if (context.colorPickerEnabled) {
            rows.push_back({ S::IsChinese() ? L"开关取色器" : L"Toggle color picker", { L"M" } });
        }
        return rows;

    case ScreenshotHintStage::InPlaceOcr:
        rows.push_back({ S::IsChinese() ? L"全选文字" : L"Select all text", { L"Ctrl+A" } });
        rows.push_back({ S::IsChinese() ? L"复制文字" : L"Copy text", { L"Ctrl+C" } });
        rows.push_back({ S::IsChinese() ? L"退出取字" : L"Exit text selection", { L"Esc" } });
        return rows;

    case ScreenshotHintStage::AdjustTool:
        if (context.drawingBrokenLinePath) {
            rows.push_back({ S::IsChinese() ? L"完成折线" : L"Finish polyline", { ChipEnterRightClick() } });
            rows.push_back({ S::IsChinese() ? L"取消绘制" : L"Cancel drawing", { L"Esc" } });
        } else {
            rows.push_back({ S::IsChinese() ? L"退出工具" : L"Exit tool", { L"Esc" } });
            if (context.annotationSelected) {
                rows.push_back({ S::IsChinese() ? L"删除所选" : L"Delete selected", { L"Delete" } });
            }
            rows.push_back({ S::IsChinese() ? L"确认并复制" : L"Confirm and copy", { L"Enter" } });
        }
        return rows;
    }
    return rows;
}

int ScreenshotHintMaxVisibleRows(int availableHeightPx, const ScreenshotHintMetrics& metrics) {
    if (availableHeightPx <= 0 || metrics.lineHeight <= 0) {
        return 0;
    }
    const int minSingleRowHeight =
        metrics.paddingY * 2 + metrics.lineHeight + (std::max)(0, metrics.footerHeight);
    if (availableHeightPx < minSingleRowHeight) {
        return 0;
    }
    const int step = metrics.lineHeight + (std::max)(0, metrics.rowGap);
    if (step <= 0) {
        return 1;
    }
    return 1 + (availableHeightPx - minSingleRowHeight) / step;
}

RECT ScreenshotHintPanelRectForCornerLocal(
    const RECT& workAreaLocal,
    int panelWidth,
    int panelHeight,
    int marginPx,
    ScreenshotHintAnchorCorner corner) {
    if (panelWidth <= 0 || panelHeight <= 0 || IsRectEmptyOrInvalidLocal(workAreaLocal)) {
        return {};
    }
    const int margin = (std::max)(0, marginPx);
    const int maxWidth = static_cast<int>(workAreaLocal.right - workAreaLocal.left) - margin * 2;
    const int maxHeight = static_cast<int>(workAreaLocal.bottom - workAreaLocal.top) - margin * 2;
    if (maxWidth <= 0 || maxHeight <= 0) {
        return {};
    }
    const int clampedWidth = (std::min)(panelWidth, maxWidth);
    const int clampedHeight = (std::min)(panelHeight, maxHeight);
    if (clampedWidth <= 0 || clampedHeight <= 0) {
        return {};
    }

    int left = static_cast<int>(workAreaLocal.left) + margin;
    int top = static_cast<int>(workAreaLocal.bottom) - margin - clampedHeight;
    switch (corner) {
    case ScreenshotHintAnchorCorner::BottomRight:
        left = static_cast<int>(workAreaLocal.right) - margin - clampedWidth;
        top = static_cast<int>(workAreaLocal.bottom) - margin - clampedHeight;
        break;
    case ScreenshotHintAnchorCorner::TopLeft:
        left = static_cast<int>(workAreaLocal.left) + margin;
        top = static_cast<int>(workAreaLocal.top) + margin;
        break;
    case ScreenshotHintAnchorCorner::TopRight:
        left = static_cast<int>(workAreaLocal.right) - margin - clampedWidth;
        top = static_cast<int>(workAreaLocal.top) + margin;
        break;
    case ScreenshotHintAnchorCorner::BottomLeft:
    default:
        break;
    }
    return RECT{ left, top, left + clampedWidth, top + clampedHeight };
}

RECT ScreenshotHintPanelRectLocal(const RECT& workAreaLocal, int panelWidth, int panelHeight, int marginPx) {
    return ScreenshotHintPanelRectForCornerLocal(
        workAreaLocal, panelWidth, panelHeight, marginPx, ScreenshotHintAnchorCorner::BottomLeft);
}

bool ScreenshotHintAreaIsObscured(
    const RECT& hintDirtyLocal,
    const RECT& hintPanelLocal,
    const RECT& selectionLocal,
    std::span<const RECT> toolbarAvoidRectsLocal,
    POINT cursorLocal) {
    if (IsRectEmptyOrInvalidLocal(hintPanelLocal)) {
        return true;
    }
    const RECT effectiveDirty = IsRectEmptyOrInvalidLocal(hintDirtyLocal) ? hintPanelLocal : hintDirtyLocal;
    if (RectsIntersectLocal(effectiveDirty, selectionLocal)) {
        return true;
    }
    for (const RECT& avoidRect : toolbarAvoidRectsLocal) {
        if (RectsIntersectLocal(effectiveDirty, avoidRect)) {
            return true;
        }
    }
    if (PtInRect(&hintPanelLocal, cursorLocal) != FALSE) {
        return true;
    }
    return false;
}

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
    int hysteresisMarginPx) {
    constexpr ScreenshotHintAnchorCorner kCornerOrder[4] = {
        ScreenshotHintAnchorCorner::BottomLeft,
        ScreenshotHintAnchorCorner::TopLeft,
        ScreenshotHintAnchorCorner::BottomRight,
        ScreenshotHintAnchorCorner::TopRight,
    };

    const bool hasBoundsClip = !IsRectEmptyOrInvalidLocal(bitmapBoundsLocal);
    const int shadowPad = (std::max)(0, metrics.shadowRadius);
    const int hyst = (std::max)(0, hysteresisMarginPx);

    auto makeCandidate = [&](ScreenshotHintAnchorCorner corner) -> ScreenshotHintPlacementResult {
        ScreenshotHintPlacementResult res;
        res.corner = corner;
        res.panelRect = ScreenshotHintPanelRectForCornerLocal(
            workAreaLocal, panelWidth, panelHeight, metrics.margin, corner);
        if (IsRectEmptyOrInvalidLocal(res.panelRect)) {
            return res;
        }
        RECT dirty = res.panelRect;
        InflateRect(&dirty, shadowPad, shadowPad);
        if (hasBoundsClip) {
            RECT clamped = {};
            if (!IntersectRect(&clamped, &dirty, &bitmapBoundsLocal)) {
                return res;
            }
            dirty = clamped;
        }
        res.dirtyRect = dirty;
        res.visible = true;
        return res;
    };

    auto isClearWithPad = [&](const ScreenshotHintPlacementResult& cand, int pad) -> bool {
        if (IsRectEmptyOrInvalidLocal(cand.panelRect)) {
            return false;
        }
        RECT testPanel = cand.panelRect;
        RECT testDirty = cand.dirtyRect;
        if (pad > 0) {
            InflateRect(&testPanel, pad, pad);
            InflateRect(&testDirty, pad, pad);
        }
        return !ScreenshotHintAreaIsObscured(
            testDirty, testPanel, selectionLocal, toolbarAvoidRectsLocal, cursorLocal);
    };

    ScreenshotHintPlacementResult candidates[4];
    int prevIdx = -1;
    for (int i = 0; i < 4; ++i) {
        candidates[i] = makeCandidate(kCornerOrder[i]);
        if (kCornerOrder[i] == previousCorner) {
            prevIdx = i;
        }
    }

    if (wasVisible && prevIdx >= 0 && isClearWithPad(candidates[prevIdx], 0)) {
        for (int i = 0; i < prevIdx; ++i) {
            if (isClearWithPad(candidates[i], hyst)) {
                return candidates[i];
            }
        }
        return candidates[prevIdx];
    }

    for (int i = 0; i < 4; ++i) {
        if (isClearWithPad(candidates[i], 0)) {
            return candidates[i];
        }
    }

    ScreenshotHintPlacementResult hidden = candidates[0];
    hidden.visible = false;
    return hidden;
}

RECT ScreenshotCalcToastRectLocal(
    int bitmapWidth,
    int bitmapHeight,
    int textWidthPx,
    int textHeightPx,
    int padX,
    int padY,
    int bottomOffsetPx) {
    if (bitmapWidth <= 0 || bitmapHeight <= 0) {
        return {};
    }
    const int boxW = (std::max)(0, textWidthPx) + (std::max)(0, padX) * 2;
    const int boxH = (std::max)(0, textHeightPx) + (std::max)(0, padY) * 2;
    if (boxW <= 0 || boxH <= 0) {
        return {};
    }
    int boxX = (bitmapWidth - boxW) / 2;
    int boxY = bitmapHeight - boxH - bottomOffsetPx;
    if (boxX < 0) boxX = 0;
    if (boxY < 0) boxY = 0;
    RECT box = { boxX, boxY, boxX + boxW, boxY + boxH };
    if (box.right > bitmapWidth) box.right = bitmapWidth;
    if (box.bottom > bitmapHeight) box.bottom = bitmapHeight;
    if (IsRectEmptyOrInvalidLocal(box)) {
        return {};
    }
    return box;
}
