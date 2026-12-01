#define WIN32_LEAN_AND_MEAN
#include "screenshot/AutoMosaicSessionController.h"

#include <objidl.h>
#include <gdiplus.h>

#include "core/Language.h"
#include "screenshot/ScreenshotAnnotationGeometry.h"
#include "screenshot/ScreenshotPixelUtils.h"
#include "screenshot/ScreenshotTypes.h"
#include "screenshot/annotation/AnnotationLegacyDocument.h"
#include "screenshot/editor/ScreenshotEditorStyle.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <random>
#include <unordered_set>

namespace {

long long AmRectArea(const RECT& r) {
    if (r.right <= r.left || r.bottom <= r.top) return 0;
    return static_cast<long long>(r.right - r.left) * static_cast<long long>(r.bottom - r.top);
}

double AmRectIoU(const RECT& a, const RECT& b) {
    RECT inter = {};
    if (!IntersectRect(&inter, &a, &b)) return 0.0;
    const long long ia = AmRectArea(inter);
    if (ia <= 0) return 0.0;
    const long long ua = AmRectArea(a) + AmRectArea(b) - ia;
    return (ua > 0) ? (static_cast<double>(ia) / static_cast<double>(ua)) : 0.0;
}

bool AmContainsPoint(const RECT& r, POINT pt) {
    return pt.x >= r.left && pt.x < r.right && pt.y >= r.top && pt.y < r.bottom;
}

RECT AmNormalizedRect(POINT a, POINT b) {
    return RECT{
        (std::min)(a.x, b.x),
        (std::min)(a.y, b.y),
        (std::max)(a.x, b.x),
        (std::max)(a.y, b.y)
    };
}

void SyncEditorAnnotationCounts(
    ScreenshotEditorState& editorState,
    const ScreenshotAnnotationModel& document,
    const AnnotationHistory& history) {
    ScreenshotEditorSetAnnotationCount(editorState, static_cast<int>(document.count()));
    ScreenshotEditorSetHistoryAvailability(editorState, history.canUndo(), history.canRedo());
}

void PopulateAutoMosaicAnnotation(
    ScreenshotAnnotation& ann,
    const RECT& bounds,
    const ScreenshotEditorState& editorState) {
    ann.type = ScreenshotToolbarCommand::ToolAutoMosaic;
    ann.start = { bounds.left, bounds.top };
    ann.end = { bounds.right, bounds.bottom };
    ann.pathMode = 2;
    ann.penWidth = ScreenshotEditorToolStyleOf(editorState).mosaicPenWidth;
    ann.mosaicMode = (std::min)((std::max)(ScreenshotEditorMosaicMode(editorState), 0), 2);
    ann.mosaicBlurStrength = ScreenshotEditorBlurStrength(editorState);
    ann.mosaicSolidColor = static_cast<COLORREF>(ScreenshotEditorMosaicSolidColor(editorState));
}

bool ContainsIndexLocal(const std::vector<int>& vec, int idx) {
    return std::find(vec.begin(), vec.end(), idx) != vec.end();
}

constexpr double kScanPi = 3.14159265358979323846;

void BuildFourPointStarPath(
    Gdiplus::GraphicsPath& path,
    Gdiplus::REAL cx,
    Gdiplus::REAL cy,
    Gdiplus::REAL outerR) {
    Gdiplus::PointF pts[8];
    const Gdiplus::REAL innerR = outerR * 0.30f;
    for (int k = 0; k < 8; ++k) {
        const double angle = static_cast<double>(k) * (kScanPi * 0.25);
        const Gdiplus::REAL r = ((k & 1) == 0) ? outerR : innerR;
        pts[k] = Gdiplus::PointF(
            cx + static_cast<Gdiplus::REAL>(std::cos(angle)) * r,
            cy + static_cast<Gdiplus::REAL>(std::sin(angle)) * r);
    }
    path.Reset();
    path.AddPolygon(pts, 8);
}

void RenderScanAnimationGraphics(
    Gdiplus::Graphics& graphics,
    const RECT& scannedSourceRect,
    double scanT,
    double spinnerDeg,
    const std::vector<AutoMosaicScanStar>& stars,
    POINT screenOrigin,
    int dpi,
    bool zh) {
    const RECT cropLocal = {
        scannedSourceRect.left - screenOrigin.x,
        scannedSourceRect.top - screenOrigin.y,
        scannedSourceRect.right - screenOrigin.x,
        scannedSourceRect.bottom - screenOrigin.y
    };
    const Gdiplus::REAL x = static_cast<Gdiplus::REAL>(cropLocal.left);
    const Gdiplus::REAL y = static_cast<Gdiplus::REAL>(cropLocal.top);
    const Gdiplus::REAL w = static_cast<Gdiplus::REAL>((std::max)(1L, cropLocal.right - cropLocal.left));
    const Gdiplus::REAL h = static_cast<Gdiplus::REAL>((std::max)(1L, cropLocal.bottom - cropLocal.top));

    const double scale = (dpi > 0) ? (static_cast<double>(dpi) / 96.0) : 1.0;
    const auto S = [scale](double v) -> Gdiplus::REAL {
        return static_cast<Gdiplus::REAL>(v * scale);
    };

    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    const Gdiplus::GraphicsState baseState = graphics.Save();
    graphics.SetClip(Gdiplus::RectF(x, y, w, h));

    const Gdiplus::REAL t = static_cast<Gdiplus::REAL>((std::clamp)(scanT, 0.0, 1.0));
    const Gdiplus::REAL scanX = x + t * w;
    constexpr BYTE kAccR = 51;
    constexpr BYTE kAccG = 136;
    constexpr BYTE kAccB = 255;

    // Layer 1: Radial ambient glow & subtle swept veil clipped to [x .. scanX].
    if (scanX > x + 0.5f) {
        const Gdiplus::GraphicsState glowState = graphics.Save();
        graphics.SetClip(Gdiplus::RectF(x, y, scanX - x, h), Gdiplus::CombineModeIntersect);

        const Gdiplus::REAL rx = (std::max)(w * 0.5f, S(60.0));
        const Gdiplus::REAL ry = (std::max)(h * 0.4f, S(60.0));
        const Gdiplus::REAL cx = x + w * 0.5f;
        const Gdiplus::REAL cy = y + h * 0.5f;

        Gdiplus::GraphicsPath ovalPath;
        ovalPath.AddEllipse(cx - rx, cy - ry, rx * 2.0f, ry * 2.0f);
        Gdiplus::PathGradientBrush pgb(&ovalPath);
        pgb.SetCenterPoint(Gdiplus::PointF(cx, cy));
        Gdiplus::Color colors[4] = {
            Gdiplus::Color(0, kAccR, kAccG, kAccB),
            Gdiplus::Color(35, kAccR, kAccG, kAccB),
            Gdiplus::Color(110, kAccR, kAccG, kAccB),
            Gdiplus::Color(170, kAccR, kAccG, kAccB)
        };
        Gdiplus::REAL positions[4] = { 0.0f, 0.25f, 0.60f, 1.0f };
        pgb.SetInterpolationColors(colors, positions, 4);
        graphics.FillRectangle(&pgb, Gdiplus::RectF(x, y, scanX - x, h));

        // Swept beam trail wash across the scanned area so the scan motion reads unmistakably.
        Gdiplus::LinearGradientBrush sweepWash(
            Gdiplus::PointF(x, y),
            Gdiplus::PointF(scanX, y),
            Gdiplus::Color(22, kAccR, kAccG, kAccB),
            Gdiplus::Color(76, kAccR, kAccG, kAccB));
        graphics.FillRectangle(&sweepWash, x, y, scanX - x, h);
        graphics.Restore(glowState);
    }

    // Layer 2: Vertical glowing scan beam at scanX (`3*dpr` sharp core + soft outer halo).
    if (t > 0.001f && t < 0.999f) {
        const Gdiplus::REAL haloHalf = S(12.0);
        Gdiplus::LinearGradientBrush haloBrush(
            Gdiplus::PointF(scanX - haloHalf, y),
            Gdiplus::PointF(scanX + haloHalf, y),
            Gdiplus::Color(0, kAccR, kAccG, kAccB),
            Gdiplus::Color(0, kAccR, kAccG, kAccB));
        Gdiplus::Color haloColors[3] = {
            Gdiplus::Color(0, kAccR, kAccG, kAccB),
            Gdiplus::Color(86, kAccR, kAccG, kAccB),
            Gdiplus::Color(0, kAccR, kAccG, kAccB)
        };
        Gdiplus::REAL haloPos[3] = { 0.0f, 0.5f, 1.0f };
        haloBrush.SetInterpolationColors(haloColors, haloPos, 3);
        graphics.FillRectangle(&haloBrush, scanX - haloHalf, y, haloHalf * 2.0f, h);

        const Gdiplus::REAL beamHalf = S(1.5);
        Gdiplus::LinearGradientBrush beamBrush(
            Gdiplus::PointF(scanX - beamHalf, y),
            Gdiplus::PointF(scanX + beamHalf, y),
            Gdiplus::Color(0, kAccR, kAccG, kAccB),
            Gdiplus::Color(0, kAccR, kAccG, kAccB));
        Gdiplus::Color beamColors[5] = {
            Gdiplus::Color(0, kAccR, kAccG, kAccB),
            Gdiplus::Color(220, kAccR, kAccG, kAccB),
            Gdiplus::Color(255, 225, 242, 255),
            Gdiplus::Color(220, kAccR, kAccG, kAccB),
            Gdiplus::Color(0, kAccR, kAccG, kAccB)
        };
        Gdiplus::REAL beamPos[5] = { 0.0f, 0.15f, 0.5f, 0.85f, 1.0f };
        beamBrush.SetInterpolationColors(beamColors, beamPos, 5);
        graphics.FillRectangle(&beamBrush, scanX - beamHalf, y, beamHalf * 2.0f, h);
    }

    // Layer 3: Persistent faint trailing stars [0 .. scanT - 0.05] + bright shimmering wake (scanT - 0.05 .. scanT].
    Gdiplus::GraphicsPath starPath;
    for (const auto& star : stars) {
        if (star.xNorm > static_cast<double>(t)) continue;
        const Gdiplus::REAL sx = x + static_cast<Gdiplus::REAL>(star.xNorm) * w;
        const Gdiplus::REAL sy = y + static_cast<Gdiplus::REAL>(star.yNorm) * h;
        const Gdiplus::REAL outerR = S(star.radiusDip);

        double opacity = 0.0;
        if (star.xNorm > static_cast<double>(t) - 0.05) {
            const double phase = (static_cast<double>(t) - star.xNorm) / 0.05;
            opacity = std::pow(std::sin((std::clamp)(phase, 0.0, 1.0) * kScanPi), 0.65) * 0.94 * star.alphaScale;
        } else {
            opacity = 0.30 * star.alphaScale;
        }
        const int alphaInt = (std::clamp)(static_cast<int>(std::llround(opacity * 255.0)), 0, 255);
        if (alphaInt <= 2) continue;

        BuildFourPointStarPath(starPath, sx, sy, outerR);
        Gdiplus::SolidBrush starBrush(Gdiplus::Color(static_cast<BYTE>(alphaInt), 255, 255, 255));
        graphics.FillPath(&starBrush, &starPath);
    }

    // Layer 4: Clean bottom-centered rotating spinner ring (`20*dpr`, white track + accent 270deg arc) + Detecting label.
    if (w >= S(90.0) && h >= S(56.0)) {
        const std::wstring label = zh ? L"\x6B63\x5728\x8BC6\x522B..." : L"Detecting...";
        Gdiplus::FontFamily fontFamily(L"Microsoft YaHei");
        Gdiplus::Font font(&fontFamily, S(14.0), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::RectF textBox;
        graphics.MeasureString(label.c_str(), -1, &font, Gdiplus::PointF(0, 0), &textBox);

        const Gdiplus::REAL ringD = S(20.0);
        const Gdiplus::REAL padX = S(8.0);
        const Gdiplus::REAL totalW = ringD + padX + textBox.Width;
        const Gdiplus::REAL totalH = (std::max)(ringD, textBox.Height);
        const Gdiplus::REAL bottomMargin = S(24.0);
        const Gdiplus::REAL groupX = x + (w - totalW) * 0.5f;
        const Gdiplus::REAL groupY = (std::max)(y + S(4.0), y + h - bottomMargin - totalH);

        const Gdiplus::REAL ringX = groupX;
        const Gdiplus::REAL ringY = groupY + (totalH - ringD) * 0.5f;
        const Gdiplus::REAL strokeW = S(2.5);

        // Soft ambient drop-halo behind spinner/text so it remains legible on white or dark captures without boxing.
        Gdiplus::Pen haloTrackPen(Gdiplus::Color(90, 12, 16, 24), strokeW + S(2.0));
        graphics.DrawEllipse(&haloTrackPen, ringX, ringY, ringD, ringD);

        Gdiplus::Pen trackPen(Gdiplus::Color(235, 255, 255, 255), strokeW);
        graphics.DrawEllipse(&trackPen, ringX, ringY, ringD, ringD);

        Gdiplus::Pen arcPen(Gdiplus::Color(255, kAccR, kAccG, kAccB), strokeW);
        arcPen.SetStartCap(Gdiplus::LineCapRound);
        arcPen.SetEndCap(Gdiplus::LineCapRound);
        graphics.DrawArc(&arcPen, ringX, ringY, ringD, ringD, static_cast<Gdiplus::REAL>(90.0 + spinnerDeg), 270.0f);

        Gdiplus::StringFormat labelFmt;
        labelFmt.SetAlignment(Gdiplus::StringAlignmentNear);
        labelFmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        Gdiplus::RectF labelRc(ringX + ringD + padX, groupY, textBox.Width + S(8.0), totalH);
        Gdiplus::SolidBrush haloLabelBrush(Gdiplus::Color(115, 12, 16, 24));
        const Gdiplus::REAL d1 = S(1.0);
        for (int oy = -1; oy <= 1; oy += 2) {
            for (int ox = -1; ox <= 1; ox += 2) {
                Gdiplus::RectF offRc = labelRc;
                offRc.Offset(ox * d1, oy * d1);
                graphics.DrawString(label.c_str(), -1, &font, offRc, &labelFmt, &haloLabelBrush);
            }
        }
        Gdiplus::SolidBrush labelBrush(Gdiplus::Color(255, kAccR, kAccG, kAccB));
        graphics.DrawString(label.c_str(), -1, &font, labelRc, &labelFmt, &labelBrush);
    }

    graphics.Restore(baseState);
}

void RenderAutoMosaicGraphics(
    Gdiplus::Graphics& graphics,
    const RECT& scannedSourceRect,
    const std::vector<AutoMosaicRegionItem>& regions,
    const std::vector<int>& hoveredIndices,
    const std::vector<int>& marqueeIndices,
    bool isMarqueeDragging,
    POINT marqueeStart,
    POINT marqueeCurrent,
    POINT screenOrigin,
    int dpi,
    bool zh) {
    const double scale = (dpi > 0) ? (static_cast<double>(dpi) / 96.0) : 1.0;
    const auto S = [scale](double v) -> Gdiplus::REAL {
        return static_cast<Gdiplus::REAL>(v * scale);
    };

    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

    const RECT cropLocal = {
        scannedSourceRect.left - screenOrigin.x,
        scannedSourceRect.top - screenOrigin.y,
        scannedSourceRect.right - screenOrigin.x,
        scannedSourceRect.bottom - screenOrigin.y
    };
    const Gdiplus::GraphicsState clipState = graphics.Save();
    graphics.SetClip(Gdiplus::Rect(
        cropLocal.left, cropLocal.top,
        (std::max)(1L, cropLocal.right - cropLocal.left),
        (std::max)(1L, cropLocal.bottom - cropLocal.top)));

    Gdiplus::FontFamily fontFamily(L"Microsoft YaHei");
    Gdiplus::Font badgeFont(&fontFamily, S(10.5), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat sf;
    sf.SetAlignment(Gdiplus::StringAlignmentCenter);
    sf.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    // Production hover-only rendering: idle candidate boxes are intentionally hidden so the capture
    // stays clutter-free; only hovered (and SyncEnabled peer) or marquee-intersecting items show overlays.
    for (int i = 0; i < static_cast<int>(regions.size()); ++i) {
        const bool isHovered = ContainsIndexLocal(hoveredIndices, i);
        const bool isMarquee = ContainsIndexLocal(marqueeIndices, i);
        if (!isHovered && !isMarquee) continue;

        const auto& r = regions[i];
        const RECT rc = {
            r.bounds.left - screenOrigin.x,
            r.bounds.top - screenOrigin.y,
            r.bounds.right - screenOrigin.x,
            r.bounds.bottom - screenOrigin.y
        };
        if (rc.right <= rc.left || rc.bottom <= rc.top) continue;

        // Already-enabled items show danger-red (click to remove); inactive items show accent-blue (click to redact).
        const BYTE fillR = r.enabled ? 229 : 51;
        const BYTE fillG = r.enabled ? 62 : 136;
        const BYTE fillB = r.enabled ? 48 : 255;
        const BYTE fillA = isHovered ? 72 : 42;

        Gdiplus::SolidBrush tint(Gdiplus::Color(fillA, fillR, fillG, fillB));
        Gdiplus::Pen pen(Gdiplus::Color(255, fillR, fillG, fillB), S(2.0));
        graphics.FillRectangle(&tint,
            static_cast<Gdiplus::REAL>(rc.left), static_cast<Gdiplus::REAL>(rc.top),
            static_cast<Gdiplus::REAL>(rc.right - rc.left), static_cast<Gdiplus::REAL>(rc.bottom - rc.top));
        graphics.DrawRectangle(&pen,
            static_cast<Gdiplus::REAL>(rc.left), static_cast<Gdiplus::REAL>(rc.top),
            static_cast<Gdiplus::REAL>(rc.right - rc.left), static_cast<Gdiplus::REAL>(rc.bottom - rc.top));

        if (isHovered && !isMarqueeDragging) {
            const std::wstring badge = AutoMosaicSessionController::FormatRegionBadgeText(r.kind, r.groupId, zh);
            Gdiplus::RectF measured;
            graphics.MeasureString(badge.c_str(), -1, &badgeFont, Gdiplus::PointF(0, 0), &measured);
            const Gdiplus::REAL pillW = measured.Width + S(10.0);
            const Gdiplus::REAL pillH = measured.Height + S(4.0);
            Gdiplus::REAL pillX = static_cast<Gdiplus::REAL>(rc.left);
            Gdiplus::REAL pillY = static_cast<Gdiplus::REAL>(rc.top) - pillH - S(3.0);
            if (pillY < static_cast<Gdiplus::REAL>(cropLocal.top)) {
                pillY = static_cast<Gdiplus::REAL>(rc.top) + S(2.0);
            }
            if (pillX + pillW > static_cast<Gdiplus::REAL>(cropLocal.right)) {
                pillX = (std::max)(static_cast<Gdiplus::REAL>(cropLocal.left),
                    static_cast<Gdiplus::REAL>(cropLocal.right) - pillW);
            }
            Gdiplus::RectF pillRc(pillX, pillY, pillW, pillH);
            Gdiplus::SolidBrush pillBg(Gdiplus::Color(238, fillR, fillG, fillB));
            Gdiplus::SolidBrush textBrush(Gdiplus::Color(255, 255, 255, 255));
            graphics.FillRectangle(&pillBg, pillRc);
            graphics.DrawString(badge.c_str(), -1, &badgeFont, pillRc, &sf, &textBrush);
        }
    }

    if (isMarqueeDragging) {
        RECT mq = AmNormalizedRect(marqueeStart, marqueeCurrent);
        OffsetRect(&mq, -screenOrigin.x, -screenOrigin.y);
        if (mq.right > mq.left && mq.bottom > mq.top) {
            Gdiplus::SolidBrush mqFill(Gdiplus::Color(30, 51, 136, 255));
            Gdiplus::Pen mqPen(Gdiplus::Color(235, 51, 136, 255), S(1.5));
            const Gdiplus::REAL dash[2] = { 4.0f, 3.0f };
            mqPen.SetDashPattern(dash, 2);
            graphics.FillRectangle(&mqFill,
                static_cast<Gdiplus::REAL>(mq.left), static_cast<Gdiplus::REAL>(mq.top),
                static_cast<Gdiplus::REAL>(mq.right - mq.left), static_cast<Gdiplus::REAL>(mq.bottom - mq.top));
            graphics.DrawRectangle(&mqPen,
                static_cast<Gdiplus::REAL>(mq.left), static_cast<Gdiplus::REAL>(mq.top),
                static_cast<Gdiplus::REAL>(mq.right - mq.left), static_cast<Gdiplus::REAL>(mq.bottom - mq.top));
        }
    }
    graphics.Restore(clipState);
}

} // namespace

void AutoMosaicSessionController::ClearInteractionOnly() {
    m_hoveredIndices.clear();
    m_isMarqueeDragging = false;
    m_marqueeStart = {};
    m_marqueeCurrent = {};
    m_marqueeIndices.clear();
}

void AutoMosaicSessionController::Clear() {
    m_scanCompleted = false;
    m_scanInProgress = false;
    m_hasPendingResult = false;
    m_lastTextScanCompleted = false;
    m_scannedSourceRect = {};
    m_scanProgress = 0.0;
    m_spinnerDeg = 0.0;
    m_finishSweepStartProgress = 0.0;
    m_scanStartTickMs = 0;
    m_finishSweepStartMs = 0;
    m_finishSweepEndMs = 0;
    m_lastAnimTickMs = 0;
    m_pendingResult = {};
    m_scanStars.clear();
    m_previousSourceRect = {};
    m_previousRegions.clear();
    m_regions.clear();
    ClearInteractionOnly();
}

void AutoMosaicSessionController::CancelInFlight() {
    ++m_generation;
    m_scanInProgress = false;
    m_hasPendingResult = false;
    m_pendingResult = {};
    m_scanStars.clear();
    m_previousSourceRect = {};
    m_previousRegions.clear();
    ClearInteractionOnly();
}

bool AutoMosaicSessionController::CancelInFlightIfGeneration(uint64_t generation, const RECT& sourceRect) {
    if (!m_scanInProgress || generation != m_generation || !EqualRect(&m_scannedSourceRect, &sourceRect)) {
        return false;
    }
    CancelInFlight();
    return true;
}

void AutoMosaicSessionController::InvalidateIfSelectionChanged(const RECT& currentCrop) {
    if (!m_scanCompleted && !m_scanInProgress) return;
    if (!EqualRect(&m_scannedSourceRect, &currentCrop)) {
        ++m_generation;
        Clear();
    }
}

bool AutoMosaicSessionController::NeedsScanForRect(const RECT& sourceRect) const {
    if (IsRectEmpty(&sourceRect)) return false;
    if (!m_scanCompleted && !m_scanInProgress) return true;
    return !EqualRect(&m_scannedSourceRect, &sourceRect);
}

const wchar_t* AutoMosaicSessionController::IncompleteTextScanMessage() {
    return S::IsChinese() ? L"\u672C\u5730\u6587\u5B57\u626B\u63CF\u672A\u5B8C\u6210"
                          : L"Local text scan incomplete";
}

bool AutoMosaicSessionController::ConfirmOutput(HWND owner) const {
    if (!HasIncompleteTextScan()) return true;
    const wchar_t* prompt = S::IsChinese()
        ? L"\u56FE\u7247\u53EF\u80FD\u4ECD\u5305\u542B\u654F\u611F\u6587\u5B57\u3002\u786E\u5B9A\u7EE7\u7EED\u5417\uFF1F"
        : L"The image may still contain sensitive text. Continue?";
    return MessageBoxW(owner, prompt, IncompleteTextScanMessage(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) == IDYES;
}

uint64_t AutoMosaicSessionController::BeginScan(const RECT& sourceRect, int dpi) {
    if (EqualRect(&m_scannedSourceRect, &sourceRect) && !m_regions.empty()) {
        m_previousSourceRect = sourceRect;
        m_previousRegions = m_regions;
    } else if (!EqualRect(&m_previousSourceRect, &sourceRect)) {
        m_previousSourceRect = {};
        m_previousRegions.clear();
    }
    ++m_generation;
    m_scanInProgress = true;
    m_scanCompleted = false;
    m_hasPendingResult = false;
    m_lastTextScanCompleted = false;
    m_pendingResult = {};
    m_scannedSourceRect = sourceRect;
    m_scanDpi = (dpi > 0) ? dpi : 96;
    m_scanProgress = 0.0;
    m_spinnerDeg = 0.0;
    m_finishSweepStartProgress = 0.0;
    m_scanStartTickMs = GetTickCount64();
    m_finishSweepStartMs = 0;
    m_finishSweepEndMs = 0;
    m_lastAnimTickMs = m_scanStartTickMs;

    const double scale = static_cast<double>(m_scanDpi) / 96.0;
    const double logicalW = (std::max)(1.0, static_cast<double>(sourceRect.right - sourceRect.left) / scale);
    const double logicalH = (std::max)(1.0, static_cast<double>(sourceRect.bottom - sourceRect.top) / scale);
    const int starCount = (std::clamp)(
        static_cast<int>(std::llround((logicalW * (logicalH * 0.6)) / 8000.0 + 0.5)),
        4, 80);

    m_scanStars.clear();
    m_scanStars.reserve(static_cast<size_t>(starCount));
    std::mt19937_64 rng(
        (m_generation * 2654435761ULL) ^
        (static_cast<uint64_t>(sourceRect.right - sourceRect.left) << 16) ^
        static_cast<uint64_t>(sourceRect.bottom - sourceRect.top));
    std::uniform_real_distribution<double> u01(0.0, 1.0);
    for (int i = 0; i < starCount; ++i) {
        AutoMosaicScanStar s;
        s.xNorm = 0.02 + u01(rng) * 0.96;
        s.yNorm = 0.20 + u01(rng) * 0.60;
        s.radiusDip = 3.0 + u01(rng) * 5.0;
        s.alphaScale = 0.45 + u01(rng) * 0.55;
        m_scanStars.push_back(s);
    }

    m_regions.clear();
    ClearInteractionOnly();
    return m_generation;
}

bool AutoMosaicSessionController::TickScanAnimation(ULONGLONG nowMs) {
    if (!m_scanInProgress) return false;
    if (nowMs == 0) {
        nowMs = GetTickCount64();
    }
    double elapsedMs = 16.0;
    if (m_lastAnimTickMs > 0 && nowMs >= m_lastAnimTickMs) {
        elapsedMs = static_cast<double>((std::min)(nowMs - m_lastAnimTickMs, 100ULL));
        if (elapsedMs <= 0.0) elapsedMs = 8.0;
    }
    m_lastAnimTickMs = nowMs;

    const double ticks8ms = elapsedMs / 8.0;
    const double scale = (m_scanDpi > 0) ? (static_cast<double>(m_scanDpi) / 96.0) : 1.0;
    const double logicalW = (std::max)(1.0, static_cast<double>(m_scannedSourceRect.right - m_scannedSourceRect.left) / scale);

    if (m_hasPendingResult) {
        const double totalFinishMs = (m_finishSweepEndMs > m_finishSweepStartMs)
            ? static_cast<double>(m_finishSweepEndMs - m_finishSweepStartMs)
            : 1.0;
        const double elapsedFinishMs = (nowMs >= m_finishSweepStartMs)
            ? static_cast<double>(nowMs - m_finishSweepStartMs)
            : 0.0;
        const double frac = (std::clamp)(elapsedFinishMs / totalFinishMs, 0.0, 1.0);
        m_scanProgress = m_finishSweepStartProgress + (1.0 - m_finishSweepStartProgress) * frac;
    } else {
        m_scanProgress += ((400.0 / logicalW) / 120.0) * ticks8ms;
        if (m_scanProgress >= 1.0) {
            m_scanProgress = std::fmod(m_scanProgress, 1.0);
        }
    }
    m_spinnerDeg += 2.5 * ticks8ms;
    if (m_spinnerDeg >= 360.0) {
        m_spinnerDeg = std::fmod(m_spinnerDeg, 360.0);
    }
    return true;
}

bool AutoMosaicSessionController::QueueOrDeliverResult(
    uint64_t generation,
    AutoRedactOverlayResult result,
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState,
    size_t& outCreated,
    ULONGLONG nowMs) {
    outCreated = 0;
    if (!m_scanInProgress || generation != m_generation || !EqualRect(&m_scannedSourceRect, &result.sourceRect)) {
        return false;
    }
    if (nowMs == 0) {
        nowMs = GetTickCount64();
    }
    m_lastTextScanCompleted = result.textScanCompleted;
    const ULONGLONG elapsed = (nowMs >= m_scanStartTickMs) ? (nowMs - m_scanStartTickMs) : 0ULL;
    constexpr ULONGLONG kMinScanDurationMs = 820ULL;
    if (elapsed >= kMinScanDurationMs || m_scanProgress >= 0.90) {
        outCreated = DeliverResult(generation, result, document, history, editorState);
        return true;
    }
    m_pendingResult = std::move(result);
    m_hasPendingResult = true;
    m_finishSweepStartMs = nowMs;
    m_finishSweepStartProgress = m_scanProgress;
    m_finishSweepEndMs = (std::max)(m_scanStartTickMs + kMinScanDurationMs, nowMs + 360ULL);
    return false;
}

bool AutoMosaicSessionController::TickScanAnimationAndCommit(
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState,
    bool& outCommitted,
    size_t& outCreated,
    ULONGLONG nowMs) {
    outCommitted = false;
    outCreated = 0;
    if (!m_scanInProgress) return false;
    if (nowMs == 0) {
        nowMs = GetTickCount64();
    }
    TickScanAnimation(nowMs);
    if (m_hasPendingResult && m_scanProgress >= 0.999) {
        outCommitted = FlushPendingResult(document, history, editorState, outCreated);
        return false;
    }
    return m_scanInProgress;
}

bool AutoMosaicSessionController::FlushPendingResult(
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState,
    size_t& outCreated) {
    outCreated = 0;
    if (!m_hasPendingResult) return false;
    AutoRedactOverlayResult pending = std::move(m_pendingResult);
    m_pendingResult = {};
    m_hasPendingResult = false;
    outCreated = DeliverResult(pending.generation, pending, document, history, editorState);
    return true;
}

size_t AutoMosaicSessionController::DeliverResult(
    uint64_t generation,
    const AutoRedactOverlayResult& result,
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState) {
    if (generation != m_generation || !EqualRect(&m_scannedSourceRect, &result.sourceRect)) {
        return 0;
    }

    m_scanInProgress = false;
    m_scanCompleted = true;
    m_hasPendingResult = false;
    m_lastTextScanCompleted = result.textScanCompleted;
    m_pendingResult = {};
    m_scanStars.clear();
    m_regions.clear();
    ClearInteractionOnly();

    struct DocMosaicEntry {
        std::wstring id;
        RECT bounds = {};
    };
    std::vector<DocMosaicEntry> docMosaics;
    document.forEach([&](const ScreenshotAnnotationItem& docItem) {
        if (docItem.role() == AnnotationRole::AutoMosaicRect) {
            docMosaics.push_back({ docItem.id(), ScreenshotAnnotationNormalizeRect(docItem.start(), docItem.end()) });
        }
    });

    std::unordered_set<std::wstring> claimedDocIds;
    const bool hasPrev = EqualRect(&m_previousSourceRect, &m_scannedSourceRect) && !m_previousRegions.empty();
    std::vector<bool> usedPrev(m_previousRegions.size(), false);

    auto findMatchingDocMosaic = [&](const RECT& rc) -> int {
        for (size_t di = 0; di < docMosaics.size(); ++di) {
            if (claimedDocIds.contains(docMosaics[di].id)) continue;
            if (EqualRect(&docMosaics[di].bounds, &rc)) return static_cast<int>(di);
        }
        int bestDi = -1;
        double bestIou = 0.74;
        for (size_t di = 0; di < docMosaics.size(); ++di) {
            if (claimedDocIds.contains(docMosaics[di].id)) continue;
            const double iou = AmRectIoU(docMosaics[di].bounds, rc);
            if (iou > bestIou) {
                bestIou = iou;
                bestDi = static_cast<int>(di);
            }
        }
        return bestDi;
    };

    auto findMatchingPrev = [&](AutoRedactKind kind, const RECT& rc) -> int {
        if (!hasPrev) return -1;
        for (size_t pi = 0; pi < m_previousRegions.size(); ++pi) {
            if (usedPrev[pi] || m_previousRegions[pi].kind != kind) continue;
            if (EqualRect(&m_previousRegions[pi].bounds, &rc)) return static_cast<int>(pi);
        }
        int bestPi = -1;
        double bestIou = 0.69;
        for (size_t pi = 0; pi < m_previousRegions.size(); ++pi) {
            if (usedPrev[pi] || m_previousRegions[pi].kind != kind) continue;
            const double iou = AmRectIoU(m_previousRegions[pi].bounds, rc);
            if (iou > bestIou) {
                bestIou = iou;
                bestPi = static_cast<int>(pi);
            }
        }
        return bestPi;
    };

    const std::wstring historyGroup = L"automosaic_" + ScreenshotAnnotationItem::generateId();
    bool boundsChanged = false;
    std::vector<int> initialEnableIndices;
    m_regions.reserve(result.candidates.size());
    for (const auto& cand : result.candidates) {
        RECT rc = cand.bounds;
        rc.left = (std::max)(m_scannedSourceRect.left, (std::min)(rc.left, m_scannedSourceRect.right));
        rc.top = (std::max)(m_scannedSourceRect.top, (std::min)(rc.top, m_scannedSourceRect.bottom));
        rc.right = (std::max)(m_scannedSourceRect.left, (std::min)(rc.right, m_scannedSourceRect.right));
        rc.bottom = (std::max)(m_scannedSourceRect.top, (std::min)(rc.bottom, m_scannedSourceRect.bottom));
        if (rc.right - rc.left < 4 || rc.bottom - rc.top < 4) continue;

        const int idx = static_cast<int>(m_regions.size());
        AutoMosaicRegionItem item;
        item.groupId = cand.groupId;
        item.kind = cand.kind;
        item.bounds = rc;
        item.enabled = false;
        item.matchedText = cand.matchedText;

        bool matchedExistingOrPreserved = false;
        const int prevIdx = findMatchingPrev(cand.kind, rc);
        if (prevIdx >= 0) {
            usedPrev[static_cast<size_t>(prevIdx)] = true;
            const AutoMosaicRegionItem& prev = m_previousRegions[static_cast<size_t>(prevIdx)];
            if (prev.enabled && !prev.syncedAnnotationId.empty() && !claimedDocIds.contains(prev.syncedAnnotationId)) {
                const auto* existing = document.findById(prev.syncedAnnotationId);
                if (existing && existing->role() == AnnotationRole::AutoMosaicRect) {
                    item.enabled = true;
                    item.userDisabled = false;
                    item.syncedAnnotationId = prev.syncedAnnotationId;
                    claimedDocIds.insert(item.syncedAnnotationId);
                    matchedExistingOrPreserved = true;
                }
            } else if (prev.userDisabled) {
                item.enabled = false;
                item.userDisabled = true;
                item.syncedAnnotationId = prev.syncedAnnotationId;
                matchedExistingOrPreserved = true;
            }
        }

        if (!matchedExistingOrPreserved) {
            const int docIdx = findMatchingDocMosaic(rc);
            if (docIdx >= 0) {
                const auto& docMatch = docMosaics[static_cast<size_t>(docIdx)];
                item.enabled = true;
                item.userDisabled = false;
                item.syncedAnnotationId = docMatch.id;
                claimedDocIds.insert(docMatch.id);
                matchedExistingOrPreserved = true;
            }
        }

        if (item.enabled) {
            auto* existing = document.findById(item.syncedAnnotationId);
            if (existing && existing->role() == AnnotationRole::AutoMosaicRect) {
                const RECT oldBounds = ScreenshotAnnotationNormalizeRect(existing->start(), existing->end());
                if (!EqualRect(&oldBounds, &rc)) {
                    if (!boundsChanged) history.beginGroup(historyGroup);
                    boundsChanged = true;
                    const auto before = existing->takeSnapshot();
                    existing->setStart({rc.left, rc.top});
                    existing->setEnd({rc.right, rc.bottom});
                    history.pushModify(item.syncedAnnotationId, before, existing->takeSnapshot());
                }
            }
        }
        m_regions.push_back(std::move(item));

        if (!matchedExistingOrPreserved && result.autoProcessPrivacyMosaic && cand.autoEnabled) {
            initialEnableIndices.push_back(idx);
        }
    }

    m_previousSourceRect = {};
    m_previousRegions.clear();

    if (boundsChanged) history.endGroup();
    if (!initialEnableIndices.empty()) {
        ApplyToggleIndices(initialEnableIndices, true, historyGroup.c_str(), document, history, editorState);
    }
    ScreenshotAnnotationSelectById(editorState, document, L"");
    SyncEditorAnnotationCounts(editorState, document, history);
    return initialEnableIndices.size();
}

void AutoMosaicSessionController::ExportState(
    std::vector<AutoRedactCandidate>& outCandidates,
    RECT& outScannedRect,
    bool& outScanCompleted) const {
    outCandidates.clear();
    outScannedRect = m_scannedSourceRect;
    outScanCompleted = m_scanCompleted;
    outCandidates.reserve(m_regions.size());
    for (const auto& r : m_regions) {
        AutoRedactCandidate c;
        c.bounds = r.bounds;
        c.fullLineBounds = r.bounds;
        c.kind = r.kind;
        c.groupId = r.groupId;
        c.autoEnabled = r.enabled;
        c.matchedText = r.matchedText;
        outCandidates.push_back(std::move(c));
    }
}

void AutoMosaicSessionController::ImportTransferredState(
    const std::vector<AutoRedactCandidate>& candidates,
    const RECT& scannedRect,
    bool scanCompleted,
    const ScreenshotAnnotationModel& document,
    POINT translateDelta,
    bool textScanCompleted) {
    Clear();
    if (!scanCompleted) return;
    m_scanCompleted = true;
    m_lastTextScanCompleted = textScanCompleted;
    m_scannedSourceRect = scannedRect;
    OffsetRect(&m_scannedSourceRect, translateDelta.x, translateDelta.y);

    // Pair existing ToolAutoMosaic annotations back to transferred candidate items.
    std::vector<std::pair<std::wstring, RECT>> docMosaicRects;
    document.forEach([&](const ScreenshotAnnotationItem& item) {
        if (item.role() == AnnotationRole::AutoMosaicRect ||
            item.role() == AnnotationRole::AutoMosaicPath ||
            ScreenshotAnnotationDocumentItemToolCommand(item) == ScreenshotToolbarCommand::ToolAutoMosaic) {
            RECT rc = ScreenshotAnnotationNormalizeRect(item.start(), item.end());
            docMosaicRects.emplace_back(item.id(), rc);
        }
    });

    std::unordered_set<std::wstring> claimedIds;
    m_regions.reserve(candidates.size());
    for (const auto& c : candidates) {
        AutoMosaicRegionItem item;
        item.groupId = c.groupId;
        item.kind = c.kind;
        item.bounds = c.bounds;
        OffsetRect(&item.bounds, translateDelta.x, translateDelta.y);
        item.matchedText = c.matchedText;
        for (const auto& pair : docMosaicRects) {
            if (claimedIds.contains(pair.first)) continue;
            if (EqualRect(&pair.second, &item.bounds)) {
                item.enabled = true;
                item.syncedAnnotationId = pair.first;
                claimedIds.insert(pair.first);
                break;
            }
        }
        m_regions.push_back(std::move(item));
    }
}

void AutoMosaicSessionController::ReconcileWithDocument(const ScreenshotAnnotationModel& document) {
    for (auto& r : m_regions) {
        if (r.syncedAnnotationId.empty()) {
            r.enabled = false;
            continue;
        }
        const ScreenshotAnnotationItem* item = document.findById(r.syncedAnnotationId);
        if (!item) {
            r.enabled = false;
        } else {
            r.enabled = true;
            r.bounds = ScreenshotAnnotationNormalizeRect(item->start(), item->end());
        }
    }
}

bool AutoMosaicSessionController::ApplyStyleToEnabledRegions(
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    const ScreenshotEditorState& editorState) {
    if (!m_scanCompleted || m_regions.empty()) return false;

    const int mode = (std::min)((std::max)(ScreenshotEditorMosaicMode(editorState), 0), 2);
    const int blurStr = (std::min)((std::max)(ScreenshotEditorBlurStrength(editorState), 3), 50);
    const COLORREF solidCol = static_cast<COLORREF>(ScreenshotEditorMosaicSolidColor(editorState));
    const int penWidth = ScreenshotEditorToolStyleOf(editorState).mosaicPenWidth;

    bool anyChanged = false;
    bool groupBegun = false;
    for (const auto& r : m_regions) {
        if (!r.enabled || r.syncedAnnotationId.empty()) continue;
        const ScreenshotAnnotationItem* existing = document.findById(r.syncedAnnotationId);
        if (!existing) continue;

        AnnotationSnapshot before;
        if (!ScreenshotAnnotationDocumentTakeSnapshotById(document, r.syncedAnnotationId, before)) continue;
        ScreenshotAnnotation ann;
        if (!ScreenshotAnnotationDocumentTryLegacyById(document, r.syncedAnnotationId, ann)) continue;

        if (ann.mosaicMode == mode &&
            ann.mosaicBlurStrength == blurStr &&
            ann.mosaicSolidColor == solidCol &&
            ann.penWidth == penWidth) {
            continue;
        }

        if (!groupBegun) {
            history.beginGroup(L"automosaic_style");
            groupBegun = true;
        }
        ann.mosaicMode = mode;
        ann.mosaicBlurStrength = blurStr;
        ann.mosaicSolidColor = solidCol;
        ann.penWidth = penWidth;
        AnnotationSnapshot after;
        if (ScreenshotAnnotationDocumentCommitModify(
                document, ann, -1, ScreenshotEditorSelectedAnnotationId(editorState), after)) {
            history.pushModify(r.syncedAnnotationId, before, after);
            anyChanged = true;
        }
    }
    if (groupBegun) {
        history.endGroup();
    }
    return anyChanged;
}

int AutoMosaicSessionController::HoverPriority(AutoRedactKind kind) {
    switch (kind) {
    case AutoRedactKind::Phone:
    case AutoRedactKind::Email:
    case AutoRedactKind::IpAddress:
    case AutoRedactKind::Url:
    case AutoRedactKind::QrCode:
    case AutoRedactKind::IdCard:
    case AutoRedactKind::BankCard:
    case AutoRedactKind::TokenKey:
        return 4;
    case AutoRedactKind::Nickname:
    case AutoRedactKind::Avatar:
        return 3;
    case AutoRedactKind::Button:
        return 1;
    case AutoRedactKind::Text:
    case AutoRedactKind::Number:
    default:
        return 0;
    }
}

COLORREF AutoMosaicSessionController::AccentColorForKind(AutoRedactKind kind) {
    switch (kind) {
    case AutoRedactKind::Text:      return RGB(120, 144, 156);
    case AutoRedactKind::Number:    return RGB(38, 166, 154);
    case AutoRedactKind::Phone:     return RGB(255, 152, 0);
    case AutoRedactKind::Email:     return RGB(239, 83, 80);
    case AutoRedactKind::IpAddress: return RGB(171, 71, 188);
    case AutoRedactKind::Url:       return RGB(41, 182, 246);
    case AutoRedactKind::Nickname:  return RGB(236, 64, 122);
    case AutoRedactKind::Avatar:    return RGB(102, 187, 106);
    case AutoRedactKind::Button:    return RGB(144, 164, 174);
    case AutoRedactKind::QrCode:    return RGB(92, 107, 192);
    case AutoRedactKind::IdCard:    return RGB(255, 112, 67);
    case AutoRedactKind::BankCard:  return RGB(255, 167, 38);
    case AutoRedactKind::TokenKey:  return RGB(229, 57, 53);
    }
    return RGB(51, 136, 255);
}

std::wstring AutoMosaicSessionController::FormatRegionBadgeText(AutoRedactKind kind, int groupId, bool zh) {
    const wchar_t* label = L"Text";
    switch (kind) {
    case AutoRedactKind::Text:      label = zh ? L"\x6587\x672c" : L"Text"; break;
    case AutoRedactKind::Number:    label = zh ? L"\x6570\x5b57" : L"Number"; break;
    case AutoRedactKind::Phone:     label = zh ? L"\x624b\x673a\x53f7" : L"Phone"; break;
    case AutoRedactKind::Email:     label = zh ? L"\x90ae\x7bb1" : L"Email"; break;
    case AutoRedactKind::IpAddress: label = L"IP"; break;
    case AutoRedactKind::Url:       label = zh ? L"\x7f51\x5740" : L"URL"; break;
    case AutoRedactKind::Nickname:  label = zh ? L"\x6635\x79f0" : L"Nickname"; break;
    case AutoRedactKind::Avatar:    label = zh ? L"\x5934\x50cf" : L"Avatar"; break;
    case AutoRedactKind::Button:    label = zh ? L"\x6309\x94ae" : L"Button"; break;
    case AutoRedactKind::QrCode:    label = zh ? L"\x4e8c\x7ef4\x7801" : L"QRCode"; break;
    case AutoRedactKind::IdCard:    label = zh ? L"\x8bc1\x4ef6\x53f7" : L"ID"; break;
    case AutoRedactKind::BankCard:  label = zh ? L"\x5361\x53f7" : L"Card"; break;
    case AutoRedactKind::TokenKey:  label = zh ? L"\x5bc6\x94a5" : L"Token"; break;
    }
    if (groupId > 0) {
        return std::format(L"{} #{}", label, groupId);
    }
    return label;
}

std::vector<int> AutoMosaicSessionController::SelectMatchingIndices(POINT canvasPt, bool syncEnabled) const {
    if (!m_scanCompleted || m_regions.empty()) return {};

    int bestIdx = -1;
    long long bestArea = 0;
    int bestPrio = -1;
    for (int i = 0; i < static_cast<int>(m_regions.size()); ++i) {
        if (!AmContainsPoint(m_regions[i].bounds, canvasPt)) continue;
        const long long area = AmRectArea(m_regions[i].bounds);
        const int prio = HoverPriority(m_regions[i].kind);
        if (bestIdx < 0 || area < bestArea || (area == bestArea && prio > bestPrio)) {
            bestIdx = i;
            bestArea = area;
            bestPrio = prio;
        }
    }
    if (bestIdx < 0) return {};
    if (!syncEnabled) return { bestIdx };

    const AutoMosaicRegionItem& hit = m_regions[bestIdx];
    const bool hitHighGroup = AutoRedactKindIsHighPriorityGroup(hit.kind);
    std::vector<int> out;
    for (int i = 0; i < static_cast<int>(m_regions.size()); ++i) {
        const auto& r = m_regions[i];
        if (r.groupId != hit.groupId) continue;
        if (r.kind == hit.kind || (hitHighGroup && AutoRedactKindIsHighPriorityGroup(r.kind))) {
            out.push_back(i);
        }
    }
    return out;
}

void AutoMosaicSessionController::ApplyToggleIndices(
    const std::vector<int>& indices,
    bool targetEnabled,
    const wchar_t* undoGroupName,
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState) {
    if (indices.empty()) return;

    bool groupStarted = false;
    for (int idx : indices) {
        if (idx < 0 || idx >= static_cast<int>(m_regions.size())) continue;
        AutoMosaicRegionItem& r = m_regions[idx];
        if (targetEnabled) {
            if (r.enabled && !r.syncedAnnotationId.empty() && document.findById(r.syncedAnnotationId)) {
                continue;
            }
            ScreenshotAnnotation ann;
            if (!r.syncedAnnotationId.empty()) {
                ann.id = r.syncedAnnotationId;
            }
            PopulateAutoMosaicAnnotation(ann, r.bounds, editorState);
            if (!groupStarted) {
                history.beginGroup(undoGroupName);
                groupStarted = true;
            }
            ScreenshotAnnotationDocumentCreate(document, ann, editorState);
            AnnotationSnapshot snap;
            ScreenshotAnnotationDocumentCommitCreateSnapshot(document, ann, -1, snap);
            history.pushCreate(ann.id, snap);
            r.syncedAnnotationId = ann.id;
            r.enabled = true;
            r.userDisabled = false;
        } else {
            if (!r.enabled) continue;
            if (!r.syncedAnnotationId.empty() && document.findById(r.syncedAnnotationId)) {
                AnnotationSnapshot beforeSnap;
                if (ScreenshotAnnotationDocumentTakeSnapshotById(document, r.syncedAnnotationId, beforeSnap)) {
                    if (!groupStarted) {
                        history.beginGroup(undoGroupName);
                        groupStarted = true;
                    }
                    ScreenshotAnnotationDocumentRemove(document, r.syncedAnnotationId);
                    history.pushDelete(r.syncedAnnotationId, beforeSnap);
                }
            }
            r.enabled = false;
            r.userDisabled = true;
        }
    }
    if (groupStarted) {
        history.endGroup();
        SyncEditorAnnotationCounts(editorState, document, history);
    }
}

bool AutoMosaicSessionController::OnPointerMove(POINT canvasPt, bool syncEnabled) {
    if (!m_scanCompleted) return false;
    if (m_isMarqueeDragging) {
        if (canvasPt.x == m_marqueeCurrent.x && canvasPt.y == m_marqueeCurrent.y) {
            return false;
        }
        m_marqueeCurrent = canvasPt;
        const RECT marqueeRc = AmNormalizedRect(m_marqueeStart, m_marqueeCurrent);
        m_marqueeIndices.clear();
        for (int i = 0; i < static_cast<int>(m_regions.size()); ++i) {
            RECT inter = {};
            if (IntersectRect(&inter, &marqueeRc, &m_regions[i].bounds)) {
                m_marqueeIndices.push_back(i);
            }
        }
        return true;
    }

    std::vector<int> nextHover = SelectMatchingIndices(canvasPt, syncEnabled);
    if (nextHover == m_hoveredIndices) return false;
    m_hoveredIndices = std::move(nextHover);
    return true;
}

bool AutoMosaicSessionController::OnLeftButtonDown(
    POINT canvasPt,
    bool syncEnabled,
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState,
    bool& outDocumentChanged) {
    outDocumentChanged = false;
    if (!m_scanCompleted || !AmContainsPoint(m_scannedSourceRect, canvasPt)) {
        return false;
    }

    std::vector<int> matched = SelectMatchingIndices(canvasPt, syncEnabled);
    if (!matched.empty()) {
        // Primary hit item determines toggle polarity.
        std::vector<int> single = SelectMatchingIndices(canvasPt, false);
        const bool currentEnabled = (!single.empty()) ? m_regions[single[0]].enabled : m_regions[matched[0]].enabled;
        const bool targetEnabled = !currentEnabled;
        ApplyToggleIndices(
            matched,
            targetEnabled,
            targetEnabled ? L"automosaic_enable" : L"automosaic_disable",
            document,
            history,
            editorState);
        m_hoveredIndices = matched;
        outDocumentChanged = true;
        return true;
    }

    m_isMarqueeDragging = true;
    m_marqueeStart = canvasPt;
    m_marqueeCurrent = canvasPt;
    m_marqueeIndices.clear();
    m_hoveredIndices.clear();
    return true;
}

bool AutoMosaicSessionController::OnLeftButtonUp(
    POINT canvasPt,
    bool syncEnabled,
    ScreenshotAnnotationModel& document,
    AnnotationHistory& history,
    ScreenshotEditorState& editorState,
    bool& outDocumentChanged) {
    outDocumentChanged = false;
    if (!m_isMarqueeDragging) return false;

    m_marqueeCurrent = canvasPt;
    const RECT marqueeRc = AmNormalizedRect(m_marqueeStart, m_marqueeCurrent);
    std::vector<int> selected;
    for (int i = 0; i < static_cast<int>(m_regions.size()); ++i) {
        RECT inter = {};
        if (IntersectRect(&inter, &marqueeRc, &m_regions[i].bounds)) {
            selected.push_back(i);
        }
    }

    if (!selected.empty() && syncEnabled) {
        std::vector<int> expanded;
        for (int idx : selected) {
            const auto& base = m_regions[idx];
            const bool baseHigh = AutoRedactKindIsHighPriorityGroup(base.kind);
            for (int j = 0; j < static_cast<int>(m_regions.size()); ++j) {
                const auto& r = m_regions[j];
                if (r.groupId != base.groupId) continue;
                if (r.kind == base.kind || (baseHigh && AutoRedactKindIsHighPriorityGroup(r.kind))) {
                    if (!ContainsIndexLocal(expanded, j)) expanded.push_back(j);
                }
            }
        }
        selected = std::move(expanded);
    }

    if (!selected.empty()) {
        bool allEnabled = true;
        for (int idx : selected) {
            if (!m_regions[idx].enabled) {
                allEnabled = false;
                break;
            }
        }
        ApplyToggleIndices(
            selected,
            !allEnabled,
            allEnabled ? L"automosaic_marquee_disable" : L"automosaic_marquee_enable",
            document,
            history,
            editorState);
        outDocumentChanged = true;
    }

    m_isMarqueeDragging = false;
    m_marqueeIndices.clear();
    OnPointerMove(canvasPt, syncEnabled);
    return true;
}

void AutoMosaicSessionController::RenderOverlay(
    DWORD* pixels,
    int bitmapWidth,
    int bitmapHeight,
    HDC hdc,
    POINT screenOrigin,
    int dpi,
    bool zh,
    bool isActiveTool,
    bool showOverlay) const {
    if (!showOverlay || !isActiveTool || (!m_scanCompleted && !m_scanInProgress) || !pixels || bitmapWidth <= 0 || bitmapHeight <= 0) {
        return;
    }
    if (!hdc) return;

    Gdiplus::Graphics graphics(hdc);
    if (m_scanInProgress) {
        RenderScanAnimationGraphics(
            graphics,
            m_scannedSourceRect,
            m_scanProgress,
            m_spinnerDeg,
            m_scanStars,
            screenOrigin,
            dpi,
            zh);
        return;
    }
    RenderAutoMosaicGraphics(
        graphics,
        m_scannedSourceRect,
        m_regions,
        m_hoveredIndices,
        m_marqueeIndices,
        m_isMarqueeDragging,
        m_marqueeStart,
        m_marqueeCurrent,
        screenOrigin,
        dpi,
        zh);
}

void AutoMosaicSessionController::RenderOverlayToPixels(
    DWORD* pixels,
    int bitmapWidth,
    int bitmapHeight,
    POINT screenOrigin,
    int dpi,
    bool zh,
    bool isActiveTool,
    bool showOverlay) const {
    if (!showOverlay || !isActiveTool || (!m_scanCompleted && !m_scanInProgress) || !pixels || bitmapWidth <= 0 || bitmapHeight <= 0) {
        return;
    }

    Gdiplus::Bitmap canvas(
        bitmapWidth,
        bitmapHeight,
        bitmapWidth * 4,
        PixelFormat32bppPARGB,
        reinterpret_cast<BYTE*>(pixels));
    Gdiplus::Graphics graphics(&canvas);
    if (m_scanInProgress) {
        RenderScanAnimationGraphics(
            graphics,
            m_scannedSourceRect,
            m_scanProgress,
            m_spinnerDeg,
            m_scanStars,
            screenOrigin,
            dpi,
            zh);
        return;
    }
    RenderAutoMosaicGraphics(
        graphics,
        m_scannedSourceRect,
        m_regions,
        m_hoveredIndices,
        m_marqueeIndices,
        m_isMarqueeDragging,
        m_marqueeStart,
        m_marqueeCurrent,
        screenOrigin,
        dpi,
        zh);
}

void AutoMosaicSessionController::RenderScanOverlayToSurface(
    DWORD* pixels,
    int bitmapWidth,
    int bitmapHeight,
    const RECT& targetRect,
    int dpi,
    bool zh) const {
    if (!m_scanInProgress || !pixels || bitmapWidth <= 0 || bitmapHeight <= 0 ||
        targetRect.right <= targetRect.left || targetRect.bottom <= targetRect.top) {
        return;
    }
    Gdiplus::Bitmap canvas(
        bitmapWidth,
        bitmapHeight,
        bitmapWidth * 4,
        PixelFormat32bppARGB,
        reinterpret_cast<BYTE*>(pixels));
    Gdiplus::Graphics graphics(&canvas);
    RenderScanAnimationGraphics(
        graphics,
        targetRect,
        m_scanProgress,
        m_spinnerDeg,
        m_scanStars,
        POINT{ 0, 0 },
        dpi,
        zh);
}
