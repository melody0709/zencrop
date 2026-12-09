#pragma once

// Shared "OCR and copy" shortcut policy (Shift+C). Used by:
// - Screenshot overlay Adjust (toolbar Copy OCR / silent clipboard path)
// - OCR crop overlay Adjust when silent-copy is enabled (no result window/history)
// Keep this independent of HWND so overlay dispatch and contract tests share
// the exact modifier precedence.
constexpr bool ScreenshotIsCopyOcrShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return virtualKey == 'C' && shift && !ctrl && !alt;
}

// Pin screenshot selection to screen (Shift+D) in screenshot Adjust mode.
constexpr bool ScreenshotIsPinShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return virtualKey == 'D' && shift && !ctrl && !alt;
}

constexpr bool ScreenshotIsToggleShortcutHintsShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    // 0x70 is VK_F1; keep this policy header independent of windows.h.
    return virtualKey == 0x70u && !ctrl && !shift && !alt;
}

// LongShot is deliberately non-activating so the captured application keeps
// wheel focus. Its Ctrl+C route is therefore shared by WM_HOTKEY dispatch and
// the focused-window fallback instead of relying on WM_KEYDOWN alone.
constexpr bool ScreenshotIsLongShotCopyShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return virtualKey == 'C' && ctrl && !shift && !alt;
}

constexpr bool ScreenshotIsLongShotCloseShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    // 0x1b is VK_ESCAPE; keep this policy header independent of windows.h.
    return virtualKey == 0x1bu && !ctrl && !shift && !alt;
}

constexpr bool ScreenshotIsUndoShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return virtualKey == 'Z' && ctrl && !shift && !alt;
}

constexpr bool ScreenshotIsRedoShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return (virtualKey == 'Y' && ctrl && !shift && !alt) ||
           (virtualKey == 'Z' && ctrl && shift && !alt);
}

constexpr bool ScreenshotIsRepeatSelectionShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return virtualKey == 'R' && !ctrl && !shift && !alt;
}

// Toggle hover magnifier coordinate display mode (global vs selection-relative): Shift+P.
constexpr bool ScreenshotIsToggleColorCoordModeShortcut(
    unsigned int virtualKey,
    bool ctrl,
    bool shift,
    bool alt)
{
    return virtualKey == 'P' && shift && !ctrl && !alt;
}
