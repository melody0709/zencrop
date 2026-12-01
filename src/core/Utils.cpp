#include "Utils.h"
#include <limits>
#include <optional>
#include <shellscalingapi.h>
#include <string>

RECT GetVirtualScreenRect() {
    RECT rect;
    rect.left = GetSystemMetrics(SM_XVIRTUALSCREEN);
    rect.top = GetSystemMetrics(SM_YVIRTUALSCREEN);
    rect.right = rect.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    rect.bottom = rect.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    return rect;
}

RECT GetClientRectInScreenSpace(HWND hwnd) {
    RECT rect;
    GetClientRect(hwnd, &rect);
    POINT ptLeftTop = { rect.left, rect.top };
    POINT ptRightBottom = { rect.right, rect.bottom };
    ClientToScreen(hwnd, &ptLeftTop);
    ClientToScreen(hwnd, &ptRightBottom);
    rect.left = ptLeftTop.x;
    rect.top = ptLeftTop.y;
    rect.right = ptRightBottom.x;
    rect.bottom = ptRightBottom.y;
    return rect;
}

bool IsXamlOrDCompWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;

    wchar_t className[256] = {};
    GetClassNameW(hwnd, className, 256);
    std::wstring classStr(className);

    // Only strict UWP/Modern apps hosted in ApplicationFrameWindow or CoreWindow
    // suffer from the "all white" issue when reparented.
    // Applications using XAML Islands (Task Manager), DirectComposition,
    // or Chromium-based rendering handle reparenting perfectly fine and
    // shouldn't be forced into Viewport mode.
    if (classStr == L"ApplicationFrameWindow") return true;
    if (classStr == L"Windows.UI.Core.CoreWindow") return true;

    return false;
}

static HWND FindVisibleTopLevelOwner(HWND hwnd) {
    if (!hwnd) return nullptr;
    HWND curr = hwnd;
    while (curr) {
        HWND owner = GetWindow(curr, GW_OWNER);
        HWND parent = GetParent(curr);
        HWND candidate = owner ? owner : parent;
        if (!candidate || candidate == curr) break;

        if (IsWindowVisible(candidate)) {
            LONG_PTR style = GetWindowLongPtrW(candidate, GWL_STYLE);
            if (!(style & WS_CHILD)) {
                RECT rc = {};
                GetWindowRect(candidate, &rc);
                if ((rc.right - rc.left) >= 100 && (rc.bottom - rc.top) >= 100) {
                    return candidate;
                }
            }
        }
        curr = candidate;
    }
    return nullptr;
}

static HWND ResolveAnchorWindow(HWND hwnd, HWND anchorWnd) {
    if (anchorWnd && IsWindow(anchorWnd)) {
        while (anchorWnd && (GetWindowLongPtrW(anchorWnd, GWL_STYLE) & WS_CHILD)) {
            HWND p = GetParent(anchorWnd);
            if (!p) break;
            anchorWnd = p;
        }
        if (anchorWnd && IsWindowVisible(anchorWnd)) {
            return anchorWnd;
        }
    }
    return FindVisibleTopLevelOwner(hwnd);
}

int ClampWindowCoordinate(int coordinate, int extent, int workStart, int workEnd, int gap) {
    const int minimum = workStart + gap;
    const int maximum = workEnd - extent - gap;
    if (maximum < minimum) return workStart;
    return (std::max)(minimum, (std::min)(coordinate, maximum));
}

void PositionWindowNearAnchor(HWND hwnd, HWND anchorWnd) {
    if (!hwnd || !IsWindow(hwnd)) return;

    HWND targetAnchor = ResolveAnchorWindow(hwnd, anchorWnd);
    RECT rcAnchor = {};
    if (targetAnchor && IsWindowVisible(targetAnchor)) {
        GetWindowRect(targetAnchor, &rcAnchor);
    } else {
        HMONITOR hMon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfoW(hMon, &mi)) {
            rcAnchor = mi.rcWork;
        } else {
            SystemParametersInfoW(SPI_GETWORKAREA, 0, &rcAnchor, 0);
        }
    }

    HMONITOR monitor = MonitorFromRect(&rcAnchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo = { sizeof(monitorInfo) };
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) {
        return;
    }
    const RECT& rcWork = monitorInfo.rcWork;

    RECT rcWin = {};
    GetWindowRect(hwnd, &rcWin);
    const int winW = rcWin.right - rcWin.left;
    const int winH = rcWin.bottom - rcWin.top;
    if (winW <= 0 || winH <= 0) return;

    if (!targetAnchor || !IsWindowVisible(targetAnchor)) {
        const int cx = rcWork.left + (rcWork.right - rcWork.left - winW) / 2;
        const int cy = rcWork.top + (rcWork.bottom - rcWork.top - winH) / 2;
        SetWindowPos(hwnd, nullptr, cx, cy, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return;
    }

    const int gap = 10;

    // Follow candidate directions:
    // 1. Right (preferred: side-by-side right, top-aligned)
    // 2. Left  (fallback 1: side-by-side left, top-aligned)
    // 3. Below (fallback 2: stacked below, left-aligned)
    // 4. Above (fallback 3: stacked above, left-aligned)
    const bool rightFits = (rcAnchor.right + gap + winW <= rcWork.right);
    const bool leftFits  = (rcAnchor.left - gap - winW >= rcWork.left);
    const bool belowFits = (rcAnchor.bottom + gap + winH <= rcWork.bottom);
    const bool aboveFits = (rcAnchor.top - gap - winH >= rcWork.top);

    POINT pos = {};
    if (rightFits) {
        pos.x = rcAnchor.right + gap;
        pos.y = rcAnchor.top;
    } else if (leftFits) {
        pos.x = rcAnchor.left - gap - winW;
        pos.y = rcAnchor.top;
    } else if (belowFits) {
        pos.x = rcAnchor.left;
        pos.y = rcAnchor.bottom + gap;
    } else if (aboveFits) {
        pos.x = rcAnchor.left;
        pos.y = rcAnchor.top - gap - winH;
    } else {
        // None fit completely without overlap: select side with maximum remaining space
        const int rightSpace = rcWork.right - (rcAnchor.right + gap);
        const int leftSpace  = (rcAnchor.left - gap) - rcWork.left;
        const int belowSpace = rcWork.bottom - (rcAnchor.bottom + gap);
        const int aboveSpace = (rcAnchor.top - gap) - rcWork.top;

        int maxSpace = rightSpace;
        pos.x = rcAnchor.right + gap;
        pos.y = rcAnchor.top;

        if (leftSpace > maxSpace) {
            maxSpace = leftSpace;
            pos.x = rcAnchor.left - gap - winW;
            pos.y = rcAnchor.top;
        }
        if (belowSpace > maxSpace) {
            maxSpace = belowSpace;
            pos.x = rcAnchor.left;
            pos.y = rcAnchor.bottom + gap;
        }
        if (aboveSpace > maxSpace) {
            pos.x = rcAnchor.left;
            pos.y = rcAnchor.top - gap - winH;
        }
    }

    // Clamp coordinates so the window is always completely within the work area
    pos.x = ClampWindowCoordinate(pos.x, winW, rcWork.left, rcWork.right, 0);
    pos.y = ClampWindowCoordinate(pos.y, winH, rcWork.top, rcWork.bottom, 0);

    SetWindowPos(hwnd, nullptr, pos.x, pos.y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

namespace {

constexpr std::optional<POINT> OutsideAnchor(RECT anchor, RECT work, SIZE window, int gap) {
    if (window.cx > work.right - work.left || window.cy > work.bottom - work.top) return std::nullopt;
    const LONG right = work.right - window.cx, bottom = work.bottom - window.cy;
    const LONG x = std::clamp(anchor.left, work.left, right);
    const LONG y = std::clamp(anchor.top, work.top, bottom);
    if (anchor.right + gap <= right) return POINT{(std::max)(anchor.right + gap, work.left), y};
    if (anchor.left - gap - window.cx >= work.left) return POINT{(std::min)(anchor.left - gap - window.cx, right), y};
    if (anchor.bottom + gap <= bottom) return POINT{x, (std::max)(anchor.bottom + gap, work.top)};
    if (anchor.top - gap - window.cy >= work.top) return POINT{x, (std::min)(anchor.top - gap - window.cy, bottom)};
    return std::nullopt;
}

SIZE SizeOnMonitor(SIZE current, UINT currentDpi, HMONITOR monitor) {
    DEVICE_SCALE_FACTOR scale{};
    if (FAILED(GetScaleFactorForMonitor(monitor, &scale))) return current;
    const UINT dpi = MulDiv(96, scale, 100);
    return {MulDiv(current.cx, dpi, currentDpi), MulDiv(current.cy, dpi, currentDpi)};
}

static_assert(OutsideAnchor({20, 20, 80, 80}, {0, 0, 240, 240}, {100, 100}, 10)->x == 90);
static_assert(OutsideAnchor({140, 20, 220, 80}, {0, 0, 240, 240}, {100, 100}, 10)->x == 30);
static_assert(OutsideAnchor({20, 20, 220, 80}, {0, 0, 240, 240}, {100, 100}, 10)->y == 90);
static_assert(OutsideAnchor({20, 160, 220, 220}, {0, 0, 240, 240}, {100, 100}, 10)->y == 50);
static_assert(OutsideAnchor({0, 0, 240, 240}, {-240, -40, 0, 200}, {100, 100}, 10)->x == -110);

} // namespace

void PositionWindowOutsideAnchor(HWND hwnd, HWND anchorWnd) {
    RECT anchor{}, dialog{};
    if (!GetWindowRect(anchorWnd, &anchor) || !GetWindowRect(hwnd, &dialog)) return;
    const auto home = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    const int gap = MulDiv(10, (std::max)(96u, GetDpiForWindow(anchorWnd)), 96);
    struct Placement {
        HMONITOR home;
        RECT anchor;
        SIZE size;
        UINT dpi;
        int gap;
        std::optional<POINT> best;
        int64_t distance = (std::numeric_limits<int64_t>::max)();
    } placement{home, anchor, {dialog.right - dialog.left, dialog.bottom - dialog.top},
        (std::max)(96u, GetDpiForWindow(hwnd)), gap};
    MONITORINFO info{sizeof(info)};
    if (GetMonitorInfoW(home, &info)) {
        const auto size = SizeOnMonitor(placement.size, placement.dpi, home);
        placement.best = OutsideAnchor(anchor, info.rcWork, size, gap);
        if (!placement.best) placement.best = OutsideAnchor(anchor, info.rcWork, size, 0);
    }
    if (!placement.best) {
        EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR monitor, HDC, LPRECT, LPARAM arg) -> BOOL {
            auto& p = *reinterpret_cast<Placement*>(arg);
            MONITORINFO info{sizeof(info)};
            if (monitor == p.home || !GetMonitorInfoW(monitor, &info)) return TRUE;
            const auto size = SizeOnMonitor(p.size, p.dpi, monitor);
            auto pos = OutsideAnchor(p.anchor, info.rcWork, size, p.gap);
            if (!pos) pos = OutsideAnchor(p.anchor, info.rcWork, size, 0);
            if (!pos) return TRUE;
            const int64_t dx = 2LL * pos->x + size.cx - p.anchor.left - p.anchor.right;
            const int64_t dy = 2LL * pos->y + size.cy - p.anchor.top - p.anchor.bottom;
            const auto distance = dx * dx + dy * dy;
            if (distance < p.distance) {
                p.best = pos;
                p.distance = distance;
            }
            return TRUE;
        }, reinterpret_cast<LPARAM>(&placement));
    }
    if (placement.best) {
        SetWindowPos(hwnd, nullptr, placement.best->x, placement.best->y, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    } else {
        PositionWindowNearAnchor(hwnd, anchorWnd);
    }
}
