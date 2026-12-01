// Contract tests for AutoMosaic detection, perceptual clustering, interactive
// candidate controller, Pin transfer, and SolidFill mosaic rendering.

#include "AutoRedactDetector.h"
#include "AutoMosaicSessionController.h"
#include "AnnotationEditController.h"
#include "ScreenshotAnnotationLegacy.h"
#include "ScreenshotImageUtils.h"
#include "ScreenshotTypes.h"
#include "annotation/AnnotationHistory.h"
#include "annotation/AnnotationLegacyDocument.h"
#include "annotation/AnnotationModel.h"
#include "editor/ScreenshotEditorState.h"

#include <gdiplus.h>
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

static int g_fail = 0;

static void Expect(bool cond, const char* name) {
    if (!cond) {
        std::cerr << "FAIL " << name << "\n";
        ++g_fail;
    } else {
        std::cout << "PASS " << name << "\n";
    }
}

static OcrTextLineBox MakeLine(int left, int top, int right, int bottom, const std::wstring& text) {
    OcrTextLineBox line;
    line.bounds = { left, top, right, bottom };
    line.text = text;
    if (!text.empty()) {
        const int totalW = (std::max)(1, right - left);
        const int n = static_cast<int>(text.size());
        line.words.reserve(n);
        for (int i = 0; i < n; ++i) {
            const int x0 = left + (totalW * i) / n;
            const int x1 = left + (totalW * (i + 1)) / n;
            OcrWordBox wb;
            wb.text = text.substr(i, 1);
            wb.bounds = RECT{ x0, top, (std::max)(x0 + 1, x1), bottom };
            line.words.push_back(std::move(wb));
        }
        line.exactWordBounds = true;
    }
    return line;
}

static DWORD Bgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
    return (static_cast<DWORD>(a) << 24) |
        (static_cast<DWORD>(r) << 16) |
        (static_cast<DWORD>(g) << 8) |
        static_cast<DWORD>(b);
}

static void FillRectPixels(
    std::vector<DWORD>& pixels,
    int imgW,
    int imgH,
    const RECT& rc,
    DWORD color) {
    const int x0 = (std::max)(0, static_cast<int>(rc.left));
    const int y0 = (std::max)(0, static_cast<int>(rc.top));
    const int x1 = (std::min)(imgW, static_cast<int>(rc.right));
    const int y1 = (std::min)(imgH, static_cast<int>(rc.bottom));
    for (int y = y0; y < y1; ++y) {
        DWORD* row = pixels.data() + static_cast<size_t>(y) * imgW;
        for (int x = x0; x < x1; ++x) {
            row[x] = color;
        }
    }
}

int main() {
    Gdiplus::GdiplusStartupInput gdiInput;
    ULONG_PTR gdiToken = 0;
    Gdiplus::GdiplusStartup(&gdiToken, &gdiInput, nullptr);

    // 1. Category policy & punctuation normalization.
    {
        Expect(!AutoRedactKindDefaultEnabled(AutoRedactKind::Text), "text default off");
        Expect(!AutoRedactKindDefaultEnabled(AutoRedactKind::Number), "number default off");
        Expect(!AutoRedactKindDefaultEnabled(AutoRedactKind::Button), "button default off");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::Phone), "phone default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::Email), "email default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::IpAddress), "ip default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::Url), "url default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::Nickname), "nickname default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::Avatar), "avatar default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::QrCode), "qr default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::IdCard), "idcard default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::BankCard), "bankcard default on");
        Expect(AutoRedactKindDefaultEnabled(AutoRedactKind::TokenKey), "token default on");
        Expect(AutoRedactKindIsHighPriorityGroup(AutoRedactKind::Phone), "phone high priority");
        Expect(!AutoRedactKindIsHighPriorityGroup(AutoRedactKind::Text), "text not high priority");
        Expect(NormalizeAutoRedactPunctuation(L"\xFF08\x5F20\x4E09\xFF09") == L"(\x5F20\x4E09)",
            "full-width parentheses normalized");
    }

    // 2. Perceptual DCT hash & Hamming clustering thresholds.
    {
        const int w = 64;
        const int h = 64;
        std::vector<DWORD> imgA(static_cast<size_t>(w) * h, Bgra(240, 240, 240));
        std::vector<DWORD> imgB(static_cast<size_t>(w) * h, Bgra(236, 238, 240));
        std::vector<DWORD> imgC(static_cast<size_t>(w) * h, Bgra(240, 240, 240));

        FillRectPixels(imgA, w, h, { 8, 8, 56, 32 }, Bgra(30, 90, 200));
        FillRectPixels(imgB, w, h, { 8, 8, 56, 32 }, Bgra(34, 92, 198));
        FillRectPixels(imgC, w, h, { 8, 32, 56, 56 }, Bgra(200, 40, 40));

        std::array<uint8_t, 64> hA{}, hB{}, hC{};
        Expect(ComputeDctPerceptualHash64(imgA.data(), w, h, { 0, 0, w, h }, hA), "hash A ok");
        Expect(ComputeDctPerceptualHash64(imgB.data(), w, h, { 0, 0, w, h }, hB), "hash B ok");
        Expect(ComputeDctPerceptualHash64(imgC.data(), w, h, { 0, 0, w, h }, hC), "hash C ok");
        Expect(HammingDistance64(hA, hB) < 13, "near-identical avatar hamming < 13");
        Expect(HammingDistance64(hA, hC) >= 13, "flipped avatar hamming >= 13");
    }

    // 3. Multimodal PII rules + non-overlapping priority.
    {
        std::vector<OcrTextLineBox> lines;
        lines.push_back(MakeLine(10, 10, 610, 34, L"Tel 13812345678 Mail user@example.com"));
        lines.push_back(MakeLine(10, 44, 610, 68, L"Site https://zencrop.example.com/api IP 10.20.30.40"));
        lines.push_back(MakeLine(10, 78, 610, 102, L"ID 11010519491231002X Card 6222021001112223334"));
        lines.push_back(MakeLine(10, 112, 610, 136, L"Key sk-abcdefghijklmnopqrstuvwx"));
        lines.push_back(MakeLine(10, 146, 300, 170, L"Plain caption 42"));

        const auto items = DetectPiiInOcrLines(lines, 800, 300, 4, false);
        auto hasKind = [&](AutoRedactKind k) {
            return std::any_of(items.begin(), items.end(), [&](const AutoRedactCandidate& c) {
                return c.kind == k;
            });
        };
        Expect(hasKind(AutoRedactKind::Phone), "pii phone detected");
        Expect(hasKind(AutoRedactKind::Email), "pii email detected");
        Expect(hasKind(AutoRedactKind::Url), "pii url detected");
        Expect(hasKind(AutoRedactKind::IpAddress), "pii ip detected");
        Expect(hasKind(AutoRedactKind::IdCard), "pii idcard detected");
        Expect(hasKind(AutoRedactKind::BankCard), "pii bankcard detected");
        Expect(hasKind(AutoRedactKind::TokenKey), "pii token detected");
        Expect(hasKind(AutoRedactKind::Text), "plain text candidate detected");
    }

    // 4. Avatar clustering + Avatar->Nickname promotion + QR merge.
    {
        const int w = 320;
        const int h = 240;
        std::vector<DWORD> img(static_cast<size_t>(w) * h, Bgra(248, 248, 248));
        auto drawAvatar = [&](int ox, int oy) {
            const int r = 21;
            const int cx = ox + 22;
            const int cy = oy + 22;
            for (int y = oy; y < oy + 44; ++y) {
                for (int x = ox; x < ox + 44; ++x) {
                    const int dx = x - cx;
                    const int dy = y - cy;
                    if (dx * dx + dy * dy <= r * r) {
                        const uint8_t shadeR = static_cast<uint8_t>(40 + ((x - ox) * 180) / 44);
                        const uint8_t shadeG = static_cast<uint8_t>(60 + ((y - oy) * 160) / 44);
                        const uint8_t shadeB = static_cast<uint8_t>(110 + (((x + y) - (ox + oy)) * 120) / 88);
                        img[static_cast<size_t>(y) * w + x] = Bgra(shadeR, shadeG, shadeB);
                    }
                }
            }
        };
        drawAvatar(20, 20);
        drawAvatar(20, 90);

        const auto visual = DetectVisualRedactRegions(img.data(), w, h);
        bool hasAvatar = false;
        for (const auto& v : visual) {
            if (v.kind == AutoRedactKind::Avatar) hasAvatar = true;
        }
        Expect(hasAvatar, "textured circular avatar detected");
        std::vector<OcrTextLineBox> lines;
        lines.push_back(MakeLine(72, 26, 170, 50, L"Alice"));
        lines.push_back(MakeLine(72, 96, 170, 120, L"Alice"));
        lines.push_back(MakeLine(200, 160, 270, 230, L"qr-code"));

        const std::vector<RECT> qrs = { RECT{ 198, 158, 272, 232 } };
        const auto built = BuildAutoRedactObjects(lines, visual, qrs, w, h, 4, false);

        int nickGroup1 = -1;
        int nickGroup2 = -1;
        bool hasQr = false;
        for (const auto& c : built) {
            if (c.kind == AutoRedactKind::Nickname && c.bounds.top < 70) nickGroup1 = c.groupId;
            if (c.kind == AutoRedactKind::Nickname && c.bounds.top >= 70) nickGroup2 = c.groupId;
            if (c.kind == AutoRedactKind::QrCode) hasQr = true;
        }
        Expect(nickGroup1 > 0 && nickGroup1 == nickGroup2, "repeated nickname shares group id");
        Expect(hasQr, "qr region present after merge");
    }

    // 5. Controller interactive toggle, sync/unsync, marquee, Pin handoff, and SolidFill draw.
    {
        ScreenshotAnnotationModel doc;
        AnnotationHistory history;
        ScreenshotEditorState editor;
        ScreenshotEditorSelectTool(editor, ScreenshotToolbarCommand::ToolAutoMosaic);
        editor.effectStyle.mosaicMode = 2; // SolidFill
        editor.effectStyle.mosaicSolidColor = static_cast<uint32_t>(RGB(12, 34, 56));
        editor.effectStyle.blurStrength = 14;
        editor.effectStyle.autoProcessPrivacyMosaic = true;

        AutoMosaicSessionController ctrl;
        const RECT crop = { 0, 0, 400, 300 };
        const uint64_t gen = ctrl.BeginScan(crop);

        AutoRedactOverlayResult res;
        res.generation = gen;
        res.sourceRect = crop;
        res.autoProcessPrivacyMosaic = true;

        AutoRedactCandidate cPhone;
        cPhone.kind = AutoRedactKind::Phone;
        cPhone.groupId = 10;
        cPhone.autoEnabled = true;
        cPhone.bounds = { 20, 20, 120, 44 };
        cPhone.fullLineBounds = cPhone.bounds;

        AutoRedactCandidate cText1;
        cText1.kind = AutoRedactKind::Text;
        cText1.groupId = 20;
        cText1.bounds = { 20, 70, 120, 94 };
        cText1.fullLineBounds = cText1.bounds;

        AutoRedactCandidate cText2 = cText1;
        cText2.bounds = { 20, 110, 120, 134 };
        cText2.fullLineBounds = cText2.bounds;

        res.candidates = { cPhone, cText1, cText2 };
        const size_t initialOn = ctrl.DeliverResult(gen, res, doc, history, editor);
        Expect(initialOn == 1, "only phone auto-enabled on delivery");
        Expect(doc.count() == 1, "doc has 1 synced mosaic annotation");

        bool docChanged = false;
        Expect(ctrl.OnLeftButtonDown({ 50, 80 }, /*sync*/ true, doc, history, editor, docChanged),
            "click inactive text toggles");
        Expect(docChanged && doc.count() == 3, "sync click enables both matching group texts");

        docChanged = false;
        Expect(ctrl.OnLeftButtonDown({ 50, 80 }, /*sync*/ false, doc, history, editor, docChanged),
            "unsync click toggles single region");
        Expect(docChanged && doc.count() == 2, "unsync click disables only clicked region");

        // Verify undo reconciles controller state cleanly.
        Expect(history.applyUndoRedo(false, doc, editor), "undo after toggle");
        ctrl.ReconcileWithDocument(doc);
        Expect(ctrl.Regions()[1].enabled && ctrl.Regions()[2].enabled, "reconcile restores enabled state");

        // Verify Pin transfer keeps state & synced IDs.
        std::vector<AutoRedactCandidate> exported;
        RECT exportedRect{};
        bool exportedDone = false;
        ctrl.ExportState(exported, exportedRect, exportedDone);
        AutoMosaicSessionController pinCtrl;
        pinCtrl.ImportTransferredState(exported, exportedRect, exportedDone, doc, POINT{ 0, 0 }, false);
        Expect(pinCtrl.HasIncompleteTextScan(), "pin transfer preserves incomplete text scan status");
        Expect(pinCtrl.IsScanCompleted() && pinCtrl.Regions().size() == 3, "pin transfer preserves regions");
        Expect(!pinCtrl.Regions()[0].syncedAnnotationId.empty(), "pin transfer relinks annotation id");

        // Verify SolidFill rendering writes exact solid RGB color cleanly.
        const int sw = 64;
        const int sh = 64;
        std::vector<DWORD> pixels(static_cast<size_t>(sw) * sh, Bgra(255, 255, 255));
        ScreenshotDrawMosaicAnnotationLocal(
            pixels.data(),
            sw,
            sh,
            nullptr,
            10,
            2,
            2,
            10,
            POINT{ 10, 10 },
            POINT{ 40, 40 },
            nullptr,
            0,
            0.0,
            RECT{ 0, 0, sw, sh },
            RGB(12, 34, 56));
        const DWORD centerPx = pixels[25u * sw + 25u];
        Expect((centerPx & 0x00FFFFFFu) == ((12u << 16) | (34u << 8) | 56u), "solid fill renders exact color");

        // Verify autoProcessPrivacyMosaic=false skips initial auto-redaction.
        ScreenshotAnnotationModel docOff;
        AnnotationHistory histOff;
        AutoMosaicSessionController ctrlOff;
        const uint64_t genOff = ctrlOff.BeginScan(crop);
        AutoRedactOverlayResult resOff = res;
        resOff.generation = genOff;
        resOff.autoProcessPrivacyMosaic = false;
        const size_t initialOff = ctrlOff.DeliverResult(genOff, resOff, docOff, histOff, editor);
        Expect(initialOff == 0 && docOff.empty(), "auto-process toggle false creates no initial mosaic");

        // 6. Verify ScanAnimationItem state seeding & deterministic frame advancement.
        AutoMosaicSessionController animCtrl;
        const uint64_t animGen = animCtrl.BeginScan(RECT{ 0, 0, 800, 500 }, 96);
        Expect(animCtrl.IsScanInProgress(), "scan animation active after BeginScan");
        Expect(animCtrl.ScanStars().size() >= 4 && animCtrl.ScanStars().size() <= 80,
            "scan animation star count clamped in [4, 80]");
        const ULONGLONG t0 = GetTickCount64();
        Expect(animCtrl.TickScanAnimation(t0 + 16), "scan animation ticks while in progress");
        Expect(animCtrl.ScanProgress() > 0.0 && animCtrl.SpinnerDegrees() > 0.0,
            "scan beam progress and spinner angle advance on tick");
        AutoRedactOverlayResult animRes;
        animRes.generation = animGen;
        animRes.sourceRect = RECT{ 0, 0, 800, 500 };
        ScreenshotAnnotationModel animDoc;
        AnnotationHistory animHist;
        animCtrl.DeliverResult(animGen, animRes, animDoc, animHist, editor);
        Expect(!animCtrl.IsScanInProgress() && animCtrl.IsScanCompleted(),
            "scan animation stops upon result delivery");
        Expect(!animCtrl.TickScanAnimation(t0 + 32), "tick returns false after completion");

        // 6b. Early OCR completion holds pending result briefly so scan beam sweeps cleanly to 1.0.
        AutoMosaicSessionController sweepCtrl;
        ScreenshotAnnotationModel sweepDoc;
        AnnotationHistory sweepHist;
        const RECT sweepCrop{ 0, 0, 800, 500 };
        const ULONGLONG st0 = GetTickCount64();
        const uint64_t sGen = sweepCtrl.BeginScan(sweepCrop, 96);
        AutoRedactOverlayResult sRes = res;
        sRes.generation = sGen;
        sRes.sourceRect = sweepCrop;
        size_t sCreated = 0;
        const bool immediateCommit = sweepCtrl.QueueOrDeliverResult(
            sGen, sRes, sweepDoc, sweepHist, editor, sCreated, st0 + 120);
        Expect(!immediateCommit && sweepCtrl.HasPendingResult() && sweepCtrl.IsScanInProgress(),
            "early OCR completion holds result for graceful sweep");
        bool committedOnTick = false;
        size_t tickCreated = 0;
        const bool stillGoing = sweepCtrl.TickScanAnimationAndCommit(
            sweepDoc, sweepHist, editor, committedOnTick, tickCreated, st0 + 320);
        Expect(stillGoing && !committedOnTick && sweepCtrl.ScanProgress() > 0.0,
            "graceful sweep keeps advancing mid-animation");
        const bool stillGoingEnd = sweepCtrl.TickScanAnimationAndCommit(
            sweepDoc, sweepHist, editor, committedOnTick, tickCreated, st0 + 1200);
        Expect(!stillGoingEnd && committedOnTick && tickCreated == 1 && !sweepCtrl.HasPendingResult() &&
            sweepCtrl.IsScanCompleted() && sweepDoc.count() == 1,
            "pending auto-redact commits deterministically when sweep reaches 1.0");
    }

    // 7. Area-averaged mosaic, padded Gaussian blur context, and freehand stroke alignment.
    {
        // Thin 2px dark stroke offset at x=2..4 inside [0..8) block on pure white canvas:
        // corner pixel (0,0) is white, so area averaging must darken the tile (unlike corner sampling).
        const int mw = 32;
        const int mh = 16;
        std::vector<DWORD> thinImg(static_cast<size_t>(mw) * mh, Bgra(255, 255, 255));
        FillRectPixels(thinImg, mw, mh, RECT{ 2, 0, 4, 16 }, Bgra(0, 0, 0));
        ScreenshotDrawMosaicAnnotationLocal(
            thinImg.data(), mw, mh, nullptr,
            8, 0 /*Mosaic*/, 2 /*Rect*/, 12,
            POINT{ 0, 0 }, POINT{ 32, 16 }, nullptr, 0, 0.0,
            RECT{ 0, 0, mw, mh }, RGB(0, 0, 0));
        const DWORD tilePx = thinImg[1u * mw + 1u];
        const unsigned int tileR = (tilePx >> 16) & 0xFFu;
        Expect(tileR < 245u, "INTER_AREA mosaic captures offset thin stroke instead of blank white corner");

        // Padded Gaussian blur pulls context across boundary edges cleanly.
        const int bw = 48;
        const int bh = 32;
        std::vector<DWORD> blurImg(static_cast<size_t>(bw) * bh, Bgra(240, 240, 240));
        FillRectPixels(blurImg, bw, bh, RECT{ 0, 0, 12, bh }, Bgra(240, 20, 20));
        ScreenshotDrawMosaicAnnotationLocal(
            blurImg.data(), bw, bh, nullptr,
            6, 1 /*Blur*/, 2 /*Rect*/, 12,
            POINT{ 12, 4 }, POINT{ 36, 28 }, nullptr, 0, 0.0,
            RECT{ 0, 0, bw, bh }, RGB(0, 0, 0));
        const DWORD edgePx = blurImg[16u * bw + 13u];
        const unsigned int edgeR = (edgePx >> 16) & 0xFFu;
        const unsigned int edgeG = (edgePx >> 8) & 0xFFu;
        Expect(edgeR > edgeG + 10u, "padded Gaussian blur pulls adjacent red context across ROI edge");

        // Freehand mosaic & Gaussian blur modify only the stroke corridor.
        std::vector<DWORD> pathImg(static_cast<size_t>(bw) * bh, Bgra(245, 245, 245));
        FillRectPixels(pathImg, bw, bh, RECT{ 8, 13, 40, 16 }, Bgra(15, 15, 15));
        const POINT strokePts[2] = { POINT{ 10, 15 }, POINT{ 38, 15 } };
        ScreenshotDrawMosaicAnnotationLocal(
            pathImg.data(), bw, bh, nullptr,
            6, 0 /*Mosaic*/, 1 /*Path*/, 10,
            POINT{}, POINT{}, strokePts, 2, 0.0,
            RECT{ 0, 0, bw, bh }, RGB(0, 0, 0));
        const DWORD insideStroke = pathImg[15u * bw + 20u];
        const DWORD outsideStroke = pathImg[2u * bw + 2u];
        Expect(((insideStroke >> 16) & 0xFFu) > 20u && ((insideStroke >> 16) & 0xFFu) < 240u,
            "freehand area mosaic blends stroke tiles smoothly");
        Expect(outsideStroke == Bgra(245, 245, 245), "freehand mosaic preserves pixels outside stroke radius");

        // Grid alignment invariance: extending stroke does not shift already-rendered interior tiles.
        std::vector<DWORD> pathShort(static_cast<size_t>(bw) * bh, Bgra(245, 245, 245));
        FillRectPixels(pathShort, bw, bh, RECT{ 8, 13, 40, 16 }, Bgra(15, 15, 15));
        const POINT shortPts[2] = { POINT{ 10, 15 }, POINT{ 26, 15 } };
        ScreenshotDrawMosaicAnnotationLocal(
            pathShort.data(), bw, bh, nullptr,
            6, 0 /*Mosaic*/, 1 /*Path*/, 10,
            POINT{}, POINT{}, shortPts, 2, 0.0,
            RECT{ 0, 0, bw, bh }, RGB(0, 0, 0));
        Expect(pathShort[15u * bw + 20u] == insideStroke,
            "grid-aligned freehand mosaic eliminates tile shimmer on stroke extension");
    }

    // 8. Paragraph grouping, dark-mode shieldedRects suppression, and RFC URL trimming.
    {
        std::vector<OcrTextLineBox> lines;
        // Small header
        lines.push_back(MakeLine(80, 20, 260, 40, L"The Business Times"));
        // URL breadcrumb separated by middle dot + trailing text
        lines.push_back(MakeLine(80, 60, 560, 78, L"https://example.com/news \x00B7 Translate this page"));
        // Large 2-line headline (height 36, vertical gap 6)
        lines.push_back(MakeLine(80, 96, 620, 132, L"Headline Part One"));
        lines.push_back(MakeLine(80, 138, 420, 174, L"1080B valuation target"));
        // Small 2-line body paragraph below headline (height 20, font change prevents merge with headline)
        lines.push_back(MakeLine(80, 186, 680, 206, L"Oct 21, 2026 - First body sentence here"));
        lines.push_back(MakeLine(80, 214, 650, 234, L"Second body sentence wrapping under first."));

        const auto blocks = GroupOcrLinesIntoParagraphBlocks(lines, 800, 400);
        Expect(blocks.size() == 4, "paragraph grouping merges headline/body pairs without merging header or different sizes");

        const auto pii = DetectPiiInOcrLines(lines, 800, 400, 4, false);
        std::wstring foundUrl;
        int textBlockCount = 0;
        for (const auto& c : pii) {
            if (c.kind == AutoRedactKind::Url) foundUrl = c.matchedText;
            if (c.kind == AutoRedactKind::Text) ++textBlockCount;
        }
        Expect(foundUrl == L"https://example.com/news", "url regex stops before middle dot and Translate");
        Expect(textBlockCount == 4, "plain text emitted per paragraph block instead of fragmented lines");

        // Dark-mode capture with white glyph strokes inside a shielded text box + separate icon block.
        const int dw = 240;
        const int dh = 160;
        std::vector<DWORD> darkImg(static_cast<size_t>(dw) * dh, Bgra(28, 30, 34));
        // Synthetic white glyph-like rectangles inside text block [80..210, 20..52]
        for (int gx = 86; gx < 200; gx += 18) {
            FillRectPixels(darkImg, dw, dh, RECT{ gx, 26, gx + 12, 46 }, Bgra(235, 235, 235));
        }
        // Unshielded bordered badge at [20..56, 20..56]
        FillRectPixels(darkImg, dw, dh, RECT{ 20, 20, 56, 56 }, Bgra(220, 180, 40));

        const std::vector<RECT> shields = { RECT{ 80, 20, 210, 54 } };
        const auto cvShielded = DetectVisualRedactRegions(darkImg.data(), dw, dh, {}, shields);
        bool leakedInsideShield = false;
        bool keptUnshielded = false;
        for (const auto& c : cvShielded) {
            RECT inter{};
            if (IntersectRect(&inter, &c.bounds, &shields[0])) {
                leakedInsideShield = true;
            }
            if (c.bounds.left <= 30 && c.bounds.right >= 46) {
                keptUnshielded = true;
            }
        }
        Expect(!leakedInsideShield, "shieldedRects prevents dark-mode glyph fragmentation into CV boxes");
        Expect(keptUnshielded, "unshielded UI block still detected normally");
    }

    // 9. P1 separated phone regex, P1 deferred export during scan, P2 rescan ID/toggle preservation,
    //    P2 preview/cropped-export/rotated grid alignment, and anti-aliased stroke edges.
    {
        // 9a. Separated Chinese mobile formats match Phone (autoEnabled) and do not fall back to Number.
        std::vector<OcrTextLineBox> phoneLines;
        phoneLines.push_back(MakeLine(10, 10, 420, 32, L"Dash 138-1234-5678"));
        phoneLines.push_back(MakeLine(10, 42, 420, 64, L"Space 139 1234 5678"));
        phoneLines.push_back(MakeLine(10, 74, 420, 96, L"Intl +86 150-8765-4321"));
        const auto phonePii = DetectPiiInOcrLines(phoneLines, 500, 140, 4, false);
        int phoneMatches = 0;
        int numberMatches = 0;
        for (const auto& c : phonePii) {
            if (c.kind == AutoRedactKind::Phone && c.autoEnabled) ++phoneMatches;
            if (c.kind == AutoRedactKind::Number) ++numberMatches;
        }
        Expect(phoneMatches == 3 && numberMatches == 0,
            "separated Chinese phone numbers match default-enabled Phone instead of Number");

        // 9b. Rescan reuses syncedAnnotationId and preserves user toggle-off state without orphan layers.
        ScreenshotAnnotationModel rescanDoc;
        AnnotationHistory rescanHist;
        ScreenshotEditorState rescanEditor;
        ScreenshotEditorSelectTool(rescanEditor, ScreenshotToolbarCommand::ToolAutoMosaic);
        AutoMosaicSessionController rescanCtrl;
        const RECT rCrop = { 0, 0, 400, 300 };
        const uint64_t rg1 = rescanCtrl.BeginScan(rCrop, 96);
        AutoRedactOverlayResult rr1;
        rr1.generation = rg1;
        rr1.sourceRect = rCrop;
        rr1.autoProcessPrivacyMosaic = true;
        AutoRedactCandidate cP1;
        cP1.kind = AutoRedactKind::Phone;
        cP1.groupId = 1;
        cP1.autoEnabled = true;
        cP1.bounds = { 20, 20, 140, 44 };
        cP1.fullLineBounds = cP1.bounds;
        AutoRedactCandidate cE1;
        cE1.kind = AutoRedactKind::Email;
        cE1.groupId = 2;
        cE1.autoEnabled = true;
        cE1.bounds = { 20, 60, 200, 84 };
        cE1.fullLineBounds = cE1.bounds;
        rr1.candidates = { cP1, cE1 };
        rescanCtrl.DeliverResult(rg1, rr1, rescanDoc, rescanHist, rescanEditor);
        Expect(rescanDoc.count() == 2, "rescan initial scan commits 2 PII masks");
        const std::wstring phoneAnnId = rescanCtrl.Regions()[0].syncedAnnotationId;

        bool changed = false;
        rescanCtrl.OnLeftButtonDown({ 50, 70 }, false, rescanDoc, rescanHist, rescanEditor, changed);
        Expect(changed && rescanDoc.count() == 1 && !rescanCtrl.Regions()[1].enabled,
            "user disables second candidate cleanly");

        const uint64_t rg2 = rescanCtrl.BeginScan(rCrop, 96);
        AutoRedactOverlayResult rr2 = rr1;
        rr2.generation = rg2;
        OffsetRect(&rr2.candidates[0].bounds, 10, 0);
        rescanCtrl.DeliverResult(rg2, rr2, rescanDoc, rescanHist, rescanEditor);
        Expect(rescanDoc.count() == 1 &&
            rescanCtrl.Regions().size() == 2 &&
            rescanCtrl.Regions()[0].enabled &&
            rescanCtrl.Regions()[0].syncedAnnotationId == phoneAnnId &&
            !rescanCtrl.Regions()[1].enabled,
            "rescan reuses existing phone annotation ID and keeps email disabled without duplicate layer");

        const auto* updatedMask = rescanDoc.findById(phoneAnnId);
        Expect(updatedMask && updatedMask->start().x == 30 && updatedMask->end().x == 150,
            "rescan extends the reused mask over newly detected pixels");
        Expect(rescanHist.applyUndoRedo(false, rescanDoc, rescanEditor) &&
                rescanDoc.findById(phoneAnnId) && rescanDoc.findById(phoneAnnId)->end().x == 140,
            "undo restores the pre-rescan mask bounds");
        Expect(rescanHist.applyUndoRedo(true, rescanDoc, rescanEditor), "redo reapplies rescan mask bounds");
        rescanCtrl.ReconcileWithDocument(rescanDoc);
        rescanCtrl.OnLeftButtonDown({ 145, 30 }, false, rescanDoc, rescanHist, rescanEditor, changed);
        Expect(rescanDoc.empty(), "toggling off reused phone candidate leaves zero orphan masks");

        // 9c. Export queued while AutoMosaic scan is in-flight executes only after masks commit (and clears on cancel).
        AnnotationEditController editCtrl;
        editCtrl.InitializeBlank(RECT{ 0, 0, 320, 200 }, 96);
        int copyCalls = 0;
        int ocrCalls = 0;
        int toastCalls = 0;
        int cancelCalls = 0;
        AnnotationEditHostCallbacks editCb;
        editCb.onRequestCopy = [&]() { ++copyCalls; };
        editCb.onRequestInPlaceOcr = [&]() { ++ocrCalls; };
        editCb.onShowToast = [&](const std::wstring&) { ++toastCalls; };
        uint64_t activeScanGen = 0;
        editCb.onRequestAutoMosaicScan = [&](uint64_t generation, RECT, bool, int) {
            activeScanGen = generation;
            return true;
        };
        editCb.onCancelAutoMosaicScan = [&]() { ++cancelCalls; };
        editCtrl.SetCallbacks(std::move(editCb));

        Expect(editCtrl.ApplyToolbarCommand(ScreenshotToolbarCommand::ToolAutoMosaic, nullptr, POINT{}),
            "edit controller triggers auto mosaic scan");
        Expect(editCtrl.IsAutoMosaicScanning(), "edit controller reports active scan");
        editCtrl.ApplyToolbarCommand(ScreenshotToolbarCommand::Copy, nullptr, POINT{});
        Expect(copyCalls == 0 && editCtrl.HasPendingAutoMosaicExport(),
            "copy waits when auto-mosaic worker scan has not completed");

        AutoRedactOverlayResult scanOut;
        scanOut.generation = activeScanGen;
        scanOut.sourceRect = RECT{ 0, 0, 320, 200 };
        scanOut.textScanCompleted = true;
        scanOut.autoProcessPrivacyMosaic = true;
        scanOut.candidates = { cP1 };
        editCtrl.DeliverAutoMosaicResult(activeScanGen, scanOut);
        Expect(copyCalls == 1 && !editCtrl.HasPendingAutoMosaicExport() && editCtrl.Document().count() == 1,
            "queued copy runs automatically right after scan masks commit");

        // Cancelled worker result stops scanning without triggering copy.
        copyCalls = 0;
        Expect(editCtrl.RequestAutoMosaicScan(true) && editCtrl.IsAutoMosaicScanning(),
            "force rescan restarts scanning");
        editCtrl.ApplyToolbarCommand(ScreenshotToolbarCommand::Copy, nullptr, POINT{});
        Expect(copyCalls == 0 && editCtrl.HasPendingAutoMosaicExport(),
            "copy waits during second active scan");
        AutoRedactOverlayResult cancelOut;
        cancelOut.generation = activeScanGen;
        cancelOut.sourceRect = RECT{ 0, 0, 320, 200 };
        cancelOut.cancelled = true;
        editCtrl.DeliverAutoMosaicResult(cancelOut.generation, cancelOut);
        Expect(!editCtrl.IsAutoMosaicScanning() && !editCtrl.HasPendingAutoMosaicExport() && copyCalls == 0,
            "cancelled worker result clears spinner and pending export safely");
        (void)cancelCalls;

        Expect(editCtrl.ApplyToolbarCommand(ScreenshotToolbarCommand::ConfigAutoMosaicRun, nullptr, {}) &&
                editCtrl.IsAutoMosaicScanning(), "explicit auto redact restarts a scan from the toolbar");
        editCtrl.ApplyToolbarCommand(ScreenshotToolbarCommand::Copy, nullptr, {});
        const int toastsBeforeFailure = toastCalls;
        scanOut.generation = activeScanGen;
        scanOut.textScanCompleted = false;
        editCtrl.DeliverAutoMosaicResult(scanOut.generation, scanOut);
        Expect(copyCalls == 0 && !editCtrl.HasPendingAutoMosaicExport() && !editCtrl.IsAutoMosaicScanning() &&
                toastCalls == toastsBeforeFailure + 1 && editCtrl.Document().count() == 1,
            "incomplete OCR cancels queued copy, warns and keeps the detected mask");

        Expect(editCtrl.RequestAutoMosaicScan(true), "OCR request test starts a new scan");
        editCtrl.ApplyToolbarCommand(ScreenshotToolbarCommand::InPlaceOcr, nullptr, {});
        Expect(ocrCalls == 0 && editCtrl.HasPendingAutoMosaicExport(), "in-place OCR waits until auto redact finishes");
        scanOut.generation = activeScanGen;
        scanOut.textScanCompleted = true;
        editCtrl.DeliverAutoMosaicResult(scanOut.generation, scanOut);
        Expect(ocrCalls == 1 && !editCtrl.HasPendingAutoMosaicExport(), "in-place OCR resumes after successful text scan");

        // 9d. Shared grid origin: preview vs cropped non-multiple export match pixel-for-pixel (axis & rotated).
        const int fullW = 48;
        const int fullH = 48;
        const RECT cropBox = { 7, 5, 43, 41 }; // non-multiple of block=6
        const int cropW = cropBox.right - cropBox.left;
        const int cropH = cropBox.bottom - cropBox.top;
        const RECT annBoxScreen = { 11, 8, 35, 34 };
        const int block = 6;

        std::vector<DWORD> previewPx(static_cast<size_t>(fullW) * fullH);
        for (int y = 0; y < fullH; ++y) {
            for (int x = 0; x < fullW; ++x) {
                previewPx[static_cast<size_t>(y) * fullW + x] =
                    Bgra(static_cast<uint8_t>((x * 13 + y * 5) & 0xFF),
                         static_cast<uint8_t>((x * 7 + y * 19) & 0xFF),
                         static_cast<uint8_t>((x * 3 + y * 11) & 0xFF));
            }
        }
        std::vector<DWORD> exportPx(static_cast<size_t>(cropW) * cropH);
        for (int y = 0; y < cropH; ++y) {
            for (int x = 0; x < cropW; ++x) {
                exportPx[static_cast<size_t>(y) * cropW + x] =
                    previewPx[static_cast<size_t>(cropBox.top + y) * fullW + (cropBox.left + x)];
            }
        }

        std::vector<DWORD> previewAxis = previewPx;
        std::vector<DWORD> exportAxis = exportPx;
        ScreenshotDrawMosaicAnnotationLocal(
            previewAxis.data(), fullW, fullH, nullptr, block, 0, 2, 10,
            POINT{ annBoxScreen.left, annBoxScreen.top }, POINT{ annBoxScreen.right, annBoxScreen.bottom },
            nullptr, 0, 0.0, cropBox, RGB(0, 0, 0), POINT{ 0, 0 });
        ScreenshotDrawMosaicAnnotationLocal(
            exportAxis.data(), cropW, cropH, nullptr, block, 0, 2, 10,
            POINT{ annBoxScreen.left - cropBox.left, annBoxScreen.top - cropBox.top },
            POINT{ annBoxScreen.right - cropBox.left, annBoxScreen.bottom - cropBox.top },
            nullptr, 0, 0.0, RECT{ 0, 0, cropW, cropH }, RGB(0, 0, 0),
            POINT{ cropBox.left, cropBox.top });

        bool axisExactMatch = true;
        for (int y = 0; y < cropH && axisExactMatch; ++y) {
            for (int x = 0; x < cropW; ++x) {
                if (previewAxis[static_cast<size_t>(cropBox.top + y) * fullW + (cropBox.left + x)] !=
                    exportAxis[static_cast<size_t>(y) * cropW + x]) {
                    axisExactMatch = false;
                    break;
                }
            }
        }
        Expect(axisExactMatch, "non-multiple cropped export matches preview mosaic pixel-for-pixel");

        PinnedAnnotationSessionPayload payload;
        payload.mosaicGridOrigin = {cropBox.left, cropBox.top};
        payload.editorState.effectStyle.mosaicStrength = block;
        ScreenshotAnnotation maskAnnotation;
        maskAnnotation.type = ScreenshotToolbarCommand::ToolMosaic;
        maskAnnotation.pathMode = 2;
        maskAnnotation.start = {annBoxScreen.left - cropBox.left, annBoxScreen.top - cropBox.top};
        maskAnnotation.end = {annBoxScreen.right - cropBox.left, annBoxScreen.bottom - cropBox.top};
        ScreenshotAnnotationDocumentCreate(payload.document, maskAnnotation, payload.editorState);
        AnnotationEditController transferred;
        transferred.LoadFromPayload(std::move(payload), {0, 0, cropW, cropH});
        std::vector<DWORD> transferredPixels(exportPx.size());
        Expect(transferred.RenderComposite(transferredPixels.data(), cropW, cropH, exportPx.data(), false, 96, {}) &&
                transferredPixels == exportAxis, "transferred pin composite uses the original mosaic grid");
        const auto snapshot = transferred.CaptureRenderSnapshot();
        Expect(snapshot.Render(transferredPixels.data(), cropW, cropH, exportPx.data()) &&
                transferredPixels == exportAxis, "recording snapshot uses the same mosaic grid as screenshot export");

        auto renderRotatedDib = [](std::vector<DWORD>& buf, int w, int h, POINT s, POINT e, RECT clip, POINT gridOrig) {
            BITMAPINFO bmi = {};
            bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
            bmi.bmiHeader.biWidth = w;
            bmi.bmiHeader.biHeight = -h;
            bmi.bmiHeader.biPlanes = 1;
            bmi.bmiHeader.biBitCount = 32;
            bmi.bmiHeader.biCompression = BI_RGB;
            void* bits = nullptr;
            HDC screenDc = GetDC(nullptr);
            HDC memDc = CreateCompatibleDC(screenDc);
            ReleaseDC(nullptr, screenDc);
            HBITMAP dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
            HBITMAP old = static_cast<HBITMAP>(SelectObject(memDc, dib));
            std::copy(buf.begin(), buf.end(), static_cast<DWORD*>(bits));
            ScreenshotDrawMosaicAnnotationLocal(
                static_cast<DWORD*>(bits), w, h, memDc, 6, 0, 2, 10,
                s, e, nullptr, 0, 25.0, clip, RGB(0, 0, 0), gridOrig);
            GdiFlush();
            std::copy_n(static_cast<const DWORD*>(bits), buf.size(), buf.begin());
            SelectObject(memDc, old);
            DeleteObject(dib);
            DeleteDC(memDc);
        };
        std::vector<DWORD> previewRot = previewPx;
        std::vector<DWORD> exportRot = exportPx;
        renderRotatedDib(previewRot, fullW, fullH,
            POINT{ annBoxScreen.left, annBoxScreen.top }, POINT{ annBoxScreen.right, annBoxScreen.bottom },
            cropBox, POINT{ 0, 0 });
        renderRotatedDib(exportRot, cropW, cropH,
            POINT{ annBoxScreen.left - cropBox.left, annBoxScreen.top - cropBox.top },
            POINT{ annBoxScreen.right - cropBox.left, annBoxScreen.bottom - cropBox.top },
            RECT{ 0, 0, cropW, cropH }, POINT{ cropBox.left, cropBox.top });
        bool rotExactMatch = true;
        for (int y = 0; y < cropH && rotExactMatch; ++y) {
            for (int x = 0; x < cropW; ++x) {
                if (previewRot[static_cast<size_t>(cropBox.top + y) * fullW + (cropBox.left + x)] !=
                    exportRot[static_cast<size_t>(y) * cropW + x]) {
                    rotExactMatch = false;
                    break;
                }
            }
        }
        Expect(rotExactMatch, "rotated mosaic preview and cropped export match pixel-for-pixel");

        // 9e. Freehand brush mask produces smooth anti-aliased intermediate alpha coverage at silhouette edges.
        std::vector<unsigned char> strokeMask(40u * 40u, 0);
        const std::vector<POINT> diagPts = { POINT{ 10, 10 }, POINT{ 30, 22 } };
        ScreenshotBuildStrokeMaskLocal(strokeMask, RECT{ 0, 0, 40, 40 }, diagPts, 7);
        bool hasFractionalCoverage = false;
        bool hasCore = false;
        for (unsigned char v : strokeMask) {
            if (v == 255) hasCore = true;
            if (v > 0 && v < 255) hasFractionalCoverage = true;
        }
        Expect(hasCore && hasFractionalCoverage,
            "freehand brush mask emits smooth 0..255 anti-aliased edge coverage instead of binary 0/1");
    }

    {
        constexpr int edge = 24;
        std::vector<DWORD> clean(edge * edge);
        for (int y = 0; y < edge; ++y) {
            for (int x = 0; x < edge; ++x) {
                clean[y * edge + x] = (x % 2 == 0) ? Bgra(0, 0, 0) : Bgra(240, 240, 240);
            }
        }

        PinnedAnnotationSessionPayload payload;
        ScreenshotAnnotation eraser;
        eraser.type = ScreenshotToolbarCommand::ToolEraser;
        eraser.pathMode = 2;
        eraser.start = {4, 4};
        eraser.end = {20, 20};
        ScreenshotAnnotationDocumentCreate(payload.document, eraser, payload.editorState);

        ScreenshotAnnotation mosaic;
        mosaic.type = ScreenshotToolbarCommand::ToolAutoMosaic;
        mosaic.pathMode = 2;
        mosaic.start = eraser.start;
        mosaic.end = eraser.end;
        ScreenshotAnnotationDocumentCreate(payload.document, mosaic, payload.editorState);

        AnnotationEditController editor;
        editor.LoadFromPayload(std::move(payload), {0, 0, edge, edge});
        std::vector<DWORD> out(clean.size());
        for (const int legacyStrength : {0, 1}) {
            editor.State().effectStyle.mosaicStrength = legacyStrength;
            Expect(editor.RenderComposite(out.data(), edge, edge, clean.data(), false, 96, {}) &&
                    out[10 * edge + 10] == Bgra(120, 120, 120) && out[10 * edge + 11] == Bgra(120, 120, 120),
                "legacy mosaic strength renders the minimum grid over earlier eraser strokes");
        }
    }

    if (gdiToken) {
        Gdiplus::GdiplusShutdown(gdiToken);
    }
    return g_fail == 0 ? 0 : 1;
}
