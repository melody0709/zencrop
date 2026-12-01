#include "WindowCapturePrivacy.h"

namespace {
constexpr DWORD kWdaExcludeFromCaptureValue = 0x00000011;
}

bool SetWindowExcludeFromCapture(HWND hwnd, bool exclude) {
    if (!hwnd || !IsWindow(hwnd)) {
        return false;
    }
    return SetWindowDisplayAffinity(
        hwnd, exclude ? kWdaExcludeFromCaptureValue : WDA_NONE) != FALSE;
}

bool RequireWindowCaptureExclusion(HWND hwnd) {
    DWORD affinity = 0;
    return SetWindowExcludeFromCapture(hwnd, true) &&
        GetWindowDisplayAffinity(hwnd, &affinity) && affinity == kWdaExcludeFromCaptureValue;
}
