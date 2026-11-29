#include "screenshot/PinnedImageMenu.h"

#include "core/Language.h"
#include "image/BitmapCodec.h"

#include <gdiplus.h>
#include <objidl.h>
#include <shellapi.h>
#include <shlwapi.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <memory>

namespace {

struct ScopedGdiplusSessionLocal {
    ULONG_PTR token = 0;
    bool ok = false;
    ScopedGdiplusSessionLocal() {
        Gdiplus::GdiplusStartupInput input;
        ok = (Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok);
    }
    ~ScopedGdiplusSessionLocal() {
        if (ok) Gdiplus::GdiplusShutdown(token);
    }
};

bool CopyGdiplusBitmapToPixels(Gdiplus::Bitmap& bmp, PinnedRasterData& out) {
    const UINT w = bmp.GetWidth();
    const UINT h = bmp.GetHeight();
    if (w == 0 || h == 0) return false;

    Gdiplus::Rect rc(0, 0, static_cast<INT>(w), static_cast<INT>(h));
    Gdiplus::BitmapData data = {};
    if (bmp.LockBits(&rc, Gdiplus::ImageLockModeRead, PixelFormat32bppARGB, &data) != Gdiplus::Ok) {
        return false;
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.pixelsTopDown.assign(static_cast<size_t>(w) * static_cast<size_t>(h), 0);

    bool anyAlpha = false;
    const BYTE* base = static_cast<const BYTE*>(data.Scan0);
    for (UINT y = 0; y < h; ++y) {
        const BYTE* row = data.Stride >= 0
            ? base + static_cast<size_t>(y) * static_cast<size_t>(data.Stride)
            : base + static_cast<size_t>(h - 1 - y) * static_cast<size_t>(-data.Stride);
        DWORD* dst = out.pixelsTopDown.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        std::memcpy(dst, row, static_cast<size_t>(w) * sizeof(DWORD));
        if (!anyAlpha) {
            for (UINT x = 0; x < w; ++x) {
                if ((dst[x] >> 24) != 0) {
                    anyAlpha = true;
                    break;
                }
            }
        }
    }
    bmp.UnlockBits(&data);

    if (!anyAlpha) {
        for (DWORD& px : out.pixelsTopDown) {
            px |= 0xFF000000;
        }
    }
    return true;
}

bool DecodeDibBytesToPixels(const BYTE* bytes, size_t sizeBytes, PinnedRasterData& out) {
    if (!bytes || sizeBytes < sizeof(BITMAPINFOHEADER)) return false;
    BITMAPINFOHEADER hdr = {};
    std::memcpy(&hdr, bytes, sizeof(hdr));
    if (hdr.biSize < sizeof(BITMAPINFOHEADER) || hdr.biSize > sizeBytes) return false;

    const int w = hdr.biWidth;
    const int absH = hdr.biHeight < 0 ? -hdr.biHeight : hdr.biHeight;
    const bool topDown = hdr.biHeight < 0;
    if (w <= 0 || absH <= 0 || w > 16384 || absH > 16384) return false;

    if ((hdr.biBitCount != 32 && hdr.biBitCount != 24) ||
        (hdr.biCompression != BI_RGB && hdr.biCompression != BI_BITFIELDS)) {
        return false;
    }

    size_t paletteBytes = 0;
    if (hdr.biCompression == BI_BITFIELDS && hdr.biSize == sizeof(BITMAPINFOHEADER)) {
        paletteBytes = 3 * sizeof(DWORD);
    }
    if (hdr.biClrUsed > 0) {
        paletteBytes = static_cast<size_t>(hdr.biClrUsed) * sizeof(RGBQUAD);
    }
    const size_t pixelOffset = static_cast<size_t>(hdr.biSize) + paletteBytes;
    if (pixelOffset > sizeBytes) return false;

    const size_t rowStride = ((static_cast<size_t>(w) * hdr.biBitCount + 31) / 32) * 4;
    if (rowStride * static_cast<size_t>(absH) > sizeBytes - pixelOffset) return false;

    const BYTE* srcBase = bytes + pixelOffset;
    out.width = w;
    out.height = absH;
    out.pixelsTopDown.assign(static_cast<size_t>(w) * static_cast<size_t>(absH), 0);

    bool anyAlpha = false;
    for (int y = 0; y < absH; ++y) {
        const int srcY = topDown ? y : (absH - 1 - y);
        const BYTE* row = srcBase + static_cast<size_t>(srcY) * rowStride;
        DWORD* dst = out.pixelsTopDown.data() + static_cast<size_t>(y) * static_cast<size_t>(w);
        if (hdr.biBitCount == 32) {
            std::memcpy(dst, row, static_cast<size_t>(w) * sizeof(DWORD));
            if (!anyAlpha) {
                for (int x = 0; x < w; ++x) {
                    if ((dst[x] >> 24) != 0) {
                        anyAlpha = true;
                        break;
                    }
                }
            }
        } else {
            for (int x = 0; x < w; ++x) {
                const BYTE b = row[x * 3 + 0];
                const BYTE g = row[x * 3 + 1];
                const BYTE r = row[x * 3 + 2];
                dst[x] = 0xFF000000u | (static_cast<DWORD>(r) << 16) | (static_cast<DWORD>(g) << 8) | b;
            }
            anyAlpha = true;
        }
    }

    if (!anyAlpha) {
        for (DWORD& px : out.pixelsTopDown) {
            px |= 0xFF000000u;
        }
    }
    return true;
}

} // namespace

HMENU BuildPinnedImageContextMenu(
    const PinnedImageState& state,
    bool inPlaceOcrActive,
    bool canAnnotate,
    bool annotationEditActive) {
    const bool zh = S::IsChinese();
    HMENU hMenu = CreatePopupMenu();
    if (!hMenu) return nullptr;

    AppendMenuW(hMenu, MF_STRING, IDM_PIN_COPY, zh ? L"\u590D\u5236\u56FE\u50CF\tCtrl+C" : L"Copy Image\tCtrl+C");
    AppendMenuW(hMenu, MF_STRING, IDM_PIN_COPY_RAW, zh ? L"\u590D\u5236\u65E0\u6807\u6CE8\u539F\u5E95\u56FE" : L"Copy Raw Base Image");
    AppendMenuW(hMenu, MF_STRING, IDM_PIN_SAVE_AS, zh ? L"\u53E6\u5B58\u4E3A..." : L"Save As...");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING | (inPlaceOcrActive ? MF_CHECKED : 0),
        IDM_PIN_INPLACE_OCR, zh ? L"OCR \u539F\u4F4D\u53D6\u5B57" : L"In-Place OCR");
    AppendMenuW(hMenu,
        MF_STRING | (canAnnotate ? 0 : MF_GRAYED) | (annotationEditActive ? MF_CHECKED : 0),
        IDM_PIN_ANNOTATE, zh ? L"\u6807\u6CE8\u7F16\u8F91" : L"Edit Annotations");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING, IDM_PIN_RESET_ZOOM_100, zh ? L"\u91CD\u7F6E\u7F29\u653E 100%\tCtrl+0" : L"Reset Zoom 100%\tCtrl+0");
    AppendMenuW(hMenu, MF_STRING | (state.showBorderShadow ? MF_CHECKED : 0),
        IDM_PIN_TOGGLE_BORDER, zh ? L"\u663E\u793A\u8FB9\u6846\u4E0E\u9634\u5F71" : L"Border & Shadow");
    AppendMenuW(hMenu, MF_STRING | (state.showCheckerboard ? MF_CHECKED : 0),
        IDM_PIN_TOGGLE_CHECKERBOARD, zh ? L"\u900F\u660E\u80CC\u666F\u68CB\u76D8\u683C" : L"Transparency Checkerboard");

    HMENU hTransform = CreatePopupMenu();
    AppendMenuW(hTransform, MF_STRING, IDM_PIN_ROTATE_LEFT, zh ? L"\u5DE6\u65CB 90\u00B0" : L"Rotate Left 90\u00B0");
    AppendMenuW(hTransform, MF_STRING, IDM_PIN_ROTATE_RIGHT, zh ? L"\u53F3\u65CB 90\u00B0" : L"Rotate Right 90\u00B0");
    AppendMenuW(hTransform, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hTransform, MF_STRING | (state.flipHorizontal ? MF_CHECKED : 0),
        IDM_PIN_FLIP_H, zh ? L"\u6C34\u5E73\u7FFB\u8F6C" : L"Flip Horizontal");
    AppendMenuW(hTransform, MF_STRING | (state.flipVertical ? MF_CHECKED : 0),
        IDM_PIN_FLIP_V, zh ? L"\u5782\u76F4\u7FFB\u8F6C" : L"Flip Vertical");
    AppendMenuW(hTransform, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hTransform, MF_STRING, IDM_PIN_RESET_TRANSFORM, zh ? L"\u91CD\u7F6E\u53D8\u6362" : L"Reset Transform");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hTransform),
        zh ? L"\u65CB\u8F6C\u4E0E\u7FFB\u8F6C" : L"Rotate & Flip");

    HMENU hOpacity = CreatePopupMenu();
    AppendMenuW(hOpacity, MF_STRING | (state.opacityPercent >= 95 ? MF_CHECKED : 0), IDM_PIN_OPACITY_100, L"100%");
    AppendMenuW(hOpacity, MF_STRING | (state.opacityPercent == 75 ? MF_CHECKED : 0), IDM_PIN_OPACITY_75, L"75%");
    AppendMenuW(hOpacity, MF_STRING | (state.opacityPercent == 50 ? MF_CHECKED : 0), IDM_PIN_OPACITY_50, L"50%");
    AppendMenuW(hOpacity, MF_STRING | (state.opacityPercent == 25 ? MF_CHECKED : 0), IDM_PIN_OPACITY_25, L"25%");
    AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(hOpacity),
        zh ? L"\u4E0D\u900F\u660E\u5EA6 (Shift+\u6EDA\u8F6E)" : L"Opacity (Shift+Wheel)");

    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(hMenu, MF_STRING | (state.thumbnailMode ? MF_CHECKED : 0),
        IDM_PIN_TOGGLE_THUMBNAIL, zh ? L"\u7F29\u7565\u56FE\u6A21\u5F0F" : L"Thumbnail Mode");
    AppendMenuW(hMenu, MF_STRING | (state.collapsedToEdge ? MF_CHECKED : 0),
        IDM_PIN_TOGGLE_COLLAPSE, zh ? L"\u8D34\u8FB9\u6536\u8D77 (\u9876\u90E8)" : L"Hide to Top Edge");
    AppendMenuW(hMenu, MF_STRING | (state.locked ? MF_CHECKED : 0),
        IDM_PIN_TOGGLE_LOCK, zh ? L"\u9501\u5B9A\u7A97\u53E3" : L"Lock Window");
    AppendMenuW(hMenu, MF_STRING | (state.clickThrough ? MF_CHECKED : 0),
        IDM_PIN_TOGGLE_CLICK_THROUGH, zh ? L"\u9F20\u6807\u70B9\u51FB\u7A7F\u900F" : L"Click-Through");
    AppendMenuW(hMenu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(hMenu, MF_STRING | (state.locked ? MF_GRAYED : 0),
        IDM_PIN_CLOSE, zh ? L"\u5173\u95ED\u6B64\u8D34\u56FE\tEsc" : L"Close Pin\tEsc");
    AppendMenuW(hMenu, MF_STRING, IDM_PIN_CLOSE_ALL, zh ? L"\u5173\u95ED\u5168\u90E8\u8D34\u56FE" : L"Close All Pins");
    return hMenu;
}

bool IsSupportedPinImageFileExtension(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    if (dot == std::wstring::npos) return false;
    std::wstring ext = path.substr(dot);
    for (wchar_t& ch : ext) {
        ch = static_cast<wchar_t>(std::towlower(ch));
    }
    return ext == L".png" || ext == L".jpg" || ext == L".jpeg" ||
           ext == L".bmp" || ext == L".webp" || ext == L".avif" ||
           ext == L".gif" || ext == L".tif" || ext == L".tiff";
}

PinnedRasterData DecodeImageFileToPixels(const std::wstring& path) {
    PinnedRasterData out;
    if (path.empty()) {
        out.error = S::IsChinese() ? L"\u56FE\u50CF\u8DEF\u5F84\u4E3A\u7A7A\u3002" : L"Image path is empty.";
        return out;
    }

    ScopedGdiplusSessionLocal gdiplus;
    std::wstring loadErr;
    std::unique_ptr<Gdiplus::Bitmap> bmp(ImageCodec::LoadBitmapFromFile(path, &loadErr));
    if (!bmp) {
        out.error = loadErr.empty()
            ? (S::IsChinese() ? L"\u65E0\u6CD5\u89E3\u7801\u8BE5\u56FE\u50CF\u6587\u4EF6\u3002" : L"Failed to decode image file.")
            : loadErr;
        return out;
    }
    if (!CopyGdiplusBitmapToPixels(*bmp, out)) {
        out.width = 0;
        out.height = 0;
        out.pixelsTopDown.clear();
        out.error = S::IsChinese() ? L"\u8BFB\u53D6\u56FE\u50CF\u50CF\u7D20\u5931\u8D25\u3002" : L"Failed to read decoded image pixels.";
    }
    return out;
}

PinnedRasterData RenderTextCardPixels(const std::wstring& text, UINT dpi) {
    PinnedRasterData out;
    if (text.empty()) return out;

    ScopedGdiplusSessionLocal gdiplus;
    if (!gdiplus.ok) return out;

    const UINT safeDpi = dpi == 0 ? 96u : dpi;
    auto Spx = [safeDpi](int px) { return MulDiv(px, static_cast<int>(safeDpi), 96); };

    std::wstring bounded = text;
    if (bounded.size() > 3500) {
        bounded.resize(3500);
        bounded += L"\n...";
    }

    const int maxW = (std::max)(260, Spx(520));
    const int minW = (std::max)(180, Spx(240));
    const int maxH = (std::max)(120, Spx(460));
    const int padX = Spx(16);
    const int padY = Spx(14);
    const Gdiplus::REAL fontSize = static_cast<Gdiplus::REAL>((std::max)(13, Spx(14)));

    {
        Gdiplus::FontFamily segoe(L"Segoe UI");
        const Gdiplus::FontFamily* family = segoe.IsAvailable() ? &segoe : Gdiplus::FontFamily::GenericSansSerif();
        Gdiplus::Font font(family, fontSize, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat fmt;
        fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisWord);

        Gdiplus::Bitmap probe(1, 1, PixelFormat32bppARGB);
        Gdiplus::Graphics probeG(&probe);
        probeG.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);

        Gdiplus::RectF layoutRect(0.0f, 0.0f, static_cast<Gdiplus::REAL>(maxW - padX * 2), static_cast<Gdiplus::REAL>(maxH - padY * 2));
        Gdiplus::RectF measured;
        probeG.MeasureString(bounded.c_str(), -1, &font, layoutRect, &fmt, &measured);

        const int cardW = (std::clamp)(static_cast<int>(std::ceil(measured.Width)) + padX * 2 + 4, minW, maxW);
        const int cardH = (std::clamp)(static_cast<int>(std::ceil(measured.Height)) + padY * 2 + 4, Spx(64), maxH);

        Gdiplus::Bitmap card(cardW, cardH, PixelFormat32bppARGB);
        Gdiplus::Graphics g(&card);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
        g.Clear(Gdiplus::Color(248, 24, 24, 27));

        Gdiplus::Pen border(Gdiplus::Color(255, 63, 63, 70), 1.0f);
        g.DrawRectangle(&border, 0.5f, 0.5f, static_cast<Gdiplus::REAL>(cardW - 1), static_cast<Gdiplus::REAL>(cardH - 1));

        Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 244, 244, 245));
        Gdiplus::RectF drawRect(
            static_cast<Gdiplus::REAL>(padX),
            static_cast<Gdiplus::REAL>(padY),
            static_cast<Gdiplus::REAL>(cardW - padX * 2),
            static_cast<Gdiplus::REAL>(cardH - padY * 2));
        g.DrawString(bounded.c_str(), -1, &font, drawRect, &fmt, &textBrush);

        CopyGdiplusBitmapToPixels(card, out);
    }
    return out;
}

ClipboardPinInput ReadClipboardForPin(HWND owner, UINT dpi) {
    ClipboardPinInput result;
    ScopedGdiplusSessionLocal gdiplus;
    if (!OpenClipboard(owner)) return result;

    const UINT pngFmt = RegisterClipboardFormatW(L"PNG");
    if (pngFmt != 0 && IsClipboardFormatAvailable(pngFmt)) {
        HANDLE hData = GetClipboardData(pngFmt);
        if (hData) {
            const SIZE_T sz = GlobalSize(hData);
            const void* ptr = GlobalLock(hData);
            if (ptr && sz > 0 && sz <= 128u * 1024u * 1024u) {
                IStream* stream = SHCreateMemStream(static_cast<const BYTE*>(ptr), static_cast<UINT>(sz));
                GlobalUnlock(hData);
                if (stream) {
                    std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromStream(stream));
                    stream->Release();
                    if (bmp && bmp->GetLastStatus() == Gdiplus::Ok && CopyGdiplusBitmapToPixels(*bmp, result.raster)) {
                        result.kind = ClipboardPinKind::Pixels;
                        CloseClipboard();
                        return result;
                    }
                }
            } else if (ptr) {
                GlobalUnlock(hData);
            }
        }
    }

    const UINT dibFormats[] = { CF_DIBV5, CF_DIB };
    for (UINT fmt : dibFormats) {
        if (!IsClipboardFormatAvailable(fmt)) continue;
        HANDLE hData = GetClipboardData(fmt);
        if (!hData) continue;
        const SIZE_T sz = GlobalSize(hData);
        const void* ptr = GlobalLock(hData);
        if (ptr && sz > 0) {
            const bool ok = DecodeDibBytesToPixels(static_cast<const BYTE*>(ptr), sz, result.raster);
            GlobalUnlock(hData);
            if (ok) {
                result.kind = ClipboardPinKind::Pixels;
                CloseClipboard();
                return result;
            }
        } else if (ptr) {
            GlobalUnlock(hData);
        }
    }

    if (IsClipboardFormatAvailable(CF_BITMAP)) {
        HBITMAP hBmp = static_cast<HBITMAP>(GetClipboardData(CF_BITMAP));
        if (hBmp) {
            std::unique_ptr<Gdiplus::Bitmap> bmp(Gdiplus::Bitmap::FromHBITMAP(hBmp, nullptr));
            if (bmp && bmp->GetLastStatus() == Gdiplus::Ok && CopyGdiplusBitmapToPixels(*bmp, result.raster)) {
                result.kind = ClipboardPinKind::Pixels;
                CloseClipboard();
                return result;
            }
        }
    }

    if (IsClipboardFormatAvailable(CF_HDROP)) {
        HDROP hDrop = static_cast<HDROP>(GetClipboardData(CF_HDROP));
        if (hDrop) {
            const UINT count = DragQueryFileW(hDrop, 0xFFFFFFFF, nullptr, 0);
            for (UINT i = 0; i < count; ++i) {
                const UINT len = DragQueryFileW(hDrop, i, nullptr, 0);
                if (len == 0 || len > 32767) continue;
                std::wstring path(len + 1, L'\0');
                const UINT copied = DragQueryFileW(hDrop, i, path.data(), len + 1);
                if (copied > 0) {
                    path.resize(copied);
                    if (IsSupportedPinImageFileExtension(path)) {
                        result.filePaths.push_back(std::move(path));
                    }
                }
            }
            if (!result.filePaths.empty()) {
                result.kind = ClipboardPinKind::FilePaths;
                CloseClipboard();
                return result;
            }
        }
    }

    if (IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        HANDLE hText = GetClipboardData(CF_UNICODETEXT);
        if (hText) {
            const wchar_t* ptr = static_cast<const wchar_t*>(GlobalLock(hText));
            if (ptr && *ptr != L'\0') {
                std::wstring text(ptr);
                GlobalUnlock(hText);
                result.raster = RenderTextCardPixels(text, dpi);
                if (!result.raster.pixelsTopDown.empty()) {
                    result.kind = ClipboardPinKind::TextCard;
                    CloseClipboard();
                    return result;
                }
            } else if (ptr) {
                GlobalUnlock(hText);
            }
        }
    }

    CloseClipboard();
    return result;
}
