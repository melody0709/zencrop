#pragma once
#include <windows.h>
#include <string>

// Hover magnifier color text formatting.
//
// Implements four CSS-friendly built-in presets (#HEX -> HEX -> RGB -> HSL)
// and placeholder substitution for color, cursor-position, and selection values.
// The placeholder grammar: '%' + 2-char key + optional 1-char suffix.
// Suffixes (when present) make the placeholder 4 chars; without a suffix the
// default rendering is decimal integer (or formatted string for %Hs/%Hl).

struct HoverColorFormat {
    const wchar_t* name;
    const wchar_t* tmpl;
};

extern const HoverColorFormat kHoverColorFormats[4];
extern const int kHoverColorFormatCount;

// Convert COLORREF (0x00BBGGRR) to standard HSL:
//   hueDeg   - 0..359
//   satPct   - 0.0..100.0
//   lightPct - 0.0..100.0
void ScreenshotRgbToHsl(COLORREF color, int& hueDeg, double& satPct, double& lightPct);

// Format color text by substituting placeholders in `tmpl`.
//   color        - sampled pixel color
//   mousePos     - current cursor position (screen coords)
//   screenshotRect - current crop rect (screen coords)
std::wstring FormatHoverColorText(COLORREF color,
                                  const std::wstring& tmpl,
                                  POINT mousePos,
                                  RECT screenshotRect);

// Convenience: format using the preset at `formatIndex` (0..3).
std::wstring FormatHoverColorByIndex(COLORREF color, int formatIndex,
                                     POINT mousePos, RECT screenshotRect);

// Cycle to the next format index: (index + 1) % kHoverColorFormatCount.
int GetNextHoverColorFormat(int currentIndex);

// Convert a COLORREF to "#RRGGBB" (uppercase). Used by the HEX presets and
// exposed here so other modules (e.g. clipboard copy) can reuse it.
std::wstring HoverColorToHex(COLORREF c);
