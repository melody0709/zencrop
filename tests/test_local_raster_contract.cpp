#include "ocr/LocalRaster.h"
#include "ocr/OcrTextGeometry.h"
#include "ocr/OcrUtils.h"
#include "ocr/ScreenshotTableLatexService.h"
#include "ocr/QrCodeDetector.h"
#include "ocr/AutoRedactDetector.h"

#include <gdiplus.h>

#include <cstdlib>
#include <iostream>

namespace {

[[noreturn]] void Fail(const char* message) {
    std::cerr << "FAIL: " << message << '\n';
    std::exit(1);
}

void Expect(bool condition, const char* message) {
    if (!condition) Fail(message);
}

HBITMAP CreateBitmap(int width, int height) {
    Gdiplus::Bitmap bitmap(width, height, PixelFormat32bppARGB);
    Gdiplus::Graphics graphics(&bitmap);
    graphics.Clear(Gdiplus::Color(255, 30, 60, 90));
    HBITMAP hBitmap = nullptr;
    if (bitmap.GetHBITMAP(Gdiplus::Color(255, 255, 255), &hBitmap) != Gdiplus::Ok) {
        return nullptr;
    }
    return hBitmap;
}

void ExpectDimensions(HBITMAP bitmap, int width, int height) {
    BITMAP info = {};
    Expect(GetObject(bitmap, sizeof(info), &info) == sizeof(info),
        "canonical bitmap dimensions unavailable");
    Expect(info.bmWidth == width && std::abs(info.bmHeight) == height,
        "canonical bitmap dimensions are incorrect");
}

} // namespace

int wmain() {
    Gdiplus::GdiplusStartupInput startupInput;
    ULONG_PTR token = 0;
    Expect(Gdiplus::GdiplusStartup(&token, &startupInput, nullptr) == Gdiplus::Ok,
        "GDI+ startup failed");

    {
        HBITMAP bitmap = CreateBitmap(5000, 1000);
        Expect(bitmap != nullptr, "failed to create edge-limit fixture");
        LocalRasterLimits limits;
        limits.maxPixelEdge = 4000;
        limits.maxMegapixels = 12;
        LocalRasterInfo info;
        std::wstring error;
        Expect(CanonicalizeLocalRaster(bitmap, limits, &info, &error),
            "edge-limited canonicalization failed");
        Expect(info.scaledDown && info.canonicalWidth == 4000 && info.canonicalHeight == 800,
            "max edge preserves aspect ratio");
        ExpectDimensions(bitmap, 4000, 800);
        DeleteObject(bitmap);
    }

    {
        HBITMAP bitmap = CreateBitmap(6000, 3000);
        Expect(bitmap != nullptr, "failed to create megapixel fixture");
        LocalRasterLimits limits;
        limits.maxPixelEdge = 0;
        limits.maxMegapixels = 12;
        LocalRasterInfo info;
        std::wstring error;
        Expect(CanonicalizeLocalRaster(bitmap, limits, &info, &error),
            "megapixel-limited canonicalization failed");
        const long long pixels = static_cast<long long>(info.canonicalWidth) *
            info.canonicalHeight;
        Expect(info.scaledDown && pixels <= 12000000LL,
            "max megapixels limits the canonical raster");
        Expect(info.canonicalWidth * 3000 == info.canonicalHeight * 6000,
            "megapixel limit preserves the source aspect ratio");
        DeleteObject(bitmap);
    }

    {
        HBITMAP bitmap = CreateBitmap(200, 100);
        Expect(bitmap != nullptr, "failed to create no-upscale fixture");
        LocalRasterLimits limits;
        LocalRasterInfo info;
        std::wstring error;
        Expect(CanonicalizeLocalRaster(bitmap, limits, &info, &error),
            "small canonicalization failed");
        Expect(!info.scaledDown && info.canonicalWidth == 200 && info.canonicalHeight == 100,
            "canonical raster limits never upscale an image");
        ExpectDimensions(bitmap, 200, 100);
        DeleteObject(bitmap);
    }

    {
        auto* bitmap = new Gdiplus::Bitmap(1, 1, PixelFormat32bppARGB);
        Expect(bitmap->GetLastStatus() == Gdiplus::Ok,
            "failed to create transparent canonicalization fixture");
        Expect(bitmap->SetPixel(0, 0, Gdiplus::Color(128, 255, 0, 0)) == Gdiplus::Ok,
            "failed to set transparent canonicalization pixel");
        LocalRasterLimits limits;
        LocalRasterInfo info;
        std::wstring error;
        Expect(CanonicalizeLocalRaster(bitmap, limits, &info, &error),
            "transparent canonicalization failed");
        Gdiplus::Color pixel;
        Expect(bitmap->GetPixel(0, 0, &pixel) == Gdiplus::Ok,
            "failed to read canonicalized transparent pixel");
        Expect(pixel.GetAlpha() == 255 && pixel.GetRed() >= 250 &&
            pixel.GetGreen() >= 120 && pixel.GetBlue() >= 120,
            "canonical Local raster composites transparency onto white");
        delete bitmap;
    }

    // Phase 3.1: ScaleOcrOutputToOriginalRaster + OcrTextSelectionModel contracts.
    {
        OcrOutput out;
        out.success = true;
        out.rasterWidth = 400;
        out.rasterHeight = 200;
        out.bboxes.push_back({ 20, 10, 120, 30 });
        OcrLayoutBlock blk;
        blk.bbox = { 20, 10, 120, 30 };
        blk.polygon = { {20.0f, 10.0f}, {120.0f, 10.0f}, {120.0f, 30.0f}, {20.0f, 30.0f} };
        blk.content = L"Hello world";
        out.blocks.push_back(blk);

        OcrTextLineBox line;
        line.text = L"Hello world";
        line.bounds = { 20, 10, 120, 30 };
        line.exactWordBounds = true;
        line.words.push_back({ L"Hello", { 20, 10, 65, 30 } });
        line.words.push_back({ L"world", { 75, 10, 120, 30 } });
        out.textLines.push_back(line);

        ScaleOcrOutputToOriginalRaster(out, 800, 400, 400, 200);
        Expect(out.rasterWidth == 800 && out.rasterHeight == 400, "scaled raster dimensions restored");
        Expect(out.bboxes[0].left == 40 && out.bboxes[0].top == 20 &&
               out.bboxes[0].right == 240 && out.bboxes[0].bottom == 60, "bbox scaled 2x");
        Expect(out.blocks[0].bbox.right == 240 && out.blocks[0].polygon[2].x == 240.0f, "block polygon scaled 2x");
        Expect(out.textLines[0].words[1].bounds.left == 150 && out.textLines[0].words[1].bounds.right == 240,
            "word bbox scaled cleanly");

        // Multi-line selection + CJK/ASCII paragraph merging + line break toggle
        OcrTextSelectionModel model;
        OcrTextLineBox en1;
        en1.text = L"Open source";
        en1.bounds = { 10, 10, 210, 34 };
        en1.exactWordBounds = true;
        en1.words = { { L"Open", { 10, 10, 90, 34 } }, { L"source", { 100, 10, 210, 34 } } };

        OcrTextLineBox en2;
        en2.text = L"code iiiWWWW";
        en2.bounds = { 10, 40, 250, 64 };
        en2.exactWordBounds = false;

        OcrTextLineBox zh1;
        zh1.text = L"\u4e2d\u6587\u6d4b\u8bd5";
        zh1.bounds = { 10, 74, 170, 98 };
        zh1.exactWordBounds = false;

        OcrTextLineBox zh2;
        zh2.text = L"\u7ee7\u7eed\u6587\u672c";
        zh2.bounds = { 10, 104, 170, 128 };
        zh2.exactWordBounds = false;

        model.SetLines({ en1, en2, zh1, zh2 }, 400, 200);
        Expect(model.IsPointOverText(50, 20) && !model.IsPointOverText(350, 180),
            "hit detection over text line");

        model.DoubleClickAt(40, 20);
        Expect(model.HasSelection() && model.GetSelectedText(true) == L"Open",
            "double-click exact word selects Open");

        model.TripleClickAt(150, 50);
        Expect(model.GetSelectedText(true) == L"code iiiWWWW",
            "triple-click imprecise line selects full line");
        const auto hl = model.GetSelectionHighlightRects();
        Expect(hl.size() == 1 && hl[0].left == 10 && hl[0].right == 250,
            "full-line highlight clamps cleanly to line bounds");

        // Near-full-line drag tolerance snaps cleanly and keeps inside line bounds
        model.BeginDrag(22, 85, false);
        model.UpdateDrag(162, 85);
        model.EndDrag();
        const auto nearFullHl = model.GetSelectionHighlightRects();
        Expect(!nearFullHl.empty() && nearFullHl[0].left >= 10 && nearFullHl[0].right <= 170,
            "imprecise drag highlight never escapes line bounds");

        model.SelectAll();
        Expect(model.GetSelectedText(true) ==
            L"Open source\r\ncode iiiWWWW\r\n\u4e2d\u6587\u6d4b\u8bd5\r\n\u7ee7\u7eed\u6587\u672c",
            "SelectAll preserveLineBreaks joins CRLF");
        Expect(model.GetSelectedText(false) ==
            L"Open source code iiiWWWW\u4e2d\u6587\u6d4b\u8bd5\u7ee7\u7eed\u6587\u672c",
            "merge paragraphs adds space for ASCII wraps and omits for CJK");
    }

    // Phase 3.2: Table clustering, LaTeX normalization & CF_HTML builder.
    {
        std::vector<OcrTextLineBox> tblLines;
        {
            OcrTextLineBox r1;
            r1.text = L"Name Value";
            r1.bounds = { 10, 10, 200, 30 };
            r1.exactWordBounds = true;
            r1.words = { { L"Name", { 10, 10, 60, 30 } }, { L"Value", { 130, 10, 200, 30 } } };
            tblLines.push_back(r1);
        }
        {
            OcrTextLineBox r2;
            r2.text = L"Alpha 42";
            r2.bounds = { 10, 42, 200, 62 };
            r2.exactWordBounds = true;
            r2.words = { { L"Alpha", { 10, 42, 70, 62 } }, { L"42", { 132, 42, 160, 62 } } };
            tblLines.push_back(r2);
        }
        const TableClusterResult tbl = ClusterTextLinesToTable(tblLines);
        Expect(tbl.rows == 2 && tbl.cols == 2, "table clustering forms 2x2 grid");
        Expect(tbl.tsv.find(L"Name\tValue") != std::wstring::npos &&
               tbl.tsv.find(L"Alpha\t42") != std::wstring::npos, "table TSV contains rows");
        Expect(tbl.markdown.find(L"| Name | Value |") != std::wstring::npos, "table markdown header formatted");
        Expect(tbl.html.find(L"<table>") != std::wstring::npos &&
               tbl.html.find(L"<td>Alpha</td>") != std::wstring::npos, "table HTML generated");

        const std::string cfHtml = BuildClipboardHtmlFragmentUtf8(tbl.html);
        Expect(cfHtml.find("Version:0.9") != std::string::npos &&
               cfHtml.find("<!--StartFragment-->") != std::string::npos &&
               cfHtml.find("<table>") != std::string::npos,
            "CF_HTML fragment carries Version:0.9 header and fragment markers");

        const LatexFormatResult lf1 = FormatLatexResult(L"```latex\n$$E = mc^2$$\n```");
        Expect(lf1.rawTex == L"E = mc^2" &&
               lf1.inlineDollar == L"$E = mc^2$" &&
               lf1.blockDollar == L"$$\nE = mc^2\n$$",
            "FormatLatexResult strips markdown fences and delimiters");
        const LatexFormatResult lf2 = FormatLatexResult(L"\\[ a^2 + b^2 = c^2 \\]");
        Expect(lf2.rawTex == L"a^2 + b^2 = c^2", "FormatLatexResult unwraps \\[ ... \\]");
    }

    // Phase 3.3 & 4: Safe URL validation & PII AutoRedact detector.
    {
        Expect(IsSafeHttpUrl(L"https://example.com/a?b=1") &&
               IsSafeHttpUrl(L"http://localhost:8080") &&
               !IsSafeHttpUrl(L"javascript:alert(1)") &&
               !IsSafeHttpUrl(L"file:///C:/Windows/win.ini") &&
               !IsSafeHttpUrl(L"cmd://calc"),
            "IsSafeHttpUrl accepts http(s) and rejects dangerous schemes");

        OcrTextLineBox piiLine;
        piiLine.text = L"Tel: 13812345678 Mail: a@b.com";
        piiLine.bounds = { 100, 100, 420, 124 };
        piiLine.exactWordBounds = false;

        const auto matched = DetectPiiInOcrLines({ piiLine }, 800, 600, 6, false);
        Expect(matched.size() >= 2, "PII regex detects both phone and email");
        for (const auto& c : matched) {
            Expect(c.bounds.left >= 0 && c.bounds.right <= 800 &&
                   c.bounds.top <= piiLine.bounds.top && c.bounds.bottom >= piiLine.bounds.bottom,
                "PII safe-margin bounds clamp within image and pad source box");
        }
        const auto wholeLine = DetectPiiInOcrLines({ piiLine }, 800, 600, 6, true);
        Expect(!wholeLine.empty() && wholeLine[0].bounds.left == piiLine.bounds.left &&
               wholeLine[0].bounds.right == piiLine.bounds.right,
            "wholeLineFallback mode expands redaction to full line rect");
    }

    Gdiplus::GdiplusShutdown(token);
    std::cout << "Local raster contract passed\n";
    return 0;
}
