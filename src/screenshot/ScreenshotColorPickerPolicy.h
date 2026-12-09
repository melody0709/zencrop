#pragma once

#include <windows.h>
#include <algorithm>

#include "ScreenshotTypes.h"

// Pure policy helpers for the screenshot hover color picker / magnifier:
// - Hover / DragCreate / Adjust 1px physical cursor nudge state (WASD + Arrows, diagonals & opposing cancellation)
// - DragCreate arrow-key selection box adjustment helper
// - Standalone Shift-tap detector (fires only on clean Shift release without chord/drag)
// - Visibility & background-sampling matrix across Hover / DragCreate / Adjust
// - Drag-edge / corner anchor resolution during Adjust resize
// - Monitor-bounded panel placement & adaptive text/marker contrast

struct ScreenshotCursorNudgeResult {
    bool handled = false;
    int dx = 0;
    int dy = 0;
};

struct ScreenshotCursorNudgeState {
    bool arrowLeft = false;
    bool arrowRight = false;
    bool arrowUp = false;
    bool arrowDown = false;
    bool wasdLeft = false;
    bool wasdRight = false;
    bool wasdUp = false;
    bool wasdDown = false;

    static constexpr bool IsArrowKey(unsigned int vk) noexcept {
        return vk == 0x25u || vk == 0x26u || vk == 0x27u || vk == 0x28u;
    }

    static constexpr bool IsWasdKey(unsigned int vk) noexcept {
        return vk == 'A' || vk == 'W' || vk == 'D' || vk == 'S';
    }

    ScreenshotCursorNudgeResult OnKeyDown(
        unsigned int vk,
        bool allowArrows = true,
        bool allowWasd = true) noexcept {
        bool matched = false;
        if (allowArrows) {
            switch (vk) {
            case 0x25u: arrowLeft = true; matched = true; break;   // VK_LEFT
            case 0x26u: arrowUp = true; matched = true; break;     // VK_UP
            case 0x27u: arrowRight = true; matched = true; break;  // VK_RIGHT
            case 0x28u: arrowDown = true; matched = true; break;   // VK_DOWN
            default: break;
            }
        }
        if (!matched && allowWasd) {
            switch (vk) {
            case 'A': wasdLeft = true; matched = true; break;
            case 'W': wasdUp = true; matched = true; break;
            case 'D': wasdRight = true; matched = true; break;
            case 'S': wasdDown = true; matched = true; break;
            default: break;
            }
        }
        if (!matched) {
            return {};
        }
        const bool left = (allowArrows && arrowLeft) || (allowWasd && wasdLeft);
        const bool right = (allowArrows && arrowRight) || (allowWasd && wasdRight);
        const bool up = (allowArrows && arrowUp) || (allowWasd && wasdUp);
        const bool down = (allowArrows && arrowDown) || (allowWasd && wasdDown);
        return {
            true,
            (right ? 1 : 0) - (left ? 1 : 0),
            (down ? 1 : 0) - (up ? 1 : 0),
        };
    }

    bool OnKeyUp(unsigned int vk) noexcept {
        switch (vk) {
        case 0x25u: arrowLeft = false; return true;
        case 0x26u: arrowUp = false; return true;
        case 0x27u: arrowRight = false; return true;
        case 0x28u: arrowDown = false; return true;
        case 'A': wasdLeft = false; return true;
        case 'W': wasdUp = false; return true;
        case 'D': wasdRight = false; return true;
        case 'S': wasdDown = false; return true;
        default:
            return false;
        }
    }

    void Reset() noexcept {
        arrowLeft = false;
        arrowRight = false;
        arrowUp = false;
        arrowDown = false;
        wasdLeft = false;
        wasdRight = false;
        wasdUp = false;
        wasdDown = false;
    }
};

// Adjust the active DragCreate marquee endpoints via arrow keys, preserving
// the user's drag orientation across all four quadrants.
inline bool ScreenshotApplyDragCreateArrowAdjust(
    POINT& start,
    POINT& current,
    unsigned int vk,
    bool ctrl,
    bool shift,
    const RECT& bounds,
    int minSize = 1) noexcept {
    if (!ScreenshotCursorNudgeState::IsArrowKey(vk)) {
        return false;
    }
    const bool xFlipped = current.x < start.x;
    const bool yFlipped = current.y < start.y;
    RECT rc = {
        (std::min)(start.x, current.x),
        (std::min)(start.y, current.y),
        (std::max)(start.x, current.x),
        (std::max)(start.y, current.y),
    };
    const int minSpan = (std::max)(1, minSize);
    if (ctrl) {
        if (vk == 0x26u) rc.top -= 1;
        else if (vk == 0x28u) rc.bottom += 1;
        else if (vk == 0x25u) rc.left -= 1;
        else if (vk == 0x27u) rc.right += 1;
    } else if (shift) {
        if (vk == 0x26u && rc.bottom - rc.top > minSpan) rc.top += 1;
        else if (vk == 0x28u && rc.bottom - rc.top > minSpan) rc.bottom -= 1;
        else if (vk == 0x25u && rc.right - rc.left > minSpan) rc.left += 1;
        else if (vk == 0x27u && rc.right - rc.left > minSpan) rc.right -= 1;
    } else {
        long dx = 0;
        long dy = 0;
        if (vk == 0x25u) dx = -1;
        else if (vk == 0x27u) dx = 1;
        else if (vk == 0x26u) dy = -1;
        else if (vk == 0x28u) dy = 1;
        if (bounds.right > bounds.left) {
            if (rc.left + dx < bounds.left) dx = bounds.left - rc.left;
            if (rc.right + dx > bounds.right) dx = bounds.right - rc.right;
        }
        if (bounds.bottom > bounds.top) {
            if (rc.top + dy < bounds.top) dy = bounds.top - rc.top;
            if (rc.bottom + dy > bounds.bottom) dy = bounds.bottom - rc.bottom;
        }
        rc.left += dx;
        rc.right += dx;
        rc.top += dy;
        rc.bottom += dy;
    }

    if (bounds.right > bounds.left) {
        rc.left = (std::clamp)(rc.left, bounds.left, bounds.right);
        rc.right = (std::clamp)(rc.right, bounds.left, bounds.right);
    }
    if (bounds.bottom > bounds.top) {
        rc.top = (std::clamp)(rc.top, bounds.top, bounds.bottom);
        rc.bottom = (std::clamp)(rc.bottom, bounds.top, bounds.bottom);
    }

    start.x = xFlipped ? rc.right : rc.left;
    current.x = xFlipped ? rc.left : rc.right;
    start.y = yFlipped ? rc.bottom : rc.top;
    current.y = yFlipped ? rc.top : rc.bottom;
    return true;
}

struct ScreenshotShiftTapState {
    bool armed = false;

    void OnKeyDown(unsigned int vk, bool isRepeat, bool ctrl, bool alt, bool eligible) noexcept {
        // 0x10 is VK_SHIFT (also cover VK_LSHIFT=0xA0 / VK_RSHIFT=0xA1 defensively).
        if (vk == 0x10u || vk == 0xA0u || vk == 0xA1u) {
            if (ctrl || alt || !eligible) {
                armed = false;
            } else if (!isRepeat) {
                armed = true;
            }
            return;
        }
        // Any other key pressed while Shift is down turns this into a chord.
        armed = false;
    }

    void Disarm() noexcept {
        armed = false;
    }

    bool OnKeyUp(unsigned int vk, bool eligible) noexcept {
        if (vk != 0x10u && vk != 0xA0u && vk != 0xA1u) {
            return false;
        }
        const bool fire = armed && eligible;
        armed = false;
        return fire;
    }
};

struct ScreenshotColorPickerVisibilityInput {
    bool screenshotMode = false;
    bool prefEnabled = false;
    bool userEnabled = true;
    bool holdingRefresh = false;
    bool inPlaceOcrActive = false;
    bool drawingSuppressed = false;
    bool cursorOverToolbar = false;
    OverlayState state = OverlayState::Hover;
    bool adjustDragging = false;
    RECT activeRect = {};
    POINT samplePoint = {};
};

struct ScreenshotColorPickerVisibility {
    bool showPanel = false;
    bool sampleBackground = false;
};

inline constexpr int kScreenshotColorPickerAdjustTolerancePx = 4;

inline ScreenshotColorPickerVisibility ScreenshotEvaluateColorPickerVisibility(
    const ScreenshotColorPickerVisibilityInput& input) noexcept {
    if (!input.screenshotMode || !input.prefEnabled || !input.userEnabled ||
        input.holdingRefresh || input.inPlaceOcrActive || input.drawingSuppressed) {
        return {};
    }
    if (input.cursorOverToolbar) {
        return {};
    }
    if (input.state == OverlayState::Hover || input.state == OverlayState::DragCreate) {
        return { true, true };
    }
    if (input.state == OverlayState::Adjust) {
        if (input.adjustDragging) {
            return { true, true };
        }
        if (input.activeRect.right > input.activeRect.left &&
            input.activeRect.bottom > input.activeRect.top) {
            const long tolLeft = input.activeRect.left - kScreenshotColorPickerAdjustTolerancePx;
            const long tolTop = input.activeRect.top - kScreenshotColorPickerAdjustTolerancePx;
            const long tolRight = input.activeRect.right + kScreenshotColorPickerAdjustTolerancePx;
            const long tolBottom = input.activeRect.bottom + kScreenshotColorPickerAdjustTolerancePx;
            if (input.samplePoint.x >= tolLeft && input.samplePoint.x < tolRight &&
                input.samplePoint.y >= tolTop && input.samplePoint.y < tolBottom) {
                return { true, true };
            }
        }
        // Outside selection in Adjust: hide visual popup but keep 1px sample fresh for C copy.
        return { false, true };
    }
    return {};
}

inline POINT ScreenshotResolveMagnifierSamplePoint(
    OverlayState state,
    AdjustAction adjustAction,
    const RECT& cropRect,
    POINT cursorPt) noexcept {
    if (state != OverlayState::Adjust ||
        cropRect.right <= cropRect.left || cropRect.bottom <= cropRect.top) {
        return cursorPt;
    }
    const long left = cropRect.left;
    const long top = cropRect.top;
    const long right = cropRect.right - 1;
    const long bottom = cropRect.bottom - 1;
    const long clampedX = (std::clamp)(cursorPt.x, left, right);
    const long clampedY = (std::clamp)(cursorPt.y, top, bottom);

    switch (adjustAction) {
    case AdjustAction::ResizeTL: return { left, top };
    case AdjustAction::ResizeTR: return { right, top };
    case AdjustAction::ResizeBL: return { left, bottom };
    case AdjustAction::ResizeBR: return { right, bottom };
    case AdjustAction::ResizeT:  return { clampedX, top };
    case AdjustAction::ResizeB:  return { clampedX, bottom };
    case AdjustAction::ResizeL:  return { left, clampedY };
    case AdjustAction::ResizeR:  return { right, clampedY };
    case AdjustAction::Move:
    case AdjustAction::None:
    default:
        return cursorPt;
    }
}

inline POINT ScreenshotComputeMagnifierPanelPos(
    POINT cursor,
    int panelW,
    int panelH,
    int gap,
    const RECT& bounds) noexcept {
    POINT pos = { cursor.x + gap, cursor.y + gap };
    if (pos.x + panelW > bounds.right) {
        pos.x = cursor.x - gap - panelW;
    }
    if (pos.y + panelH > bounds.bottom) {
        pos.y = cursor.y - gap - panelH;
    }
    const long maxX = (std::max)(bounds.left, bounds.right - static_cast<long>(panelW));
    const long maxY = (std::max)(bounds.top, bounds.bottom - static_cast<long>(panelH));
    pos.x = (std::clamp)(pos.x, bounds.left, maxX);
    pos.y = (std::clamp)(pos.y, bounds.top, maxY);
    return pos;
}

inline bool ScreenshotColorNeedsDarkForeground(COLORREF color) noexcept {
    const int r = static_cast<int>(color & 0xFFu);
    const int g = static_cast<int>((color >> 8) & 0xFFu);
    const int b = static_cast<int>((color >> 16) & 0xFFu);
    return (299 * r + 587 * g + 114 * b) >= 145000;
}
