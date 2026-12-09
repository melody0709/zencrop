#include "ScreenshotColorFormat.h"
#include "ScreenshotImageUtils.h"
#include "core/WideFormatPrimitives.h"
#include "core/WideFormatNumbers.h"
#include "core/WideColorUtils.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <format>

// Four CSS-friendly built-in color format presets: #HEX -> HEX -> RGB -> HSL.
// Supported placeholders:
//   %Re %Gr %Bl  - red / green / blue (0..255)
//   %Al          - alpha (always 255 for screen pixels)
//   %Hu %Sb %Va  - HSV hue (0..359) / saturation (0..100) / value (0..100)
//   %Hh %Hs %Hl  - HSL hue (0..359) / saturation (0.0%..100.0%) / lightness (0.0%..100.0%)
//   %Mx %My      - mouse x / y (screen coords)
//   %Rx %Ry %Rw %Rh - rect left / top / width / height
const HoverColorFormat kHoverColorFormats[4] = {
    { L"#HEX", L"#%ReX%GrX%BlX" },
    { L"HEX",  L"%ReX%GrX%BlX" },
    { L"RGB",  L"rgb(%Re, %Gr, %Bl)" },
    { L"HSL",  L"hsl(%Hh, %Hs, %Hl)" },
};
const int kHoverColorFormatCount = 4;

void ScreenshotRgbToHsl(COLORREF color, int& hueDeg, double& satPct, double& lightPct) {
    const double r = static_cast<double>(WideUnpackR(static_cast<unsigned int>(color))) / 255.0;
    const double g = static_cast<double>(WideUnpackG(static_cast<unsigned int>(color))) / 255.0;
    const double b = static_cast<double>(WideUnpackB(static_cast<unsigned int>(color))) / 255.0;
    const double cmax = (std::max)({ r, g, b });
    const double cmin = (std::min)({ r, g, b });
    const double delta = cmax - cmin;

    const double l = (cmax + cmin) * 0.5;
    double s = 0.0;
    double h = 0.0;
    if (delta > 1e-9) {
        const double denom = 1.0 - std::abs(2.0 * l - 1.0);
        s = denom > 1e-9 ? (delta / denom) : 0.0;
        if (cmax == r) {
            h = 60.0 * std::fmod((g - b) / delta, 6.0);
        } else if (cmax == g) {
            h = 60.0 * (((b - r) / delta) + 2.0);
        } else {
            h = 60.0 * (((r - g) / delta) + 4.0);
        }
        if (h < 0.0) {
            h += 360.0;
        }
    }

    int roundedHue = static_cast<int>(std::lround(h)) % 360;
    if (roundedHue < 0) {
        roundedHue += 360;
    }
    hueDeg = roundedHue;
    satPct = std::clamp(s * 100.0, 0.0, 100.0);
    lightPct = std::clamp(l * 100.0, 0.0, 100.0);
}

std::wstring HoverColorToHex(COLORREF c) {
    // OWN-80: pure color hex format (WideStringUtils); COLORREF == 0x00BBGGRR.
    return WideColorToHex(static_cast<unsigned int>(c));
}

namespace {

// Suffix characters recognized after a 2-char placeholder key:
// 'x' = lowercase hex, 'X' = uppercase hex,
// 'h'/'H' = hex without prefix, 'f'/'F' = float, 'p' = percentage,
// 'i' = integer (explicit), 's' = string (no-op for ints).
bool IsFormatSuffixChar(wchar_t ch) {
    return ch == L'x' || ch == L'X' || ch == L'h' || ch == L'H' ||
           ch == L'f' || ch == L'F' || ch == L'p' || ch == L'i' || ch == L's';
}

// Render an integer value according to a suffix character (or default decimal).
// OWN-114: pure hex/float/int/percent formatters (WideStringUtils).
std::wstring RenderInt(int value, wchar_t suffix) {
    switch (suffix) {
    case L'x':
        return WideFormatHexLower02(static_cast<unsigned>(value));
    case L'X':
        return WideFormatHexUpper02(static_cast<unsigned>(value));
    case L'h':
        return WideFormatHexLower(static_cast<unsigned>(value));
    case L'H':
        return WideFormatHexUpper(static_cast<unsigned>(value));
    case L'f':
        return WideFormatFloat2(static_cast<double>(value));
    case L'F':
        return WideFormatFloat1(static_cast<double>(value));
    case L'p':
        return WideFormatPercentLabel(value);
    case 0:
    case L'i':
    case L's':
    default:
        return WideFormatIntLabel(value);
    }
}

// Resolve a 2-char placeholder key to its integer value.
// Returns true and sets `out` on success; false if the key is unknown.
bool ResolvePlaceholder(const std::wstring& key, COLORREF color,
                        POINT mousePos, RECT screenshotRect, int& out) {
    if (key == L"Re") { out = WideUnpackR(static_cast<unsigned int>(color)); return true; }
    if (key == L"Gr") { out = WideUnpackG(static_cast<unsigned int>(color)); return true; }
    if (key == L"Bl") { out = WideUnpackB(static_cast<unsigned int>(color)); return true; }
    if (key == L"Al") { out = 255; return true; }
    if (key == L"Mx") { out = mousePos.x; return true; }
    if (key == L"My") { out = mousePos.y; return true; }
    if (key == L"Rx") { out = screenshotRect.left; return true; }
    if (key == L"Ry") { out = screenshotRect.top; return true; }
    if (key == L"Rw") { out = screenshotRect.right - screenshotRect.left; return true; }
    if (key == L"Rh") { out = screenshotRect.bottom - screenshotRect.top; return true; }
    if (key == L"Hu" || key == L"Sb" || key == L"Va") {
        int h = 0, s = 0, v = 0;
        ScreenshotRgbToHsvLocal(color, h, s, v);
        if (key == L"Hu") { out = h; return true; }
        if (key == L"Sb") { out = s; return true; }
        out = v; return true;
    }
    if (key == L"Hh") {
        int h = 0;
        double s = 0.0, l = 0.0;
        ScreenshotRgbToHsl(color, h, s, l);
        out = h;
        return true;
    }
    return false;
}

bool ResolveFormattedPlaceholder(const std::wstring& key, COLORREF color, std::wstring& out) {
    if (key != L"Hs" && key != L"Hl") {
        return false;
    }
    int h = 0;
    double s = 0.0, l = 0.0;
    ScreenshotRgbToHsl(color, h, s, l);
    out = std::format(L"{:.1f}%", key == L"Hs" ? s : l);
    return true;
}

} // namespace

std::wstring FormatHoverColorText(COLORREF color,
                                  const std::wstring& tmpl,
                                  POINT mousePos,
                                  RECT screenshotRect) {
    std::wstring result;
    result.reserve(tmpl.size() + 16);
    size_t i = 0;
    while (i < tmpl.size()) {
        if (tmpl[i] != L'%' || i + 2 >= tmpl.size()) {
            result += tmpl[i];
            i++;
            continue;
        }
        // Potential placeholder: '%' + 2-char key.
        std::wstring key = tmpl.substr(i + 1, 2);
        std::wstring formattedText;
        if (ResolveFormattedPlaceholder(key, color, formattedText)) {
            result += formattedText;
            i += 3;
            continue;
        }
        int value = 0;
        if (!ResolvePlaceholder(key, color, mousePos, screenshotRect, value)) {
            result += tmpl[i];
            i++;
            continue;
        }
        // Check for optional suffix char.
        wchar_t suffix = 0;
        if (i + 3 < tmpl.size() && IsFormatSuffixChar(tmpl[i + 3])) {
            suffix = tmpl[i + 3];
            result += RenderInt(value, suffix);
            i += 4;
        } else {
            result += RenderInt(value, 0);
            i += 3;
        }
    }
    return result;
}

std::wstring FormatHoverColorByIndex(COLORREF color, int formatIndex,
                                     POINT mousePos, RECT screenshotRect) {
    if (formatIndex < 0 || formatIndex >= kHoverColorFormatCount) {
        formatIndex = 0;
    }
    return FormatHoverColorText(color, kHoverColorFormats[formatIndex].tmpl,
                                mousePos, screenshotRect);
}

int GetNextHoverColorFormat(int currentIndex) {
    if (currentIndex < 0 || currentIndex >= kHoverColorFormatCount) {
        return 0;
    }
    return (currentIndex + 1) % kHoverColorFormatCount;
}
