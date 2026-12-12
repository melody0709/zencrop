#include "TranslationResultWindow.h"
#include "TranslationNamingFormatter.h"
#include "TranslationProviderCatalog.h"
#include "TranslationSpeechPlayer.h"

#include "core/AppMessages.h"
#include "core/ClipboardUtils.h"
#include "core/OcrModelRegistry.h"
#include "core/Settings.h"
#include "core/Strings.h"
#include "core/Utils.h"
#include "core/WideFormatUtils.h"
#include "ocr/OcrMarkdownPreviewHost.h"
#include "selection/SelectionTypes.h"
#include "window/AlwaysOnTop.h"

#include <commctrl.h>
#include <dwmapi.h>
#include <shellscalingapi.h>
#include <uxtheme.h>
#include <windowsx.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <exception>
#include <mutex>

namespace translation {
namespace {

struct AsyncErrorPayload {
    uint64_t workflowGeneration = 0;
    std::wstring message;
    bool retryOcr = false;
};

std::mutex g_asyncErrorDeliveryMutex;

// Translation result UI has its own 150%-DPI design baseline.  This keeps the
// card rhythm close to the screenshot workflow instead of inheriting the
// compact classic-dialog proportions used by the rest of the Win32 shell.
constexpr UINT kTranslationDesignDpi = 144;
constexpr int kTranslationTextEditMargin = 16;
constexpr int kTranslationMetadataTextInset = 12;
constexpr int kTranslationHeaderIconInset = 12;
constexpr int kTranslationControlRowGap = 6;
constexpr int kTranslationCardFooterHeight = 24;
constexpr int kTranslationCardFooterGap = 4;
constexpr int kTranslationSourceMinHeight = 180;
constexpr int kTranslationTranslationMinHeight = 150;
constexpr int kTranslationSourceDefaultPercent = 36;
constexpr int kTranslationSourceMaxPercent = 50;
constexpr int kTranslationAutomaticMinimumWidth = 800;
// The compact OCR header keeps the selector combos, the OCR route combo and the
// recognize button on a single row, so it needs more width than the shared
// minimum: with every combo at the shared floor (150) that row already measures
// ~890 design units, and the common label set needs ~900. Every other case
// (selected-text translation, bordered windows) keeps the shared minimum.
constexpr int kTranslationCompactOcrMinimumWidth = 980;
// The quick OCR single card (original text only) has no Source toggle and no
// translation card: it opens around 900 wide and may shrink to one short line.
constexpr int kTranslationOcrReviewSingleMinimumWidth = 900;
constexpr int kTranslationOcrReviewSingleMinimumHeight = 170;
// The compact header paints every combo at one width so the row reads as a set:
// a row of four mismatched boxes looks accidental, and the provider must keep
// room for longer profile names even while a short one is selected. The shared
// width follows the longest label currently shown, bounded to [150, 200].
constexpr int kTranslationCompactComboMinWidth = 150;
constexpr int kTranslationCompactComboMaxWidth = 200;
constexpr int kTranslationPreviewMetricSafety = 6;
// Share of the monitor width the window may take. Deliberately just under half:
// at exactly half, a window aligned with the selection fits on only one side of
// it, which pushed the placement to the other side far more often than the free
// space justified.
constexpr int kTranslationWidthCeilingPercent = 45;
constexpr ULONGLONG kTranslationResizeAnimationDurationMs = 120;
constexpr UINT kTranslationResizeAnimationFrameMs = 15;

constexpr COLORREF kWindowBackground = RGB(29, 29, 32);
constexpr COLORREF kCardBackground = RGB(9, 9, 10);
constexpr COLORREF kCardBorder = RGB(38, 38, 43);
constexpr COLORREF kTextPrimary = RGB(244, 244, 247);
constexpr COLORREF kTextMuted = RGB(164, 164, 174);
constexpr COLORREF kAccent = RGB(49, 130, 246);
constexpr COLORREF kAccentHover = RGB(68, 145, 255);
constexpr COLORREF kAccentPressed = RGB(36, 107, 218);
constexpr COLORREF kControlBackground = RGB(33, 33, 37);
constexpr COLORREF kControlHover = RGB(46, 46, 52);
constexpr COLORREF kControlPressed = RGB(25, 25, 29);
constexpr COLORREF kControlBorder = RGB(62, 62, 70);
constexpr COLORREF kControlBorderHover = RGB(88, 88, 98);
constexpr COLORREF kControlBorderPressed = RGB(75, 111, 165);
constexpr COLORREF kCloseHover = RGB(145, 49, 53);
constexpr int kDwmWindowCornerPreference = 33;
constexpr int kDwmBorderColor = 34;
constexpr DWORD kDwmRoundCornerPreference = 2;
constexpr UINT kTranslationChildKeyboardMessage = WM_APP + 74;
constexpr UINT kTranslationChildZoomMessage = WM_APP + 75;
constexpr UINT kReplaceOutcomeMessage = WM_APP + 76;
constexpr WPARAM kTranslationChildKeyShift = static_cast<WPARAM>(1) << 16;
constexpr WPARAM kTranslationChildKeyControl = static_cast<WPARAM>(1) << 17;
constexpr UINT_PTR kTranslationChildKeyboardSubclass = 1;

// Track visibility through the control's own WS_VISIBLE style, not
// IsWindowVisible(): the latter also reports FALSE for children of a
// not-yet-shown top-level window, so hiding a control before Show() was
// dropped as a no-op. The control then kept both its style and its startup
// geometry and reappeared once the parent was displayed, leaving a stale
// source footer ("Copy" / "Characters: N") over the translation card.
void SetControlVisible(HWND control, bool visible) {
    if (!control) return;
    const bool currentlyVisible =
        (GetWindowLongPtrW(control, GWL_STYLE) & WS_VISIBLE) != 0;
    if (currentlyVisible == visible) return;
    ShowWindow(control, visible ? SW_SHOW : SW_HIDE);
}

bool IsIdleStageText(const std::wstring& text) {
    return text.empty() || text == L"Ready" || text == L"\u5c31\u7eea";
}

bool StageLabelNeedsPresentation(HWND control) {
    if (!control) return false;
    const int length = GetWindowTextLengthW(control);
    std::wstring text(static_cast<size_t>((std::max)(0, length)) + 1, L'\0');
    if (length > 0) GetWindowTextW(control, text.data(), length + 1);
    text.resize(static_cast<size_t>((std::max)(0, length)));
    return !IsIdleStageText(text);
}

bool SetControlText(HWND control, const std::wstring& text) {
    if (!control) return false;
    const int length = GetWindowTextLengthW(control);
    std::wstring current(static_cast<size_t>((std::max)(0, length)) + 1, L'\0');
    if (length > 0) GetWindowTextW(control, current.data(), length + 1);
    current.resize(static_cast<size_t>((std::max)(0, length)));
    if (current == text) return false;
    SetWindowTextW(control, text.c_str());
    return true;
}

UINT NativeWindowDpi(HWND hwnd) {
    const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
    return dpi ? dpi : kTranslationDesignDpi;
}

int ScaleForDpi(int value, UINT dpi) {
    return (std::max)(1, MulDiv(value, static_cast<int>(dpi),
        static_cast<int>(kTranslationDesignDpi)));
}

UINT MonitorDpi(HMONITOR monitor) {
    UINT x = 0;
    UINT y = 0;
    if (monitor && SUCCEEDED(GetDpiForMonitor(monitor, MDT_EFFECTIVE_DPI, &x, &y)) && x != 0) {
        return x;
    }
    return kTranslationDesignDpi;
}

// Keeps an anchored top-left inside the work area without shifting a window that
// already fits. The nudge is a last resort so a grown window cannot leave the
// screen, and gap 0 means a window sitting flush against an edge stays there.
POINT ClampAnchoredPosition(POINT position, const SIZE& size) {
    const HMONITOR monitor = MonitorFromPoint(position, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo = { sizeof(monitorInfo) };
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) return position;
    position.x = ClampWindowCoordinate(
        position.x, size.cx, monitorInfo.rcWork.left, monitorInfo.rcWork.right, 0);
    position.y = ClampWindowCoordinate(
        position.y, size.cy, monitorInfo.rcWork.top, monitorInfo.rcWork.bottom, 0);
    return position;
}

HFONT DefaultFont(UINT dpi) {
    NONCLIENTMETRICSW metrics = { sizeof(metrics) };
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(metrics), &metrics, 0);
    const UINT systemDpi = GetDpiForSystem();
    if (dpi != 0 && systemDpi != 0 && dpi != systemDpi) {
        if (metrics.lfMessageFont.lfHeight != 0) {
            metrics.lfMessageFont.lfHeight = MulDiv(
                metrics.lfMessageFont.lfHeight, static_cast<int>(dpi),
                static_cast<int>(systemDpi));
        }
        if (metrics.lfMessageFont.lfWidth != 0) {
            metrics.lfMessageFont.lfWidth = MulDiv(
                metrics.lfMessageFont.lfWidth, static_cast<int>(dpi),
                static_cast<int>(systemDpi));
        }
    }
    return CreateFontIndirectW(&metrics.lfMessageFont);
}

HFONT CompactDefaultFont(UINT dpi) {
    zencrop::ScopedHFONT base(DefaultFont(dpi));
    if (!base) return nullptr;
    LOGFONTW logFont = {};
    if (GetObjectW(base.get(), sizeof(logFont), &logFont) <= 0) {
        return nullptr;
    }

    const int step = ScaleForDpi(1, dpi);
    if (logFont.lfHeight < 0) {
        logFont.lfHeight += static_cast<LONG>(step);
    } else if (logFont.lfHeight > 0) {
        logFont.lfHeight = (std::max)(static_cast<LONG>(1),
            logFont.lfHeight - static_cast<LONG>(step));
    }
    return CreateFontIndirectW(&logFont);
}

HFONT TitleFont(UINT dpi) {
    return CreateFontW(-ScaleForDpi(18, dpi), 0, 0, 0, FW_SEMIBOLD,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

HFONT TextFont(int fontSize, UINT dpi) {
    const int scaledSize = ScaleForDpi((std::clamp)(fontSize, 8, 32), dpi);
    return CreateFontW(-scaledSize, 0, 0, 0, FW_NORMAL,
        FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

// Retain OCR hard line breaks in both cards. The native multiline edit still
// performs automatic soft wrapping for long lines, so reflow follows the card
// width without losing the source layout that the translation must mirror.
std::wstring NormalizeCardTextForWrap(const std::wstring& text) {
    std::wstring normalized;
    normalized.reserve(text.size());
    size_t cursor = 0;
    while (cursor < text.size()) {
        const wchar_t current = text[cursor];
        if (current != L'\r' && current != L'\n') {
            normalized.push_back(current);
            ++cursor;
            continue;
        }
        if (current == L'\r' && cursor + 1 < text.size() && text[cursor + 1] == L'\n') {
            ++cursor;
        }
        normalized += L"\r\n";
        ++cursor;
    }
    return normalized;
}

int MeasureWrappedTextHeight(HDC hdc, HFONT font, const std::wstring& text, int width) {
    if (!hdc || !font || width <= 0) return 0;
    HGDIOBJ previousFont = SelectObject(hdc, font);
    TEXTMETRICW metrics = {};
    const int lineHeight = GetTextMetricsW(hdc, &metrics)
        ? metrics.tmHeight + metrics.tmExternalLeading : 1;
    std::wstring measuredText = text.empty() ? L" " : text;
    RECT measured = { 0, 0, width, lineHeight };
    DrawTextW(hdc, measuredText.c_str(), -1, &measured,
        DT_CALCRECT | DT_EDITCONTROL | DT_NOPREFIX | DT_WORDBREAK);
    SelectObject(hdc, previousFont);
    return (std::max)(lineHeight,
        static_cast<int>(measured.bottom - measured.top));
}

int MeasureUsefulTextWidth(HDC hdc, HFONT font, const std::wstring& text, int maxWidth) {
    if (!hdc || !font || maxWidth <= 0) return 0;
    HGDIOBJ previousFont = SelectObject(hdc, font);
    int longest = 0;
    size_t lineStart = 0;
    for (size_t index = 0; index <= text.size(); ++index) {
        const bool lineEnd = index == text.size() || text[index] == L'\r' ||
            text[index] == L'\n';
        if (!lineEnd) continue;
        if (index > lineStart) {
            SIZE lineSize = {};
            GetTextExtentPoint32W(hdc, text.c_str() + lineStart,
                static_cast<int>(index - lineStart), &lineSize);
            longest = (std::max)(longest, static_cast<int>(lineSize.cx));
        }
        if (index < text.size() && text[index] == L'\r' &&
            index + 1 < text.size() && text[index + 1] == L'\n') {
            ++index;
        }
        lineStart = index + 1;
    }
    SelectObject(hdc, previousFont);
    return (std::min)(longest, maxWidth);
}

// The size a card asks for must come from the text it renders, but the stored
// text is Markdown. A link draws only its label and keeps the target invisible,
// so measuring the raw text counted the whole URL: a captured hyperlinked title
// (a YouTube video title, say) was enough to push the width requirement past the
// ceiling and pin the window at its widest, far past the longest rendered line.
// Only the link and image targets are dropped here -- emphasis markers and list
// prefixes stay, because "*", "_" and "-" also occur as ordinary characters and
// under-measuring them would be worse than the few pixels they add.
std::wstring MarkdownDisplayText(const std::wstring& text) {
    std::wstring display;
    display.reserve(text.size());
    for (size_t index = 0; index < text.size();) {
        // "![alt](target)" and "[label](target)" both render as their text.
        const bool image = text[index] == L'!' && index + 1 < text.size() &&
            text[index + 1] == L'[';
        if (text[index] == L'[' || image) {
            const size_t labelStart = index + (image ? 2 : 1);
            const size_t labelEnd = text.find(L']', labelStart);
            if (labelEnd != std::wstring::npos && labelEnd + 1 < text.size() &&
                text[labelEnd + 1] == L'(') {
                const size_t targetEnd = text.find(L')', labelEnd + 2);
                if (targetEnd != std::wstring::npos) {
                    display.append(text, labelStart, labelEnd - labelStart);
                    index = targetEnd + 1;
                    continue;
                }
            }
        }
        display.push_back(text[index]);
        ++index;
    }
    return display;
}

// The height a card needs comes from the renderer that is actually showing it.
// A native estimate must never outrank a live preview measurement: it is taken
// with a different font and does not scale with the preview's zoom, so taking
// the max() of the two would keep the window from shrinking when the user zooms
// out (the estimate stays at its zoom-1.0 size while the preview shrinks).
int ResolveCardContentHeight(
    int nativeTextHeight, int nativeAllowance,
    bool previewShown, bool previewMetricsValid, int previewHeight) {
    if (previewShown && previewMetricsValid && previewHeight > 0) return previewHeight;
    return nativeTextHeight + nativeAllowance;
}

std::wstring CharacterCountText(const std::wstring& text) {
    return (S::IsChinese() ? L"\u5b57\u7b26: " : L"Characters: ") +
        std::to_wstring(text.size());
}

// OCR engine display names mirror the Settings > OCR "Mode" wording, so the
// translation window's OCR route reads exactly like the mode picked there.
// "paddle_local" (PaddleOCR-VL with document parsing off) is not offered by the
// route menu -- its local entry is the document-parsing variant -- but it can
// still be the resolved engine, so it keeps an explicit suffix.
std::wstring FriendlyOcrProviderLabel(const std::wstring& provider) {
    if (provider == L"local") {
        return S::IsChinese() ? L"\u672c\u5730\uff08Windows OCR\uff09"
                              : L"Local (Windows OCR)";
    }
    if (provider == L"paddle_local_doc") {
        // The route menu keeps the full Settings wording ("PaddleOCR-VL <ver>
        // Local"); the button/badge drops the " Local" suffix to fit the shared
        // one-row header.
        return OcrModelRegistryActivePaddleVlDisplayNameFromSettings();
    }
    if (provider == L"paddle_local") {
        return OcrModelRegistryActivePaddleVlDisplayNameFromSettings() +
            (S::IsChinese() ? L" \u56fe\u50cf" : L" Image");
    }
    if (provider == L"paddle_cloud") {
        return S::IsChinese() ? L"PaddleOCR \u4e91\u7aef" : L"PaddleOCR Cloud";
    }
    if (provider == L"ppocrv6_onnx") {
        return S::IsChinese() ? L"PP-OCRv6 \u672c\u5730" : L"PP-OCRv6 Local";
    }
    return provider;
}

std::wstring CompactOcrRouteLabel(const std::wstring& route) {
    if (route == L"current") {
        return S::IsChinese() ? L"\u5f53\u524d\u8bbe\u7f6e" : L"Current settings";
    }
    return FriendlyOcrProviderLabel(route);
}

std::wstring OcrRouteButtonLabel(const std::wstring& route) {
    return (S::IsChinese() ? L"OCR\uff1a" : L"OCR: ") + CompactOcrRouteLabel(route);
}

std::wstring ProviderButtonLabel(const std::wstring& displayName) {
    return (S::IsChinese() ? L"Provider\uff1a" : L"Provider: ") + displayName;
}

std::wstring ShortResolvedLanguageTag(const std::wstring& code) {
    const bool zh = S::IsChinese();
    if (code == L"en") return zh ? L"\u82f1\u8bed" : L"EN";
    if (code == L"zh-Hans") return zh ? L"\u4e2d\u6587" : L"CN";
    if (code == L"zh-Hant") return zh ? L"\u7e41\u4e2d" : L"TW";
    if (code == L"ja") return zh ? L"\u65e5\u8bed" : L"JA";
    if (code == L"ko") return zh ? L"\u97e9\u8bed" : L"KO";
    return {};
}

std::wstring VisualLanguageLabel(bool sourceLanguage, const std::wstring& code,
                                 const std::wstring& fullLabel, bool compactHeader,
                                 const std::wstring& resolvedCode = {}) {
    if (code == L"auto") {
        const std::wstring tag = ShortResolvedLanguageTag(resolvedCode);
        if (!tag.empty()) {
            return (S::IsChinese() ? L"\u81ea\u52a8 \u00b7 " : L"Auto \u00b7 ") + tag;
        }
        if (!compactHeader) return fullLabel;
        if (sourceLanguage) {
            return S::IsChinese() ? L"\u81ea\u52a8" : L"Auto";
        }
        return S::IsChinese() ? L"\u4e2d\u82f1\u4e92\u8bd1" : L"CN \u2194 EN";
    }
    return fullLabel;
}

void ConfigureCompactPopupMenu(HMENU menu) {
    if (!menu) return;
    MENUINFO info = { sizeof(info) };
    info.fMask = MIM_STYLE;
    info.dwStyle = MNS_NOCHECK;
    SetMenuInfo(menu, &info);
}

bool AppendCompactPopupItem(HMENU menu, UINT id, const std::wstring& label) {
    if (!menu) return false;
    // The owner-draw menu is modal and the backing vectors remain unchanged
    // until TrackPopupMenuEx returns; callers must preserve that lifetime.
    MENUITEMINFOW item = { sizeof(item) };
    item.fMask = MIIM_FTYPE | MIIM_ID | MIIM_DATA;
    item.fType = MFT_OWNERDRAW;
    item.wID = id;
    item.dwItemData = reinterpret_cast<ULONG_PTR>(label.c_str());
    return InsertMenuItemW(menu, GetMenuItemCount(menu), TRUE, &item) != FALSE;
}

void MeasureCompactPopupItem(MEASUREITEMSTRUCT& measure, HFONT font, UINT dpi,
                             int anchorWidth = 0, bool anchorIsEngineLabel = false) {
    const wchar_t* label = reinterpret_cast<const wchar_t*>(measure.itemData);
    if (!label || !font) return;
    HDC dc = GetDC(nullptr);
    if (!dc) return;
    HGDIOBJ previousFont = SelectObject(dc, font);
    SIZE textSize = {};
    GetTextExtentPoint32W(dc, label, lstrlenW(label), &textSize);
    TEXTMETRICW metrics = {};
    GetTextMetricsW(dc, &metrics);
    SelectObject(dc, previousFont);
    ReleaseDC(nullptr, dc);

    const int horizontalPadding = ScaleForDpi(24, dpi);
    const int verticalPadding = ScaleForDpi(8, dpi);
    const int textWidth = static_cast<int>(textSize.cx);
    const int lineHeight = static_cast<int>(metrics.tmHeight);
    int itemWidth = (std::max)(ScaleForDpi(80, dpi), textWidth + horizontalPadding);
    if (anchorWidth > 0) {
        const int textPadding = ScaleForDpi(anchorIsEngineLabel ? 8 : 10, dpi);
        const int arrowWidth = ScaleForDpi(22, dpi);
        const int arrowMargin = ScaleForDpi(4, dpi);
        const int menuOverhang = ScaleForDpi(10, dpi);
        const int anchorTextWidth = (std::max)(
            0, anchorWidth - textPadding - arrowWidth - arrowMargin - menuOverhang);
        itemWidth = (std::max)(itemWidth, anchorTextWidth + horizontalPadding);
    }
    measure.itemWidth = static_cast<UINT>(itemWidth);
    measure.itemHeight = static_cast<UINT>((std::max)(
        ScaleForDpi(24, dpi), lineHeight + verticalPadding));
}

void DrawCompactPopupItem(const DRAWITEMSTRUCT& draw, HFONT font, UINT dpi) {
    const wchar_t* label = reinterpret_cast<const wchar_t*>(draw.itemData);
    if (!label) return;
    const bool selected = (draw.itemState & ODS_SELECTED) != 0;
    const bool disabled = (draw.itemState & ODS_DISABLED) != 0;
    const COLORREF background = GetSysColor(selected ? COLOR_HIGHLIGHT : COLOR_MENU);
    const COLORREF foreground = GetSysColor(disabled
        ? COLOR_GRAYTEXT : (selected ? COLOR_HIGHLIGHTTEXT : COLOR_MENUTEXT));
    zencrop::ScopedHBRUSH brush(CreateSolidBrush(background));
    FillRect(draw.hDC, &draw.rcItem, brush.get());

    RECT text = draw.rcItem;
    const int padding = ScaleForDpi(12, dpi);
    text.left += padding;
    text.right -= padding;
    SetBkMode(draw.hDC, TRANSPARENT);
    SetTextColor(draw.hDC, foreground);
    HGDIOBJ previousFont = font ? SelectObject(draw.hDC, font) : nullptr;
    DrawTextW(draw.hDC, label, -1, &text,
        DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
    if (previousFont) SelectObject(draw.hDC, previousFont);
}

void FillRoundedRect(HDC hdc, const RECT& rect, int radius,
                     COLORREF fill, COLORREF border) {
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    zencrop::ScopedHBRUSH brush(CreateSolidBrush(fill));
    zencrop::ScopedHPEN pen(CreatePen(PS_SOLID, 1, border));
    zencrop::ScopedSelectObject selectBrush(hdc, brush.get());
    zencrop::ScopedSelectObject selectPen(hdc, pen.get());
    RoundRect(hdc, rect.left, rect.top, rect.right, rect.bottom,
        radius * 2, radius * 2);

    // GDI's RoundRect can leave the long edges looking slightly uneven when
    // a rounded control is painted next to clipped child windows. Redraw the
    // straight portions explicitly so card/control separators remain crisp.
    const int rectWidth = static_cast<int>(rect.right - rect.left);
    const int rectHeight = static_cast<int>(rect.bottom - rect.top);
    const int edgeRadius = (std::min)(radius, (std::min)(rectWidth, rectHeight) / 2);
    MoveToEx(hdc, rect.left + edgeRadius, rect.top, nullptr);
    LineTo(hdc, rect.right - edgeRadius, rect.top);
    MoveToEx(hdc, rect.left + edgeRadius, rect.bottom - 1, nullptr);
    LineTo(hdc, rect.right - edgeRadius, rect.bottom - 1);
    MoveToEx(hdc, rect.left, rect.top + edgeRadius, nullptr);
    LineTo(hdc, rect.left, rect.bottom - edgeRadius - 1);
    MoveToEx(hdc, rect.right - 1, rect.top + edgeRadius, nullptr);
    LineTo(hdc, rect.right - 1, rect.bottom - edgeRadius - 1);
}

bool PointInChild(HWND parent, HWND child, POINT point) {
    if (!child || !IsWindowVisible(child)) return false;
    RECT rect = {};
    if (!GetWindowRect(child, &rect)) return false;
    MapWindowPoints(HWND_DESKTOP, parent, reinterpret_cast<POINT*>(&rect), 2);
    return PtInRect(&rect, point) != FALSE;
}

POINT CalculateWindowPositionNearSource(const RECT& sourceRect, int windowWidth,
                                        int windowHeight) {
    HMONITOR monitor = MonitorFromRect(&sourceRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo = { sizeof(monitorInfo) };
    const int gap = ScaleForDpi(10, MonitorDpi(monitor));
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) {
        return { sourceRect.left, sourceRect.bottom + gap };
    }

    const bool belowFits = sourceRect.bottom + gap + windowHeight <= monitorInfo.rcWork.bottom;
    const bool aboveFits = sourceRect.top - gap - windowHeight >= monitorInfo.rcWork.top;
    POINT position = {};
    if (belowFits) {
        // Above and below the text come first, below as the preferred one.
        position.x = sourceRect.left;
        position.y = sourceRect.bottom + gap;
    } else if (aboveFits) {
        position.x = sourceRect.left;
        position.y = sourceRect.top - windowHeight - gap;
    } else {
        // Neither side above nor below the text can hold the window, so it has
        // to sit beside it, and which side is a measured choice. A hardcoded
        // preference (right first, left only as a fallback when the right could
        // not fit at all) ignored a visibly emptier left side; the width ceiling
        // being a fraction of the monitor makes "the right side just fits" the
        // common case, so that preference fired far more often than the free
        // space justified. Ties keep the left side: the fallback rule is gone
        // rather than merely reordered.
        const int leftSpace = (sourceRect.left - gap) - monitorInfo.rcWork.left;
        const int rightSpace = monitorInfo.rcWork.right - (sourceRect.right + gap);
        const bool leftHolds = leftSpace >= windowWidth;
        const bool rightHolds = rightSpace >= windowWidth;
        const bool useLeft =
            leftHolds != rightHolds ? leftHolds : leftSpace >= rightSpace;
        position.x = useLeft ? sourceRect.left - windowWidth - gap
                             : sourceRect.right + gap;
        position.y = sourceRect.top;
    }

    position.x = ClampWindowCoordinate(position.x, windowWidth,
        monitorInfo.rcWork.left, monitorInfo.rcWork.right, gap);
    position.y = ClampWindowCoordinate(position.y, windowHeight,
        monitorInfo.rcWork.top, monitorInfo.rcWork.bottom, gap);
    return position;
}

LRESULT CALLBACK TranslationChildKeyboardProc(HWND hwnd, UINT message,
                                              WPARAM wParam, LPARAM lParam,
                                              UINT_PTR, DWORD_PTR) {
    // Every subclassed child paints its own background: the owner-draw buttons
    // fill their whole rectangle in WM_DRAWITEM and the edits fill theirs from
    // WM_CTLCOLOREDIT. The erase the system performs first would paint the class
    // brush instead -- pure white for the Button class on a light system theme --
    // over the dark card, which reached the screen as a white flash whenever a
    // control was invalidated for erase (the Source/Preview button switches its
    // text on every toggle) or re-shown.
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_MOUSEWHEEL &&
        (GET_KEYSTATE_WPARAM(wParam) & MK_CONTROL) != 0) {
        HWND parent = GetParent(hwnd);
        if (parent) {
            SendMessageW(parent, kTranslationChildZoomMessage,
                GET_WHEEL_DELTA_WPARAM(wParam) > 0 ? 1 : static_cast<WPARAM>(-1),
                reinterpret_cast<LPARAM>(hwnd));
        }
        return 0;
    }
    if (message == WM_KEYDOWN &&
        (GetKeyState(VK_CONTROL) & 0x8000) != 0 &&
        (wParam == VK_OEM_PLUS || wParam == VK_ADD ||
         wParam == VK_OEM_MINUS || wParam == VK_SUBTRACT || wParam == L'0')) {
        HWND parent = GetParent(hwnd);
        if (parent) {
            const WPARAM step = (wParam == VK_OEM_PLUS || wParam == VK_ADD)
                ? 1
                : (wParam == VK_OEM_MINUS || wParam == VK_SUBTRACT)
                    ? static_cast<WPARAM>(-1)
                    : 0;
            SendMessageW(parent, kTranslationChildZoomMessage, step,
                reinterpret_cast<LPARAM>(hwnd));
        }
        return 0;
    }
    if (message == WM_KEYDOWN &&
        (wParam == VK_TAB || wParam == VK_ESCAPE ||
         (wParam == L'W' && (GetKeyState(VK_CONTROL) & 0x8000) != 0))) {
        HWND parent = GetParent(hwnd);
        if (parent) {
            WPARAM key = wParam;
            if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) key |= kTranslationChildKeyShift;
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) key |= kTranslationChildKeyControl;
            SendMessageW(parent, kTranslationChildKeyboardMessage, key,
                reinterpret_cast<LPARAM>(hwnd));
        }
        return 0;
    }
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

} // namespace

const wchar_t* TranslationResultWindow::ClassName() {
    return L"ZenCrop.TranslationResultWindow";
}

void TranslationResultWindow::RegisterClass() {
    static std::once_flag once;
    std::call_once(once, [] {
        WNDCLASSEXW wc = { sizeof(wc) };
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = &TranslationResultWindow::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = nullptr;
        wc.lpszClassName = ClassName();
        RegisterClassExW(&wc);
    });
}

TranslationResultWindow::TranslationResultWindow(
    const TranslationRequest& request,
    const TranslationLaunchContext& context,
    CommandCallback callback)
    : layoutDpi_(kTranslationDesignDpi), sourceMode_(context.mode),
      sourceRect_(context.anchorRect), callback_(std::move(callback)) {
    RegisterClass();
    createdChinese_ = S::IsChinese();
    const TranslationSettings initialSettings = LoadTranslationSettings();
    const bool ocrReview = sourceMode_ == TranslationSourceMode::OcrReview;
    if (ocrReview) {
        // 144 DPI design baseline, shared with the dashboard and this window:
        // the quick OCR card follows the OCR font and zoom preferences, not
        // the translation ones (translation zoom stays on its own setting).
        const OcrSettings ocrSettings = LoadOcrSettings();
        sourceFontSize_ = (std::clamp)(ocrSettings.ocrFontSize, 8, 32);
        sourceEditFontSize_ = ocrSettings.resultEditFontSize > 0
            ? (std::clamp)(ocrSettings.resultEditFontSize, 8, 32)
            : sourceFontSize_;
        sourcePreviewZoomFactor_ = (std::clamp)(ocrSettings.resultPreviewZoomFactor,
            kTranslationPreviewZoomMin, kTranslationPreviewZoomMax);
    } else {
        sourcePreviewZoomFactor_ = (std::clamp)(initialSettings.sourcePreviewZoomFactor,
            kTranslationPreviewZoomMin, kTranslationPreviewZoomMax);
        translationPreviewZoomFactor_ = (std::clamp)(
            initialSettings.translationPreviewZoomFactor,
            kTranslationPreviewZoomMin, kTranslationPreviewZoomMax);
        sourceFontSize_ = (std::clamp)(initialSettings.sourceFontSize,
            kTranslationSourceFontSizeMin, kTranslationSourceFontSizeMax);
        sourceEditFontSize_ = sourceFontSize_;
    }
    // The window opens on the monitor that hosts the source rect, so the layout
    // DPI must be known before the one automatic-size model can be asked for a
    // size; content-driven metrics only arrive after the previews exist.
    SetLayoutDpi(MonitorDpi(
        MonitorFromRect(&sourceRect_, MONITOR_DEFAULTTONEAREST)));
    const SIZE initialSize = CalculateAutomaticWindowSize();
    window_ = CreateWindowExW(
        // Keep the result window in the taskbar even after Show() assigns the
        // durable application window as its owner.
        WS_EX_APPWINDOW,
        ClassName(),
        WindowTitleText().c_str(),
        // A frameless popup needs these styles for standard taskbar
        // click-to-minimize behavior.
        WS_POPUP | WS_THICKFRAME | WS_CLIPCHILDREN | WS_SYSMENU | WS_MINIMIZEBOX,
        CW_USEDEFAULT, CW_USEDEFAULT, initialSize.cx, initialSize.cy,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (window_) {
        SetLayoutDpi(NativeWindowDpi(window_));
        ApplyDarkWindowChrome();
        CreateControls(request);
        if (!ocrReview) {
            // Both OCR and selected-text launches use the same source preview.
            // Selected text still keeps the editable Source mode so users can
            // correct the text before translating again.
            CreateSourcePreviewHost();
            UpdateSourceModeButton();
            CreateTranslationPreviewHost();
        }
        // The quick OCR review creates both hosts on demand instead: a plain
        // text result never spins up WebView2 for the original, and the
        // translation host waits for the first translation to pass pre-flight.
        UpdateSourceModeButton();
        const SIZE layoutSize = CalculateAutomaticWindowSize();
        RECT currentRect = {};
        if (GetWindowRect(window_, &currentRect) &&
            (currentRect.right - currentRect.left != layoutSize.cx ||
             currentRect.bottom - currentRect.top != layoutSize.cy)) {
            SetWindowPos(window_, nullptr, 0, 0, layoutSize.cx, layoutSize.cy,
                SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
        requestedWindowSize_ = layoutSize;
        requestedWindowSizeValid_ = true;
    }
}

std::wstring TranslationResultWindow::WindowTitleText() const {
    const bool zh = S::IsChinese();
    switch (sourceMode_) {
    case TranslationSourceMode::SelectedText:
        return zh ? L"ZenCrop \u5212\u8bcd\u7ffb\u8bd1" : L"ZenCrop Selection Translate";
    case TranslationSourceMode::OcrReview:
        return zh ? L"ZenCrop OCR" : L"ZenCrop OCR";
    default:
        return zh ? L"ZenCrop \u7ffb\u8bd1" : L"ZenCrop Translate";
    }
}

void TranslationResultWindow::PersistPreviewZoomFactor(
    bool sourcePreview, double zoomFactor) {
    if (!std::isfinite(zoomFactor)) return;
    zoomFactor = (std::clamp)(zoomFactor,
        kTranslationPreviewZoomMin, kTranslationPreviewZoomMax);
    double& currentZoomFactor = sourcePreview
        ? sourcePreviewZoomFactor_
        : translationPreviewZoomFactor_;
    if (std::abs(currentZoomFactor - zoomFactor) < 0.001) return;
    currentZoomFactor = zoomFactor;
    if (sourcePreview && sourceMode_ == TranslationSourceMode::OcrReview) {
        // The quick OCR preview has its own persisted zoom, written as one
        // field under the settings write lock.
        UpdateOcrResultPreviewZoomFactor(zoomFactor);
        return;
    }
    TranslationSettings settings = LoadTranslationSettings();
    if (!settings.schemaSupported) return;
    if (sourcePreview) {
        settings.sourcePreviewZoomFactor = zoomFactor;
    } else {
        settings.translationPreviewZoomFactor = zoomFactor;
    }
    SaveTranslationSettings(settings);
}

bool TranslationResultWindow::HandlePreviewAccelerator(UINT virtualKey, bool ctrlDown) {
    if (!ctrlDown || virtualKey != L'W' || !window_ || !IsWindow(window_)) {
        return false;
    }
    SendMessageW(window_, WM_CLOSE, 0, 0);
    return true;
}

bool TranslationResultWindow::CreateSourcePreviewHost() {
    if (sourcePreview_) return !sourcePreviewFailed_;
    if (!window_ || !IsWindow(window_)) return false;
    sourcePreview_ = std::make_unique<OcrMarkdownPreviewHost>();
    OcrMarkdownPreviewHost::Callbacks sourcePreviewCallbacks;
    sourcePreviewCallbacks.onAcceleratorKey = [this](UINT virtualKey, bool ctrlDown) {
        return HandlePreviewAccelerator(virtualKey, ctrlDown);
    };
    sourcePreviewCallbacks.onZoomFactorChanged =
        [this](double zoomFactor) {
            PersistPreviewZoomFactor(true, zoomFactor);
            // Zoom changes what the preview needs, so it has to move the
            // window the same way the Source editor's Ctrl+wheel does
            // after switching its font. The preview re-measures itself
            // at the new scale and reports the new content height.
            ResizeToAutomaticWindowSize();
        };
    sourcePreviewCallbacks.onPreviewEditorState = [this](
        const OcrMarkdownPreviewHost::PreviewEditorState& state) {
        if (hiddenRetained_) return;
        const bool editingChanged = sourcePreviewEditorActive_ != state.active;
        sourcePreviewEditorActive_ = state.active;
        if (editingChanged && replacementTarget_.IsPopulated()) LayoutControls();
        sourcePreviewEditorContentUnits_ = state.contentUtf16Units;
        sourcePreviewEditorHasText_ = state.hasNonWhitespace;
        UpdateSourceModeButton();
        UpdateSourceEditorFooterActions();
        UpdateActionAvailability();
        if (!state.active) CompleteTextEntryAfterEditorClose();
    };
    sourcePreviewCallbacks.onReady = [this]() {
        if (hiddenRetained_) return;
        sourcePreviewFailed_ = false;
        if (sourcePreview_) {
            sourcePreview_->SetBounds(sourceContentRect_);
            sourcePreview_->RenderMarkdown(-1, sourceMarkdownText_, true);
        }
        UpdateSourceModeButton();
        UpdateSourcePreviewVisibility();
    };
    sourcePreviewCallbacks.onContentMetrics = [this](
        const OcrMarkdownPreviewHost::PreviewContentMetrics& metrics) {
        if (hiddenRetained_ || !showSourceText_) return;
        sourcePreviewMetricsValid_ = true;
        sourcePreviewContentHeight_ = metrics.scrollHeight;
        if (!sourcePreviewRenderReady_) {
            sourcePreviewRenderReady_ = true;
            UpdateSourcePreviewVisibility();
            StartPendingTextEntry();
        }
        // Every metrics pass is a content change (a re-render, a zoom
        // step, a resize); the automatic model itself decides whether
        // the requested size actually moved, so this cannot loop.
        if (!sourceMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    sourcePreviewCallbacks.onUnavailable = [this](const std::wstring&) {
        sourcePreviewFailed_ = true;
        sourcePreviewMetricsValid_ = false;
        sourcePreviewRenderReady_ = false;
        sourceDisplayMode_ = SourceDisplayMode::Source;
        manualEntryPending_ = false;
        UpdateSourceModeButton();
        UpdateSourcePreviewVisibility();
        if (manualEntryMode_ && sourceEdit_) SetFocus(sourceEdit_);
        if (!sourceMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    sourcePreviewCallbacks.onRenderError = [this](int, const std::wstring&) {
        sourcePreviewFailed_ = true;
        sourcePreviewMetricsValid_ = false;
        sourcePreviewRenderReady_ = false;
        sourceDisplayMode_ = SourceDisplayMode::Source;
        manualEntryPending_ = false;
        UpdateSourceModeButton();
        UpdateSourcePreviewVisibility();
        if (!sourceMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    sourcePreviewCallbacks.onProcessFailed = [this]() {
        sourcePreviewFailed_ = true;
        sourcePreviewMetricsValid_ = false;
        sourcePreviewRenderReady_ = false;
        sourceDisplayMode_ = SourceDisplayMode::Source;
        manualEntryPending_ = false;
        UpdateSourceModeButton();
        UpdateSourcePreviewVisibility();
        if (!sourceMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    sourcePreviewCallbacks.onPreviewDocumentEdit = [this](bool sourceRequired) {
        if (busy_ || hiddenRetained_) return;
        if (manualEntryMode_ && SourceText().empty()) {
            sourcePreview_->StartDocumentEditing(false);
        } else if (sourceRequired) {
            SetSourceDisplayMode(SourceDisplayMode::Source, true);
        } else if (sourcePreview_ && sourceDisplayMode_ == SourceDisplayMode::Preview) {
            sourcePreview_->StartDocumentEditing();
        }
    };
    sourcePreviewCallbacks.onPreviewDocumentSave = [this](
        const std::wstring& content,
        const std::wstring& renderToken) {
        if (!sourcePreview_ || hiddenRetained_) return;
        if (busy_) {
            switchToSourceAfterDocumentSave_ = false;
            sourcePreview_->PostPreviewDocumentSaveResult(renderToken, false, L"busy");
            return;
        }
        const std::wstring normalized = NormalizeCardTextForWrap(content);
        if (manualEntryMode_ &&
            !selection::HasNonWhitespace(normalized)) {
            sourcePreview_->PostPreviewDocumentSaveResult(
                renderToken, false, L"empty_text");
            return;
        }
        if (manualEntryMode_ &&
            (normalized.size() > selection::kMaxSelectionTextUnits ||
             !selection::IsValidSelectionUtf16(normalized))) {
            sourcePreview_->PostPreviewDocumentSaveResult(
                renderToken, false, L"too_large");
            return;
        }
        const bool translateAfterSave =
            manualEntryMode_ && !switchToSourceAfterDocumentSave_;
        if (translateAfterSave) {
            translateAfterEditorClose_ = true;
            translateEntryGeneration_ = manualEntryGeneration_;
        }
        sourceMarkdownText_ = normalized;
        suppressCommands_ = true;
        SetControlText(sourceEdit_, normalized);
        suppressCommands_ = false;
        SetControlText(sourceCountLabel_, CharacterCountText(normalized));
        UpdateActionAvailability();
        MarkDirty();
        sourcePreview_->PostPreviewDocumentSaveResult(renderToken, true);

        const bool switchMode = switchToSourceAfterDocumentSave_;
        switchToSourceAfterDocumentSave_ = false;
        if (switchMode) {
            resolvingDocumentEditorSwitch_ = true;
            SetSourceDisplayMode(SourceDisplayMode::Source, true);
            resolvingDocumentEditorSwitch_ = false;
        } else if (!translateAfterSave) {
            sourcePreviewMetricsValid_ = false;
            sourcePreviewRenderReady_ = false;
            sourcePreview_->RenderMarkdown(-1, sourceMarkdownText_, true);
        }
        ResizeToAutomaticWindowSize();
    };
    sourcePreviewCallbacks.onPreviewDocumentCancel = [this]() {
        switchToSourceAfterDocumentSave_ = false;
        if (cancelManualEditorRequested_) {
            cancelManualEditorRequested_ = false;
            translateAfterEditorClose_ = false;
            if (manualEntryMode_ && !SourceText().empty()) EndTextEntry();
        }
        UpdateSourceEditorFooterActions();
    };
    sourcePreviewCallbacks.onPreviewSelectionState =
        [this](bool hasSelection, uint64_t generation) {
            UpdatePreviewSelectionState(
                PreviewSelectionHost::Source,
                hasSelection, generation);
        };
    sourcePreviewCallbacks.onStructuredSelectionPrepared =
        [this](const std::wstring& token, uint64_t generation,
               bool success, const std::wstring& planJson,
               const std::wstring& errorCode) {
            HandleStructuredSelectionPrepared(
                PreviewSelectionHost::Source, token, generation,
                success, planJson, errorCode);
        };
    if (!sourcePreview_->Create(window_, sourceContentRect_,
        std::move(sourcePreviewCallbacks))) {
        sourcePreviewFailed_ = true;
        sourceDisplayMode_ = SourceDisplayMode::Source;
        sourcePreview_.reset();
        return false;
    }
    sourcePreviewFailed_ = false;
    sourcePreview_->SetZoomFactor(sourcePreviewZoomFactor_);
    sourcePreview_->SetTextFontSize(sourceFontSize_);
    sourcePreview_->Show(false);
    return true;
}

bool TranslationResultWindow::CreateTranslationPreviewHost() {
    if (translationPreview_) return !translationPreviewFailed_;
    if (!window_ || !IsWindow(window_)) return false;
    translationPreview_ = std::make_unique<OcrMarkdownPreviewHost>();
    OcrMarkdownPreviewHost::Callbacks previewCallbacks;
    previewCallbacks.onAcceleratorKey = [this](UINT virtualKey, bool ctrlDown) {
        return HandlePreviewAccelerator(virtualKey, ctrlDown);
    };
    previewCallbacks.onZoomFactorChanged =
        [this](double zoomFactor) {
            PersistPreviewZoomFactor(false, zoomFactor);
            ResizeToAutomaticWindowSize();
        };
    previewCallbacks.onReady = [this]() {
        if (hiddenRetained_) return;
        translationPreviewFailed_ = false;
        if (translationPreview_) {
            translationPreview_->SetBounds(translationContentRect_);
            translationPreview_->RenderMarkdown(-1, translationMarkdownText_, true);
            UpdateTranslationPreviewVisibility();
        }
    };
    previewCallbacks.onContentMetrics = [this](
        const OcrMarkdownPreviewHost::PreviewContentMetrics& metrics) {
        if (hiddenRetained_) return;
        translationPreviewMetricsValid_ = true;
        translationPreviewContentHeight_ = metrics.scrollHeight;
        if (!translationPreviewRenderReady_) {
            translationPreviewRenderReady_ = true;
            UpdateTranslationPreviewVisibility();
        }
        if (!translationMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    previewCallbacks.onUnavailable = [this](const std::wstring&) {
        translationPreviewFailed_ = true;
        translationPreviewMetricsValid_ = false;
        translationPreviewRenderReady_ = false;
        translationPreviewStreamSeeded_ = false;
        UpdateTranslationPreviewVisibility();
        if (!translationMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    previewCallbacks.onRenderError = [this](int, const std::wstring&) {
        translationPreviewFailed_ = true;
        translationPreviewMetricsValid_ = false;
        translationPreviewRenderReady_ = false;
        translationPreviewStreamSeeded_ = false;
        UpdateTranslationPreviewVisibility();
        if (!translationMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    previewCallbacks.onProcessFailed = [this]() {
        translationPreviewFailed_ = true;
        translationPreviewMetricsValid_ = false;
        translationPreviewRenderReady_ = false;
        translationPreviewStreamSeeded_ = false;
        UpdateTranslationPreviewVisibility();
        if (!translationMarkdownText_.empty()) ResizeToAutomaticWindowSize();
    };
    previewCallbacks.onPreviewSelectionState =
        [this](bool hasSelection, uint64_t generation) {
            UpdatePreviewSelectionState(
                PreviewSelectionHost::Translation,
                hasSelection, generation);
        };
    previewCallbacks.onStructuredSelectionPrepared =
        [this](const std::wstring& token, uint64_t generation,
               bool success, const std::wstring& planJson,
               const std::wstring& errorCode) {
            HandleStructuredSelectionPrepared(
                PreviewSelectionHost::Translation, token, generation,
                success, planJson, errorCode);
        };
    if (!translationPreview_->Create(window_, translationContentRect_,
        std::move(previewCallbacks))) {
        translationPreviewFailed_ = true;
        translationPreview_.reset();
        return false;
    }
    translationPreviewFailed_ = false;
    translationPreview_->SetZoomFactor(translationPreviewZoomFactor_);
    // The translation preview renders at the same font the native
    // fallback edit measures with, otherwise the automatic height mixes
    // two different typographies (the source preview has always done
    // this; the translation side was left at the host default).
    translationPreview_->SetTextFontSize(textFontSize_);
    translationPreview_->Show(false);
    return true;
}

bool TranslationResultWindow::EnsureSourcePreviewHost() {
    if (!CreateSourcePreviewHost()) return false;
    UpdateSourceModeButton();
    LayoutControls();
    return true;
}

bool TranslationResultWindow::EnsureTranslationPreviewHost() {
    if (!CreateTranslationPreviewHost()) return false;
    UpdateTranslationPreviewVisibility();
    return true;
}

void TranslationResultWindow::ApplyOcrReviewRecognition(
    const std::wstring& text, OcrResultInitialView view,
    DWORD elapsedMs, bool autoCopied) {
    ocrElapsedMs_ = elapsedMs;
    ocrAutoCopied_ = autoCopied;
    if (view == OcrResultInitialView::MarkdownPreview) {
        EnsureSourcePreviewHost();
    }
    SetSourceText(text);
    const auto displayMode = view == OcrResultInitialView::MarkdownPreview
        ? SourceDisplayMode::Preview : SourceDisplayMode::Source;
    if (displayMode != sourceDisplayMode_) SetSourceDisplayMode(displayMode);
    UpdateOcrReviewStatus();
    UpdateActionAvailability();
    ResizeToAutomaticWindowSize();
}

void TranslationResultWindow::BeginOcrReviewTranslation() {
    if (!IsOcrReviewSingleCard()) return;
    // The translation preview host is created only now, when the first
    // translation passed its pre-flight; a WebView2 failure falls back to the
    // native translation edit.
    EnsureTranslationPreviewHost();
    hasTranslationStarted_ = true;
    // The original is visible on the first expansion whatever the saved
    // show-source preference says; the toggle is live from here on.
    showSourceText_ = true;
    SetControlVisible(translateButton_, false);
    InvalidateRect(window_, nullptr, TRUE);
    LayoutControls();
    ResizeToAutomaticWindowSize();
}

void TranslationResultWindow::UpdateOcrReviewStatus() {
    if (!sourceStatusLabel_) return;
    const bool zh = S::IsChinese();
    const wchar_t* copyStatus = ocrAutoCopied_
        ? (zh ? L"\u2713 \u5df2\u81ea\u52a8\u590d\u5236" : L"\u2713 Auto-copied")
        : (zh ? L"\u590d\u5236\u5931\u8d25" : L"Copy failed");
    std::wstring text = copyStatus;
    if (ocrElapsedMs_ > 0) {
        // OWN-113: pure seconds label (WideStringUtils). Both locales use %.1fs.
        text += L" \u00b7 " + WideFormatSeconds1(ocrElapsedMs_ / 1000.0);
    }
    SetControlText(sourceStatusLabel_, text);
}

bool TranslationResultWindow::PostAsyncError(
    HWND window, uint64_t workflowGeneration,
    const std::wstring& message, bool retryOcr) {
    std::lock_guard lock(g_asyncErrorDeliveryMutex);
    if (!window || GetWindowLongPtrW(window, GWLP_USERDATA) == 0) return false;
    AsyncErrorPayload* payload = nullptr;
    try {
        payload = new AsyncErrorPayload{workflowGeneration, message, retryOcr};
    } catch (...) {
        return false;
    }
    if (!PostMessageW(window, kAsyncErrorMessage, 0,
                      reinterpret_cast<LPARAM>(payload))) {
        delete payload;
        return false;
    }
    return true;
}

UINT TranslationResultWindow::LayoutDpi() const {
    return layoutDpi_ ? layoutDpi_ : kTranslationDesignDpi;
}

void TranslationResultWindow::SetLayoutDpi(UINT dpi) {
    if (dpi != 0) layoutDpi_ = dpi;
}

TranslationResultWindow::~TranslationResultWindow() {
    callback_ = {};
    if (speakSourceButton_) {
        TranslationSpeechPlayer::Shared().Stop(reinterpret_cast<uintptr_t>(speakSourceButton_));
    }
    if (speakTranslationButton_) {
        TranslationSpeechPlayer::Shared().Stop(reinterpret_cast<uintptr_t>(speakTranslationButton_));
    }
    const HWND windowHandle = window_;
    if (windowHandle && IsWindow(windowHandle)) {
        KillTimer(windowHandle, kResizeAnimationTimer);
    }
    if (translationPreview_) {
        translationPreview_->Destroy();
        translationPreview_.reset();
    }
    if (sourcePreview_) {
        sourcePreview_->Destroy();
        sourcePreview_.reset();
    }
    if (pinToolTip_ && IsWindow(pinToolTip_)) DestroyWindow(pinToolTip_);
    pinToolTip_ = nullptr;
    if (windowHandle && IsWindow(windowHandle)) DestroyWindow(windowHandle);
    font_.reset();
    compactFont_.reset();
    titleFont_.reset();
    textFont_.reset();
    sourceTextFont_.reset();
}

void TranslationResultWindow::ApplyDarkWindowChrome() {
    if (!window_) return;
    const BOOL dark = TRUE;
    const COLORREF borderColor = showWindowBorder_ ? kCardBorder : kWindowBackground;
    DwmSetWindowAttribute(window_, DWMWA_USE_IMMERSIVE_DARK_MODE,
        &dark, sizeof(dark));
    DwmSetWindowAttribute(window_, kDwmWindowCornerPreference,
        &kDwmRoundCornerPreference, sizeof(kDwmRoundCornerPreference));
    DwmSetWindowAttribute(window_, kDwmBorderColor,
        &borderColor, sizeof(borderColor));
}

void TranslationResultWindow::RebuildLocalizedMenuModels() {
    const bool zh = S::IsChinese();
    sourceLanguages_.clear();
    targetLanguages_.clear();
    ocrRoutes_.clear();
    AddLanguage(sourceLanguages_, zh ? L"\u81ea\u52a8\u68c0\u6d4b" : L"Auto detect", L"auto");
    AddLanguage(sourceLanguages_, zh ? L"\u7b80\u4f53\u4e2d\u6587" : L"Simplified Chinese", L"zh-Hans");
    AddLanguage(sourceLanguages_, L"English", L"en");
    AddLanguage(sourceLanguages_, zh ? L"\u7e41\u9ad4\u4e2d\u6587" : L"Traditional Chinese", L"zh-Hant");
    AddLanguage(sourceLanguages_, L"\u65e5\u672c\u8a9e", L"ja");
    AddLanguage(sourceLanguages_, L"\ud55c\uad6d\uc5b4", L"ko");
    AddLanguage(targetLanguages_, zh ? L"\u81ea\u52a8\uff08\u4e2d\u82f1\u4e92\u8bd1\uff09" : L"Auto (CN \u2194 EN)", L"auto");
    AddLanguage(targetLanguages_, zh ? L"\u7b80\u4f53\u4e2d\u6587" : L"Simplified Chinese", L"zh-Hans");
    AddLanguage(targetLanguages_, L"English", L"en");
    AddLanguage(targetLanguages_, zh ? L"\u7e41\u9ad4\u4e2d\u6587" : L"Traditional Chinese", L"zh-Hant");
    AddLanguage(targetLanguages_, L"\u65e5\u672c\u8a9e", L"ja");
    AddLanguage(targetLanguages_, L"\ud55c\uad6d\uc5b4", L"ko");

    if (sourceMode_ == TranslationSourceMode::OcrImage ||
        sourceMode_ == TranslationSourceMode::OcrReview) {
        // Mirrors Settings > OCR "Mode" (same wording, same order). The local
        // PaddleOCR entry is the active PaddleOCR-VL document-parsing route;
        // there is no separate image entry, so the window cannot silently drop
        // the user into plain image OCR.
        AddOcrRoute(zh ? L"\u5f53\u524d\u8bbe\u7f6e" : L"Current settings", L"current");
        AddOcrRoute(zh ? L"\u672c\u5730\uff08Windows OCR\uff09" : L"Local (Windows OCR)", L"local");
        AddOcrRoute(zh ? L"PaddleOCR \u4e91\u7aef" : L"PaddleOCR Cloud", L"paddle_cloud");
        AddOcrRoute(OcrModelRegistryActivePaddleVlDisplayNameFromSettings().c_str(), L"paddle_local_doc");
        AddOcrRoute(zh ? L"PP-OCRv6 \u672c\u5730" : L"PP-OCRv6 Local", L"ppocrv6_onnx");
    }
}

void TranslationResultWindow::CreateControls(const TranslationRequest& request) {
    font_.reset(DefaultFont(LayoutDpi()));
    compactFont_.reset(CompactDefaultFont(LayoutDpi()));
    titleFont_.reset(TitleFont(LayoutDpi()));
    textFontSize_ = (std::clamp)(LoadOcrSettings().ocrFontSize, 8, 32);
    textFont_.reset(TextFont(textFontSize_, LayoutDpi()));
    sourceTextFont_.reset(TextFont(sourceEditFontSize_, LayoutDpi()));
    auto create = [&](DWORD exStyle, const wchar_t* cls, const wchar_t* text,
                      DWORD style, int id) {
        HWND control = CreateWindowExW(exStyle, cls, text, style,
            0, 0, 0, 0, window_, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
            GetModuleHandleW(nullptr), nullptr);
        if (control && font_) {
            SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(font_.get()), TRUE);
        }
        return control;
    };
    const DWORD staticStyle = WS_CHILD | WS_VISIBLE | SS_CENTERIMAGE | SS_NOPREFIX;
    const DWORD buttonStyle = WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW;

    stageLabel_ = create(0, L"STATIC",
        sourceMode_ == TranslationSourceMode::SelectedText
            ? (S::IsChinese() ? L"\u6b63\u5728\u7ffb\u8bd1\u2026" : L"Translating...")
            : sourceMode_ == TranslationSourceMode::OcrReview ? L""
            : (S::IsChinese() ? L"\u6b63\u5728\u8bc6\u522b\u6587\u5b57\u2026" :
                L"Recognizing text..."),
        staticStyle, kStageLabel);
    if (ShowsOcrControls()) {
        engineLabel_ = create(0, L"BUTTON", L"", buttonStyle, kEngineLabel);
    }
    targetLabel_ = create(0, L"STATIC", L"\u2192", staticStyle | SS_CENTER,
        kTargetLabel);
    showSourceToggle_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u539f\u6587" : L"Source",
        buttonStyle, kShowSource);

    sourceCombo_ = create(0, L"BUTTON", L"", buttonStyle, kSourceCombo);
    targetCombo_ = create(0, L"BUTTON", L"", buttonStyle, kTargetCombo);
    providerCombo_ = create(0, L"BUTTON", L"", buttonStyle, kProviderCombo);
    modelCombo_ = create(0, L"BUTTON", L"", buttonStyle, kModelCombo);

    for (HWND control : {stageLabel_, engineLabel_, targetLabel_,
                         showSourceToggle_, sourceCombo_, targetCombo_,
                         providerCombo_, modelCombo_}) {
        if (control && compactFont_) {
            SendMessageW(control, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
    }

    sourceCountLabel_ = create(0, L"STATIC", CharacterCountText(L"").c_str(),
        staticStyle, kSourceCount);
    translationCountLabel_ = create(0, L"STATIC", CharacterCountText(L"").c_str(),
        staticStyle, kTranslationCount);
    translationElapsedLabel_ = create(0, L"STATIC", L"", staticStyle | SS_RIGHT,
        kTranslationElapsed);
    sourceEdit_ = create(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL |
        WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_NOHIDESEL, kSourceEdit);
    translationEdit_ = create(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL |
        WS_TABSTOP | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | ES_WANTRETURN | ES_NOHIDESEL,
        kTranslationEdit);
    if (textFont_) {
        if (sourceTextFont_) {
            SendMessageW(sourceEdit_, WM_SETFONT,
                reinterpret_cast<WPARAM>(sourceTextFont_.get()), TRUE);
        }
        SendMessageW(translationEdit_, WM_SETFONT,
            reinterpret_cast<WPARAM>(textFont_.get()), TRUE);
    }
    ShowWindow(translationElapsedLabel_, SW_HIDE);

    copySourceButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u590d\u5236" : L"Copy", buttonStyle, kCopySource);
    copyTranslationButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u590d\u5236" : L"Copy", buttonStyle, kCopyTranslation);
    speakSourceButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u6717\u8bfb" : L"Speak", buttonStyle, kSpeakSource);
    speakTranslationButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u6717\u8bfb" : L"Speak", buttonStyle, kSpeakTranslation);
    if (compactFont_) {
        if (speakSourceButton_) {
            SendMessageW(speakSourceButton_, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
        if (speakTranslationButton_) {
            SendMessageW(speakTranslationButton_, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
    }
    sourceEditorCancelButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u53d6\u6d88" : L"Cancel", buttonStyle, kSourceEditorCancel);
    sourceEditorSaveButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u4fdd\u5b58" : L"Save", buttonStyle, kSourceEditorSave);
    ShowWindow(sourceEditorCancelButton_, SW_HIDE);
    ShowWindow(sourceEditorSaveButton_, SW_HIDE);
    if (ShowsOcrControls()) {
        recognizeButton_ = create(0, L"BUTTON",
            S::IsChinese() ? L"\u91cd\u65b0\u8bc6\u522b" : L"Recognize again",
            buttonStyle, kRecognizeAgain);
    }
    retranslateButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u91cd\u65b0\u7ffb\u8bd1" : L"Translate again",
        buttonStyle, kRetranslate);
    cancelButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u53d6\u6d88" : L"Cancel", buttonStyle, kCancel);
    replaceOriginalButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"替换原文" : L"Replace", buttonStyle, kReplaceOriginal);
    if (replaceOriginalButton_) {
        if (compactFont_) {
            SendMessageW(replaceOriginalButton_, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
        ShowWindow(replaceOriginalButton_, SW_HIDE);
    }
    for (size_t i = 0; i < kAllNamingStyles.size(); ++i) {
        namingChipButtons_[i] = create(
            0, L"BUTTON", NamingChipTag(kAllNamingStyles[i]),
            buttonStyle, kNamingChipBase + static_cast<int>(i));
        if (namingChipButtons_[i]) {
            if (compactFont_) {
                SendMessageW(namingChipButtons_[i], WM_SETFONT,
                    reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
            }
            ShowWindow(namingChipButtons_[i], SW_HIDE);
        }
    }
    const bool ocrReview = sourceMode_ == TranslationSourceMode::OcrReview;
    if (ocrReview) {
        // The single card's primary action and its footer status line.
        translateButton_ = create(0, L"BUTTON",
            S::IsChinese() ? L"\u7ffb\u8bd1" : L"Translate", buttonStyle, kTranslate);
        sourceStatusLabel_ = create(0, L"STATIC", L"", staticStyle, kSourceStatus);
        if (sourceStatusLabel_ && font_) {
            SendMessageW(sourceStatusLabel_, WM_SETFONT,
                reinterpret_cast<WPARAM>(font_.get()), TRUE);
        }
        if (translateButton_ && compactFont_) {
            SendMessageW(translateButton_, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
    }
    pinButton_ = create(0, L"BUTTON", L"", buttonStyle, kPin);
    sourceModeButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"\u539f\u6587" : L"Source", buttonStyle,
        kSourceMode);
    minimizeButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"最小化" : L"Minimize", buttonStyle, kMinimize);
    closeButton_ = create(0, L"BUTTON",
        S::IsChinese() ? L"关闭" : L"Close", buttonStyle, kClose);

    for (HWND control : {sourceEdit_, translationEdit_, engineLabel_, showSourceToggle_, sourceCombo_,
                          targetCombo_, providerCombo_, modelCombo_, copySourceButton_, copyTranslationButton_,
                          speakSourceButton_, speakTranslationButton_,
                          sourceEditorCancelButton_, sourceEditorSaveButton_, recognizeButton_,
                          retranslateButton_, cancelButton_, replaceOriginalButton_, pinButton_,
                          sourceModeButton_, minimizeButton_, closeButton_,
                          translateButton_}) {
        if (control) {
            SetWindowSubclass(control, TranslationChildKeyboardProc,
                kTranslationChildKeyboardSubclass, 0);
        }
    }
    for (HWND chip : namingChipButtons_) {
        if (chip) {
            SetWindowSubclass(chip, TranslationChildKeyboardProc,
                kTranslationChildKeyboardSubclass, 0);
        }
    }
    if (sourceModeButton_ && compactFont_) {
        SendMessageW(sourceModeButton_, WM_SETFONT,
            reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
    }
    UpdatePinAccessibleState();
    pinToolTip_ = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        TTS_ALWAYSTIP | TTS_NOPREFIX, CW_USEDEFAULT, CW_USEDEFAULT,
        CW_USEDEFAULT, CW_USEDEFAULT, window_, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (pinToolTip_ && pinButton_) {
        TOOLINFOW tool = { sizeof(tool) };
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = window_;
        tool.uId = reinterpret_cast<UINT_PTR>(pinButton_);
        tool.lpszText = const_cast<wchar_t*>(pinToolTipText_.c_str());
        SendMessageW(pinToolTip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }
    if (pinToolTip_ && recognizeButton_) {
        TOOLINFOW tool = { sizeof(tool) };
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = window_;
        tool.uId = reinterpret_cast<UINT_PTR>(recognizeButton_);
        tool.lpszText = const_cast<wchar_t*>(S::IsChinese()
            ? L"\u91cd\u65b0\u8bc6\u522b" : L"Recognize again");
        SendMessageW(pinToolTip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }
    if (pinToolTip_ && modelCombo_) {
        TOOLINFOW tool = { sizeof(tool) };
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = window_;
        tool.uId = reinterpret_cast<UINT_PTR>(modelCombo_);
        tool.lpszText = const_cast<wchar_t*>(modelToolTipText_.c_str());
        SendMessageW(pinToolTip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }

    for (HWND control : { sourceEdit_, translationEdit_ }) {
        if (control) SetWindowTheme(control, L"DarkMode_Explorer", nullptr);
    }
    const int editMargin = ScaleForDpi(kTranslationTextEditMargin, LayoutDpi());
    SendMessageW(sourceEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
        MAKELPARAM(editMargin, editMargin));
    SendMessageW(translationEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
        MAKELPARAM(editMargin, editMargin));

    RebuildLocalizedMenuModels();

    const TranslationSettings providerSettings = LoadTranslationSettings();
    for (const auto& profile : providerSettings.providerProfiles) {
        if (!profile.enabled) continue;
        AddProviderOption(profile.displayName.c_str(), profile.id.c_str());
    }

    const auto select = [](const std::vector<LanguageOption>& languages,
                           const std::wstring& value) {
        for (size_t index = 0; index < languages.size(); ++index) {
            if (languages[index].value == value) return static_cast<int>(index);
        }
        return languages.empty() ? -1 : 0;
    };
    sourceLanguageIndex_ = select(sourceLanguages_, request.sourceLanguage);
    targetLanguageIndex_ = select(targetLanguages_, request.targetLanguage);
    if (sourceLanguageIndex_ >= 0) {
        SetWindowTextW(sourceCombo_, sourceLanguages_[sourceLanguageIndex_].label.c_str());
    }
    if (targetLanguageIndex_ >= 0) {
        SetWindowTextW(targetCombo_, targetLanguages_[targetLanguageIndex_].label.c_str());
    }
    ocrRouteIndex_ = 0;
    providerIndex_ = select(providerOptions_, providerSettings.activeProviderId);
    if (providerIndex_ >= 0) {
        SetWindowTextW(providerCombo_,
            ProviderButtonLabel(providerOptions_[providerIndex_].label).c_str());
    }
    RefreshModelOptions();
    SetSourceText(L"");
    SetTranslationText(L"");
    LayoutControls();
}

void TranslationResultWindow::AddLanguage(std::vector<LanguageOption>& languages,
                                          const wchar_t* label, const wchar_t* value) {
    languages.push_back({ label, value });
}

void TranslationResultWindow::ShowLanguageMenu(HWND control, bool sourceLanguage) {
    const auto& languages = sourceLanguage ? sourceLanguages_ : targetLanguages_;
    if (!control || languages.empty()) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    ConfigureCompactPopupMenu(menu);
    const int base = sourceLanguage ? kSourceLanguageMenuBase : kTargetLanguageMenuBase;
    for (size_t index = 0; index < languages.size(); ++index) {
        AppendCompactPopupItem(menu, base + static_cast<int>(index),
            languages[index].label);
    }
    RECT rect = {};
    GetWindowRect(control, &rect);
    popupMenuAnchorWidth_ = static_cast<int>(rect.right - rect.left);
    popupMenuAnchorEngineLabel_ = false;
    SetForegroundWindow(window_);
    const int result = TrackPopupMenuEx(menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        rect.left, rect.bottom, window_, nullptr);
    PostMessage(window_, WM_NULL, 0, 0);
    popupMenuAnchorWidth_ = 0;
    popupMenuAnchorEngineLabel_ = false;
    DestroyMenu(menu);
    const int index = result - base;
    if (result < base || index < 0 || index >= static_cast<int>(languages.size())) return;
    if (sourceLanguage) {
        sourceLanguageIndex_ = index;
    } else {
        targetLanguageIndex_ = index;
    }
    SetWindowTextW(control, languages[index].label.c_str());
    InvalidateRect(control, nullptr, TRUE);
    MarkDirty();
}

void TranslationResultWindow::AddOcrRoute(const wchar_t* label, const wchar_t* value) {
    ocrRoutes_.push_back({ label, value });
}

void TranslationResultWindow::ShowOcrRouteMenu() {
    if (!ShowsOcrControls() ||
        !engineLabel_ || ocrRoutes_.empty() || busy_) return;
    const bool zh = S::IsChinese();
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    ConfigureCompactPopupMenu(menu);
    // Owner-drawn items keep the string pointer until TrackPopupMenuEx returns.
    std::wstring vlMenuLabel;
    for (size_t index = 0; index < ocrRoutes_.size(); ++index) {
        auto& route = ocrRoutes_[index];
        const bool localVl = route.value == L"paddle_local_doc";
        if (localVl) {
            route.label = OcrModelRegistryActivePaddleVlDisplayNameFromSettings();
            vlMenuLabel = route.label + (zh ? L" \u672c\u5730" : L" Local");
        }
        AppendCompactPopupItem(menu, kOcrRouteMenuBase + static_cast<int>(index),
            localVl ? vlMenuLabel : route.label);
    }
    RECT rect = {};
    GetWindowRect(engineLabel_, &rect);
    popupMenuAnchorWidth_ = static_cast<int>(rect.right - rect.left);
    popupMenuAnchorEngineLabel_ = true;
    SetForegroundWindow(window_);
    const int result = TrackPopupMenuEx(menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        rect.left, rect.bottom, window_, nullptr);
    PostMessage(window_, WM_NULL, 0, 0);
    popupMenuAnchorWidth_ = 0;
    popupMenuAnchorEngineLabel_ = false;
    DestroyMenu(menu);
    const int index = result - kOcrRouteMenuBase;
    if (result < kOcrRouteMenuBase || index < 0 ||
        index >= static_cast<int>(ocrRoutes_.size())) return;
    if (index == ocrRouteIndex_) return;
    ocrRouteIndex_ = index;
    SetOcrEngineRoute(ocrRoutes_[ocrRouteIndex_].value);
    SetStage(S::IsChinese()
        ? L"OCR 已更改，请点击重新识别"
        : L"OCR changed; click Recognize again");
    InvokeCommandSafely(Command::OcrRouteChanged);
}

void TranslationResultWindow::AddProviderOption(const wchar_t* label, const wchar_t* value) {
    providerOptions_.push_back({ label, value });
}

void TranslationResultWindow::ShowProviderMenu() {
    if (!providerCombo_ || providerOptions_.empty() || busy_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    ConfigureCompactPopupMenu(menu);
    for (size_t index = 0; index < providerOptions_.size(); ++index) {
        AppendCompactPopupItem(menu, kProviderMenuBase + static_cast<int>(index),
            providerOptions_[index].label);
    }
    RECT rect = {};
    GetWindowRect(providerCombo_, &rect);
    popupMenuAnchorWidth_ = static_cast<int>(rect.right - rect.left);
    popupMenuAnchorEngineLabel_ = false;
    SetForegroundWindow(window_);
    const int result = TrackPopupMenuEx(menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        rect.left, rect.bottom, window_, nullptr);
    PostMessage(window_, WM_NULL, 0, 0);
    popupMenuAnchorWidth_ = 0;
    popupMenuAnchorEngineLabel_ = false;
    DestroyMenu(menu);
    const int index = result - kProviderMenuBase;
    if (result < kProviderMenuBase || index < 0 ||
        index >= static_cast<int>(providerOptions_.size())) return;
    if (index == providerIndex_) return;
    providerIndex_ = index;
    SetWindowTextW(providerCombo_,
        ProviderButtonLabel(providerOptions_[providerIndex_].label).c_str());
    InvalidateRect(providerCombo_, nullptr, TRUE);
    SetStage(S::IsChinese()
        ? L"Provider 已更改，点击重新翻译以应用"
        : L"Provider changed; translate again to apply");
    RefreshModelOptions();
    InvokeCommandSafely(Command::ProviderChanged);
    LayoutControls();
}

void TranslationResultWindow::SetProviderSelection(const std::wstring& providerId) {
    for (size_t index = 0; index < providerOptions_.size(); ++index) {
        if (providerOptions_[index].value != providerId) continue;
        providerIndex_ = static_cast<int>(index);
        if (providerCombo_) {
            SetWindowTextW(providerCombo_,
                ProviderButtonLabel(providerOptions_[index].label).c_str());
            InvalidateRect(providerCombo_, nullptr, TRUE);
        }
        RefreshModelOptions();
        LayoutControls();
        return;
    }
}

std::wstring TranslationResultWindow::SelectedProvider() const {
    if (providerIndex_ < 0 ||
        providerIndex_ >= static_cast<int>(providerOptions_.size())) {
        return L"";
    }
    return providerOptions_[providerIndex_].value;
}

std::wstring TranslationResultWindow::SelectedModel() const {
    if (modelIndex_ >= 0 && modelIndex_ < static_cast<int>(modelOptions_.size())) {
        return modelOptions_[static_cast<size_t>(modelIndex_)];
    }
    return L"";
}

void TranslationResultWindow::SetModelSelection(const std::wstring& model) {
    if (model.empty()) {
        modelIndex_ = -1;
        if (modelCombo_) {
            SetWindowTextW(modelCombo_, L"");
            UpdateModelToolTip(L"");
            InvalidateRect(modelCombo_, nullptr, TRUE);
        }
        LayoutControls();
        return;
    }
    for (size_t index = 0; index < modelOptions_.size(); ++index) {
        if (modelOptions_[index] != model) continue;
        modelIndex_ = static_cast<int>(index);
        if (modelCombo_) {
            SetWindowTextW(modelCombo_, ModelDisplayText(index).c_str());
            // The tooltip keeps the exact id: the control may show a name, but the
            // value the request will carry has to stay readable somewhere.
            UpdateModelToolTip(modelOptions_[index]);
            InvalidateRect(modelCombo_, nullptr, TRUE);
        }
        LayoutControls();
        return;
    }
    modelOptions_.insert(modelOptions_.begin(), model);
    // A model that was not in the list was just chosen, so its name is unknown here
    // (the list is rebuilt on the next refresh and picks the side table up).
    modelLabels_.insert(modelLabels_.begin(), std::wstring());
    modelIndex_ = 0;
    if (modelCombo_) {
        SetWindowTextW(modelCombo_, model.c_str());
        UpdateModelToolTip(model);
        SetControlVisible(modelCombo_, true);
        InvalidateRect(modelCombo_, nullptr, TRUE);
    }
    LayoutControls();
}

std::wstring TranslationResultWindow::ModelDisplayText(size_t index) const {
    if (index >= modelOptions_.size()) return {};
    if (index < modelLabels_.size() && !modelLabels_[index].empty()) {
        return modelLabels_[index];
    }
    return modelOptions_[index];
}

void TranslationResultWindow::UpdateModelToolTip(const std::wstring& model) {
    modelToolTipText_ = S::IsChinese()
        ? (L"\u6a21\u578b: " + (model.empty() ? L"(\u9ed8\u8ba4)" : model))
        : (L"Model: " + (model.empty() ? L"(default)" : model));
    if (pinToolTip_ && modelCombo_) {
        TOOLINFOW tool = { sizeof(tool) };
        tool.uFlags = TTF_IDISHWND;
        tool.hwnd = window_;
        tool.uId = reinterpret_cast<UINT_PTR>(modelCombo_);
        tool.lpszText = const_cast<wchar_t*>(modelToolTipText_.c_str());
        SendMessageW(pinToolTip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
    }
}

void TranslationResultWindow::RefreshModelOptions() {
    modelOptions_.clear();
    modelLabels_.clear();
    modelIndex_ = -1;
    TranslationSettings settings = LoadTranslationSettings();
    if (sourceMode_ == TranslationSourceMode::OcrReview) {
        settings.activeProviderId = SelectedProvider();
    }
    const auto* profile = FindActiveTranslationProvider(settings);
    if (!profile) {
        if (modelCombo_) {
            SetWindowTextW(modelCombo_, L"");
            UpdateModelToolTip(L"");
            SetControlVisible(modelCombo_, false);
        }
        return;
    }
    const auto capabilities = GetCapabilities(*profile);
    if (!capabilities.requiresModel) {
        if (modelCombo_) {
            SetWindowTextW(modelCombo_, L"");
            UpdateModelToolTip(L"");
            SetControlVisible(modelCombo_, false);
        }
        return;
    }
    const auto* preset = FindTranslationProviderPreset(profile->presetKind);
    if (!preset) {
        preset = FindBuiltInProviderPreset(profile->id);
    }
    // Names come from the display side table and only describe ids the pool holds;
    // a catalog seed therefore has none, and the id is what gets painted.
    const auto labelFor = [&](const std::wstring& model) {
        const auto label = profile->customModelLabels.find(model);
        return label == profile->customModelLabels.end()
            ? std::wstring() : label->second;
    };
    if (preset) {
        for (const auto& m : preset->models) {
            if (std::find(modelOptions_.begin(), modelOptions_.end(), m) == modelOptions_.end()) {
                modelOptions_.push_back(m);
                modelLabels_.push_back(labelFor(m));
            }
        }
    }
    for (const auto& m : profile->customModels) {
        if (!m.empty() && std::find(modelOptions_.begin(), modelOptions_.end(), m) == modelOptions_.end()) {
            modelOptions_.push_back(m);
            modelLabels_.push_back(labelFor(m));
        }
    }
    if (!profile->model.empty()) {
        auto it = std::find(modelOptions_.begin(), modelOptions_.end(), profile->model);
        if (it == modelOptions_.end()) {
            modelOptions_.insert(modelOptions_.begin(), profile->model);
            modelLabels_.insert(modelLabels_.begin(), labelFor(profile->model));
            modelIndex_ = 0;
        } else {
            modelIndex_ = static_cast<int>(std::distance(modelOptions_.begin(), it));
        }
    } else if (!modelOptions_.empty()) {
        modelIndex_ = 0;
    }
    const std::wstring currentModel = SelectedModel();
    if (modelCombo_) {
        // The control paints the name; the tooltip keeps the exact id.
        SetWindowTextW(modelCombo_, modelIndex_ >= 0
            ? ModelDisplayText(static_cast<size_t>(modelIndex_)).c_str()
            : currentModel.c_str());
        UpdateModelToolTip(currentModel);
        SetControlVisible(modelCombo_, !modelOptions_.empty());
        InvalidateRect(modelCombo_, nullptr, TRUE);
    }
}

void TranslationResultWindow::ShowModelMenu() {
    if (!modelCombo_ || modelOptions_.empty() || busy_) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    ConfigureCompactPopupMenu(menu);
    for (size_t index = 0; index < modelOptions_.size(); ++index) {
        AppendCompactPopupItem(menu, kModelMenuBase + static_cast<int>(index),
            ModelDisplayText(index));
        if (static_cast<int>(index) == modelIndex_) {
            CheckMenuItem(menu, kModelMenuBase + static_cast<int>(index), MF_BYCOMMAND | MF_CHECKED);
        }
    }
    RECT rect = {};
    GetWindowRect(modelCombo_, &rect);
    popupMenuAnchorWidth_ = static_cast<int>(rect.right - rect.left);
    popupMenuAnchorEngineLabel_ = false;
    SetForegroundWindow(window_);
    const int result = TrackPopupMenuEx(menu,
        TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RIGHTBUTTON,
        rect.left, rect.bottom, window_, nullptr);
    PostMessage(window_, WM_NULL, 0, 0);
    popupMenuAnchorWidth_ = 0;
    popupMenuAnchorEngineLabel_ = false;
    DestroyMenu(menu);
    const int index = result - kModelMenuBase;
    if (result < kModelMenuBase || index < 0 ||
        index >= static_cast<int>(modelOptions_.size())) return;
    if (index == modelIndex_) return;
    modelIndex_ = index;
    const std::wstring selected = modelOptions_[static_cast<size_t>(modelIndex_)];
    SetWindowTextW(modelCombo_,
        ModelDisplayText(static_cast<size_t>(modelIndex_)).c_str());
    UpdateModelToolTip(selected);
    InvalidateRect(modelCombo_, nullptr, TRUE);
    SetStage(S::IsChinese()
        ? L"模型已更改，点击重新翻译以应用"
        : L"Model changed; translate again to apply");
    InvokeCommandSafely(Command::ModelChanged);
    LayoutControls();
}

bool TranslationResultWindow::CanReuse() const {
    if (!IsValid() || createdChinese_ != S::IsChinese())
        return false;
    if (!hiddenRetained_)
        return true;
    const auto settings = LoadTranslationSettings();
    size_t option = 0;
    for (const auto &profile : settings.providerProfiles) {
        if (!profile.enabled)
            continue;
        if (option >= providerOptions_.size() || providerOptions_[option].value != profile.id ||
            providerOptions_[option].label != profile.displayName)
            return false;
        ++option;
    }
    if (option != providerOptions_.size())
        return false;
    const auto healthy = [](const auto &host) { return host && (host->IsReady() || host->IsCreating()); };
    return healthy(sourcePreview_) && healthy(translationPreview_);
}


void TranslationResultWindow::Show(
    HWND owner, const POINT* retainedPosition) {
    if (!window_) return;
    ResumeRetainedWindow();
    if (reopenLayoutPending_) {
        reopenLayoutPending_ = false;
        const UINT targetDpi = MonitorDpi(MonitorFromRect(&sourceRect_, MONITOR_DEFAULTTONEAREST));
        if (targetDpi != LayoutDpi()) {
            SetLayoutDpi(targetDpi);
            RefreshFontForLayoutDpi();
        }
        // Clear stale dimensions before placing the newly anchored session.
        ResizeToAutomaticWindowSize();
    }
    if (owner && IsWindow(owner)) SetWindowLongPtrW(window_, GWLP_HWNDPARENT,
        reinterpret_cast<LONG_PTR>(owner));
    autoPositionNearSource_ = retainedPosition == nullptr;
    if (retainedPosition) {
        SetWindowPos(window_, nullptr,
            retainedPosition->x, retainedPosition->y, 0, 0,
            SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        positionAnchored_ = true;
    } else {
        PositionNearSourceRect();
    }
    ShowWindow(window_, SW_SHOWNORMAL);
    presentationActive_ = true;
    UpdatePreviewPresentation();
    SetForegroundWindow(window_);
}

void TranslationResultWindow::Activate() {
    if (!window_ || !IsWindow(window_)) return;
    if (hiddenRetained_) {
        Show(nullptr);
        return;
    }
    if (IsIconic(window_)) ShowWindow(window_, SW_RESTORE);
    else ShowWindow(window_, SW_SHOWNORMAL);
    presentationActive_ = true;
    UpdatePreviewPresentation();
    SetForegroundWindow(window_);
    if (manualEntryMode_) {
        if (sourcePreview_ && sourcePreview_->HasActiveEditor()) {
            sourcePreview_->StartDocumentEditing(manualEntrySelectAll_);
        } else if (sourceDisplayMode_ == SourceDisplayMode::Source && sourceEdit_) {
            SetFocus(sourceEdit_);
        }
    }
}

void TranslationResultWindow::PrepareForReuse(const RECT& sourceRect) {
    ResumeRetainedWindow();
    StopAutomaticResizeAnimation(false);
    CancelPendingStructuredSelection(L"superseded");
    if (speakSourceButton_) {
        TranslationSpeechPlayer::Shared().Stop(reinterpret_cast<uintptr_t>(speakSourceButton_));
    }
    if (speakTranslationButton_) {
        TranslationSpeechPlayer::Shared().Stop(reinterpret_cast<uintptr_t>(speakTranslationButton_));
    }
    translationPreviewStreamSeeded_ = false;
    detectedSourceLanguage_.clear();
    resolvedTargetLanguage_.clear();
    replacementTarget_.Clear();
    translationCompleted_ = false;
    namingChipsAvailable_ = false;
    namingChipValues_.fill({});
    namingChipToolTips_.fill({});
    if (replaceOriginalButton_) ShowWindow(replaceOriginalButton_, SW_HIDE);
    for (HWND chip : namingChipButtons_) {
        if (chip) ShowWindow(chip, SW_HIDE);
    }
    sourceRect_ = sourceRect;
    // A new source anchor re-opens the placement decision; the next Show() either
    // keeps the caller's retained position or resolves it again from the source.
    positionAnchored_ = false;
    sourcePlacement_ = SourcePlacement::None;
}

void TranslationResultWindow::PositionNearSourceRect() {
    if (!window_ || sourceRect_.right <= sourceRect_.left ||
        sourceRect_.bottom <= sourceRect_.top) {
        return;
    }
    const HMONITOR monitor = MonitorFromRect(&sourceRect_, MONITOR_DEFAULTTONEAREST);
    FitToMonitorWorkArea(monitor, MonitorDpi(monitor));
    RECT windowRect = {};
    if (!GetWindowRect(window_, &windowRect)) return;
    const POINT position = CalculateWindowPositionNearSource(
        sourceRect_, windowRect.right - windowRect.left, windowRect.bottom - windowRect.top);
    SetWindowPos(window_, nullptr, position.x, position.y, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    const int width = windowRect.right - windowRect.left;
    const int height = windowRect.bottom - windowRect.top;
    sourcePlacement_ = ClassifySourcePlacement(
        RECT{ position.x, position.y, position.x + width, position.y + height });
    positionAnchored_ = true;
}

TranslationResultWindow::SourcePlacement TranslationResultWindow::ClassifySourcePlacement(
    const RECT& windowRect) const {
    if (sourceRect_.right <= sourceRect_.left || sourceRect_.bottom <= sourceRect_.top) {
        return SourcePlacement::None;
    }
    if (windowRect.top >= sourceRect_.bottom) return SourcePlacement::Below;
    if (windowRect.bottom <= sourceRect_.top) return SourcePlacement::Above;
    if (windowRect.left >= sourceRect_.right) return SourcePlacement::Right;
    if (windowRect.right <= sourceRect_.left) return SourcePlacement::Left;
    return SourcePlacement::None;
}

void TranslationResultWindow::FitToMonitorWorkArea(HMONITOR monitor, UINT targetDpi) {
    if (!window_ || !IsWindow(window_) || !monitor) return;
    MONITORINFO info = { sizeof(info) };
    if (!GetMonitorInfoW(monitor, &info)) return;
    RECT windowRect = {};
    if (!GetWindowRect(window_, &windowRect)) return;

    const UINT dpi = targetDpi ? targetDpi : LayoutDpi();
    const int gap = ScaleForDpi(10, dpi);
    const int minimumWidth = MinimumWindowWidth(dpi, monitor);
    const int minimumHeight = MinimumWindowHeight(dpi);
    const int workWidth = static_cast<int>(info.rcWork.right - info.rcWork.left);
    const int workHeight = static_cast<int>(info.rcWork.bottom - info.rcWork.top);
    const int availableWidth = (std::max)(0, workWidth - gap * 2);
    const int availableHeight = (std::max)(0, workHeight - gap * 2);
    const int currentWidth = windowRect.right - windowRect.left;
    const int currentHeight = windowRect.bottom - windowRect.top;
    const int width = availableWidth >= minimumWidth
        ? (std::min)(currentWidth, availableWidth)
        : currentWidth;
    const int height = availableHeight >= minimumHeight
        ? (std::min)(currentHeight, availableHeight)
        : currentHeight;
    if (width == currentWidth && height == currentHeight) return;
    SetWindowPos(window_, nullptr, 0, 0, width, height,
        SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}

void TranslationResultWindow::ClampToCurrentMonitorWorkArea() {
    if (!window_ || !IsWindow(window_)) return;
    const HMONITOR monitor = MonitorFromWindow(window_, MONITOR_DEFAULTTONEAREST);
    const UINT dpi = LayoutDpi();
    FitToMonitorWorkArea(monitor, dpi);
    RECT windowRect = {};
    if (!GetWindowRect(window_, &windowRect)) return;
    MONITORINFO info = { sizeof(info) };
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return;
    const int width = windowRect.right - windowRect.left;
    const int height = windowRect.bottom - windowRect.top;
    const int gap = ScaleForDpi(10, dpi);
    const int x = ClampWindowCoordinate(windowRect.left, width,
        info.rcWork.left, info.rcWork.right, gap);
    const int y = ClampWindowCoordinate(windowRect.top, height,
        info.rcWork.top, info.rcWork.bottom, gap);
    if (x == windowRect.left && y == windowRect.top) return;
    SetWindowPos(window_, nullptr, x, y, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
}

SIZE TranslationResultWindow::CalculateAutomaticWindowSize() const {
    const UINT dpi = LayoutDpi();
    HMONITOR monitor = MonitorFromRect(&sourceRect_, MONITOR_DEFAULTTONEAREST);
    MONITORINFO monitorInfo = { sizeof(monitorInfo) };
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) {
        return { MinimumWindowWidth(dpi), MinimumWindowHeight(dpi) };
    }

    const int minWidth = MinimumWindowWidth(dpi, monitor);
    const int minHeight = MinimumWindowHeight(dpi);
    // A preview renders at its own zoom factor while the proxy measurements run
    // on the native font, so the zoom belongs in the width requirement too:
    // otherwise the one control the preview mode offers would move the height
    // but not the width. At zoom 1.0 every width below is exactly the previous
    // one. The preview's own scrollWidth cannot be used here -- it is a scroll
    // container metric that equals clientWidth, so it would feed the card width
    // back into the window width.
    //
    // Both the zoom and the link-target stripping apply exactly when the preview
    // draws the card, because that is when the target is invisible; the native
    // editor shows the raw text, so its URL is really on screen and must count.
    const bool sourceRendersMarkdown = sourceDisplayMode_ == SourceDisplayMode::Preview &&
        !sourcePreviewFailed_;
    const bool translationRendersMarkdown = !translationPreviewFailed_;
    const double sourceContentScale =
        sourceRendersMarkdown ? sourcePreviewZoomFactor_ : 1.0;
    const double translationContentScale =
        translationRendersMarkdown ? translationPreviewZoomFactor_ : 1.0;
    const std::wstring sourceWidthText = sourceRendersMarkdown
        ? MarkdownDisplayText(SourceText()) : SourceText();
    const std::wstring translationWidthText = translationRendersMarkdown
        ? MarkdownDisplayText(translationMarkdownText_) : translationMarkdownText_;
    // The width ceiling is a fraction of the monitor this window opens on, taken
    // from the physical pixels of rcMonitor so it follows the panel instead of a
    // design-unit constant. The work area stays the outer bound (minus a small
    // margin) and the shared minimum stays the floor. The zoom deliberately does
    // not raise this ceiling: zooming in must stop there, not fill the screen --
    // past the ceiling the card scrolls instead.
    const int monitorWidth = static_cast<int>(
        monitorInfo.rcMonitor.right - monitorInfo.rcMonitor.left);
    const int workWidth = static_cast<int>(
        monitorInfo.rcWork.right - monitorInfo.rcWork.left);
    const int maxWidth = (std::max)(minWidth,
        (std::min)(workWidth - ScaleForDpi(40, dpi),
            MulDiv(monitorWidth, kTranslationWidthCeilingPercent, 100)));
    // The height ceiling is the whole work area (the monitor minus the taskbar):
    // with the width capped at half the screen the window reads as a half-screen
    // column and may use that column's full height. It is still only a ceiling
    // -- the content requirement decides the actual height, so a short result
    // stays short.
    int maxHeight = (std::max)(minHeight,
        static_cast<int>(monitorInfo.rcWork.bottom - monitorInfo.rcWork.top));
    const int margin = ScaleForDpi(4, dpi);
    const int cardPadding = ScaleForDpi(8, dpi);
    const int textInset = ScaleForDpi(kTranslationTextEditMargin, dpi);
    const int cardFooterHeight = ScaleForDpi(kTranslationCardFooterHeight, dpi);
    const int cardFooterGap = ScaleForDpi(kTranslationCardFooterGap, dpi);
    const int controlRowHeight = ScaleForDpi(24, dpi);
    const int controlRowGap = ScaleForDpi(kTranslationControlRowGap, dpi);
    const bool selectorsInHeader = SelectorsInCompactHeader();
    const int headerHeight = ScaleForDpi(showWindowBorder_ ? 58 : 30, dpi);
    const int chromeHeight = headerHeight + ScaleForDpi(3, dpi) + margin +
        (selectorsInHeader
            ? (showSourceText_ ? controlRowGap : 0)
            : controlRowHeight + controlRowGap * 2);
    const int minimumBodyHeight = (std::max)(0, minHeight - chromeHeight);
    const int maximumBodyHeight = (std::max)(minimumBodyHeight, maxHeight - chromeHeight);
    const int cropWidth = (std::max)(0,
        static_cast<int>(sourceRect_.right - sourceRect_.left));
    const int cropHeight = (std::max)(0,
        static_cast<int>(sourceRect_.bottom - sourceRect_.top));
    const int cropWidthHint = (std::min)(MulDiv(cropWidth, 8, 10),
        ScaleForDpi(720, dpi));
    const int cropHeightHint = (std::min)(MulDiv(cropHeight, 8, 10),
        ScaleForDpi(520, dpi));
    const int maxMeasuredTextWidth = (std::max)(ScaleForDpi(48, dpi),
        maxWidth - ScaleForDpi(56, dpi));

    const auto scaleMeasuredWidth = [](int measuredWidth, double scale) {
        if (measuredWidth <= 0 || !std::isfinite(scale) || scale <= 0.0) {
            return measuredWidth;
        }
        return static_cast<int>(std::lround(measuredWidth * scale));
    };

    HDC measureDc = GetDC(window_);
    const int sourceTextWidth = scaleMeasuredWidth(MeasureUsefulTextWidth(
        measureDc, sourceTextFont_, sourceWidthText, maxMeasuredTextWidth),
        sourceContentScale);
    const int translationTextWidth = scaleMeasuredWidth(MeasureUsefulTextWidth(
        measureDc, textFont_, translationWidthText, maxMeasuredTextWidth),
        translationContentScale);
    const int preferredTextWidth = (std::max)(sourceTextWidth, translationTextWidth);
    if (measureDc) ReleaseDC(window_, measureDc);

    // The crop/selection width hint is dominated by the minimum width by
    // construction (its 720 cap sits below the shared 800/940 minimum), so the
    // width is driven by the measured text and the minimum, never by the crop.
    const int preferredWidth = (std::max)({ minWidth, cropWidthHint,
        preferredTextWidth + ScaleForDpi(56, dpi) });
    const int width = (std::clamp)(preferredWidth, minWidth, maxWidth);
    const int measureWidth = (std::max)(ScaleForDpi(48, dpi),
        width - margin * 2 - cardPadding * 2 - textInset * 2);
    HDC heightDc = GetDC(window_);
    const int sourceTextHeight = MeasureWrappedTextHeight(
        heightDc, sourceTextFont_, SourceText(), measureWidth);
    const int translationTextHeight = MeasureWrappedTextHeight(
        heightDc, textFont_, translationMarkdownText_, measureWidth);
    if (heightDc) ReleaseDC(window_, heightDc);

    const int previewAllowance = ScaleForDpi(16, dpi);
    const int previewMetricSafety = ScaleForDpi(kTranslationPreviewMetricSafety, dpi);
    const int sourceContentHeight = ResolveCardContentHeight(
        sourceTextHeight, previewAllowance,
        sourceDisplayMode_ == SourceDisplayMode::Preview, sourcePreviewMetricsValid_,
        sourcePreviewContentHeight_ + previewMetricSafety);
    const int translationContentHeight = ResolveCardContentHeight(
        translationTextHeight, previewAllowance,
        !translationPreviewFailed_, translationPreviewMetricsValid_,
        translationPreviewContentHeight_ + previewMetricSafety);
    const int sourceDesiredHeight = cardPadding + sourceContentHeight + cardFooterGap +
        cardFooterHeight;
    const int translationDesiredHeight = cardPadding + translationContentHeight +
        cardFooterGap + cardFooterHeight;
    const int minimumSourceHeight = ScaleForDpi(kTranslationSourceMinHeight, dpi);
    const int minimumTranslationHeight = ScaleForDpi(
        kTranslationTranslationMinHeight, dpi);
    int desiredBodyHeight = (std::max)(minimumBodyHeight,
        IsOcrReviewSingleCard() ? 0 : cropHeightHint);
    if (IsOcrReviewSingleCard()) {
        // One card, sized to its own content: a one-line result stays compact,
        // a long text grows until the work area caps it.
        desiredBodyHeight = (std::max)(desiredBodyHeight, sourceDesiredHeight);
    } else if (showSourceText_) {
        desiredBodyHeight = (std::max)(desiredBodyHeight,
            sourceDesiredHeight + minimumTranslationHeight);
    } else {
        desiredBodyHeight = (std::max)(desiredBodyHeight, translationDesiredHeight);
    }
    if (!translationMarkdownText_.empty() && showSourceText_) {
        desiredBodyHeight = (std::max)(desiredBodyHeight,
            (std::max)(minimumSourceHeight, sourceDesiredHeight) +
                translationDesiredHeight);
    }
    const int bodyHeight = (std::clamp)(desiredBodyHeight,
        minimumBodyHeight, maximumBodyHeight);
    return { width, bodyHeight + chromeHeight };
}

void TranslationResultWindow::ResizeToAutomaticWindowSize() {
    if (!window_ || !IsWindow(window_)) return;
    if (windowSizeManuallyAdjusted_) {
        LayoutControls();
        return;
    }
    const SIZE desired = CalculateAutomaticWindowSize();
    // Loop breaker. Preview metrics arrive through SetBounds -> ResizeObserver,
    // so any metrics pass must not be able to request the size it was already
    // granted. The comparison is against the last *requested* target, not the
    // live rect: while the resize animation runs the two deliberately differ,
    // and comparing against the live rect would restart the animation on every
    // pass that lands mid-flight.
    if (requestedWindowSizeValid_ &&
        requestedWindowSize_.cx == desired.cx &&
        requestedWindowSize_.cy == desired.cy) {
        LayoutControls();
        return;
    }
    RECT current = {};
    if (!GetWindowRect(window_, &current)) return;
    requestedWindowSize_ = desired;
    requestedWindowSizeValid_ = true;
    if (current.right - current.left == desired.cx &&
        current.bottom - current.top == desired.cy) {
        LayoutControls();
        return;
    }
    if (!IsWindowVisible(window_) || IsIconic(window_) || IsZoomed(window_) ||
        windowSizeMoveActive_) {
        SetWindowPos(window_, nullptr, 0, 0, desired.cx, desired.cy,
            SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (autoPositionNearSource_ && !positionAnchored_) PositionNearSourceRect();
        return;
    }
    BeginAutomaticResizeAnimation(desired);
}

void TranslationResultWindow::BeginAutomaticResizeAnimation(const SIZE& desired) {
    if (!window_ || !GetWindowRect(window_, &resizeAnimationStartRect_)) return;

    POINT targetPosition = {
        resizeAnimationStartRect_.left,
        resizeAnimationStartRect_.top,
    };
    const int sourceGap = ScaleForDpi(10, LayoutDpi());
    const bool hasSource = sourceRect_.right > sourceRect_.left &&
        sourceRect_.bottom > sourceRect_.top;
    const auto windowRectAt = [&desired](const POINT& position) {
        return RECT{ position.x, position.y,
            position.x + desired.cx, position.y + desired.cy };
    };
    const auto coversSource = [this, sourceGap](const RECT& windowRect) {
        if (sourceRect_.right <= sourceRect_.left ||
            sourceRect_.bottom <= sourceRect_.top) {
            return false;
        }
        RECT clearance = sourceRect_;
        InflateRect(&clearance, sourceGap, sourceGap);
        RECT overlap = {};
        return IntersectRect(&overlap, &windowRect, &clearance) != FALSE;
    };
    const auto insideWorkArea = [](const RECT& windowRect) {
        const HMONITOR monitor = MonitorFromRect(&windowRect, MONITOR_DEFAULTTONEAREST);
        MONITORINFO monitorInfo = { sizeof(monitorInfo) };
        if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) return true;
        return windowRect.left >= monitorInfo.rcWork.left &&
            windowRect.top >= monitorInfo.rcWork.top &&
            windowRect.right <= monitorInfo.rcWork.right &&
            windowRect.bottom <= monitorInfo.rcWork.bottom;
    };

    if (!autoPositionNearSource_ || !hasSource) {
        // The user placed this window (or there is no anchor): only keep it on
        // screen, never move it on principle.
        targetPosition = ClampAnchoredPosition(targetPosition, desired);
    } else if (!positionAnchored_) {
        targetPosition = CalculateWindowPositionNearSource(
            sourceRect_, desired.cx, desired.cy);
    } else {
        // Hold the edge facing the source and let the window grow away from the
        // text it translates: a top-left pin made a shrinking window wander away
        // from the selection and a growing one swallow it.
        switch (sourcePlacement_) {
        case SourcePlacement::Below:
            targetPosition.y = sourceRect_.bottom + sourceGap;
            break;
        case SourcePlacement::Above:
            targetPosition.y = sourceRect_.top - sourceGap - desired.cy;
            break;
        case SourcePlacement::Right:
            targetPosition.x = sourceRect_.right + sourceGap;
            break;
        case SourcePlacement::Left:
            targetPosition.x = sourceRect_.left - sourceGap - desired.cx;
            break;
        case SourcePlacement::None:
            break;
        }
        const RECT pinned = windowRectAt(targetPosition);
        if (coversSource(pinned) || !insideWorkArea(pinned)) {
            // That side no longer fits at this size: re-place once, and keep the
            // anchor if even the replacement cannot clear the source.
            const POINT replacement = CalculateWindowPositionNearSource(
                sourceRect_, desired.cx, desired.cy);
            const RECT replaced = windowRectAt(replacement);
            if (!coversSource(replaced) && insideWorkArea(replaced)) {
                targetPosition = replacement;
            } else {
                targetPosition = ClampAnchoredPosition(targetPosition, desired);
            }
        }
    }
    if (autoPositionNearSource_ && hasSource) {
        sourcePlacement_ = ClassifySourcePlacement(windowRectAt(targetPosition));
    }
    resizeAnimationTargetRect_ = {
        targetPosition.x,
        targetPosition.y,
        targetPosition.x + desired.cx,
        targetPosition.y + desired.cy,
    };
    resizeAnimationStartedTick_ = GetTickCount64();
    resizeAnimationActive_ = true;
    if (!SetTimer(window_, kResizeAnimationTimer,
            kTranslationResizeAnimationFrameMs, nullptr)) {
        resizeAnimationActive_ = false;
        SetWindowPos(window_, nullptr,
            resizeAnimationTargetRect_.left, resizeAnimationTargetRect_.top,
            desired.cx, desired.cy, SWP_NOZORDER | SWP_NOACTIVATE);
    }
}

void TranslationResultWindow::UpdateAutomaticResizeAnimation() {
    if (!resizeAnimationActive_ || !window_ || !IsWindow(window_)) return;

    const ULONGLONG elapsed = GetTickCount64() - resizeAnimationStartedTick_;
    const double progress = (std::min)(1.0,
        static_cast<double>(elapsed) /
            static_cast<double>(kTranslationResizeAnimationDurationMs));
    const double remaining = 1.0 - progress;
    const double eased = 1.0 - remaining * remaining * remaining;
    const auto interpolate = [eased](LONG start, LONG target) {
        return static_cast<LONG>(std::lround(
            static_cast<double>(start) +
            static_cast<double>(target - start) * eased));
    };
    RECT frame = {
        interpolate(resizeAnimationStartRect_.left, resizeAnimationTargetRect_.left),
        interpolate(resizeAnimationStartRect_.top, resizeAnimationTargetRect_.top),
        interpolate(resizeAnimationStartRect_.right, resizeAnimationTargetRect_.right),
        interpolate(resizeAnimationStartRect_.bottom, resizeAnimationTargetRect_.bottom),
    };
    SetWindowPos(window_, nullptr, frame.left, frame.top,
        frame.right - frame.left, frame.bottom - frame.top,
        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);

    if (progress >= 1.0) {
        KillTimer(window_, kResizeAnimationTimer);
        resizeAnimationActive_ = false;
        LayoutControls();
    }
}

void TranslationResultWindow::StopAutomaticResizeAnimation(bool finish) {
    if (!resizeAnimationActive_) return;
    KillTimer(window_, kResizeAnimationTimer);
    if (finish && window_ && IsWindow(window_)) {
        SetWindowPos(window_, nullptr,
            resizeAnimationTargetRect_.left, resizeAnimationTargetRect_.top,
            resizeAnimationTargetRect_.right - resizeAnimationTargetRect_.left,
            resizeAnimationTargetRect_.bottom - resizeAnimationTargetRect_.top,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW);
    }
    resizeAnimationActive_ = false;
    if (finish) LayoutControls();
}

void TranslationResultWindow::SetStage(const std::wstring& stage) {
    if (!stageLabel_) return;
    // Remember the pure stage text: the translation elapsed timer derives its
    // rolling label from this so seconds never accumulate on themselves.
    lastStageText_ = stage;
    SetWindowTextW(stageLabel_, stage.c_str());
    const bool showStage = !IsIdleStageText(stage);
    SetControlVisible(stageLabel_, showStage);
    if (IsOcrReviewSingleCard() && window_ && IsWindow(window_)) {
        // The single card shares one footer slot between stageLabel_ and
        // sourceStatusLabel_ (and may drop sourceCountLabel_ when narrow),
        // so both show and hide transitions must re-run layout.
        LayoutControls();
    } else if (showStage) {
        SetControlVisible(translationElapsedLabel_, false);
    } else if (showTranslationElapsed_ && window_ && IsWindow(window_)) {
        // Let the existing layout pass place the elapsed label before showing
        // it. In the bordered variant it may not have received geometry yet.
        LayoutControls();
    }
}

void TranslationResultWindow::BeginOcrElapsed() {
    if (!ShowsOcrControls() ||
        !window_ || !IsWindow(window_)) return;
    showOcrElapsed_ = true;
    ocrStartedTick_ = GetTickCount64();
    SetTimer(window_, kOcrElapsedTimer, 250, nullptr);
    UpdateOcrElapsedStage();
}

void TranslationResultWindow::EndOcrElapsed() {
    if (!ShowsOcrControls()) return;
    showOcrElapsed_ = false;
    ocrStartedTick_ = 0;
    if (window_ && IsWindow(window_)) KillTimer(window_, kOcrElapsedTimer);
}

void TranslationResultWindow::UpdateOcrElapsedStage() {
    if (!showOcrElapsed_ || !stageLabel_) return;
    const double elapsed = static_cast<double>(GetTickCount64() - ocrStartedTick_) / 1000.0;
    // WideFormatSeconds1 already carries the "s" unit, so appending another one
    // rendered "3.2ss". The spacing also matches the translation-phase label.
    const std::wstring prefix = S::IsChinese()
        ? L"\u6b63\u5728\u8bc6\u522b\u6587\u5b57\u2026" : L"Recognizing text...";
    SetWindowTextW(stageLabel_,
        (prefix + L" " + WideFormatSeconds1(elapsed)).c_str());
}

void TranslationResultWindow::BeginTranslationElapsed() {
    if (!window_ || !IsWindow(window_)) return;
    translationElapsedRunning_ = true;
    translationElapsedTick_ = GetTickCount64();
    SetTimer(window_, kTranslationElapsedTimer, 250, nullptr);
    UpdateTranslationElapsedStage();
}

void TranslationResultWindow::EndTranslationElapsed() {
    // Idempotent: every finish path may call this, and KillTimer is harmless
    // when no timer is pending.
    translationElapsedRunning_ = false;
    translationElapsedTick_ = 0;
    if (window_ && IsWindow(window_)) {
        KillTimer(window_, kTranslationElapsedTimer);
    }
}

void TranslationResultWindow::UpdateTranslationElapsedStage() {
    if (!translationElapsedRunning_ || !stageLabel_) return;
    // Never decorate a terminal stage. KillTimer does not remove WM_TIMER
    // messages that are already posted, so a tick can still be dispatched after
    // the counter was stopped and would otherwise turn "Ready" into
    // "Ready 0.3s".
    if (IsIdleStageText(lastStageText_)) return;
    // Appends the running seconds to the current stage text, so a retry can
    // change the wording ("请求超时，正在重试…") while the counter keeps
    // counting up instead of restarting. WideFormatSeconds1 already carries the
    // "s" unit.
    const double elapsed =
        static_cast<double>(GetTickCount64() - translationElapsedTick_) / 1000.0;
    SetWindowTextW(stageLabel_,
        (lastStageText_ + L" " + WideFormatSeconds1(elapsed)).c_str());
}

void TranslationResultWindow::SetOcrEngineRoute(const std::wstring& route) {
    if (!engineLabel_) return;
    displayedOcrEngineRoute_ = route;
    // The route combo is measured from this text, so a longer badge has to widen
    // the shared combo width now rather than at the next unrelated layout pass.
    if (SetControlText(engineLabel_, OcrRouteButtonLabel(route))) LayoutControls();
}

void TranslationResultWindow::SetOcrRouteSelection(const std::wstring& route) {
    if (!ShowsOcrControls()) return;
    for (size_t index = 0; index < ocrRoutes_.size(); ++index) {
        if (ocrRoutes_[index].value == route) {
            ocrRouteIndex_ = static_cast<int>(index);
            return;
        }
    }
    ocrRouteIndex_ = 0;
}

void TranslationResultWindow::SetSourceText(const std::wstring& text) {
    EndTextEntry();
    const std::wstring displayText = NormalizeCardTextForWrap(text);
    if (displayText == sourceMarkdownText_ && !sourcePreviewFailed_) {
        ResizeToAutomaticWindowSize();
        return;
    }
    const bool waitForPreview = sourcePreview_ &&
        (sourcePreview_->IsReady() || sourcePreview_->IsCreating());
    sourceMarkdownText_ = displayText;
    sourceDisplayMode_ = waitForPreview
        ? SourceDisplayMode::Preview : SourceDisplayMode::Source;
    // A missing host means "not created yet" only for the quick OCR review
    // (its preview is created on demand); everywhere else it is a failure.
    sourcePreviewFailed_ = sourcePreview_ ? !waitForPreview
        : sourceMode_ != TranslationSourceMode::OcrReview;
    sourcePreviewMetricsValid_ = false;
    sourcePreviewRenderReady_ = false;
    sourcePreviewContentHeight_ = 0;
    suppressCommands_ = true;
    SetControlText(sourceEdit_, displayText);
    suppressCommands_ = false;
    if (waitForPreview) {
        sourcePreview_->RenderMarkdown(-1, displayText, true);
        UpdateSourcePreviewVisibility();
    }
    SetControlText(sourceCountLabel_, CharacterCountText(displayText));
    if (displayText.empty()) {
        UpdateSourcePreviewVisibility();
    } else if (!waitForPreview) {
        ResizeToAutomaticWindowSize();
    }
}

void TranslationResultWindow::SetTranslationText(const std::wstring& text, bool completed) {
    // A failed or cancelled stream may still have readable text in the preview.
    const bool wasCompleted = translationCompleted_;
    translationCompleted_ = completed && !busy_ && !text.empty() &&
        (!replacementTarget_.IsPopulated() || SourceText() == replacementTarget_.originalSourceText);
    const std::wstring displayText = NormalizeCardTextForWrap(text);
    // When streaming transitions to completed (!busy_), force one final full
    // RenderMarkdown pass even if the final text matches the last transient chunk
    // so KaTeX, tables, and code-copy badges render cleanly.
    const bool needsFinalUpgrade = !busy_ && translationPreviewStreamSeeded_;
    const bool refreshReplace = wasCompleted != translationCompleted_ && replacementTarget_.IsPopulated();
    if (displayText == translationMarkdownText_ && !translationPreviewFailed_ && !needsFinalUpgrade) {
        if (refreshReplace) LayoutControls(true);
        ResizeToAutomaticWindowSize();
        return;
    }
    const bool waitForPreview = translationPreview_ &&
        (translationPreview_->IsReady() || translationPreview_->IsCreating());
    const bool reuseLiveTransient = busy_ && waitForPreview &&
        translationPreviewStreamSeeded_ && !displayText.empty();
    translationMarkdownText_ = displayText;
    if (refreshReplace) LayoutControls(true);
    // A previous render can fail while the WebView remains alive. A new
    // translation is a fresh render attempt; keep the native edit as a
    // fallback only if this attempt reports another error.
    translationPreviewFailed_ = !waitForPreview;
    const bool keepVisibleDuringUpgrade =
        needsFinalUpgrade && waitForPreview && translationPreviewRenderReady_ && !displayText.empty();
    if (!reuseLiveTransient) {
        translationPreviewMetricsValid_ = false;
        if (!keepVisibleDuringUpgrade) {
            translationPreviewRenderReady_ = false;
            translationPreviewContentHeight_ = 0;
        }
        translationPreviewStreamSeeded_ = false;
    }
    SetControlText(translationEdit_, displayText);
    if (waitForPreview) {
        if (reuseLiveTransient) {
            translationPreview_->RenderTransientMarkdown(-1, displayText, true);
        } else {
            translationPreview_->RenderMarkdown(-1, displayText, true);
            if (busy_ && !displayText.empty()) {
                translationPreviewStreamSeeded_ = true;
            }
            if (!keepVisibleDuringUpgrade) {
                UpdateTranslationPreviewVisibility();
            }
        }
    }
    SetControlText(translationCountLabel_, CharacterCountText(displayText));
    if (displayText.empty()) {
        UpdateTranslationPreviewVisibility();
    } else if (!waitForPreview) {
        ResizeToAutomaticWindowSize();
    }
    UpdateActionAvailability();
    RefreshNamingChips();
}

void TranslationResultWindow::FinalizeStreamingPreview() {
    if (!busy_ && translationPreviewStreamSeeded_) {
        if (!translationMarkdownText_.empty()) {
            const std::wstring current = translationMarkdownText_;
            SetTranslationText(current);
        } else {
            translationPreviewStreamSeeded_ = false;
        }
    }
}

void TranslationResultWindow::SetDetectedSourceLanguage(const std::wstring& sourceLanguage) {
    if (detectedSourceLanguage_ == sourceLanguage) return;
    detectedSourceLanguage_ = sourceLanguage;
    if (window_ && IsWindow(window_)) {
        LayoutControls(true);
        if (sourceCombo_) InvalidateRect(sourceCombo_, nullptr, TRUE);
    }
}

void TranslationResultWindow::SetResolvedTargetLanguage(const std::wstring& targetLanguage) {
    if (resolvedTargetLanguage_ == targetLanguage) return;
    resolvedTargetLanguage_ = targetLanguage;
    RefreshNamingChips();
    if (window_ && IsWindow(window_)) {
        LayoutControls(true);
        if (targetCombo_) InvalidateRect(targetCombo_, nullptr, TRUE);
    }
}

void TranslationResultWindow::SetShowNamingChips(bool show) {
    if (showNamingChips_ == show) return;
    showNamingChips_ = show;
    RefreshNamingChips();
}

void TranslationResultWindow::SetReplacementTarget(
    const TranslationLaunchContext& context, const std::wstring& originalSelection) {
    replacementTarget_ = {context.replacementTopLevel, context.replacementFocus,
                          context.replacementProcessId, NormalizeCardTextForWrap(originalSelection),
                          originalSelection, context.replacementDocument, context.replacementNativeRange};
    if (window_ && IsWindow(window_)) LayoutControls(true);
}

void TranslationResultWindow::UpdateReplacementOriginalSource(const std::wstring& originalSource) {
    if (!replacementTarget_.topLevelWindow) return;
    replacementTarget_.originalSourceText = NormalizeCardTextForWrap(originalSource);
    if (window_ && IsWindow(window_)) LayoutControls(true);
}

bool TranslationResultWindow::CanReplaceOriginalNow() const {
    if (busy_ || sourcePreviewEditorActive_ || !translationCompleted_ || IsOcrReviewSingleCard() ||
        sourceMode_ != TranslationSourceMode::SelectedText || translationMarkdownText_.empty() ||
        !replacementTarget_.IsPopulated() || replacementTarget_.topLevelWindow == window_) {
        return false;
    }
    return selection::CanApplySelectionReplacement(replacementTarget_, SourceText(), alwaysOnTop_);
}

void TranslationResultWindow::TriggerReplaceOriginal() {
    if (!CanReplaceOriginalNow()) return;
    auto target = std::move(replacementTarget_);
    replacementTarget_.Clear();
    const std::wstring textToPaste = translationMarkdownText_;
    // Grant foreground rights to the original window BEFORE hiding ours so
    // Windows' foreground lock does not reject SetForegroundWindow on the worker.
    if (IsWindow(target.topLevelWindow)) {
        SetForegroundWindow(target.topLevelWindow);
    }
    if (window_ && IsWindow(window_)) {
        ShowWindow(window_, SW_HIDE);
    }
    const HWND selfHwnd = window_;
    const uint64_t gen = workflowGeneration_.load(std::memory_order_acquire);
    selection::ApplySelectionReplacementAsync(
        std::move(target),
        textToPaste,
        [selfHwnd, gen](selection::ReplacementOutcome outcome) {
            std::lock_guard lock(g_asyncErrorDeliveryMutex);
            if (!selfHwnd || !IsWindow(selfHwnd)) return;
            if (!GetWindowLongPtrW(selfHwnd, GWLP_USERDATA)) return;
            PostMessageW(
                selfHwnd, kReplaceOutcomeMessage,
                static_cast<WPARAM>(outcome),
                static_cast<LPARAM>(gen));
        });
}

void TranslationResultWindow::RefreshNamingChips() {
    std::vector<std::wstring> words;
    const bool eligible = !busy_ && showNamingChips_ && !IsOcrReviewSingleCard() &&
        CanOfferNamingChips(translationMarkdownText_, resolvedTargetLanguage_, &words);
    namingChipsAvailable_ = eligible;
    if (eligible) {
        for (size_t i = 0; i < kAllNamingStyles.size(); ++i) {
            namingChipValues_[i] = FormatNamingStyle(words, kAllNamingStyles[i]);
            namingChipToolTips_[i] = std::wstring(NamingStyleLabel(kAllNamingStyles[i], S::IsChinese())) +
                L": " + namingChipValues_[i];
            if (pinToolTip_ && namingChipButtons_[i]) {
                TOOLINFOW info = { sizeof(info) };
                info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
                info.hwnd = window_;
                info.uId = reinterpret_cast<UINT_PTR>(namingChipButtons_[i]);
                info.lpszText = namingChipToolTips_[i].data();
                SendMessageW(pinToolTip_, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&info));
                SendMessageW(pinToolTip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
            }
        }
    } else {
        for (size_t i = 0; i < namingChipButtons_.size(); ++i) {
            namingChipValues_[i].clear();
            if (namingChipButtons_[i]) SetControlVisible(namingChipButtons_[i], false);
        }
    }
    if (window_ && IsWindow(window_)) {
        LayoutControls(true);
    }
}

void TranslationResultWindow::SetTranslationElapsed(DWORD elapsedMs) {
    showTranslationElapsed_ = true;
    if (translationElapsedLabel_) {
        const std::wstring text = WideFormatSeconds1(elapsedMs / 1000.0);
        SetWindowTextW(translationElapsedLabel_, text.c_str());
    }
}

void TranslationResultWindow::ClearTranslationElapsed() {
    showTranslationElapsed_ = false;
    SetControlText(translationElapsedLabel_, L"");
    SetControlVisible(translationElapsedLabel_, false);
}

void TranslationResultWindow::SetBusy(bool busy) {
    if (busy) {
        translationCompleted_ = false;
        if (replaceOriginalButton_) ShowWindow(replaceOriginalButton_, SW_HIDE);
    }
    if (!busy) {
        // Stop both counters before the state-equality early return. A busy flag
        // that is already clear must not leave a timer running: it would keep
        // repainting the stage label of an already-finished workflow. The
        // translation counter also has to stop before any terminal stage is
        // shown, so "Ready"/error text is never overwritten by a later tick.
        EndOcrElapsed();
        EndTranslationElapsed();
    }
    if (busy_ == busy) return;
    busy_ = busy;
    EnableWindow(engineLabel_, !busy);
    EnableWindow(recognizeButton_, !busy);
    EnableWindow(sourceCombo_, !busy);
    EnableWindow(targetCombo_, !busy);
    EnableWindow(sourceEdit_, !busy);
    if (showSourceToggle_) EnableWindow(showSourceToggle_, !busy && !manualEntryMode_);
    UpdateSourcePreviewVisibility();
    UpdateTranslationPreviewVisibility();
    UpdateActionAvailability();
    RefreshNamingChips();
    SetControlVisible(retranslateButton_, !busy_ && !retryOcrMode_);
    SetControlVisible(cancelButton_, busy_);
    // The single quick OCR card swaps its primary action for Cancel while busy;
    // once the translation card exists, Cancel lives in that card's footer.
    if (translateButton_) {
        SetControlVisible(translateButton_, IsOcrReviewSingleCard() && !busy_);
    }
}

void TranslationResultWindow::SetSourceDisplayMode(
    SourceDisplayMode mode, bool focusEdit) {
    if (mode == SourceDisplayMode::Preview &&
        (!sourcePreview_ || sourcePreviewFailed_)) {
        mode = SourceDisplayMode::Source;
    }
    if (mode == SourceDisplayMode::Source &&
        sourceDisplayMode_ == SourceDisplayMode::Preview &&
        !resolvingDocumentEditorSwitch_ &&
        !ResolveDocumentEditorBeforeSourceMode()) {
        return;
    }
    sourceDisplayMode_ = mode;
    if (mode == SourceDisplayMode::Preview) {
        sourceMarkdownText_ = SourceText();
        sourcePreviewRenderReady_ = false;
        if (sourcePreview_) {
            sourcePreview_->RenderMarkdown(-1, sourceMarkdownText_, true);
        }
    }
    UpdateSourceModeButton();
    UpdateSourcePreviewVisibility();
    if (focusEdit && sourceEdit_ && showSourceText_) {
        ShowWindow(sourceEdit_, SW_SHOW);
        SetFocus(sourceEdit_);
    }
}

void TranslationResultWindow::UpdateSourceModeButton() {
    if (!sourceModeButton_) return;
    const bool textChanged = SetControlText(sourceModeButton_,
        sourceDisplayMode_ == SourceDisplayMode::Preview
            ? (S::IsChinese() ? L"\u539f\u6587" : L"Source")
            : (S::IsChinese() ? L"\u9884\u89c8" : L"Preview"));
    // Without a host the button is available only for the quick OCR review,
    // whose preview is created on demand; a failed host keeps it disabled.
    const bool previewUsable = sourcePreview_
        ? (!sourcePreviewFailed_ && !sourcePreview_->IsEditorActionPending())
        : (sourceMode_ == TranslationSourceMode::OcrReview && !sourcePreviewFailed_);
    const bool available = !busy_ && showSourceText_ && previewUsable;
    const bool enabledChanged = (IsWindowEnabled(sourceModeButton_) != FALSE) != available;
    if (enabledChanged) EnableWindow(sourceModeButton_, available);
    if (textChanged || enabledChanged) InvalidateRect(sourceModeButton_, nullptr, TRUE);
}

bool TranslationResultWindow::ResolveDocumentEditorBeforeSourceMode() {
    if (!sourcePreview_ || !sourcePreview_->HasActiveEditor()) return true;
    if (sourcePreview_->IsEditorActionPending()) {
        MessageBeep(MB_ICONWARNING);
        return false;
    }
    if (sourcePreview_->IsEditorComposing()) {
        MessageBeep(MB_ICONWARNING);
        return false;
    }
    if (!sourcePreview_->HasDirtyEditor()) {
        sourcePreview_->CancelActiveEditor();
        return true;
    }

    const int choice = MessageBoxW(
        window_,
        S::IsChinese()
            ? L"Markdown 编辑尚未保存。\n\n是：保存并切换\n否：放弃修改并切换\n取消：继续编辑"
            : L"The Markdown edit has not been saved.\n\nYes: save and switch\nNo: discard and switch\nCancel: keep editing",
        S::IsChinese() ? L"ZenCrop 翻译" : L"ZenCrop Translate",
        MB_YESNOCANCEL | MB_ICONQUESTION);
    if (choice == IDCANCEL) return false;
    if (choice == IDNO) {
        sourcePreview_->CancelActiveEditor();
        return true;
    }
    switchToSourceAfterDocumentSave_ = true;
    sourcePreview_->RequestActiveEditorSave();
    return false;
}

void TranslationResultWindow::UpdateSourcePreviewVisibility() {
    const bool previewReady = (!busy_ || sourceMode_ == TranslationSourceMode::OcrReview) && showSourceText_ &&
        sourceDisplayMode_ == SourceDisplayMode::Preview &&
        sourcePreview_ && sourcePreview_->IsReady() &&
        sourcePreviewRenderReady_ && !sourcePreviewFailed_ &&
        (!sourceMarkdownText_.empty() || manualEntryMode_);
    SetControlVisible(sourceEdit_, !previewReady && showSourceText_);
    if (sourcePreview_) {
        sourcePreview_->Show(presentationActive_ && !hiddenRetained_ && !IsIconic(window_) && previewReady);
        sourcePreview_->SetBounds(sourceContentRect_);
    }
    UpdateSourceModeButton();
    UpdateSourceEditorFooterActions();
}

void TranslationResultWindow::UpdateSourceEditorFooterActions() {
    const bool editing = showSourceText_ && !busy_ &&
        sourceDisplayMode_ == SourceDisplayMode::Preview && sourcePreview_ &&
        sourcePreview_->IsReady() && sourcePreview_->HasActiveEditor();
    const bool pending = editing && sourcePreview_->IsEditorActionPending();
    const bool validManualText = sourcePreviewEditorHasText_ &&
        sourcePreviewEditorContentUnits_ <= selection::kMaxSelectionTextUnits;
    const bool canSave = editing && !pending &&
        !sourcePreview_->IsEditorComposing() && sourcePreview_->CanSaveActiveEditor() &&
        (manualEntryMode_ ? validManualText : sourcePreview_->HasDirtyEditor());
    SetControlVisible(sourceEditorCancelButton_, editing);
    SetControlVisible(sourceEditorSaveButton_, editing);
    if (sourceEditorCancelButton_) EnableWindow(sourceEditorCancelButton_, editing && !pending);
    if (sourceEditorSaveButton_) EnableWindow(sourceEditorSaveButton_, canSave);
    if (copySourceButton_) EnableWindow(copySourceButton_, !editing);
}

void TranslationResultWindow::CancelSourceDocumentEditor() {
    if (!sourcePreview_ || !sourcePreview_->HasActiveEditor() ||
        sourcePreview_->IsEditorActionPending()) return;
    cancelManualEditorRequested_ = manualEntryMode_;
    sourcePreview_->CancelActiveEditor();
    UpdateSourceEditorFooterActions();
}

void TranslationResultWindow::UpdateTranslationPreviewVisibility() {
    // The translation card does not exist on the single quick OCR card, so
    // neither its native edit nor its preview may show there.
    const bool cardVisible = !IsOcrReviewSingleCard();
    const bool previewReady = cardVisible && translationPreview_ &&
        translationPreview_->IsReady() && !translationPreviewFailed_ &&
        translationPreviewRenderReady_ && !translationMarkdownText_.empty();
    SetControlVisible(translationEdit_, cardVisible && !previewReady);
    if (translationPreview_) {
        translationPreview_->Show(presentationActive_ && !hiddenRetained_ && !IsIconic(window_) && previewReady);
        translationPreview_->SetBounds(translationContentRect_);
    }
}

void TranslationResultWindow::SetAlwaysOnTop(bool alwaysOnTop) {
    if (!window_ || !IsWindow(window_)) return;
    if (alwaysOnTop_ == alwaysOnTop) return;

    // Screenshot translation is a native ZenCrop window, so use the same
    // manager as the existing crop/viewport windows.  Besides HWND_TOPMOST,
    // it owns the optional border and follows move/minimize/destroy events.
    auto& manager = AlwaysOnTopManager::Instance();
    if (alwaysOnTop) {
        manager.PinWindow(window_);
    } else {
        manager.UnpinWindow(window_);
    }
    alwaysOnTop_ = manager.IsPinned(window_);
    if (replacementTarget_.IsPopulated()) LayoutControls();
    UpdatePinAccessibleState();
    if (pinButton_) InvalidateRect(pinButton_, nullptr, TRUE);
}

void TranslationResultWindow::SetShowWindowBorder(bool show) {
    if (showWindowBorder_ == show) return;
    showWindowBorder_ = show;
    ApplyDarkWindowChrome();
    ResizeToAutomaticWindowSize();
    if (window_) InvalidateRect(window_, nullptr, TRUE);
}

void TranslationResultWindow::SetShowSourceText(bool show) {
    // The single quick OCR card always shows the original: the preference is
    // consulted from the first expansion on.
    if (IsOcrReviewSingleCard()) return;
    if (showSourceText_ == show) return;
    if (!show && sourceSplitterDragging_) {
        sourceSplitterDragging_ = false;
        sourceSplitterHot_ = false;
        if (GetCapture() == window_) ReleaseCapture();
    }
    if (!show && (GetFocus() == sourceEdit_ || GetFocus() == copySourceButton_ ||
                  GetFocus() == sourceEditorCancelButton_ ||
                  GetFocus() == sourceEditorSaveButton_ || GetFocus() == sourceModeButton_)) {
        SetFocus(showSourceToggle_);
    }
    showSourceText_ = show;
    // RenderMarkdown clears any active document editor, so never re-render while
    // the user is mid-edit: the draft lives inside the preview only and hiding
    // the card is not a commit.  An active editor also means the preview kept
    // usable bounds, so its last metric is still the right one to reuse.
    const bool preservingEditor = sourcePreview_ && sourcePreview_->HasActiveEditor();
    if (show) {
        // Re-showing the preview must re-render it, not only re-layout it.  The
        // height measured while the card was hidden comes from the native Source
        // editor's font and wrapping, which disagrees with the preview's own
        // Markdown layout; the WebView2 ResizeObserver also only reports metrics
        // for a viewport that is still hidden, so that stale height would
        // otherwise survive the toggle.  Drop the stale metric and re-arm the
        // render gate so the next onContentMetrics pass publishes the real
        // preview height and drives one more automatic resize.
        if (!preservingEditor) {
            sourcePreviewMetricsValid_ = false;
            sourcePreviewContentHeight_ = 0;
            sourcePreviewRenderReady_ = false;
            if (sourceDisplayMode_ == SourceDisplayMode::Preview && sourcePreview_) {
                // Give the preview real bounds before it measures the new render.
                LayoutControls();
                sourcePreview_->RenderMarkdown(-1, sourceMarkdownText_, true);
            }
        }
    } else {
        // The hidden preview has no usable layout bounds.  Do not let a height
        // measured for that state drive the first visible layout.
        sourcePreviewMetricsValid_ = false;
        sourcePreviewContentHeight_ = 0;
    }
    SetControlVisible(copySourceButton_, show);
    SetControlVisible(speakSourceButton_, show);
    SetControlVisible(sourceCountLabel_, show);
    UpdateSourceEditorFooterActions();
    ResizeToAutomaticWindowSize();
    if (showSourceToggle_) InvalidateRect(showSourceToggle_, nullptr, TRUE);
}

void TranslationResultWindow::SetRetryOcrMode(bool retryOcr) {
    // The quick OCR review never enters retry mode: a failed or cancelled
    // re-recognition keeps the previous text, which stays translatable.
    const bool next = sourceMode_ == TranslationSourceMode::OcrImage && retryOcr;
    if (retryOcrMode_ == next) return;
    retryOcrMode_ = next;
    UpdateActionAvailability();
    SetControlVisible(retranslateButton_, !busy_ && !retryOcrMode_);
    SetControlVisible(cancelButton_, busy_);
}

std::wstring TranslationResultWindow::SourceText() const {
    const int length = GetWindowTextLengthW(sourceEdit_);
    if (length <= 0) return {};
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(sourceEdit_, value.data(), length + 1);
    if (copied <= 0) return {};
    value.resize(static_cast<size_t>(copied));
    return value;
}

std::wstring TranslationResultWindow::SourceLanguage() const {
    if (sourceLanguageIndex_ < 0 || sourceLanguageIndex_ >= static_cast<int>(sourceLanguages_.size())) {
        return L"auto";
    }
    return sourceLanguages_[sourceLanguageIndex_].value;
}

void TranslationResultWindow::SetSourceLanguage(const std::wstring& value) {
    suppressCommands_ = true;
    for (size_t index = 0; index < sourceLanguages_.size(); ++index) {
        if (sourceLanguages_[index].value == value) {
            if (sourceLanguageIndex_ == static_cast<int>(index)) {
                suppressCommands_ = false;
                return;
            }
            sourceLanguageIndex_ = static_cast<int>(index);
            if (SetControlText(sourceCombo_, sourceLanguages_[index].label)) {
                InvalidateRect(sourceCombo_, nullptr, TRUE);
            }
            suppressCommands_ = false;
            return;
        }
    }
    suppressCommands_ = false;
}

void TranslationResultWindow::SetTargetLanguage(const std::wstring& value) {
    suppressCommands_ = true;
    for (size_t index = 0; index < targetLanguages_.size(); ++index) {
        if (targetLanguages_[index].value != value) continue;
        if (targetLanguageIndex_ != static_cast<int>(index)) {
            targetLanguageIndex_ = static_cast<int>(index);
            if (SetControlText(targetCombo_, targetLanguages_[index].label)) {
                InvalidateRect(targetCombo_, nullptr, TRUE);
            }
        }
        break;
    }
    suppressCommands_ = false;
}

std::wstring TranslationResultWindow::TargetLanguage() const {
    if (targetLanguageIndex_ < 0 || targetLanguageIndex_ >= static_cast<int>(targetLanguages_.size())) {
        return L"auto";
    }
    return targetLanguages_[targetLanguageIndex_].value;
}

std::wstring TranslationResultWindow::OcrRoute() const {
    if (ocrRouteIndex_ < 0 || ocrRouteIndex_ >= static_cast<int>(ocrRoutes_.size())) {
        return L"current";
    }
    return ocrRoutes_[ocrRouteIndex_].value;
}

void TranslationResultWindow::CopyControlText(HWND control) {
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) {
        CopyTextToClipboard(window_, L"");
        return;
    }
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(control, text.data(), length + 1);
    if (copied <= 0) return;
    text.resize(static_cast<size_t>(copied));
    if (!CopyTextToClipboard(window_, text)) {
        MessageBoxW(window_, S::IsChinese() ? L"\u590d\u5236\u5931\u8d25\u3002" : L"Copy failed.",
            S::IsChinese() ? L"ZenCrop \u7ffb\u8bd1" : L"ZenCrop Translate", MB_OK | MB_ICONERROR);
    }
}

void TranslationResultWindow::MarkDirty() {
    // The single card has no previous translation to update: the Translate
    // action simply becomes available and the status line stays.
    if (IsOcrReviewSingleCard()) return;
    if (busy_ || suppressCommands_) return;
    SetStage(S::IsChinese()
        ? L"\u5df2\u4fee\u6539\uff0c\u70b9\u51fb\u91cd\u65b0\u7ffb\u8bd1\u4ee5\u66f4\u65b0"
        : L"Edited; translate again to update");
}

void TranslationResultWindow::UpdateActionAvailability() {
    const std::wstring source = SourceText();
    const bool withinLimit = sourceMode_ != TranslationSourceMode::SelectedText ||
        source.size() <= selection::kMaxSelectionTextUnits;
    const bool hasSource = selection::HasNonWhitespace(source) && withinLimit &&
        selection::IsValidSelectionUtf16(source) && !sourcePreviewEditorActive_;
    if (retranslateButton_) {
        EnableWindow(retranslateButton_, !busy_ && !retryOcrMode_ && hasSource);
    }
    if (translateButton_) {
        EnableWindow(translateButton_, !busy_ && hasSource);
    }
    if (cancelButton_) {
        EnableWindow(cancelButton_, busy_);
    }
    if (copyTranslationButton_) {
        EnableWindow(copyTranslationButton_, !busy_ && !translationMarkdownText_.empty());
    }
    if (speakSourceButton_) {
        EnableWindow(speakSourceButton_, hasSource);
    }
    if (speakTranslationButton_) {
        EnableWindow(speakTranslationButton_, !busy_ && !translationMarkdownText_.empty());
    }
}

void TranslationResultWindow::UpdatePinAccessibleState() {
    pinToolTipText_ = alwaysOnTop_
        ? (S::IsChinese() ? L"\u53d6\u6d88\u7ed3\u679c\u7a97\u53e3\u7f6e\u9876" : L"Unpin result window")
        : (S::IsChinese() ? L"\u7f6e\u9876\u7ed3\u679c\u7a97\u53e3" : L"Pin result window on top");
    if (pinButton_) SetWindowTextW(pinButton_, pinToolTipText_.c_str());
    if (!pinToolTip_ || !pinButton_) return;
    TOOLINFOW tool = { sizeof(tool) };
    tool.uFlags = TTF_IDISHWND;
    tool.hwnd = window_;
    tool.uId = reinterpret_cast<UINT_PTR>(pinButton_);
    tool.lpszText = const_cast<wchar_t*>(pinToolTipText_.c_str());
    SendMessageW(pinToolTip_, TTM_UPDATETIPTEXTW, 0, reinterpret_cast<LPARAM>(&tool));
}

void TranslationResultWindow::NotifyClose() {
    if (speakSourceButton_) {
        TranslationSpeechPlayer::Shared().Stop(reinterpret_cast<uintptr_t>(speakSourceButton_));
    }
    if (speakTranslationButton_) {
        TranslationSpeechPlayer::Shared().Stop(reinterpret_cast<uintptr_t>(speakTranslationButton_));
    }
    if (closeNotified_) return;
    closeNotified_ = true;
    InvokeCommandSafely(Command::Close);
}

void TranslationResultWindow::InvokeCommandSafely(Command command) noexcept {
    try {
        // Keep a local copy: owner callbacks are allowed to tear down the
        // coordinator (and therefore this window) while the command is being
        // dispatched. The local callable keeps its own captures alive and no
        // member is touched after the invocation returns.
        CommandCallback callback = callback_;
        if (callback) callback(command);
    } catch (const std::exception&) {
        OutputDebugStringW(L"[Translation] result-window command callback threw a standard exception.\n");
    } catch (...) {
        OutputDebugStringW(L"[Translation] result-window command callback threw an unknown exception.\n");
    }
}

void TranslationResultWindow::FocusRelative(HWND current, bool previous) {
    const std::array<HWND, 26> controls = {
        showSourceToggle_, providerCombo_, modelCombo_, sourceCombo_, targetCombo_, sourceEdit_,
        copySourceButton_, speakSourceButton_, sourceEditorCancelButton_, sourceEditorSaveButton_,
        translationEdit_, copyTranslationButton_, speakTranslationButton_,
        namingChipButtons_[0], namingChipButtons_[1], namingChipButtons_[2],
        namingChipButtons_[3], namingChipButtons_[4],
        replaceOriginalButton_, retranslateButton_, cancelButton_,
        sourceModeButton_, pinButton_, minimizeButton_, closeButton_,
        translateButton_,
    };
    std::vector<HWND> focusable;
    focusable.reserve(controls.size());
    for (HWND control : controls) {
        if (!control || !IsWindow(control) || !IsWindowVisible(control) ||
            !IsWindowEnabled(control) ||
            (GetWindowLongPtrW(control, GWL_STYLE) & WS_TABSTOP) == 0) {
            continue;
        }
        focusable.push_back(control);
    }
    if (focusable.empty()) return;
    const auto currentIt = std::find(focusable.begin(), focusable.end(), current);
    if (currentIt == focusable.end()) {
        SetFocus(previous ? focusable.back() : focusable.front());
        return;
    }
    const size_t index = static_cast<size_t>(currentIt - focusable.begin());
    const size_t next = previous
        ? (index + focusable.size() - 1) % focusable.size()
        : (index + 1) % focusable.size();
    SetFocus(focusable[next]);
}

void TranslationResultWindow::HandleEscape() {
    if (busy_) {
        InvokeCommandSafely(Command::Cancel);
        return;
    }
    CloseFromUser();
}

void TranslationResultWindow::HandleChildKey(HWND child, WPARAM key) {
    const WPARAM virtualKey = LOWORD(key);
    if (virtualKey == L'W' && (key & kTranslationChildKeyControl) != 0) {
        SendMessageW(window_, WM_CLOSE, 0, 0);
    } else if (virtualKey == VK_ESCAPE) {
        if (sourceMode_ == TranslationSourceMode::OcrReview) {
            // Busy first (cancel the OCR/translation in flight), then leave
            // an active editor, then close. Ctrl+W always closes.
            if (busy_) {
                HandleEscape();
            } else if (sourcePreview_ && sourcePreview_->HasActiveEditor()) {
                CancelSourceDocumentEditor();
            } else {
                HandleEscape();
            }
        } else if (!busy_ && sourcePreview_ && sourcePreview_->HasActiveEditor()) {
            CancelSourceDocumentEditor();
        } else {
            HandleEscape();
        }
    } else if (virtualKey == VK_TAB) {
        FocusRelative(child, (key & kTranslationChildKeyShift) != 0);
    }
}

void TranslationResultWindow::RefreshFontForLayoutDpi() {
    zencrop::ScopedHFONT replacement(DefaultFont(LayoutDpi()));
    zencrop::ScopedHFONT replacementCompact(CompactDefaultFont(LayoutDpi()));
    zencrop::ScopedHFONT replacementTitle(TitleFont(LayoutDpi()));
    zencrop::ScopedHFONT replacementText(TextFont(textFontSize_, LayoutDpi()));
    zencrop::ScopedHFONT replacementSourceText(TextFont(sourceEditFontSize_, LayoutDpi()));
    if (!replacement || !replacementCompact || !replacementTitle || !replacementText ||
        !replacementSourceText) {
        return;
    }
    font_ = std::move(replacement);
    compactFont_ = std::move(replacementCompact);
    titleFont_ = std::move(replacementTitle);
    textFont_ = std::move(replacementText);
    sourceTextFont_ = std::move(replacementSourceText);
    EnumChildWindows(window_, [](HWND child, LPARAM parameter) {
        SendMessageW(child, WM_SETFONT, static_cast<WPARAM>(parameter), TRUE);
        return TRUE;
    }, reinterpret_cast<LPARAM>(font_.get()));
    // Must stay in sync with the compact-font list in CreateControls(): a control
    // painted with compactFont_ but measured with font_ would be laid out too
    // narrow (the provider combo and the source-mode button were the ones missing
    // here).
    for (HWND control : {stageLabel_, engineLabel_, targetLabel_,
                         showSourceToggle_, sourceCombo_, targetCombo_,
                         providerCombo_, modelCombo_, sourceModeButton_,
                         speakSourceButton_, speakTranslationButton_,
                         replaceOriginalButton_, translateButton_}) {
        if (control) {
            SendMessageW(control, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
    }
    for (HWND chip : namingChipButtons_) {
        if (chip) {
            SendMessageW(chip, WM_SETFONT,
                reinterpret_cast<WPARAM>(compactFont_.get()), TRUE);
        }
    }
    if (sourceEdit_) SendMessageW(sourceEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(sourceTextFont_.get()), TRUE);
    if (translationEdit_) SendMessageW(translationEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(textFont_.get()), TRUE);
    const int editMargin = ScaleForDpi(kTranslationTextEditMargin, LayoutDpi());
    if (sourceEdit_) {
        SendMessageW(sourceEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
            MAKELPARAM(editMargin, editMargin));
    }
    if (translationEdit_) {
        SendMessageW(translationEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN,
            MAKELPARAM(editMargin, editMargin));
    }
}

void TranslationResultWindow::AdjustSourceEditFontSize(int step, bool reset) {
    if (reset && sourceMode_ == TranslationSourceMode::OcrReview) {
        sourceFontSize_ = LoadOcrSettings().ocrFontSize;
    }
    const int next = reset
        ? sourceFontSize_
        : (std::clamp)(sourceEditFontSize_ + step,
            kTranslationSourceFontSizeMin, kTranslationSourceFontSizeMax);
    if (sourceMode_ == TranslationSourceMode::OcrReview &&
        (reset || next != sourceEditFontSize_)) {
        // The quick OCR editor size is its own runtime field: Ctrl+0 always
        // writes "follow the OCR font", a step writes the new size.
        UpdateOcrResultEditFontSize(reset ? 0 : next);
    }
    if (next == sourceEditFontSize_) return;
    zencrop::ScopedHFONT replacement(TextFont(next, LayoutDpi()));
    if (!replacement) return;
    sourceTextFont_ = std::move(replacement);
    sourceEditFontSize_ = next;
    if (sourceEdit_) {
        SendMessageW(sourceEdit_, WM_SETFONT,
            reinterpret_cast<WPARAM>(sourceTextFont_.get()), TRUE);
    }
    ResizeToAutomaticWindowSize();
}

int TranslationResultWindow::MinimumWindowHeight(UINT dpi) const {
    return ScaleForDpi(IsOcrReviewSingleCard()
        ? kTranslationOcrReviewSingleMinimumHeight : 420, dpi);
}

int TranslationResultWindow::MinimumWindowWidth(UINT dpi, HMONITOR monitor) const {
    const bool compactOcr = !showWindowBorder_ && ShowsOcrControls();
    // The single quick OCR card has no Source toggle, so it needs less than the
    // compact OCR header; the expanded card keeps the OCR minimum.
    const int designMinimum = ScaleForDpi(
        !compactOcr ? kTranslationAutomaticMinimumWidth
            : IsOcrReviewSingleCard() ? kTranslationOcrReviewSingleMinimumWidth
                                      : kTranslationCompactOcrMinimumWidth,
        dpi);
    if (!compactOcr) return designMinimum;
    // A small monitor at a high scale factor can offer less than the one-row
    // header wants. Cap the requirement by the work area (never below the shared
    // minimum) so the window still opens fully on screen; the shared combo width
    // then narrows as a set instead of the window running off screen.
    if (!monitor) {
        monitor = MonitorFromRect(&sourceRect_, MONITOR_DEFAULTTONEAREST);
    }
    MONITORINFO monitorInfo = { sizeof(monitorInfo) };
    if (!monitor || !GetMonitorInfoW(monitor, &monitorInfo)) return designMinimum;
    const int workWidthLimit = (std::max)(
        ScaleForDpi(kTranslationAutomaticMinimumWidth, dpi),
        static_cast<int>(monitorInfo.rcWork.right - monitorInfo.rcWork.left) -
            ScaleForDpi(40, dpi));
    return (std::min)(designMinimum, workWidthLimit);
}

void TranslationResultWindow::LayoutControls(bool redraw) {
    if (!window_) return;
    RECT rc = {};
    GetClientRect(window_, &rc);
    const int clientWidth = static_cast<int>(rc.right - rc.left);
    const int clientHeight = static_cast<int>(rc.bottom - rc.top);
    if (clientWidth <= 0 || clientHeight <= 0) return;

    const UINT dpi = LayoutDpi();
    const int margin = ScaleForDpi(4, dpi);
    const bool compactHeader = !showWindowBorder_;
    const int headerIconInset = ScaleForDpi(kTranslationHeaderIconInset, dpi);
    const int headerHeight = ScaleForDpi(compactHeader ? 30 : 58, dpi);
    const int metadataTop = ScaleForDpi(compactHeader ? 5 : 34, dpi);
    const int metadataHeight = ScaleForDpi(20, dpi);
    const int headerButtonWidth = ScaleForDpi(30, dpi);
    const int headerButtonTop = ScaleForDpi(compactHeader ? 0 : 8, dpi);
    const int headerButtonGap = ScaleForDpi(4, dpi);
    const int sourceModeWidth = ScaleForDpi(64, dpi);
    const int sourceModeHeight = ScaleForDpi(22, dpi);
    const int sourceModeTop = headerButtonTop +
        (headerButtonWidth - sourceModeHeight) / 2;
    // The compact header tightens its horizontal rhythm to 5 units to keep the
    // single control row narrow; the bordered layout keeps 6.
    const int rowGap = ScaleForDpi(compactHeader ? 5 : 6, dpi);
    const int controlRowHeight = ScaleForDpi(24, dpi);
    const int comboHeight = ScaleForDpi(24, dpi);
    // Checkbox + gap + the short "Source" / "原文" label.
    const int showSourceWidth = ScaleForDpi(76, dpi);
    const int controlRowGap = ScaleForDpi(kTranslationControlRowGap, dpi);
    const int cardPadding = ScaleForDpi(8, dpi);
    const int cardFooterHeight = ScaleForDpi(kTranslationCardFooterHeight, dpi);
    const int actionHeight = ScaleForDpi(24, dpi);
    const int copyWidth = ScaleForDpi(58, dpi);
    const int countWidth = ScaleForDpi(122, dpi);
    const int elapsedWidth = ScaleForDpi(58, dpi);
    const int retranslateWidth = ScaleForDpi(132, dpi);
    const int contentWidth = (std::max)(ScaleForDpi(120, dpi), clientWidth - margin * 2);
    const int toggleX = margin + ScaleForDpi(8, dpi);
    const auto move = [](HWND control, int x, int y, int width, int height) {
        if (!control) return;
        SetWindowPos(control, nullptr, x, y, width, height,
            SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOREDRAW);
    };

    const int closeX = clientWidth - headerIconInset - headerButtonWidth;
    const int minimizeX = closeX - headerButtonGap - headerButtonWidth;
    // The compact header normally hides Minimize (pin + close only); the
    // quick OCR review is a standalone popup and keeps it.
    const bool singleCard = IsOcrReviewSingleCard();
    const bool showMinimize = !compactHeader ||
        sourceMode_ == TranslationSourceMode::OcrReview;
    const int pinX = showMinimize
        ? minimizeX - headerButtonGap - headerButtonWidth
        : closeX - headerButtonGap - headerButtonWidth;
    move(pinButton_, pinX, headerButtonTop,
        headerButtonWidth, headerButtonWidth);
    if (redraw) SetControlVisible(minimizeButton_, showMinimize);
    if (showMinimize) {
        move(minimizeButton_, minimizeX, headerButtonTop,
            headerButtonWidth, headerButtonWidth);
    }
    move(closeButton_, closeX, headerButtonTop,
        headerButtonWidth, headerButtonWidth);

    const bool showOcrControls = ShowsOcrControls();
    const bool compactOcrHeader = compactHeader && showOcrControls;
    const bool selectorsInHeader = SelectorsInCompactHeader();
    const bool showSourceInHeader = compactHeader;
    const bool showSourceMode = sourceModeButton_ && showSourceText_;
    const bool sourceModeInHeader = !compactHeader && showSourceMode;
    const bool stageInHeader = !compactHeader;
    if (sourceModeButton_) {
        if (redraw) SetControlVisible(sourceModeButton_, showSourceMode);
    }
    const int metadataLeft = ScaleForDpi(kTranslationMetadataTextInset, dpi);
    const int stageMinimumWidth = stageInHeader ? ScaleForDpi(48, dpi) : 0;
    // Every control width is budgeted in a single pass once the label text has
    // been measured, because the compact header row holds Show source, the
    // selectors and (OCR only) the route combo plus the recognize button at
    // once. Placement happens after that budget, so it stays below.
    const int minimumRecognizeWidth = showOcrControls
        ? (compactOcrHeader ? headerButtonWidth : ScaleForDpi(132, dpi)) : 0;
    int recognizeWidth = showOcrControls
        ? (compactOcrHeader ? headerButtonWidth : ScaleForDpi(150, dpi)) : 0;
    const int recognizeHeight = compactOcrHeader ? headerButtonWidth : actionHeight;
    const int recognizeTop = headerButtonTop +
        (headerButtonWidth - recognizeHeight) / 2;
    const int engineMaximumWidth = ScaleForDpi(compactOcrHeader ? 240 : 232, dpi);
    const int engineMinimumWidth = showOcrControls
        ? ScaleForDpi(compactOcrHeader ? 110 : 128, dpi) : 0;

    const int bodyTop = headerHeight + ScaleForDpi(3, dpi);
    const int arrowWidth = ScaleForDpi(16, dpi);
    const int actionWidth = (std::min)(retranslateWidth,
        (std::max)(ScaleForDpi(128, dpi), contentWidth / 5));
    // "Translate" is longer than the existing "Save" label. Keep both
    // source-editor actions readable at the default window size and DPI.
    const int sourceEditorActionWidth = ScaleForDpi(96, dpi);
    const int showSourceToComboGap = ScaleForDpi(24, dpi);
    const int minimumComboWidth = ScaleForDpi(58, dpi);
    const int minimumTargetComboWidth = compactHeader
        ? ScaleForDpi(75, dpi) : minimumComboWidth;
    const int minimumProviderWidth = ScaleForDpi(80, dpi);
    const int providerMaximumWidth = ScaleForDpi(160, dpi);
    const int minimumModelWidth = ScaleForDpi(85, dpi);
    const int modelMaximumWidth = ScaleForDpi(160, dpi);
    const bool showModel = modelCombo_ && !modelOptions_.empty();
    if (redraw) SetControlVisible(modelCombo_, showModel);
    const int selectorClusterGaps = rowGap * (showModel ? 4 : 3);
    const int minimumSelectorWidth = minimumProviderWidth + (showModel ? minimumModelWidth : 0) + minimumComboWidth +
        minimumTargetComboWidth + arrowWidth + selectorClusterGaps;
    // Combo boxes are sized by the label they currently show, not by their
    // longest option: the popup menus measure their own width, so this keeps the
    // shared header row as narrow as the current selection needs and stops an
    // unused long name (provider profile, language, route) from starving the
    // other controls of the one-row compact header.
    int sourceLanguageTextWidth = 0;
    int targetLanguageTextWidth = 0;
    int providerTextWidth = 0;
    int modelTextWidth = 0;
    int engineTextWidth = 0;
    HDC languageMeasureDc = GetDC(window_);
    if (languageMeasureDc && compactFont_) {
        HGDIOBJ previousFont = SelectObject(languageMeasureDc, compactFont_);
        const auto measureLabel = [&](const std::wstring& text) {
            if (text.empty()) return 0;
            SIZE textSize = {};
            GetTextExtentPoint32W(languageMeasureDc, text.c_str(),
                static_cast<int>(text.size()), &textSize);
            return static_cast<int>(textSize.cx);
        };
        const auto selectedLanguageLabel =
            [](const std::vector<LanguageOption>& languages, int index) {
                if (index < 0 || index >= static_cast<int>(languages.size())) {
                    return std::wstring();
                }
                return languages[static_cast<size_t>(index)].label;
            };
        sourceLanguageTextWidth = measureLabel(
            VisualLanguageLabel(true, (sourceLanguageIndex_ >= 0 && sourceLanguageIndex_ < static_cast<int>(sourceLanguages_.size())) ? sourceLanguages_[static_cast<size_t>(sourceLanguageIndex_)].value : L"", selectedLanguageLabel(sourceLanguages_, sourceLanguageIndex_), compactHeader, detectedSourceLanguage_));
        targetLanguageTextWidth = measureLabel(
            VisualLanguageLabel(false, (targetLanguageIndex_ >= 0 && targetLanguageIndex_ < static_cast<int>(targetLanguages_.size())) ? targetLanguages_[static_cast<size_t>(targetLanguageIndex_)].value : L"", selectedLanguageLabel(targetLanguages_, targetLanguageIndex_), compactHeader, resolvedTargetLanguage_));
        if (providerIndex_ >= 0 &&
            providerIndex_ < static_cast<int>(providerOptions_.size())) {
            // Must match the painted label: the compact header drops the
            // "Provider：" prefix, so its button is sized for the bare name.
            const std::wstring& name =
                providerOptions_[static_cast<size_t>(providerIndex_)].label;
            providerTextWidth = measureLabel(
                compactHeader ? name : ProviderButtonLabel(name));
        }
        if (showModel && modelIndex_ >= 0 &&
            modelIndex_ < static_cast<int>(modelOptions_.size())) {
            // Width of what the control actually paints (the name when it has one).
            modelTextWidth = measureLabel(
                ModelDisplayText(static_cast<size_t>(modelIndex_)));
        }
        if (compactOcrHeader && ocrRouteIndex_ >= 0 &&
            ocrRouteIndex_ < static_cast<int>(ocrRoutes_.size())) {
            // The menu model already holds the compact label. Resizing must not
            // reload settings and probe model directories on every layout pass.
            engineTextWidth = measureLabel(ocrRoutes_[static_cast<size_t>(ocrRouteIndex_)].label);
        }
        // The route button also shows the resolved engine badge, which the
        // coordinator sets independently of the menu selection ("Current
        // settings" resolves to a concrete engine, so the two usually differ).
        if (compactOcrHeader && engineLabel_) {
            wchar_t badge[128] = {};
            if (GetWindowTextW(engineLabel_, badge,
                    static_cast<int>(std::size(badge))) > 0) {
                std::wstring badgeText(badge);
                const size_t separator = badgeText.find_first_of(L":\uff1a");
                if (separator != std::wstring::npos) {
                    badgeText.erase(0, separator + 1);
                    while (!badgeText.empty() && badgeText.front() == L' ') {
                        badgeText.erase(0, 1);
                    }
                }
                engineTextWidth = (std::max)(engineTextWidth, measureLabel(badgeText));
            }
        }
        SelectObject(languageMeasureDc, previousFont);
    }
    if (languageMeasureDc) ReleaseDC(window_, languageMeasureDc);

    const int comboTextExtra = ScaleForDpi(24, dpi);
    const auto preferredComboWidth = [&](int textWidth, int minimumWidth, int maximumWidth, int fallbackWidth) {
        return (std::min)(maximumWidth,
            (std::max)(minimumWidth,
                textWidth > 0 ? textWidth + comboTextExtra : fallbackWidth));
    };

    int providerWidth = preferredComboWidth(
        providerTextWidth, minimumProviderWidth, providerMaximumWidth, ScaleForDpi(100, dpi));
    int modelWidth = showModel
        ? preferredComboWidth(
            modelTextWidth, minimumModelWidth, modelMaximumWidth, ScaleForDpi(110, dpi))
        : 0;
    int sourceComboWidth = preferredComboWidth(
        sourceLanguageTextWidth, minimumComboWidth,
        ScaleForDpi(compactHeader ? 120 : 200, dpi), ScaleForDpi(75, dpi));
    int targetComboWidth = preferredComboWidth(
        targetLanguageTextWidth, minimumTargetComboWidth,
        ScaleForDpi(compactHeader ? 135 : 200, dpi), ScaleForDpi(90, dpi));
    int engineWidth = 0;
    if (showOcrControls) {
        engineWidth = compactOcrHeader
            ? preferredComboWidth(
                engineTextWidth, engineMinimumWidth, engineMaximumWidth, ScaleForDpi(120, dpi))
            : (std::min)(engineMaximumWidth,
                (std::max)(engineMinimumWidth, contentWidth / 3));
    }

    if (compactHeader) {
        // One row: Source | selectors | [OCR route | recognize]. Controls give
        // way cheapest-loss-first: route label, model, provider, then source
        // and target language. The single card has no Source toggle, so the
        // row starts at the left margin.
        const int rowLeft = singleCard
            ? toggleX : toggleX + showSourceWidth + rowGap;
        const int rowRight = pinX - rowGap;
        const int currentClusterWidth = providerWidth + (showModel ? modelWidth : 0) +
            sourceComboWidth + targetComboWidth + arrowWidth + selectorClusterGaps;
        int shortfall = currentClusterWidth +
            (showOcrControls ? rowGap + engineWidth + rowGap + recognizeWidth : 0) -
            (std::max)(0, rowRight - rowLeft);
        if (showOcrControls && shortfall > 0) {
            const int reduction = (std::min)(shortfall,
                engineWidth - engineMinimumWidth);
            engineWidth -= reduction;
            shortfall -= reduction;
        }
        if (showModel && shortfall > 0) {
            const int reduction = (std::min)(shortfall,
                modelWidth - minimumModelWidth);
            modelWidth -= reduction;
            shortfall -= reduction;
        }
        if (shortfall > 0) {
            const int reduction = (std::min)(shortfall,
                providerWidth - minimumProviderWidth);
            providerWidth -= reduction;
            shortfall -= reduction;
        }
        if (shortfall > 0) {
            const int reduction = (std::min)(shortfall,
                sourceComboWidth - minimumComboWidth);
            sourceComboWidth -= reduction;
            shortfall -= reduction;
        }
        if (shortfall > 0) {
            const int reduction = (std::min)(shortfall,
                targetComboWidth - minimumTargetComboWidth);
            targetComboWidth -= reduction;
        }
    } else {
        // Bordered window: the header row keeps the stage label and the OCR
        // controls; the selectors keep their own row below it.
        const int topGapCount = (showOcrControls ? 3 : 1) +
            (sourceModeInHeader ? 1 : 0);
        int topShortfall = stageMinimumWidth + rowGap * topGapCount + engineWidth +
            (sourceModeInHeader ? sourceModeWidth : 0) + recognizeWidth -
            (pinX - metadataLeft);
        if (topShortfall > 0) {
            const int reduction = (std::min)(topShortfall,
                recognizeWidth - minimumRecognizeWidth);
            recognizeWidth -= reduction;
            topShortfall -= reduction;
        }
        if (topShortfall > 0) {
            const int reduction = (std::min)(topShortfall,
                engineWidth - engineMinimumWidth);
            engineWidth -= reduction;
        }
        const int selectorStart = margin + showSourceWidth + rowGap +
            showSourceToComboGap;
        const int selectorAvailable = (std::max)(minimumSelectorWidth,
            (clientWidth - margin) - selectorStart);
        int selectorShortfall = providerWidth + (showModel ? modelWidth : 0) +
            sourceComboWidth + targetComboWidth + arrowWidth +
            selectorClusterGaps - selectorAvailable;
        if (showModel && selectorShortfall > 0) {
            const int modelReduction = (std::min)(selectorShortfall,
                modelWidth - minimumModelWidth);
            modelWidth -= modelReduction;
            selectorShortfall -= modelReduction;
        }
        if (selectorShortfall > 0) {
            const int providerReduction = (std::min)(selectorShortfall,
                providerWidth - minimumProviderWidth);
            providerWidth -= providerReduction;
            selectorShortfall -= providerReduction;
        }
        if (selectorShortfall > 0) {
            const int sourceReduction = (std::min)(selectorShortfall,
                sourceComboWidth - minimumComboWidth);
            sourceComboWidth -= sourceReduction;
            selectorShortfall -= sourceReduction;
        }
        if (selectorShortfall > 0) {
            const int targetReduction = (std::min)(selectorShortfall,
                targetComboWidth - minimumTargetComboWidth);
            targetComboWidth -= targetReduction;
        }
    }

    const int recognizeX = showOcrControls
        ? pinX - rowGap - recognizeWidth : pinX;
    const int engineX = showOcrControls
        ? recognizeX - rowGap - engineWidth : pinX;
    const int sourceModeX = (showOcrControls ? engineX : pinX) -
        rowGap - sourceModeWidth;
    const int engineAnchor = sourceModeInHeader
        ? sourceModeX : (showOcrControls ? engineX : pinX);
    // A compact OCR header right-aligns the selectors against the route combo;
    // every other case right-aligns them against the window (or the card edge).
    const int controlRowRight = compactHeader
        ? (showOcrControls ? engineX - rowGap : pinX - rowGap)
        : clientWidth - margin;
    const int clusterRight = compactHeader
        ? controlRowRight
        : (std::max)(controlRowRight, margin + showSourceWidth +
            showSourceToComboGap + rowGap + minimumSelectorWidth);

    if (sourceModeInHeader) {
        move(sourceModeButton_, sourceModeX, sourceModeTop,
            sourceModeWidth, sourceModeHeight);
    }
    // The Source toggle is hidden on the single card (the original is always
    // shown there) and in the bordered layout it sits on the selector row.
    if (showSourceInHeader && !singleCard) {
        move(showSourceToggle_, toggleX,
            (headerHeight - controlRowHeight) / 2,
            showSourceWidth, controlRowHeight);
    }
    if (redraw) SetControlVisible(showSourceToggle_, !singleCard);
    if (showOcrControls) {
        move(recognizeButton_, recognizeX, recognizeTop,
            recognizeWidth, recognizeHeight);
    }
    if (stageInHeader) {
        move(stageLabel_, metadataLeft, metadataTop,
            (std::max)(stageMinimumWidth, engineAnchor - metadataLeft - rowGap),
            metadataHeight);
    }
    if (showOcrControls) {
        move(engineLabel_, engineX,
            compactOcrHeader ? (headerHeight - actionHeight) / 2 : metadataTop,
            engineWidth, compactOcrHeader ? actionHeight : metadataHeight);
    }

    int controlTop = selectorsInHeader
        ? (headerHeight - controlRowHeight) / 2
        : bodyTop;
    const int cardsTop = bodyTop;
    const int betweenCardsHeight = selectorsInHeader
        ? controlRowGap
        : controlRowHeight + controlRowGap * 2;
    if (singleCard) {
        // One card: the original takes the whole body, the translation card
        // and the splitter do not exist yet.
        sourceCardRect_ = { margin, cardsTop, clientWidth - margin, clientHeight - margin };
        sourceSplitterRect_ = {};
        translationCardRect_ = {};
    } else if (showSourceText_) {
        const int cardSpace = (std::max)(ScaleForDpi(200, dpi),
            clientHeight - cardsTop - betweenCardsHeight - margin);
        const int minSourceHeight = ScaleForDpi(kTranslationSourceMinHeight, dpi);
        const int minTranslationHeight = ScaleForDpi(kTranslationTranslationMinHeight, dpi);
        const int measureWidth = (std::max)(ScaleForDpi(48, dpi),
            contentWidth - cardPadding * 2 -
            ScaleForDpi(kTranslationTextEditMargin * 2, dpi));
        const std::wstring sourceText = SourceText();
        HDC measureDc = GetDC(window_);
        const int sourceTextHeight = MeasureWrappedTextHeight(
            measureDc, sourceTextFont_, sourceText, measureWidth);
        const int translationTextHeight = MeasureWrappedTextHeight(
            measureDc, textFont_, translationMarkdownText_, measureWidth);
        if (measureDc) ReleaseDC(window_, measureDc);
        // Preview has its own vertical content padding and Markdown block
        // margins. Reserve a small allowance so switching modes does not
        // immediately introduce a scrollbar for otherwise fitting text.
        const int previewVerticalAllowance = ScaleForDpi(16, dpi);
        const int previewMetricSafety = ScaleForDpi(kTranslationPreviewMetricSafety, dpi);
        const int sourceContentHeight = ResolveCardContentHeight(
            sourceTextHeight, previewVerticalAllowance,
            sourceDisplayMode_ == SourceDisplayMode::Preview, sourcePreviewMetricsValid_,
            sourcePreviewContentHeight_ + previewMetricSafety);
        const int translationContentHeight = ResolveCardContentHeight(
            translationTextHeight, previewVerticalAllowance,
            !translationPreviewFailed_, translationPreviewMetricsValid_,
            translationPreviewContentHeight_ + previewMetricSafety);
        const int desiredSourceHeight = cardPadding + sourceContentHeight +
            ScaleForDpi(kTranslationCardFooterGap, dpi) +
            cardFooterHeight;
        const int desiredTranslationHeight = cardPadding + translationContentHeight +
            ScaleForDpi(kTranslationCardFooterGap, dpi) +
            cardFooterHeight;
        const int manualSourceMaxHeight = (std::max)(minSourceHeight,
            cardSpace - minTranslationHeight);
        int sourceHeight = 0;
        if (sourceSplitPermille_ >= 0) {
            sourceHeight = MulDiv(cardSpace, sourceSplitPermille_, 1000);
            sourceHeight = (std::clamp)(sourceHeight,
                minSourceHeight, manualSourceMaxHeight);
        } else {
            // The automatic window size is the sum of both card requirements, so
            // while that sum still fits the space each card must keep its own
            // requirement: the 36%/50% shares exist to settle a conflict (a
            // manually resized window, or the height ceiling), and letting them
            // bind here clipped the source card whenever it was the taller one
            // -- zooming the translation preview out shrank the sum and made
            // that clipping worse.
            const bool requirementsFit =
                desiredSourceHeight + desiredTranslationHeight <= cardSpace;
            const int automaticSourceMaxHeight = (std::max)(minSourceHeight,
                (std::min)(manualSourceMaxHeight,
                    requirementsFit
                        ? cardSpace - desiredTranslationHeight
                        : cardSpace * kTranslationSourceMaxPercent / 100));
            const int automaticSourceBaselineHeight = (std::min)(
                automaticSourceMaxHeight,
                sourceText.empty()
                    ? (std::max)(minSourceHeight,
                        cardSpace * kTranslationSourceDefaultPercent / 100)
                    : minSourceHeight);
            sourceHeight = (std::clamp)(desiredSourceHeight,
                automaticSourceBaselineHeight, automaticSourceMaxHeight);
        }
        sourceCardRect_ = { margin, cardsTop, clientWidth - margin, cardsTop + sourceHeight };
        sourceSplitterRect_ = { margin, sourceCardRect_.bottom,
            clientWidth - margin, sourceCardRect_.bottom + controlRowGap };
        const int translationTop = sourceCardRect_.bottom + controlRowGap +
            (selectorsInHeader ? 0 : controlRowHeight + controlRowGap);
        translationCardRect_ = { margin, translationTop, clientWidth - margin,
            translationTop + cardSpace - sourceHeight };
        if (!selectorsInHeader) {
            controlTop = sourceCardRect_.bottom + controlRowGap;
        }
    } else {
        sourceCardRect_ = {};
        sourceContentRect_ = {};
        sourceSplitterRect_ = {};
        translationCardRect_ = { margin, cardsTop +
            (selectorsInHeader ? 0 : controlRowHeight + controlRowGap),
            clientWidth - margin, clientHeight - margin };
    }

    const int selectorWidth = providerWidth + (showModel ? modelWidth : 0) +
        sourceComboWidth + targetComboWidth + arrowWidth + selectorClusterGaps;
    const int providerX = clusterRight - selectorWidth;
    int nextX = providerX + providerWidth + rowGap;
    if (showModel) {
        move(modelCombo_, nextX, controlTop, modelWidth, comboHeight);
        nextX += modelWidth + rowGap;
    } else if (modelCombo_) {
        SetControlVisible(modelCombo_, false);
    }
    const int sourceComboX = nextX;
    const int arrowX = sourceComboX + sourceComboWidth + rowGap;
    const int targetComboX = arrowX + arrowWidth + rowGap;
    if (!showSourceInHeader) {
        move(showSourceToggle_, toggleX, controlTop,
            showSourceWidth, controlRowHeight);
    }
    move(providerCombo_, providerX, controlTop, providerWidth, comboHeight);
    move(sourceCombo_, sourceComboX, controlTop, sourceComboWidth, comboHeight);
    move(targetLabel_, arrowX, controlTop, arrowWidth, controlRowHeight);
    move(targetCombo_, targetComboX, controlTop, targetComboWidth, comboHeight);

    const auto layoutCard = [&](const RECT& card, HWND edit, HWND count, HWND copy) {
        const int footerTop = card.bottom - cardFooterHeight;
        const int editTop = card.top + cardPadding;
        const int editHeight = (std::max)(ScaleForDpi(30, dpi),
            footerTop - editTop - ScaleForDpi(kTranslationCardFooterGap, dpi));
        const int footerButtonTop = footerTop + (cardFooterHeight - actionHeight) / 2;
        move(edit, card.left + cardPadding, editTop,
            (std::max)(ScaleForDpi(48, dpi), contentWidth - cardPadding * 2), editHeight);
        if (edit == sourceEdit_) {
            sourceContentRect_ = {
                card.left + cardPadding,
                editTop,
                card.left + cardPadding + (std::max)(ScaleForDpi(48, dpi),
                    contentWidth - cardPadding * 2),
                editTop + editHeight,
            };
        } else if (edit == translationEdit_) {
            translationContentRect_ = {
                card.left + cardPadding,
                editTop,
                card.left + cardPadding + (std::max)(ScaleForDpi(48, dpi),
                    contentWidth - cardPadding * 2),
                editTop + editHeight,
            };
        }
        const int speakWidth = ScaleForDpi(S::IsChinese() ? 48 : 52, dpi);
        move(copy, card.left + cardPadding, footerButtonTop, copyWidth, actionHeight);
        int countX = card.left + cardPadding + copyWidth + rowGap;
        HWND speakBtn = (edit == sourceEdit_) ? speakSourceButton_ : speakTranslationButton_;
        if (speakBtn) {
            move(speakBtn, countX, footerButtonTop, speakWidth, actionHeight);
            countX += speakWidth + rowGap;
        }
        if (edit == sourceEdit_ && compactHeader && showSourceMode) {
            move(sourceModeButton_, countX, footerButtonTop,
                sourceModeWidth, actionHeight);
            countX += sourceModeWidth + rowGap;
        }
        move(count, countX, footerTop, countWidth, cardFooterHeight);
        if (edit == sourceEdit_) {
            const int sourceSaveX = card.right - cardPadding - sourceEditorActionWidth;
            const int sourceCancelX = sourceSaveX - rowGap - sourceEditorActionWidth;
            move(sourceEditorCancelButton_, sourceCancelX, footerButtonTop,
                sourceEditorActionWidth, actionHeight);
            move(sourceEditorSaveButton_, sourceSaveX, footerButtonTop,
                sourceEditorActionWidth, actionHeight);
            if (singleCard) {
                // Single card footer: Copy | Preview/Source | Characters |
                // copy result + OCR time, and the primary action on the right
                // (Translate, or Cancel while busy). A stage that needs
                // showing (a pre-flight error above all) takes the status slot
                // and drops the character count rather than being hidden.
                move(translateButton_, sourceSaveX, footerButtonTop,
                    sourceEditorActionWidth, actionHeight);
                move(cancelButton_, sourceSaveX, footerButtonTop,
                    sourceEditorActionWidth, actionHeight);
                const int statusAfterCount = countX + countWidth + rowGap;
                const int statusAfterMode = card.left + cardPadding + copyWidth +
                    rowGap +
                    (speakSourceButton_ ? speakWidth + rowGap : 0) +
                    (compactHeader && showSourceMode ? sourceModeWidth + rowGap : 0);
                const int statusAvailable = sourceSaveX - rowGap - statusAfterCount;
                const bool showStage = StageLabelNeedsPresentation(stageLabel_);
                const bool dropCount = showStage && statusAvailable < ScaleForDpi(40, dpi);
                const int statusX = dropCount ? statusAfterMode : statusAfterCount;
                const int statusWidth = (std::max)(0, sourceSaveX - rowGap - statusX);
                if (dropCount) {
                    move(count, statusX, footerTop, 0, cardFooterHeight);
                }
                move(sourceStatusLabel_, statusX, footerTop, statusWidth, cardFooterHeight);
                move(stageLabel_, statusX, footerTop, statusWidth, cardFooterHeight);
                if (redraw) {
                    SetControlVisible(sourceCountLabel_, !dropCount);
                    SetControlVisible(stageLabel_, showStage);
                    SetControlVisible(sourceStatusLabel_, !showStage);
                    SetControlVisible(translationElapsedLabel_, false);
                    SetControlVisible(translateButton_, !busy_);
                    SetControlVisible(cancelButton_, busy_);
                }
            }
        }
        if (edit == translationEdit_) {
            // Translate again / Cancel share one slot at the footer's right
            // edge. The row already exists, so the action adds no height.
            const int footerActionX = card.right - cardPadding - actionWidth;
            move(retranslateButton_, footerActionX, footerButtonTop,
                actionWidth, actionHeight);
            move(cancelButton_, footerActionX, footerButtonTop,
                actionWidth, actionHeight);
            if (redraw) {
                SetControlVisible(retranslateButton_, !busy_ && !retryOcrMode_);
                SetControlVisible(cancelButton_, busy_);
            }
            const int elapsedX = countX + countWidth + rowGap;
            const int minElapsedWidth = ScaleForDpi(40, dpi);
            const int chipGap = ScaleForDpi(4, dpi);
            const int chipWidth = ScaleForDpi(34, dpi);
            const int totalChipsWidth = static_cast<int>(namingChipButtons_.size()) * chipWidth +
                static_cast<int>(namingChipButtons_.size() - 1) * chipGap;
            int rightEdgeForStatus = footerActionX;
            const int replaceWidth = ScaleForDpi(S::IsChinese() ? 68 : 62, dpi);
            const bool showReplace = CanReplaceOriginalNow() &&
                (rightEdgeForStatus - rowGap - replaceWidth - rowGap - elapsedX >= minElapsedWidth);
            if (showReplace) {
                const int replaceX = rightEdgeForStatus - rowGap - replaceWidth;
                rightEdgeForStatus = replaceX;
                move(replaceOriginalButton_, replaceX, footerButtonTop, replaceWidth, actionHeight);
                if (redraw) SetControlVisible(replaceOriginalButton_, true);
            } else if (redraw) {
                SetControlVisible(replaceOriginalButton_, false);
            }
            const bool showChips = namingChipsAvailable_ && !busy_ &&
                (rightEdgeForStatus - rowGap - totalChipsWidth - rowGap - elapsedX >= minElapsedWidth);
            if (showChips) {
                int chipX = rightEdgeForStatus - rowGap - totalChipsWidth;
                rightEdgeForStatus = chipX;
                for (size_t i = 0; i < namingChipButtons_.size(); ++i) {
                    move(namingChipButtons_[i], chipX, footerButtonTop, chipWidth, actionHeight);
                    if (redraw) SetControlVisible(namingChipButtons_[i], true);
                    chipX += chipWidth + chipGap;
                }
            } else if (redraw) {
                for (HWND chip : namingChipButtons_) SetControlVisible(chip, false);
            }
            const int elapsedAvailable = rightEdgeForStatus - rowGap - elapsedX;
            if (compactHeader) {
                const bool showStage = StageLabelNeedsPresentation(stageLabel_);
                const bool hasStatusRoom = elapsedAvailable >= minElapsedWidth;
                move(stageLabel_, elapsedX, footerTop,
                    (std::max)(0, elapsedAvailable), cardFooterHeight);
                move(translationElapsedLabel_, elapsedX, footerTop,
                    (std::min)(elapsedWidth, (std::max)(0, elapsedAvailable)),
                    cardFooterHeight);
                if (redraw) {
                    SetControlVisible(stageLabel_, showStage && hasStatusRoom);
                    SetControlVisible(translationElapsedLabel_, !showStage &&
                        showTranslationElapsed_ && hasStatusRoom);
                }
            } else if (showTranslationElapsed_ && elapsedAvailable >= minElapsedWidth) {
                move(translationElapsedLabel_, elapsedX, footerTop,
                    (std::min)(elapsedWidth, elapsedAvailable), cardFooterHeight);
                if (redraw) SetControlVisible(translationElapsedLabel_, true);
            } else {
                if (redraw) SetControlVisible(translationElapsedLabel_, false);
            }
        }
    };

    if (singleCard) {
        // Only the original card exists. The translation card's controls are
        // hidden here and UpdateTranslationPreviewVisibility keeps the edit
        // and the preview hidden for as long as the single card lasts.
        layoutCard(sourceCardRect_, sourceEdit_, sourceCountLabel_, copySourceButton_);
        if (redraw) {
            SetControlVisible(copyTranslationButton_, false);
            SetControlVisible(speakTranslationButton_, false);
            SetControlVisible(translationCountLabel_, false);
            SetControlVisible(retranslateButton_, false);
            SetControlVisible(replaceOriginalButton_, false);
            for (HWND chip : namingChipButtons_) SetControlVisible(chip, false);
        }
        SetControlVisible(translationEdit_, false);
    } else {
        if (redraw) {
            SetControlVisible(sourceStatusLabel_, false);
            SetControlVisible(sourceCountLabel_, showSourceText_);
            SetControlVisible(speakSourceButton_, showSourceText_);
            SetControlVisible(copyTranslationButton_, true);
            SetControlVisible(speakTranslationButton_, true);
            SetControlVisible(translationCountLabel_, true);
        }
        if (showSourceText_) {
            layoutCard(sourceCardRect_, sourceEdit_, sourceCountLabel_, copySourceButton_);
        }
        layoutCard(translationCardRect_, translationEdit_, translationCountLabel_,
            copyTranslationButton_);
    }
    if (redraw) {
        if (translationPreview_) {
            translationPreview_->SetBounds(translationContentRect_);
        }
        if (sourcePreview_) {
            sourcePreview_->SetBounds(sourceContentRect_);
        }
        UpdateSourcePreviewVisibility();
        UpdateTranslationPreviewVisibility();
        RedrawWindow(window_, nullptr, nullptr,
            RDW_INVALIDATE | RDW_ALLCHILDREN);
    }
}

void TranslationResultWindow::Paint() {
    PAINTSTRUCT ps = {};
    HDC hdc = BeginPaint(window_, &ps);
    RECT client = {};
    GetClientRect(window_, &client);
    const UINT dpi = LayoutDpi();
    const bool compactHeader = !showWindowBorder_;
    const int headerIconInset = ScaleForDpi(kTranslationHeaderIconInset, dpi);
    const int titleTop = ScaleForDpi(8, dpi);
    const int titleHeight = ScaleForDpi(24, dpi);

    zencrop::ScopedHBRUSH background(CreateSolidBrush(kWindowBackground));
    FillRect(hdc, &client, background.get());

    if (showSourceText_ && sourceCardRect_.right > sourceCardRect_.left) {
        FillRoundedRect(hdc, sourceCardRect_, ScaleForDpi(14, dpi),
            kCardBackground, kCardBorder);
    }
    if (translationCardRect_.right > translationCardRect_.left) {
        FillRoundedRect(hdc, translationCardRect_, ScaleForDpi(14, dpi),
            kCardBackground, kCardBorder);
    }
    if (showSourceText_ && sourceSplitterRect_.right > sourceSplitterRect_.left) {
        const int lineY = sourceSplitterRect_.top +
            (sourceSplitterRect_.bottom - sourceSplitterRect_.top) / 2;
        const int lineInset = ScaleForDpi(8, dpi);
        zencrop::ScopedHPEN splitterPen(CreatePen(PS_SOLID, 1,
            sourceSplitterDragging_ || sourceSplitterHot_ ? kAccent : kCardBorder));
        zencrop::ScopedSelectObject selectPen(hdc, splitterPen.get());
        MoveToEx(hdc, sourceSplitterRect_.left + lineInset, lineY, nullptr);
        LineTo(hdc, sourceSplitterRect_.right - lineInset, lineY);
    }

    if (showWindowBorder_) {
        zencrop::ScopedHBRUSH border(CreateSolidBrush(kCardBorder));
        FrameRect(hdc, &client, border.get());
    }

    if (!compactHeader) {
        HFONT oldFont = titleFont_ ? static_cast<HFONT>(SelectObject(hdc, titleFont_)) : nullptr;
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, kAccent);
        RECT logoRect = { headerIconInset, titleTop,
            headerIconInset + ScaleForDpi(24, dpi), titleTop + titleHeight };
        DrawTextW(hdc, L"Z", -1, &logoRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SetTextColor(hdc, kTextPrimary);
        RECT titleRect = { logoRect.right + ScaleForDpi(8, dpi), titleTop,
            client.right - headerIconInset - ScaleForDpi(76, dpi), titleTop + titleHeight };
        const std::wstring title = WindowTitleText();
        DrawTextW(hdc, title.c_str(), -1,
            &titleRect, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (oldFont) SelectObject(hdc, oldFont);
    }
    EndPaint(window_, &ps);
}

bool TranslationResultWindow::IsPointInSourceSplitter(POINT point) const {
    return showSourceText_ && PtInRect(&sourceSplitterRect_, point) != FALSE;
}

void TranslationResultWindow::UpdateSourceSplitFromPoint(int clientY) {
    if (!showSourceText_) return;
    const int sourceHeight = sourceCardRect_.bottom - sourceCardRect_.top;
    const int translationHeight = translationCardRect_.bottom - translationCardRect_.top;
    const int cardSpace = sourceHeight + translationHeight;
    if (cardSpace <= 0) return;

    const int minSourceHeight = ScaleForDpi(kTranslationSourceMinHeight, LayoutDpi());
    const int minTranslationHeight = ScaleForDpi(
        kTranslationTranslationMinHeight, LayoutDpi());
    const int maxSourceHeight = (std::max)(minSourceHeight,
        cardSpace - minTranslationHeight);
    const int requestedHeight = clientY - sourceSplitterDragOffset_ - sourceCardRect_.top;
    const int clampedHeight = (std::clamp)(requestedHeight,
        minSourceHeight, maxSourceHeight);
    sourceSplitPermille_ = (std::clamp)(MulDiv(clampedHeight, 1000, cardSpace),
        0, 1000);
    LayoutControls();
}

void TranslationResultWindow::ResetSourceSplit() {
    sourceSplitPermille_ = -1;
    LayoutControls();
}

void TranslationResultWindow::DrawOwnerDrawControl(const DRAWITEMSTRUCT& draw) {
    const int id = static_cast<int>(draw.CtlID);
    const bool disabled = (draw.itemState & ODS_DISABLED) != 0;
    const bool hot = (draw.itemState & ODS_HOTLIGHT) != 0;
    const bool pressed = (draw.itemState & ODS_SELECTED) != 0;
    const UINT dpi = LayoutDpi();
    const int radius = ScaleForDpi(7, dpi);

    if (id == kShowSource) {
        zencrop::ScopedHBRUSH backgroundBrush(CreateSolidBrush(kWindowBackground));
        FillRect(draw.hDC, &draw.rcItem, backgroundBrush.get());
        const int box = ScaleForDpi(16, dpi);
        const int left = draw.rcItem.left;
        const int top = draw.rcItem.top +
            ((draw.rcItem.bottom - draw.rcItem.top) - box) / 2;
        RECT check = { left, top, left + box, top + box };
        FillRoundedRect(draw.hDC, check, ScaleForDpi(3, dpi),
            showSourceText_ ? kAccent : kControlBackground,
            showSourceText_ ? kAccent : kTextMuted);
        SetBkMode(draw.hDC, TRANSPARENT);
        SetTextColor(draw.hDC, showSourceText_ ? kTextPrimary : kTextMuted);
        if (showSourceText_) {
            HFONT old = font_ ? static_cast<HFONT>(SelectObject(draw.hDC, font_.get())) : nullptr;
            DrawTextW(draw.hDC, L"\u2713", -1, &check, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            if (old) SelectObject(draw.hDC, old);
        }
        RECT text = { check.right + ScaleForDpi(6, dpi), draw.rcItem.top,
            draw.rcItem.right, draw.rcItem.bottom };
        wchar_t label[64] = {};
        GetWindowTextW(draw.hwndItem, label, static_cast<int>(std::size(label)));
        SetTextColor(draw.hDC, disabled ? kTextMuted : kTextPrimary);
        DrawTextW(draw.hDC, label, -1, &text,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if ((draw.itemState & ODS_FOCUS) != 0) {
            RECT focus = draw.rcItem;
            InflateRect(&focus, -ScaleForDpi(2, dpi), -ScaleForDpi(2, dpi));
            DrawFocusRect(draw.hDC, &focus);
        }
        return;
    }

    if (id == kEngineLabel || id == kSourceCombo || id == kTargetCombo ||
        id == kProviderCombo || id == kModelCombo) {
        const COLORREF background = pressed ? kControlPressed : hot ? kControlHover : kControlBackground;
        const COLORREF border = disabled ? kControlBackground :
            (pressed ? kControlBorderPressed : hot ? kControlBorderHover : kControlBorder);
        zencrop::ScopedHBRUSH underlay(CreateSolidBrush(kWindowBackground));
        FillRect(draw.hDC, &draw.rcItem, underlay.get());
        FillRoundedRect(draw.hDC, draw.rcItem, radius, background, border);
        wchar_t label[128] = {};
        GetWindowTextW(draw.hwndItem, label, static_cast<int>(std::size(label)));
        std::wstring compactLabelBuffer;
        const wchar_t* visualLabel = label;
        // Every compact (borderless) header paints the bare profile name for the
        // provider control, not just the OCR variant. At the default compact
        // window size the "Provider：" prefix alone eats most of the button's
        // text width, so the name -- the only part that identifies the model
        // actually in use -- was the piece that got ellipsized.
        const bool compactHeader = !showWindowBorder_;
        const bool compactOcr = compactHeader && ShowsOcrControls();
        if (compactOcr && id == kEngineLabel) {
            const wchar_t* separator = wcschr(label, L':');
            if (!separator) separator = wcschr(label, L'\uff1a');
            if (separator) {
                visualLabel = separator + 1;
                while (*visualLabel == L' ') ++visualLabel;
            }
        } else if (compactHeader && id == kProviderCombo &&
                   providerIndex_ >= 0 &&
                   providerIndex_ < static_cast<int>(providerOptions_.size())) {
            visualLabel = providerOptions_[providerIndex_].label.c_str();
        } else if (id == kModelCombo) {
            if (modelIndex_ >= 0 &&
                modelIndex_ < static_cast<int>(modelOptions_.size())) {
                // Painted through a buffer: ModelDisplayText returns a temporary
                // whenever the provider gave the model a name.
                compactLabelBuffer = ModelDisplayText(
                    static_cast<size_t>(modelIndex_));
                visualLabel = compactLabelBuffer.c_str();
            }
        } else if (id == kSourceCombo) {
            if (sourceLanguageIndex_ >= 0 &&
                sourceLanguageIndex_ < static_cast<int>(sourceLanguages_.size())) {
                compactLabelBuffer = VisualLanguageLabel(
                    true, sourceLanguages_[static_cast<size_t>(sourceLanguageIndex_)].value,
                    sourceLanguages_[static_cast<size_t>(sourceLanguageIndex_)].label,
                    compactHeader, detectedSourceLanguage_);
                visualLabel = compactLabelBuffer.c_str();
            }
        } else if (id == kTargetCombo) {
            if (targetLanguageIndex_ >= 0 &&
                targetLanguageIndex_ < static_cast<int>(targetLanguages_.size())) {
                compactLabelBuffer = VisualLanguageLabel(
                    false, targetLanguages_[static_cast<size_t>(targetLanguageIndex_)].value,
                    targetLanguages_[static_cast<size_t>(targetLanguageIndex_)].label,
                    compactHeader, resolvedTargetLanguage_);
                visualLabel = compactLabelBuffer.c_str();
            }
        }
        // Padding 6 + caret column 16 = 22, matching comboTextExtra (24) with a
        // two unit slack so rounding can never ellipsize a fitting label.
        const int textPadding = ScaleForDpi(6, dpi);
        const int arrowWidth = ScaleForDpi(16, dpi);
        RECT text = { draw.rcItem.left + textPadding, draw.rcItem.top,
            draw.rcItem.right - arrowWidth, draw.rcItem.bottom };
        SetBkMode(draw.hDC, TRANSPARENT);
        SetTextColor(draw.hDC, disabled ? kTextMuted : kTextPrimary);
        DrawTextW(draw.hDC, visualLabel, -1, &text,
            DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        const int midX = draw.rcItem.right - arrowWidth / 2 - ScaleForDpi(4, dpi);
        const int midY = (draw.rcItem.top + draw.rcItem.bottom) / 2;
        const int half = ScaleForDpi(4, dpi);
        POINT triangle[] = {
            { midX - half, midY - half / 2 },
            { midX + half, midY - half / 2 },
            { midX, midY + half / 2 + 1 },
        };
        zencrop::ScopedHBRUSH arrow(CreateSolidBrush(disabled || !hot ? kTextMuted : kTextPrimary));
        zencrop::ScopedSelectObject oldBrush(draw.hDC, arrow.get());
        zencrop::ScopedSelectObject oldPen(draw.hDC, GetStockObject(NULL_PEN));
        Polygon(draw.hDC, triangle, static_cast<int>(std::size(triangle)));
        if ((draw.itemState & ODS_FOCUS) != 0) {
            RECT focus = draw.rcItem;
            InflateRect(&focus, -ScaleForDpi(2, dpi), -ScaleForDpi(2, dpi));
            DrawFocusRect(draw.hDC, &focus);
        }
        return;
    }

    if (id == kPin) {
        zencrop::ScopedHBRUSH background(CreateSolidBrush(kWindowBackground));
        FillRect(draw.hDC, &draw.rcItem, background.get());
        const COLORREF pinColor = disabled ? kTextMuted :
            (alwaysOnTop_ ? (pressed ? kAccentPressed : hot ? kAccentHover : kAccent) : kTextMuted);
        const int centerX = (draw.rcItem.left + draw.rcItem.right) / 2;
        const int centerY = (draw.rcItem.top + draw.rcItem.bottom) / 2;
        constexpr double kInvSqrt2 = 0.7071067811865476;
        const auto rotate = [&](int designX, int designY) {
            const int x = MulDiv(designX, static_cast<int>(dpi),
                static_cast<int>(kTranslationDesignDpi));
            const int y = MulDiv(designY, static_cast<int>(dpi),
                static_cast<int>(kTranslationDesignDpi));
            return POINT{
                centerX + static_cast<int>(std::lround((x - y) * kInvSqrt2)),
                centerY + static_cast<int>(std::lround((x + y) * kInvSqrt2)),
            };
        };

        // Use a thin, tilted thumbtack outline rather than a filled toolbar
        // glyph. Keep the hit target roomy but render the
        // actual icon at the same compact visual weight.
        POINT outline[] = {
            rotate(-5, -7), rotate(5, -7), rotate(5, -3), rotate(7, -1),
            rotate(7, 1), rotate(-7, 1), rotate(-7, -1), rotate(-5, -3),
        };
        zencrop::ScopedHPEN pen(CreatePen(PS_SOLID, 1, pinColor));
        zencrop::ScopedSelectObject oldPen(draw.hDC, pen.get());
        zencrop::ScopedSelectObject oldBrush(draw.hDC, GetStockObject(NULL_BRUSH));
        Polygon(draw.hDC, outline, static_cast<int>(std::size(outline)));
        const POINT needleStart = rotate(0, 1);
        const POINT needleEnd = rotate(0, 8);
        MoveToEx(draw.hDC, needleStart.x, needleStart.y, nullptr);
        LineTo(draw.hDC, needleEnd.x, needleEnd.y);
        if ((draw.itemState & ODS_FOCUS) != 0) {
            RECT focus = draw.rcItem;
            InflateRect(&focus, -ScaleForDpi(2, dpi), -ScaleForDpi(2, dpi));
            DrawFocusRect(draw.hDC, &focus);
        }
        return;
    }

    const bool isHeaderButton = id == kMinimize || id == kClose;
    const bool usesHeaderUnderlay = id == kSourceMode ||
        (id == kRecognizeAgain && !showWindowBorder_);
    const bool isCopyButton = id == kCopySource || id == kCopyTranslation;
    const bool isPrimary = id == kRetranslate || id == kSourceEditorSave ||
        id == kTranslate;
    COLORREF background = isHeaderButton ? kWindowBackground :
        (isPrimary ? (pressed ? kAccentPressed : hot ? kAccentHover : kAccent)
                   : (pressed ? kControlPressed : hot ? kControlHover : kControlBackground));
    COLORREF border = isPrimary ? background :
        (pressed ? kControlBorderPressed : hot ? kControlBorderHover : kControlBorder);
    if (id == kClose && hot) {
        background = kCloseHover;
        border = kCloseHover;
    }
    if (isCopyButton) {
        background = hot ? kControlHover : kCardBackground;
        border = hot ? kControlBorderHover : kCardBackground;
    }
    if (disabled) {
        background = isPrimary ? RGB(58, 77, 104) :
            (isCopyButton ? kCardBackground : kControlBackground);
        border = isPrimary ? background :
            (isCopyButton ? kCardBackground : kControlBackground);
    }

    if (isHeaderButton) {
        zencrop::ScopedHBRUSH brush(CreateSolidBrush(background));
        FillRect(draw.hDC, &draw.rcItem, brush.get());
    } else if (isCopyButton) {
        zencrop::ScopedHBRUSH underlay(CreateSolidBrush(kCardBackground));
        FillRect(draw.hDC, &draw.rcItem, underlay.get());
        FillRoundedRect(draw.hDC, draw.rcItem, ScaleForDpi(5, dpi),
            background, border);
    } else {
        zencrop::ScopedHBRUSH underlay(CreateSolidBrush(
            usesHeaderUnderlay ? kWindowBackground : kCardBackground));
        FillRect(draw.hDC, &draw.rcItem, underlay.get());
        FillRoundedRect(draw.hDC, draw.rcItem, radius, background, border);
    }

    wchar_t label[96] = {};
    GetWindowTextW(draw.hwndItem, label, static_cast<int>(std::size(label)));
    const wchar_t* visualLabel = id == kMinimize ? L"\u2212" :
        (id == kClose ? L"\u00d7" :
        (id == kRecognizeAgain && !showWindowBorder_ ? L"\u21bb" : label));
    SetBkMode(draw.hDC, TRANSPARENT);
    SetTextColor(draw.hDC, disabled ? kTextMuted :
        (isPrimary ? RGB(255, 255, 255) : (isCopyButton ? kTextMuted : kTextPrimary)));
    RECT textRect = draw.rcItem;
    DrawTextW(draw.hDC, visualLabel, -1, &textRect,
        DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    if ((draw.itemState & ODS_FOCUS) != 0) {
        RECT focus = draw.rcItem;
        InflateRect(&focus, -ScaleForDpi(2, dpi), -ScaleForDpi(2, dpi));
        DrawFocusRect(draw.hDC, &focus);
    }
}

LRESULT CALLBACK TranslationResultWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TranslationResultWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = reinterpret_cast<TranslationResultWindow*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        self->window_ = hwnd;
    } else {
        self = reinterpret_cast<TranslationResultWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, msg, wParam, lParam)
                : DefWindowProcW(hwnd, msg, wParam, lParam);
}

void TranslationResultWindow::RefreshLocalizedTexts() {
    if (!window_) return;
    const bool zh = S::IsChinese();
    // 菜单项显示名在创建时按当时语言固化，必须按 token 重建并恢复当前选择，
    // 否则重新打开语言/OCR 路由菜单仍是旧语言。
    const std::wstring sourceToken =
        (sourceLanguageIndex_ >= 0 && sourceLanguageIndex_ < static_cast<int>(sourceLanguages_.size()))
            ? sourceLanguages_[sourceLanguageIndex_].value : std::wstring();
    const std::wstring targetToken =
        (targetLanguageIndex_ >= 0 && targetLanguageIndex_ < static_cast<int>(targetLanguages_.size()))
            ? targetLanguages_[targetLanguageIndex_].value : std::wstring();
    const std::wstring routeToken =
        (ocrRouteIndex_ >= 0 && ocrRouteIndex_ < static_cast<int>(ocrRoutes_.size()))
            ? ocrRoutes_[ocrRouteIndex_].value : std::wstring();
    RebuildLocalizedMenuModels();
    const auto restoreIndex = [](const std::vector<LanguageOption>& items, const std::wstring& value) {
        for (size_t index = 0; index < items.size(); ++index) {
            if (items[index].value == value) return static_cast<int>(index);
        }
        return -1;
    };
    const int sourceIndex = sourceToken.empty() ? -1 : restoreIndex(sourceLanguages_, sourceToken);
    if (sourceIndex >= 0) {
        sourceLanguageIndex_ = sourceIndex;
        SetWindowTextW(sourceCombo_, sourceLanguages_[sourceIndex].label.c_str());
    }
    const int targetIndex = targetToken.empty() ? -1 : restoreIndex(targetLanguages_, targetToken);
    if (targetIndex >= 0) {
        targetLanguageIndex_ = targetIndex;
        SetWindowTextW(targetCombo_, targetLanguages_[targetIndex].label.c_str());
    }
    const int routeIndex = routeToken.empty() ? -1 : restoreIndex(ocrRoutes_, routeToken);
    if (routeIndex >= 0) {
        ocrRouteIndex_ = routeIndex;
        const auto& displayedRoute = displayedOcrEngineRoute_.empty() ? routeToken : displayedOcrEngineRoute_;
        SetControlText(engineLabel_, OcrRouteButtonLabel(displayedRoute));
    }
    SetWindowTextW(window_, WindowTitleText().c_str());
    auto setText = [](HWND control, const wchar_t* text) {
        if (control) SetWindowTextW(control, text);
    };
    setText(showSourceToggle_, zh ? L"\u539f\u6587" : L"Source");
    setText(copySourceButton_, zh ? L"\u590d\u5236" : L"Copy");
    setText(copyTranslationButton_, zh ? L"\u590d\u5236" : L"Copy");
    setText(speakSourceButton_, zh ? L"\u6717\u8bfb" : L"Speak");
    setText(speakTranslationButton_, zh ? L"\u6717\u8bfb" : L"Speak");
    setText(sourceEditorCancelButton_, zh ? L"\u53d6\u6d88" : L"Cancel");
    setText(sourceEditorSaveButton_, zh ? L"\u4fdd\u5b58" : L"Save");
    setText(recognizeButton_, zh ? L"\u91cd\u65b0\u8bc6\u522b" : L"Recognize again");
    setText(retranslateButton_, zh ? L"\u91cd\u65b0\u7ffb\u8bd1" : L"Translate again");
    setText(cancelButton_, zh ? L"\u53d6\u6d88" : L"Cancel");
    setText(replaceOriginalButton_, zh ? L"替换原文" : L"Replace");
    // Quick OCR single card: the primary action and the footer status follow
    // the language too (the status text itself is language-dependent).
    setText(translateButton_, zh ? L"\u7ffb\u8bd1" : L"Translate");
    SetControlText(sourceCountLabel_, CharacterCountText(SourceText()));
    SetControlText(translationCountLabel_, CharacterCountText(translationMarkdownText_));
    RefreshNamingChips();
    UpdateOcrReviewStatus();
    // 文案取决于当前显示模式（预览/原文），不能无条件写成“原文”。
    UpdateSourceModeButton();
    setText(minimizeButton_, zh ? L"\u6700\u5c0f\u5316" : L"Minimize");
    setText(closeButton_, zh ? L"\u5173\u95ed" : L"Close");
    // 预览宿主不随按钮文案重绘，单独下发语言（命令名/分组名仍保持英文）。
    if (sourcePreview_) sourcePreview_->SetLanguage(zh);
    if (translationPreview_) translationPreview_->SetLanguage(zh);
    LayoutControls();
}

LRESULT TranslationResultWindow::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_APP_LANGUAGE_CHANGED:
        RefreshLocalizedTexts();
        return 0;
    case kAsyncErrorMessage: {
        std::unique_ptr<AsyncErrorPayload> payload(
            reinterpret_cast<AsyncErrorPayload*>(lParam));
        if (payload) {
            if (hiddenRetained_) return 0;
            if (payload->workflowGeneration != 0 &&
                payload->workflowGeneration != workflowGeneration_.load(
                    std::memory_order_acquire)) {
                return 0;
            }
            translationPreviewFailed_ = true;
            if (translationPreview_) translationPreview_->Show(false);
            SetBusy(false);
            SetRetryOcrMode(payload->retryOcr);
            SetStage(payload->message);
            UpdateTranslationPreviewVisibility();
        }
        return 0;
    }
    case kReplaceOutcomeMessage: {
        const auto outcome = static_cast<selection::ReplacementOutcome>(wParam);
        const auto msgGen = static_cast<uint64_t>(lParam);
        if (hiddenRetained_) return 0;
        if (msgGen != 0 && msgGen != workflowGeneration_.load(std::memory_order_acquire)) {
            return 0;
        }
        if (outcome == selection::ReplacementOutcome::Succeeded) {
            CloseFromUser();
        } else {
            if (window_ && IsWindow(window_)) {
                ShowWindow(window_, SW_SHOW);
                SetForegroundWindow(window_);
            }
            SetStage(selection::ReplacementOutcomeMessage(outcome));
            LayoutControls(true);
        }
        return 0;
    }
    case kTranslationChildKeyboardMessage:
        HandleChildKey(reinterpret_cast<HWND>(lParam), wParam);
        return 0;
    case kTranslationChildZoomMessage:
        if (reinterpret_cast<HWND>(lParam) == sourceEdit_) {
            const auto signedStep = static_cast<INT_PTR>(wParam);
            AdjustSourceEditFontSize(
                signedStep > 0 ? 1 : signedStep < 0 ? -1 : 0,
                signedStep == 0);
        }
        return 0;
    case WM_NCCALCSIZE:
        if (wParam) return 0;
        break;
    case WM_NCACTIVATE:
        return TRUE;
    case WM_NCHITTEST: {
        POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        ScreenToClient(hwnd, &point);
        RECT client = {};
        GetClientRect(hwnd, &client);
        const int border = (std::max)(ScaleForDpi(6, LayoutDpi()), 5);
        const bool left = point.x < client.left + border;
        const bool right = point.x >= client.right - border;
        const bool top = point.y < client.top + border;
        const bool bottom = point.y >= client.bottom - border;
        if (top && left) return HTTOPLEFT;
        if (top && right) return HTTOPRIGHT;
        if (bottom && left) return HTBOTTOMLEFT;
        if (bottom && right) return HTBOTTOMRIGHT;
        if (left) return HTLEFT;
        if (right) return HTRIGHT;
        if (top) return HTTOP;
        if (bottom) return HTBOTTOM;
        // The compact header row is packed with controls, so the 3px strip
        // between it and the first card counts as drag area as well.
        const int headerHitHeight = ScaleForDpi(showWindowBorder_ ? 58 : 33, LayoutDpi());
        if (point.y < headerHitHeight &&
            !PointInChild(hwnd, showSourceToggle_, point) &&
            !PointInChild(hwnd, providerCombo_, point) &&
            !PointInChild(hwnd, modelCombo_, point) &&
            !PointInChild(hwnd, sourceCombo_, point) &&
            !PointInChild(hwnd, targetLabel_, point) &&
            !PointInChild(hwnd, targetCombo_, point) &&
            !PointInChild(hwnd, engineLabel_, point) &&
            !PointInChild(hwnd, recognizeButton_, point) &&
            !PointInChild(hwnd, sourceModeButton_, point) &&
            !PointInChild(hwnd, pinButton_, point) &&
            !PointInChild(hwnd, minimizeButton_, point) &&
            !PointInChild(hwnd, closeButton_, point)) {
            return HTCAPTION;
        }
        return HTCLIENT;
    }
    case WM_SETCURSOR: {
        POINT point = {};
        GetCursorPos(&point);
        ScreenToClient(hwnd, &point);
        if (sourceSplitterDragging_ || IsPointInSourceSplitter(point)) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
            return TRUE;
        }
        break;
    }
    case WM_LBUTTONDOWN: {
        POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (IsPointInSourceSplitter(point)) {
            sourceSplitterDragging_ = true;
            sourceSplitterHot_ = true;
            sourceSplitterDragOffset_ = point.y - sourceCardRect_.bottom;
            SetCapture(hwnd);
            InvalidateRect(hwnd, &sourceSplitterRect_, FALSE);
            return 0;
        }
        break;
    }
    case WM_MOUSEMOVE: {
        POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (sourceSplitterDragging_) {
            UpdateSourceSplitFromPoint(point.y);
            return 0;
        }
        const bool hot = IsPointInSourceSplitter(point);
        if (hot != sourceSplitterHot_) {
            sourceSplitterHot_ = hot;
            InvalidateRect(hwnd, &sourceSplitterRect_, FALSE);
            if (hot) {
                TRACKMOUSEEVENT tracking = { sizeof(tracking), TME_LEAVE, hwnd, 0 };
                TrackMouseEvent(&tracking);
            }
        }
        break;
    }
    case WM_MOUSELEAVE:
        if (!sourceSplitterDragging_ && sourceSplitterHot_) {
            sourceSplitterHot_ = false;
            InvalidateRect(hwnd, &sourceSplitterRect_, FALSE);
        }
        return 0;
    case WM_LBUTTONUP:
        if (sourceSplitterDragging_) {
            sourceSplitterDragging_ = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
            sourceSplitterHot_ = IsPointInSourceSplitter(point);
            InvalidateRect(hwnd, &sourceSplitterRect_, FALSE);
            return 0;
        }
        break;
    case WM_CAPTURECHANGED:
        if (sourceSplitterDragging_) {
            sourceSplitterDragging_ = false;
            sourceSplitterHot_ = false;
            InvalidateRect(hwnd, &sourceSplitterRect_, FALSE);
        }
        return 0;
    case WM_LBUTTONDBLCLK: {
        POINT point = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        if (IsPointInSourceSplitter(point)) {
            if (GetCapture() == hwnd) ReleaseCapture();
            sourceSplitterDragging_ = false;
            sourceSplitterHot_ = true;
            ResetSourceSplit();
            return 0;
        }
        break;
    }
    case WM_PAINT:
        Paint();
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_CTLCOLORSTATIC: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        HWND control = reinterpret_cast<HWND>(lParam);
        const bool onCard = control == sourceCountLabel_ || control == translationCountLabel_ ||
            control == translationElapsedLabel_ || control == translationEdit_ ||
            control == sourceStatusLabel_ ||
            (control == stageLabel_ && !showWindowBorder_);
        SetBkColor(hdc, onCard ? kCardBackground : kWindowBackground);
        SetTextColor(hdc, control == targetLabel_ ||
            control == translationEdit_
            ? kTextPrimary : kTextMuted);
        static HBRUSH windowBrush = CreateSolidBrush(kWindowBackground);
        static HBRUSH cardBrush = CreateSolidBrush(kCardBackground);
        return reinterpret_cast<LRESULT>(onCard ? cardBrush : windowBrush);
    }
    case WM_CTLCOLOREDIT: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kCardBackground);
        SetTextColor(hdc, kTextPrimary);
        static HBRUSH cardBrush = CreateSolidBrush(kCardBackground);
        return reinterpret_cast<LRESULT>(cardBrush);
    }
    case WM_CTLCOLORLISTBOX: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetBkColor(hdc, kCardBackground);
        SetTextColor(hdc, kTextPrimary);
        static HBRUSH cardBrush = CreateSolidBrush(kCardBackground);
        return reinterpret_cast<LRESULT>(cardBrush);
    }
    case WM_MEASUREITEM: {
        auto* measure = reinterpret_cast<MEASUREITEMSTRUCT*>(lParam);
        if (measure && measure->CtlType == ODT_MENU) {
            MeasureCompactPopupItem(*measure, compactFont_, LayoutDpi(),
                popupMenuAnchorWidth_, popupMenuAnchorEngineLabel_);
            return TRUE;
        }
        break;
    }
    case WM_DRAWITEM: {
        auto* draw = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
        if (!draw) break;
        if (draw->CtlType == ODT_MENU) {
            DrawCompactPopupItem(*draw, compactFont_, LayoutDpi());
            return TRUE;
        }
        if (draw->CtlType == ODT_BUTTON) {
            DrawOwnerDrawControl(*draw);
            return TRUE;
        }
        break;
    }
    case WM_SIZE:
        LayoutControls(!resizeAnimationActive_);
        return 0;
    case WM_ENTERSIZEMOVE:
        StopAutomaticResizeAnimation(true);
        windowSizeMoveActive_ = true;
        GetWindowRect(hwnd, &windowSizeMoveStartRect_);
        return 0;
    case WM_EXITSIZEMOVE:
        if (windowSizeMoveActive_) {
            RECT current = {};
            GetWindowRect(hwnd, &current);
            if (current.left != windowSizeMoveStartRect_.left ||
                current.top != windowSizeMoveStartRect_.top) {
                autoPositionNearSource_ = false;
            }
            if (current.right - current.left !=
                    windowSizeMoveStartRect_.right - windowSizeMoveStartRect_.left ||
                current.bottom - current.top !=
                    windowSizeMoveStartRect_.bottom - windowSizeMoveStartRect_.top) {
                windowSizeManuallyAdjusted_ = true;
            }
            windowSizeMoveActive_ = false;
        }
        return 0;
    case WM_TIMER:
        if (wParam == kIdleEvictionTimer) {
            EvictRetainedWindow();
            return 0;
        }
        if (wParam == kResizeAnimationTimer) {
            UpdateAutomaticResizeAnimation();
            return 0;
        }
        if (wParam == kOcrElapsedTimer) {
            UpdateOcrElapsedStage();
            if (sourceMode_ == TranslationSourceMode::OcrReview && busy_) {
                InvokeCommandSafely(Command::CheckOcrReviewDelivery);
            }
            return 0;
        }
        if (wParam == kTranslationElapsedTimer) {
            UpdateTranslationElapsedStage();
            if (sourceMode_ == TranslationSourceMode::OcrReview && busy_) {
                InvokeCommandSafely(Command::CheckOcrReviewDelivery);
            }
            return 0;
        }
        if (wParam == kStructuredSelectionTimer) {
            CancelPendingStructuredSelection(L"conversion_timeout");
            return 0;
        }
        break;
    case WM_DPICHANGED: {
        StopAutomaticResizeAnimation(false);
        SetLayoutDpi(LOWORD(wParam));
        RefreshFontForLayoutDpi();
        const auto* suggested = reinterpret_cast<const RECT*>(lParam);
        if (suggested) {
            SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                suggested->right - suggested->left, suggested->bottom - suggested->top,
                SWP_NOZORDER | SWP_NOACTIVATE);
        }
        ApplyDarkWindowChrome();
        ResizeToAutomaticWindowSize();
        if (autoPositionNearSource_) {
            ClampToCurrentMonitorWorkArea();
        }
        return 0;
    }
    case WM_GETMINMAXINFO: {
        auto* info = reinterpret_cast<MINMAXINFO*>(lParam);
        const UINT dpi = LayoutDpi();
        info->ptMinTrackSize.x = MinimumWindowWidth(dpi);
        info->ptMinTrackSize.y = MinimumWindowHeight(dpi);
        return 0;
    }
    case WM_COMMAND:
        if (suppressCommands_) return 0;
        if (LOWORD(wParam) == kShowSource && HIWORD(wParam) == BN_CLICKED) {
            if (manualEntryMode_) return 0;
            SetShowSourceText(!showSourceText_);
            InvokeCommandSafely(Command::ToggleShowSource);
            return 0;
        }
        if (LOWORD(wParam) == kSourceMode && HIWORD(wParam) == BN_CLICKED) {
            if (sourceMode_ == TranslationSourceMode::OcrReview &&
                sourceDisplayMode_ == SourceDisplayMode::Source && !sourcePreview_) {
                // Switching a plain-text card to the preview creates the
                // WebView2 host on demand; a runtime failure keeps the editor.
                if (!EnsureSourcePreviewHost()) {
                    MessageBeep(MB_ICONWARNING);
                    return 0;
                }
            }
            SetSourceDisplayMode(
                sourceDisplayMode_ == SourceDisplayMode::Preview
                    ? SourceDisplayMode::Source
                    : SourceDisplayMode::Preview,
                sourceDisplayMode_ == SourceDisplayMode::Preview);
            return 0;
        }
        if (LOWORD(wParam) == kSourceCombo && HIWORD(wParam) == BN_CLICKED) {
            ShowLanguageMenu(sourceCombo_, true);
            return 0;
        }
        if (LOWORD(wParam) == kTargetCombo && HIWORD(wParam) == BN_CLICKED) {
            ShowLanguageMenu(targetCombo_, false);
            return 0;
        }
        if (ShowsOcrControls() &&
            LOWORD(wParam) == kEngineLabel && HIWORD(wParam) == BN_CLICKED) {
            ShowOcrRouteMenu();
            return 0;
        }
        if (LOWORD(wParam) == kProviderCombo && HIWORD(wParam) == BN_CLICKED) {
            ShowProviderMenu();
            return 0;
        }
        if (LOWORD(wParam) == kModelCombo && HIWORD(wParam) == BN_CLICKED) {
            ShowModelMenu();
            return 0;
        }
        if (LOWORD(wParam) == kCopySource && HIWORD(wParam) == BN_CLICKED) {
            CopyControlText(sourceEdit_);
            return 0;
        }
        if (LOWORD(wParam) == kSourceEditorCancel && HIWORD(wParam) == BN_CLICKED) {
            CancelSourceDocumentEditor();
            return 0;
        }
        if (LOWORD(wParam) == kSourceEditorSave && HIWORD(wParam) == BN_CLICKED) {
            if (sourcePreview_) {
                if (manualEntryMode_) {
                    translateAfterEditorClose_ = true;
                    translateEntryGeneration_ = manualEntryGeneration_;
                }
                if (manualEntryMode_ && !sourcePreview_->HasDirtyEditor()) {
                    cancelManualEditorRequested_ = false;
                    sourcePreview_->CancelActiveEditor();
                } else {
                    sourcePreview_->RequestActiveEditorSave();
                }
            }
            return 0;
        }
        if (LOWORD(wParam) == kReplaceOriginal && HIWORD(wParam) == BN_CLICKED) {
            TriggerReplaceOriginal();
            return 0;
        }
        if (LOWORD(wParam) == kCopyTranslation && HIWORD(wParam) == BN_CLICKED) {
            CopyControlText(translationEdit_);
            return 0;
        }
        if (LOWORD(wParam) == kSpeakSource && HIWORD(wParam) == BN_CLICKED) {
            const std::wstring langHint = SourceLanguage() == L"auto"
                ? detectedSourceLanguage_ : SourceLanguage();
            TranslationSpeechPlayer::Shared().ToggleSpeak(
                SourceText(), langHint, reinterpret_cast<uintptr_t>(speakSourceButton_));
            return 0;
        }
        if (LOWORD(wParam) == kSpeakTranslation && HIWORD(wParam) == BN_CLICKED) {
            const std::wstring langHint = resolvedTargetLanguage_.empty()
                ? TargetLanguage() : resolvedTargetLanguage_;
            TranslationSpeechPlayer::Shared().ToggleSpeak(
                translationMarkdownText_, langHint,
                reinterpret_cast<uintptr_t>(speakTranslationButton_));
            return 0;
        }
        if (LOWORD(wParam) >= kNamingChipBase &&
            LOWORD(wParam) < kNamingChipBase + static_cast<int>(namingChipButtons_.size()) &&
            HIWORD(wParam) == BN_CLICKED) {
            const size_t idx = static_cast<size_t>(LOWORD(wParam) - kNamingChipBase);
            if (idx < namingChipValues_.size() && !namingChipValues_[idx].empty()) {
                if (CopyTextToClipboard(window_, namingChipValues_[idx])) {
                    SetStage((S::IsChinese() ? L"已复制：" : L"Copied: ") + namingChipValues_[idx]);
                }
            }
            return 0;
        }
        if (ShowsOcrControls() &&
            LOWORD(wParam) == kRecognizeAgain && HIWORD(wParam) == BN_CLICKED) {
            InvokeCommandSafely(Command::RecognizeAgain);
            return 0;
        }
        if (LOWORD(wParam) == kRetranslate && HIWORD(wParam) == BN_CLICKED) {
            InvokeCommandSafely(Command::Retranslate);
            return 0;
        }
        if (LOWORD(wParam) == kTranslate && HIWORD(wParam) == BN_CLICKED) {
            InvokeCommandSafely(Command::Translate);
            return 0;
        }
        if (LOWORD(wParam) == kCancel && HIWORD(wParam) == BN_CLICKED) {
            InvokeCommandSafely(Command::Cancel);
            return 0;
        }
        if (LOWORD(wParam) == kPin && HIWORD(wParam) == BN_CLICKED) {
            InvokeCommandSafely(Command::ToggleAlwaysOnTop);
            return 0;
        }
        if (LOWORD(wParam) == kMinimize && HIWORD(wParam) == BN_CLICKED) {
            ShowWindow(hwnd, SW_MINIMIZE);
            return 0;
        }
        if (LOWORD(wParam) == kClose && HIWORD(wParam) == BN_CLICKED) {
            CloseFromUser();
            return 0;
        }
        if (LOWORD(wParam) == kSourceEdit && HIWORD(wParam) == EN_CHANGE) {
            const std::wstring source = SourceText();
            // Editing back to the original text must not re-enable an unrelated translation.
            if (replacementTarget_.IsPopulated() && source != replacementTarget_.originalSourceText) {
                translationCompleted_ = false;
            }
            if (sourceMode_ == TranslationSourceMode::OcrReview) {
                // A late first render must not replace text edited in the fallback control.
                sourceMarkdownText_ = source;
                if (sourceDisplayMode_ == SourceDisplayMode::Preview && !sourcePreviewRenderReady_) {
                    SetSourceDisplayMode(SourceDisplayMode::Source);
                }
            }
            if (sourceCountLabel_) {
                const std::wstring count = CharacterCountText(source);
                SetWindowTextW(sourceCountLabel_, count.c_str());
            }
            ResizeToAutomaticWindowSize();
            MarkDirty();
            UpdateActionAvailability();
            return 0;
        }
        break;
    case WM_KEYDOWN:
        if (wParam == L'W' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
            SendMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wParam == VK_ESCAPE) {
            if (sourceMode_ == TranslationSourceMode::OcrReview) {
                // Same order as the child-key path: busy, then editor, then close.
                if (busy_) {
                    HandleEscape();
                } else if (sourcePreview_ && sourcePreview_->HasActiveEditor()) {
                    CancelSourceDocumentEditor();
                } else {
                    HandleEscape();
                }
            } else if (!busy_ && sourcePreview_ && sourcePreview_->HasActiveEditor()) {
                CancelSourceDocumentEditor();
            } else {
                HandleEscape();
            }
            return 0;
        }
        if (wParam == VK_TAB) {
            FocusRelative(GetFocus(), (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            return 0;
        }
        break;
    case WM_CLOSE:
        CloseFromUser();
        return 0;
    case WM_DESTROY:
        presentationActive_ = false;
        KillTimer(hwnd, kIdleEvictionTimer);
        DestroyPreviews();
        KillTimer(hwnd, kResizeAnimationTimer);
        KillTimer(hwnd, kStructuredSelectionTimer);
        pendingStructuredSelectionCallback_ = {};
        pendingStructuredSelectionHost_ = PreviewSelectionHost::None;
        pendingStructuredSelectionToken_.clear();
        pendingStructuredSelectionGeneration_ = 0;
        resizeAnimationActive_ = false;
        // Do not leave a stale entry or a border window behind if the user
        // closes the result window while it is pinned.
        if (AlwaysOnTopManager::Instance().IsPinned(hwnd)) {
            AlwaysOnTopManager::Instance().UnpinWindow(hwnd);
        }
        alwaysOnTop_ = false;
        NotifyClose();
        return 0;
    case WM_NCDESTROY: {
        // Close delivery before draining this HWND's queued payloads.
        {
            std::lock_guard lock(g_asyncErrorDeliveryMutex);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        }
        MSG message = {};
        while (PeekMessageW(&message, hwnd, kAsyncErrorMessage, kAsyncErrorMessage, PM_REMOVE)) {
            delete reinterpret_cast<AsyncErrorPayload*>(message.lParam);
        }
        window_ = nullptr;
        return 0;
    }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace translation
