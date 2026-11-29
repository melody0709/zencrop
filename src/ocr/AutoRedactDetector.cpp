#include "ocr/AutoRedactDetector.h"

#ifdef ZENCROP_WITH_OPENCV_DBPOST
#include <opencv2/imgproc.hpp>
#endif

#include <algorithm>
#include <cmath>
#include <regex>

namespace {

double CharVisualWeightLocal(wchar_t ch) {
    if (ch <= 0x0020) return 0.45;
    if (ch >= 0x4E00 && ch <= 0x9FFF) return 1.0;
    if (ch >= 0x3000 && ch <= 0x30FF) return 1.0;
    if (ch >= 0xFF00 && ch <= 0xFFEF) return 1.0;
    if (ch == L'i' || ch == L'l' || ch == L'I' || ch == L'.' || ch == L':' || ch == L'-') return 0.35;
    return 0.62;
}

RECT EstimateSubstringRectFromLine(
    const OcrTextLineBox& line,
    size_t charStart,
    size_t charEnd,
    int imageWidth,
    int imageHeight,
    int safeMarginPx) {
    if (!line.words.empty()) {
        size_t cursor = 0;
        bool hasAny = false;
        RECT merged = {};
        for (const auto& w : line.words) {
            const size_t pos = line.text.find(w.text, cursor);
            if (pos == std::wstring::npos) continue;
            const size_t wEnd = pos + w.text.size();
            cursor = wEnd;
            if (wEnd > charStart && pos < charEnd &&
                w.bounds.right > w.bounds.left && w.bounds.bottom > w.bounds.top) {
                if (!hasAny) {
                    merged = w.bounds;
                    hasAny = true;
                } else {
                    merged.left = (std::min)(merged.left, w.bounds.left);
                    merged.top = (std::min)(merged.top, w.bounds.top);
                    merged.right = (std::max)(merged.right, w.bounds.right);
                    merged.bottom = (std::max)(merged.bottom, w.bounds.bottom);
                }
            }
        }
        if (hasAny) {
            merged.left = (std::max)(0L, merged.left - safeMarginPx);
            merged.right = (std::min)(static_cast<LONG>(imageWidth), merged.right + safeMarginPx);
            return merged;
        }
    }

    double totalW = 0.0;
    double startW = 0.0;
    double endW = 0.0;
    for (size_t i = 0; i < line.text.size(); ++i) {
        const double wt = CharVisualWeightLocal(line.text[i]);
        if (i < charStart) startW += wt;
        if (i < charEnd) endW += wt;
        totalW += wt;
    }
    if (totalW <= 0.0) totalW = 1.0;

    const LONG lineW = (std::max)(1L, line.bounds.right - line.bounds.left);
    LONG left = line.bounds.left + static_cast<LONG>(std::floor(lineW * (startW / totalW))) - safeMarginPx;
    LONG right = line.bounds.left + static_cast<LONG>(std::ceil(lineW * (endW / totalW))) + safeMarginPx;
    left = (std::clamp)(left, 0L, static_cast<LONG>(imageWidth));
    right = (std::clamp)(right, 0L, static_cast<LONG>(imageWidth));
    if (right <= left) right = (std::min)(static_cast<LONG>(imageWidth), left + 2L);
    return RECT{
        left,
        (std::max)(0L, line.bounds.top),
        right,
        (std::min)(static_cast<LONG>(imageHeight), line.bounds.bottom)
    };
}

bool RectsSignificantlyOverlap(const RECT& a, const RECT& b) {
    RECT inter = {};
    if (!IntersectRect(&inter, &a, &b)) return false;
    const int ia = static_cast<int>((inter.right - inter.left) * (inter.bottom - inter.top));
    const int aa = static_cast<int>((a.right - a.left) * (a.bottom - a.top));
    const int ba = static_cast<int>((b.right - b.left) * (b.bottom - b.top));
    return ia > 0 && ia * 2 >= (std::min)(aa, ba);
}

void AppendRegexMatches(
    const OcrTextLineBox& line,
    const std::wregex& re,
    AutoRedactKind kind,
    int imageWidth,
    int imageHeight,
    int safeMarginPx,
    bool wholeLineFallback,
    std::vector<AutoRedactCandidate>& out) {
    const RECT fullLine = RECT{
        (std::clamp)(line.bounds.left, 0L, static_cast<LONG>(imageWidth)),
        (std::clamp)(line.bounds.top, 0L, static_cast<LONG>(imageHeight)),
        (std::clamp)(line.bounds.right, 0L, static_cast<LONG>(imageWidth)),
        (std::clamp)(line.bounds.bottom, 0L, static_cast<LONG>(imageHeight))
    };
    if (fullLine.right <= fullLine.left || fullLine.bottom <= fullLine.top) return;

    auto it = std::wsregex_iterator(line.text.begin(), line.text.end(), re);
    auto end = std::wsregex_iterator();
    for (; it != end; ++it) {
        const size_t pos = static_cast<size_t>(it->position());
        const size_t len = static_cast<size_t>(it->length());
        if (len == 0) continue;

        RECT box = wholeLineFallback
            ? fullLine
            : EstimateSubstringRectFromLine(line, pos, pos + len, imageWidth, imageHeight, safeMarginPx);
        if (box.right <= box.left || box.bottom <= box.top) continue;

        bool merged = false;
        for (auto& existing : out) {
            if (RectsSignificantlyOverlap(existing.bounds, box)) {
                merged = true;
                break;
            }
        }
        if (!merged) {
            out.push_back(AutoRedactCandidate{ box, fullLine, kind, it->str() });
        }
    }
}

} // namespace

std::vector<AutoRedactCandidate> DetectPiiInOcrLines(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight,
    int safeMarginPx,
    bool wholeLineFallback) {
    std::vector<AutoRedactCandidate> out;
    if (lines.empty() || imageWidth <= 0 || imageHeight <= 0) return out;

    static const std::wregex kEmailRe(L"[A-Za-z0-9._%+\\-]+@[A-Za-z0-9.\\-]+\\.[A-Za-z]{2,}");
    static const std::wregex kTokenRe(L"(?:sk-[A-Za-z0-9]{12,}|ghp_[A-Za-z0-9]{16,}|AIza[A-Za-z0-9_\\-]{16,}|Bearer\\s+[A-Za-z0-9._\\-]{12,})");
    static const std::wregex kIdCardRe(L"\\b[1-9]\\d{5}(?:19|20)\\d{2}(?:0[1-9]|1[0-2])(?:0[1-9]|[12]\\d|3[01])\\d{3}[0-9Xx]\\b");
    static const std::wregex kBankCardRe(L"\\b\\d{4}[ \\-]?\\d{4}[ \\-]?\\d{4}[ \\-]?\\d{4,7}\\b");
    static const std::wregex kCnPhoneRe(L"(?:\\+?86[-\\s]?)?1[3-9]\\d[-\\s]?\\d{4}[-\\s]?\\d{4}\\b");
    static const std::wregex kIpRe(L"\\b(?:25[0-5]|2[0-4]\\d|[01]?\\d\\d?)\\.(?:25[0-5]|2[0-4]\\d|[01]?\\d\\d?)\\.(?:25[0-5]|2[0-4]\\d|[01]?\\d\\d?)\\.(?:25[0-5]|2[0-4]\\d|[01]?\\d\\d?)\\b");

    for (const auto& line : lines) {
        if (line.text.empty()) continue;
        AppendRegexMatches(line, kTokenRe, AutoRedactKind::TokenKey, imageWidth, imageHeight, safeMarginPx, wholeLineFallback, out);
        AppendRegexMatches(line, kEmailRe, AutoRedactKind::Email, imageWidth, imageHeight, safeMarginPx, wholeLineFallback, out);
        AppendRegexMatches(line, kIdCardRe, AutoRedactKind::IdCard, imageWidth, imageHeight, safeMarginPx, wholeLineFallback, out);
        AppendRegexMatches(line, kBankCardRe, AutoRedactKind::BankCard, imageWidth, imageHeight, safeMarginPx, wholeLineFallback, out);
        AppendRegexMatches(line, kCnPhoneRe, AutoRedactKind::Phone, imageWidth, imageHeight, safeMarginPx, wholeLineFallback, out);
        AppendRegexMatches(line, kIpRe, AutoRedactKind::IpAddress, imageWidth, imageHeight, safeMarginPx, wholeLineFallback, out);
    }
    return out;
}

std::vector<AutoRedactCandidate> DetectVisualRedactRegions(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken) {
    std::vector<AutoRedactCandidate> out;
    if (!pixelsTopDown || width < 48 || height < 48 || stopToken.stop_requested()) return out;

#ifdef ZENCROP_WITH_OPENCV_DBPOST
    try {
        cv::Mat bgra(height, width, CV_8UC4, const_cast<DWORD*>(pixelsTopDown));
        cv::Mat gray, grad;
        cv::cvtColor(bgra, gray, cv::COLOR_BGRA2GRAY);
        if (stopToken.stop_requested()) return {};
        cv::Mat edges;
        cv::Canny(gray, edges, 60, 160);
        if (stopToken.stop_requested()) return {};
        cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(5, 5));
        cv::dilate(edges, grad, kernel);
        if (stopToken.stop_requested()) return {};

        cv::Mat labels, stats, centroids;
        const int numLabels = cv::connectedComponentsWithStats(grad, labels, stats, centroids, 8, CV_32S);
        for (int i = 1; i < numLabels; ++i) {
            if ((i & 63) == 0 && stopToken.stop_requested()) return {};
            const int x = stats.at<int>(i, cv::CC_STAT_LEFT);
            const int y = stats.at<int>(i, cv::CC_STAT_TOP);
            const int w = stats.at<int>(i, cv::CC_STAT_WIDTH);
            const int h = stats.at<int>(i, cv::CC_STAT_HEIGHT);
            if (w < 28 || h < 28 || w > 120 || h > 120) continue;
            const double aspect = static_cast<double>(w) / static_cast<double>(h);
            if (aspect < 0.78 || aspect > 1.28) continue;
            // Compact square avatar heuristic near left/right edge of chat messages.
            if (x < width / 4 || x + w > (width * 3) / 4) {
                RECT rc = { x, y, x + w, y + h };
                out.push_back(AutoRedactCandidate{ rc, rc, AutoRedactKind::AvatarOrBubble, L"[Avatar]" });
            }
        }
    } catch (...) {
        return {};
    }
#else
    (void)pixelsTopDown;
    (void)width;
    (void)height;
#endif
    return out;
}
