#pragma once

#include <windows.h>

// Best-effort wrapper around SetWindowDisplayAffinity(WDA_EXCLUDEFROMCAPTURE).
// Intended ONLY for short-lived transient status popups (OcrProgressWindow,
// OcrCopyToastWindow) so they never appear in captures or screen shares.
// Never apply to PinnedImageWindow or OverlayWindow.
bool SetWindowExcludeFromCapture(HWND hwnd, bool exclude);

// Recording overlays may only be shown if they are fully excluded.
bool RequireWindowCaptureExclusion(HWND hwnd);
