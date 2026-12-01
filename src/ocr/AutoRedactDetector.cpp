#include "ocr/AutoRedactDetector.h"

#ifdef ZENCROP_WITH_OPENCV_DBPOST
#include <opencv2/imgproc.hpp>
#endif

#include <algorithm>
#include <climits>
#include <cmath>
#include <regex>
#include <unordered_map>
#include <utility>

namespace {

constexpr double kPi = 3.14159265358979323846;

#ifdef ZENCROP_WITH_OPENCV_DBPOST
cv::Rect ComputeContourBoundingRect(const std::vector<cv::Point>& pts) {
    if (pts.empty()) return {};
    int minX = pts[0].x;
    int maxX = pts[0].x;
    int minY = pts[0].y;
    int maxY = pts[0].y;
    for (size_t i = 1; i < pts.size(); ++i) {
        minX = (std::min)(minX, pts[i].x);
        maxX = (std::max)(maxX, pts[i].x);
        minY = (std::min)(minY, pts[i].y);
        maxY = (std::max)(maxY, pts[i].y);
    }
    return cv::Rect(minX, minY, maxX - minX + 1, maxY - minY + 1);
}

double ComputeContourArea(const std::vector<cv::Point>& pts) {
    if (pts.size() < 3) return 0.0;
    double area2 = 0.0;
    for (size_t i = 0; i < pts.size(); ++i) {
        const cv::Point& p0 = pts[i];
        const cv::Point& p1 = pts[(i + 1) % pts.size()];
        area2 += static_cast<double>(p0.x) * static_cast<double>(p1.y) -
                 static_cast<double>(p1.x) * static_cast<double>(p0.y);
    }
    return std::abs(area2) * 0.5;
}

double ComputeClosedContourArcLength(const std::vector<cv::Point>& pts) {
    if (pts.size() < 2) return 0.0;
    double len = 0.0;
    for (size_t i = 0; i < pts.size(); ++i) {
        const cv::Point& p0 = pts[i];
        const cv::Point& p1 = pts[(i + 1) % pts.size()];
        len += std::hypot(static_cast<double>(p1.x - p0.x), static_cast<double>(p1.y - p0.y));
    }
    return len;
}
#endif

double CharVisualWeightLocal(wchar_t ch) {
    if (ch <= 0x0020) return 0.45;
    if (ch >= 0x4E00 && ch <= 0x9FFF) return 1.0;
    if (ch >= 0x3000 && ch <= 0x30FF) return 1.0;
    if (ch >= 0xFF00 && ch <= 0xFFEF) return 1.0;
    if (ch == L'i' || ch == L'l' || ch == L'I' || ch == L'.' || ch == L':' || ch == L'-') return 0.35;
    return 0.62;
}

RECT ClampRectToImage(RECT rc, int width, int height) {
    rc.left = (std::max)(0L, (std::min)(rc.left, static_cast<LONG>(width)));
    rc.top = (std::max)(0L, (std::min)(rc.top, static_cast<LONG>(height)));
    rc.right = (std::max)(0L, (std::min)(rc.right, static_cast<LONG>(width)));
    rc.bottom = (std::max)(0L, (std::min)(rc.bottom, static_cast<LONG>(height)));
    return rc;
}

long long RectArea(const RECT& r) {
    if (r.right <= r.left || r.bottom <= r.top) return 0;
    return static_cast<long long>(r.right - r.left) * static_cast<long long>(r.bottom - r.top);
}

// Symmetric overlap check: intersection covers >= ratio of BOTH rectangles.
bool RectsSymmetricallyOverlap(const RECT& a, const RECT& b, double minRatio) {
    const long long areaA = RectArea(a);
    const long long areaB = RectArea(b);
    if (areaA <= 0 || areaB <= 0) return false;
    RECT inter = {};
    if (!IntersectRect(&inter, &a, &b)) return false;
    const double areaI = static_cast<double>(RectArea(inter));
    return (areaI / static_cast<double>(areaA) >= minRatio) &&
           (areaI / static_cast<double>(areaB) >= minRatio);
}

bool RectContainsWithTolerance(const RECT& outer, const RECT& inner, double containmentRatio) {
    const long long innerArea = RectArea(inner);
    if (innerArea <= 0) return false;
    RECT inter = {};
    if (!IntersectRect(&inter, &outer, &inner)) return false;
    return static_cast<double>(RectArea(inter)) / static_cast<double>(innerArea) >= containmentRatio;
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
            merged.top = (std::max)(0L, merged.top);
            merged.right = (std::min)(static_cast<LONG>(imageWidth), merged.right + safeMarginPx);
            merged.bottom = (std::min)(static_cast<LONG>(imageHeight), merged.bottom);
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

struct CharSpanMatch {
    size_t start = 0;
    size_t end = 0;
    AutoRedactKind kind = AutoRedactKind::Text;
    std::wstring text;
};

bool SpansOverlap(const std::vector<CharSpanMatch>& spans, size_t start, size_t end) {
    for (const auto& s : spans) {
        if (start < s.end && s.start < end) {
            return true;
        }
    }
    return false;
}

void TrimUrlMatchSpan(const std::wstring& text, size_t pos, size_t& len) {
    auto isTrailingUrlPunct = [](wchar_t ch) {
        return ch == L'.' || ch == L',' || ch == L';' || ch == L':' ||
               ch == L'!' || ch == L'?' || ch == L']' || ch == L'}' ||
               ch == L'>' || ch == L'"' || ch == L'\'';
    };
    while (len > 0) {
        const wchar_t tail = text[pos + len - 1];
        if (isTrailingUrlPunct(tail)) {
            --len;
            continue;
        }
        if (tail == L')') {
            int balance = 0;
            for (size_t i = 0; i < len - 1; ++i) {
                if (text[pos + i] == L'(') ++balance;
                else if (text[pos + i] == L')' && balance > 0) --balance;
            }
            if (balance == 0) {
                --len;
                continue;
            }
        }
        break;
    }
}

void MatchLineRegexPriority(
    const std::wstring& text,
    const std::wregex& re,
    AutoRedactKind kind,
    size_t minLength,
    std::vector<CharSpanMatch>& spans) {
    auto it = std::wsregex_iterator(text.begin(), text.end(), re);
    auto end = std::wsregex_iterator();
    for (; it != end; ++it) {
        const size_t pos = static_cast<size_t>(it->position());
        size_t len = static_cast<size_t>(it->length());
        if (kind == AutoRedactKind::Url) {
            TrimUrlMatchSpan(text, pos, len);
        }
        if (len < minLength) continue;
        if (SpansOverlap(spans, pos, pos + len)) continue;
        spans.push_back(CharSpanMatch{ pos, pos + len, kind, text.substr(pos, len) });
    }
}

bool StartsWithHttpSchemeLocal(std::wstring_view text) {
    size_t i = 0;
    while (i < text.size() && (text[i] == L' ' || text[i] == L'\t')) ++i;
    const std::wstring_view trimmed = text.substr(i);
    auto startsCaseInsensitive = [&](std::wstring_view prefix) {
        if (trimmed.size() < prefix.size()) return false;
        for (size_t k = 0; k < prefix.size(); ++k) {
            wchar_t a = trimmed[k];
            if (a >= L'A' && a <= L'Z') a = static_cast<wchar_t>(a - L'A' + L'a');
            if (a != prefix[k]) return false;
        }
        return true;
    };
    return startsCaseInsensitive(L"http://") || startsCaseInsensitive(L"https://");
}

struct ParagraphBlockLocal {
    RECT bounds = {};
    RECT lastLineBounds = {};
    bool hasUrlLine = false;
    bool coveredBySinglePii = false;
    std::vector<size_t> lineIndices;
    std::wstring joinedText;
};

bool CanMergeLineIntoParagraphBlock(
    const ParagraphBlockLocal& block,
    const OcrTextLineBox& line,
    const RECT& lineRect,
    bool lineIsUrl) {
    if (block.hasUrlLine || lineIsUrl) {
        return false;
    }
    const long long lastH = (std::max)(1L, block.lastLineBounds.bottom - block.lastLineBounds.top);
    const long long curH = (std::max)(1L, lineRect.bottom - lineRect.top);
    const double minH = static_cast<double>((std::min)(lastH, curH));
    const double maxH = static_cast<double>((std::max)(lastH, curH));
    const double avgH = 0.5 * static_cast<double>(lastH + curH);
    if (maxH > 1.55 * minH) {
        return false;
    }

    const long long blockW = (std::max)(1L, block.bounds.right - block.bounds.left);
    const long long curW = (std::max)(1L, lineRect.right - lineRect.left);

    // Same-line adjacent OCR chunks on virtually identical baseline.
    const double topDiff = std::abs(static_cast<double>(lineRect.top - block.lastLineBounds.top));
    const double bottomDiff = std::abs(static_cast<double>(lineRect.bottom - block.lastLineBounds.bottom));
    if (topDiff <= 0.40 * minH && bottomDiff <= 0.45 * minH) {
        const long long gapX = lineRect.left - block.lastLineBounds.right;
        if (gapX >= -static_cast<long long>(0.35 * avgH) &&
            gapX <= static_cast<long long>(1.8 * avgH)) {
            return true;
        }
    }

    // Stacked wrapped lines inside the same paragraph/column.
    const double vGap = static_cast<double>(lineRect.top - block.lastLineBounds.bottom);
    if (vGap < -0.30 * minH || vGap > 0.85 * minH) {
        return false;
    }

    const long long leftDiff = std::abs(lineRect.left - block.bounds.left);
    const bool leftAligned = static_cast<double>(leftDiff) <= 2.4 * avgH;
    const long long interLeft = (std::max)(block.bounds.left, lineRect.left);
    const long long interRight = (std::min)(block.bounds.right, lineRect.right);
    const long long horizOverlap = (std::max)(0LL, interRight - interLeft);
    const bool strongHorizOverlap = static_cast<double>(horizOverlap) >= 0.30 * static_cast<double>((std::min)(blockW, curW));
    const bool blockInsideOrBelow =
        lineRect.left >= block.bounds.left - static_cast<long long>(2.0 * avgH) &&
        lineRect.left < block.bounds.right;

    return (leftAligned || strongHorizOverlap) && blockInsideOrBelow;
}

std::vector<ParagraphBlockLocal> BuildParagraphBlocksLocal(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight) {
    std::vector<size_t> order;
    order.reserve(lines.size());
    for (size_t i = 0; i < lines.size(); ++i) {
        if (lines[i].text.empty()) continue;
        const RECT r = ClampRectToImage(lines[i].bounds, imageWidth, imageHeight);
        if (r.right - r.left < 2 || r.bottom - r.top < 2) continue;
        order.push_back(i);
    }

    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        const RECT ra = ClampRectToImage(lines[a].bounds, imageWidth, imageHeight);
        const RECT rb = ClampRectToImage(lines[b].bounds, imageWidth, imageHeight);
        const long long minH = (std::max)(1L, (std::min)(ra.bottom - ra.top, rb.bottom - rb.top));
        if (std::abs(ra.top - rb.top) > minH / 2) {
            return ra.top < rb.top;
        }
        if (ra.left != rb.left) return ra.left < rb.left;
        return ra.top < rb.top;
    });

    std::vector<ParagraphBlockLocal> blocks;
    for (size_t idx : order) {
        const OcrTextLineBox& line = lines[idx];
        const RECT rc = ClampRectToImage(line.bounds, imageWidth, imageHeight);
        const bool isUrlLine = StartsWithHttpSchemeLocal(line.text);

        int matchedBlock = -1;
        for (int bi = static_cast<int>(blocks.size()) - 1; bi >= 0; --bi) {
            // Bound vertical lookback cleanly for large multi-column pages.
            if (rc.top - blocks[bi].bounds.bottom > (std::max)(240L, (rc.bottom - rc.top) * 6L)) {
                continue;
            }
            if (CanMergeLineIntoParagraphBlock(blocks[bi], line, rc, isUrlLine)) {
                matchedBlock = bi;
                break;
            }
        }

        if (matchedBlock >= 0) {
            ParagraphBlockLocal& blk = blocks[matchedBlock];
            blk.bounds.left = (std::min)(blk.bounds.left, rc.left);
            blk.bounds.top = (std::min)(blk.bounds.top, rc.top);
            blk.bounds.right = (std::max)(blk.bounds.right, rc.right);
            blk.bounds.bottom = (std::max)(blk.bounds.bottom, rc.bottom);
            const long long minH = (std::max)(1L, (std::min)(blk.lastLineBounds.bottom - blk.lastLineBounds.top, rc.bottom - rc.top));
            const bool sameBaseline = std::abs(rc.top - blk.lastLineBounds.top) <= (minH * 2) / 5;
            blk.joinedText += sameBaseline ? L" " : L"\n";
            blk.joinedText += line.text;
            blk.lastLineBounds = rc;
            blk.lineIndices.push_back(idx);
        } else {
            ParagraphBlockLocal blk;
            blk.bounds = rc;
            blk.lastLineBounds = rc;
            blk.hasUrlLine = isUrlLine;
            blk.lineIndices.push_back(idx);
            blk.joinedText = line.text;
            blocks.push_back(std::move(blk));
        }
    }
    return blocks;
}

int HorizontalGapAtScanline(const RECT& avatar, const RECT& target, int scanY) {
    if (scanY < target.top || scanY > target.bottom) {
        return INT_MAX;
    }
    int gapLeft = 0;
    if (target.left <= avatar.left) {
        gapLeft = (target.right >= avatar.left) ? 0 : (avatar.left - target.right);
    } else {
        gapLeft = target.left - avatar.left;
    }
    int gapRight = 0;
    if (target.left <= avatar.right) {
        gapRight = (target.right >= avatar.right) ? 0 : (avatar.right - target.right);
    } else {
        gapRight = target.left - avatar.right;
    }
    return (std::min)(gapLeft, gapRight);
}

#ifdef ZENCROP_WITH_OPENCV_DBPOST
bool ComputeTop2GrayHistogramCoverage(const cv::Mat& grayRoi, double& outTop2Ratio, double& outMaskRatio) {
    if (grayRoi.empty() || grayRoi.rows <= 0 || grayRoi.cols <= 0) return false;
    const int totalPixels = grayRoi.rows * grayRoi.cols;
    if (totalPixels <= 0) return false;

    const int histSize = 256;
    const float range[] = { 0.0f, 256.0f };
    const float* histRange = { range };
    cv::Mat hist;
    cv::calcHist(&grayRoi, 1, nullptr, cv::Mat(), hist, 1, &histSize, &histRange, true, false);
    if (hist.empty()) return false;

    float best1 = 0.0f;
    float best2 = 0.0f;
    for (int i = 0; i < 256; ++i) {
        const float v = hist.at<float>(i);
        if (v > best1) {
            best2 = best1;
            best1 = v;
        } else if (v > best2) {
            best2 = v;
        }
    }
    outTop2Ratio = static_cast<double>(best1 + best2) / static_cast<double>(totalPixels);

    // Measure contrast relative to dominant bin center.
    cv::Mat fgMask = grayRoi > 16;
    outMaskRatio = static_cast<double>(cv::countNonZero(fgMask)) / static_cast<double>(totalPixels);
    return true;
}

bool ComputeDctHashFromGray(const cv::Mat& grayRoi, std::array<uint8_t, 64>& outBits) {
    outBits.fill(0);
    if (grayRoi.empty() || grayRoi.cols < 1 || grayRoi.rows < 1) return false;

    cv::Mat resized;
    cv::resize(grayRoi, resized, cv::Size(32, 32), 0.0, 0.0, cv::INTER_LINEAR);
    cv::Mat f32;
    resized.convertTo(f32, CV_32F, 1.0);
    cv::Mat dctMat;
    cv::dct(f32, dctMat);

    float coeffs[63] = {};
    int idx = 0;
    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 8; ++c) {
            if (r == 0 && c == 0) continue;
            coeffs[idx++] = dctMat.at<float>(r, c);
        }
    }
    float sorted[63];
    std::copy(std::begin(coeffs), std::end(coeffs), std::begin(sorted));
    std::nth_element(std::begin(sorted), std::begin(sorted) + 31, std::end(sorted));
    const float median = sorted[31];

    outBits[0] = 0;
    for (int r = 0; r < 8; ++r) {
        for (int c = 0; c < 8; ++c) {
            if (r == 0 && c == 0) continue;
            outBits[r * 8 + c] = (dctMat.at<float>(r, c) > median) ? 1 : 0;
        }
    }
    return true;
}
#endif

} // namespace

std::wstring NormalizeAutoRedactPunctuation(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (wchar_t ch : text) {
        switch (ch) {
        case L'\uff08': out.push_back(L'('); break;
        case L'\uff09': out.push_back(L')'); break;
        case L'\uff3b': out.push_back(L'{'); break;
        case L'\uff3d': out.push_back(L'}'); break;
        case L'\u3010': out.push_back(L'['); break;
        case L'\u3011': out.push_back(L']'); break;
        case L'\u3014': out.push_back(L'['); break;
        case L'\u3015': out.push_back(L']'); break;
        case L'\u300a': out.push_back(L'<'); break;
        case L'\u300b': out.push_back(L'>'); break;
        default: out.push_back(ch); break;
        }
    }
    return out;
}

bool ComputeDctPerceptualHash64(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    RECT roi,
    std::array<uint8_t, 64>& outBits) {
    outBits.fill(0);
    if (!pixelsTopDown || width <= 0 || height <= 0) return false;
    roi = ClampRectToImage(roi, width, height);
    if (roi.right <= roi.left || roi.bottom <= roi.top) return false;

#ifdef ZENCROP_WITH_OPENCV_DBPOST
    try {
        cv::Mat bgra(height, width, CV_8UC4, const_cast<DWORD*>(pixelsTopDown));
        cv::Rect cvRoi(roi.left, roi.top, roi.right - roi.left, roi.bottom - roi.top);
        cv::Mat cropGray;
        cv::cvtColor(bgra(cvRoi), cropGray, cv::COLOR_BGRA2GRAY);
        return ComputeDctHashFromGray(cropGray, outBits);
    } catch (...) {
        return false;
    }
#else
    (void)pixelsTopDown;
    (void)width;
    (void)height;
    (void)roi;
    return false;
#endif
}

int HammingDistance64(const std::array<uint8_t, 64>& a, const std::array<uint8_t, 64>& b) {
    int dist = 0;
    for (size_t i = 0; i < 64; ++i) {
        if ((a[i] != 0) != (b[i] != 0)) {
            ++dist;
        }
    }
    return dist;
}

std::vector<OcrTextLineBox> GroupOcrLinesIntoParagraphBlocks(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight) {
    std::vector<OcrTextLineBox> out;
    if (lines.empty() || imageWidth <= 0 || imageHeight <= 0) return out;
    const auto blocks = BuildParagraphBlocksLocal(lines, imageWidth, imageHeight);
    out.reserve(blocks.size());
    for (const auto& blk : blocks) {
        OcrTextLineBox box;
        box.bounds = blk.bounds;
        box.text = blk.joinedText;
        out.push_back(std::move(box));
    }
    return out;
}

std::vector<AutoRedactCandidate> DetectPiiInOcrLines(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight,
    int safeMarginPx,
    bool wholeLineFallback) {
    std::vector<AutoRedactCandidate> out;
    if (lines.empty() || imageWidth <= 0 || imageHeight <= 0) return out;

    static const std::wregex kEmailRe(L"\\b[A-Za-z0-9._%+\\-]+@[A-Za-z0-9.\\-]+\\.[A-Za-z]{2,}\\b");
    static const std::wregex kTokenRe(L"(?:sk-[A-Za-z0-9]{12,}|ghp_[A-Za-z0-9]{16,}|AIza[A-Za-z0-9_\\-]{16,}|Bearer\\s+[A-Za-z0-9._\\-]{12,})");
    static const std::wregex kIdCardRe(L"\\b[1-9]\\d{5}(?:19|20)\\d{2}(?:0[1-9]|1[0-2])(?:0[1-9]|[12]\\d|3[01])\\d{3}[0-9Xx]\\b");
    static const std::wregex kCnPhoneRe(L"(?:\\+86[-\\s]?|\\b(?:86[-\\s]?)?)(?:13[0-9]|14[01456879]|15[0-35-9]|16[2567]|17[0-8]|18[0-9]|19[0-35-9])[-\\s]?\\d{4}[-\\s]?\\d{4}\\b");
    static const std::wregex kBankCardRe(L"\\b\\d{4}[ \\-]?\\d{4}[ \\-]?\\d{4}[ \\-]?\\d{4,7}\\b");
    static const std::wregex kIpRe(L"\\b(?:(?:25[0-5]|2[0-4]\\d|[01]?\\d\\d?)\\.){3}(?:25[0-5]|2[0-4]\\d|[01]?\\d\\d?)\\b");
    static const std::wregex kUrlRe(L"\\bhttps?://[A-Za-z0-9\\-._~:/?#\\[\\]@!$&'()*+,;=%]+");
    static const std::wregex kNumberRe(L"\\b[\\d.,]{3,}\\b");

    const std::vector<ParagraphBlockLocal> blocks = BuildParagraphBlocksLocal(lines, imageWidth, imageHeight);
    for (const auto& blk : blocks) {
        bool singleLineFullyCoveredByOnePii = false;
        for (size_t bi = 0; bi < blk.lineIndices.size(); ++bi) {
            const auto& line = lines[blk.lineIndices[bi]];
            const RECT fullLine = ClampRectToImage(line.bounds, imageWidth, imageHeight);
            if (fullLine.right - fullLine.left < 2 || fullLine.bottom - fullLine.top < 2) continue;

            std::vector<CharSpanMatch> spans;
            MatchLineRegexPriority(line.text, kEmailRe, AutoRedactKind::Email, 1, spans);
            MatchLineRegexPriority(line.text, kTokenRe, AutoRedactKind::TokenKey, 1, spans);
            MatchLineRegexPriority(line.text, kIdCardRe, AutoRedactKind::IdCard, 1, spans);
            MatchLineRegexPriority(line.text, kBankCardRe, AutoRedactKind::BankCard, 1, spans);
            MatchLineRegexPriority(line.text, kCnPhoneRe, AutoRedactKind::Phone, 1, spans);
            MatchLineRegexPriority(line.text, kIpRe, AutoRedactKind::IpAddress, 1, spans);
            MatchLineRegexPriority(line.text, kUrlRe, AutoRedactKind::Url, 1, spans);
            MatchLineRegexPriority(line.text, kNumberRe, AutoRedactKind::Number, 2, spans);

            std::sort(spans.begin(), spans.end(), [](const CharSpanMatch& a, const CharSpanMatch& b) {
                return a.start < b.start;
            });

            if (blk.lineIndices.size() == 1 && spans.size() == 1 &&
                spans[0].start == 0 && spans[0].end >= line.text.size()) {
                singleLineFullyCoveredByOnePii = true;
            }

            for (const auto& span : spans) {
                RECT box = wholeLineFallback
                    ? fullLine
                    : EstimateSubstringRectFromLine(line, span.start, span.end, imageWidth, imageHeight, safeMarginPx);
                box = ClampRectToImage(box, imageWidth, imageHeight);
                if (box.right <= box.left || box.bottom <= box.top) continue;

                AutoRedactCandidate item;
                item.bounds = box;
                item.fullLineBounds = fullLine;
                item.kind = span.kind;
                item.autoEnabled = AutoRedactKindDefaultEnabled(span.kind);
                item.matchedText = span.text;
                out.push_back(std::move(item));
            }
        }

        // Emit one unified paragraph-level Text candidate covering the whole block unless
        // a single-line block was already 100% matched by a single PII item.
        if (blk.lineIndices.size() > 1 || !singleLineFullyCoveredByOnePii) {
            AutoRedactCandidate paraItem;
            paraItem.bounds = blk.bounds;
            paraItem.fullLineBounds = blk.bounds;
            paraItem.kind = AutoRedactKind::Text;
            paraItem.autoEnabled = AutoRedactKindDefaultEnabled(AutoRedactKind::Text);
            paraItem.matchedText = blk.joinedText;
            out.push_back(std::move(paraItem));
        }
    }
    return out;
}

std::vector<AutoRedactCandidate> DetectVisualRedactRegions(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken,
    const std::vector<RECT>& shieldedRects) {
    std::vector<AutoRedactCandidate> out;
    if (!pixelsTopDown || width < 32 || height < 32 || stopToken.stop_requested()) return out;

#ifdef ZENCROP_WITH_OPENCV_DBPOST
    try {
        cv::Mat bgra(height, width, CV_8UC4, const_cast<DWORD*>(pixelsTopDown));
        cv::Mat gray;
        cv::cvtColor(bgra, gray, cv::COLOR_BGRA2GRAY);
        if (stopToken.stop_requested()) return {};

        // Outer morphological gradient (dilate(gray, 3x3) - gray) preserves clean UI/avatar boundaries
        // on both light and dark backgrounds without blurring stroke halos across glyphs.
        cv::Mat kernel = cv::getStructuringElement(cv::MORPH_RECT, cv::Size(3, 3));
        cv::Mat dilated;
        cv::dilate(gray, dilated, kernel);
        cv::Mat outerGrad;
        cv::absdiff(dilated, gray, outerGrad);

        cv::Mat binary;
        cv::threshold(outerGrad, binary, 10.0, 255.0, cv::THRESH_BINARY);
        if (stopToken.stop_requested()) return {};

        // Shield recognized OCR text regions & QR codes before Hough/contours so glyph strokes
        // never fragment into hundreds of false Button boxes (especially on dark-mode captures).
        for (const RECT& rawShield : shieldedRects) {
            RECT sr = ClampRectToImage(rawShield, width, height);
            sr.left = (std::max)(0L, sr.left - 1L);
            sr.top = (std::max)(0L, sr.top - 1L);
            sr.right = (std::min)(static_cast<LONG>(width), sr.right + 1L);
            sr.bottom = (std::min)(static_cast<LONG>(height), sr.bottom + 1L);
            if (sr.right > sr.left && sr.bottom > sr.top) {
                binary(cv::Rect(sr.left, sr.top, sr.right - sr.left, sr.bottom - sr.top)).setTo(0);
            }
        }
        if (stopToken.stop_requested()) return {};

        std::vector<cv::Vec4i> houghLines;
        const double minLineLen = (width > 800 || height > 800) ? 150.0 : 100.0;
        cv::HoughLinesP(binary, houghLines, 1.0, kPi / 180.0, 50, minLineLen, 0.0);
        for (const auto& l : houghLines) {
            const double dx = static_cast<double>(l[2] - l[0]);
            const double dy = static_cast<double>(l[3] - l[1]);
            // Erase long nearly-axis-aligned separator bars/window frames.
            if (std::abs(dx) < 3.0 || std::abs(dy) < 3.0) {
                cv::line(binary, cv::Point(l[0], l[1]), cv::Point(l[2], l[3]), cv::Scalar(0), 3);
            }
        }
        if (stopToken.stop_requested()) return {};

        cv::Mat closed;
        cv::morphologyEx(binary, closed, cv::MORPH_CLOSE, kernel);

        std::vector<std::vector<cv::Point>> contours;
        cv::findContours(closed, contours, cv::RETR_EXTERNAL, cv::CHAIN_APPROX_SIMPLE);
        if (stopToken.stop_requested()) return {};

        for (size_t ci = 0; ci < contours.size(); ++ci) {
            if ((ci & 63) == 0 && stopToken.stop_requested()) return {};
            const cv::Rect br = ComputeContourBoundingRect(contours[ci]);
            if (br.width < 3 || br.height < 3) continue;
            // Filter out near-fullscreen borders or tiny noise (< 10 px area).
            if (br.width > static_cast<int>(width * 0.85) && br.height > static_cast<int>(height * 0.85)) continue;
            const double contourArea = ComputeContourArea(contours[ci]);
            if (contourArea < 10.0) continue;

            // Avoid matching huge background panels as avatars/buttons.
            if (br.width > 240 && br.height > 240) continue;

            const cv::Mat roiGray = gray(br);
            double top2Ratio = 1.0;
            double maskRatio = 0.0;
            if (!ComputeTop2GrayHistogramCoverage(roiGray, top2Ratio, maskRatio)) continue;
            if (cv::countNonZero(binary(br)) / static_cast<double>(br.width * br.height) > 0.8) continue;

            const double aspect = static_cast<double>(br.width) / static_cast<double>(br.height);
            AutoRedactKind kind = AutoRedactKind::Button;
            if (std::abs(aspect - 1.0) <= 0.1 && br.width >= 16 && br.height >= 16) {
                const double arc = ComputeClosedContourArcLength(contours[ci]);
                const double circ = (arc > 0.0) ? ((4.0 * kPi * contourArea) / (arc * arc)) : 0.0;
                if (circ > 0.6 && top2Ratio <= 0.4) {
                    kind = AutoRedactKind::Avatar;
                }
            } else if (br.width < 12 || br.height < 12) {
                continue;
            }

            RECT rc = { br.x, br.y, br.x + br.width, br.y + br.height };
            bool nestedOrDup = false;
            for (const auto& existing : out) {
                if (RectContainsWithTolerance(existing.bounds, rc, 0.9) ||
                    RectsSymmetricallyOverlap(existing.bounds, rc, 0.8)) {
                    nestedOrDup = true;
                    break;
                }
            }
            if (nestedOrDup) continue;

            AutoRedactCandidate item;
            item.bounds = rc;
            item.fullLineBounds = rc;
            item.kind = kind;
            item.autoEnabled = AutoRedactKindDefaultEnabled(kind);
            item.matchedText = (kind == AutoRedactKind::Avatar) ? L"[Avatar]" : L"[Button]";
            item.hasVisualHash = ComputeDctHashFromGray(roiGray, item.visualHash);
            out.push_back(std::move(item));
        }

        // CV-side promotion: compact Button boxes adjacent to the right of an Avatar -> Nickname.
        for (size_t ai = 0; ai < out.size(); ++ai) {
            if (out[ai].kind != AutoRedactKind::Avatar) continue;
            const RECT& av = out[ai].bounds;
            const int avW = static_cast<int>(av.right - av.left);
            const int avH = static_cast<int>(av.bottom - av.top);
            const int scanY = av.top + (avH / 4);
            for (size_t bi = 0; bi < out.size(); ++bi) {
                if (ai == bi || out[bi].kind != AutoRedactKind::Button) continue;
                const RECT& btn = out[bi].bounds;
                if (btn.left < av.left) continue;
                const int gap = HorizontalGapAtScanline(av, btn, scanY);
                if (gap == INT_MAX) continue;
                const int btnH = static_cast<int>(btn.bottom - btn.top);
                const double div = (static_cast<double>(btnH) > static_cast<double>(avH) / 2.3) ? 1.5 : 2.0;
                const int maxGap = static_cast<int>(static_cast<double>(avW) / div);
                if (gap < maxGap) {
                    out[bi].kind = AutoRedactKind::Nickname;
                    out[bi].autoEnabled = true;
                    out[bi].matchedText = L"[Nickname]";
                }
            }
        }

        // Visual pHash clustering for Avatar (< 13) and Button/Nickname (< 5).
        int nextGroupId = 1;
        for (size_t i = 0; i < out.size(); ++i) {
            if (out[i].groupId != 0) continue;
            out[i].groupId = nextGroupId++;
            if (!out[i].hasVisualHash) continue;
            const int threshold = (out[i].kind == AutoRedactKind::Avatar) ? 13 : 5;
            for (size_t j = i + 1; j < out.size(); ++j) {
                if (out[j].groupId != 0 || !out[j].hasVisualHash) continue;
                if (out[j].kind != out[i].kind) continue;
                if (HammingDistance64(out[i].visualHash, out[j].visualHash) < threshold) {
                    out[j].groupId = out[i].groupId;
                }
            }
        }
    } catch (...) {
        return {};
    }
#else
    (void)pixelsTopDown;
    (void)width;
    (void)height;
    (void)shieldedRects;
#endif
    return out;
}

std::vector<AutoRedactCandidate> BuildAutoRedactObjects(
    const std::vector<OcrTextLineBox>& lines,
    const std::vector<AutoRedactCandidate>& visualObjects,
    const std::vector<RECT>& qrBounds,
    int imageWidth,
    int imageHeight,
    int safeMarginPx,
    bool wholeLineFallback) {
    std::vector<AutoRedactCandidate> merged;
    if (imageWidth <= 0 || imageHeight <= 0) return merged;

    int nextGroupId = 1;
    std::unordered_map<std::wstring, int> textGroupMap;
    auto assignTextGroupId = [&](const std::wstring& raw) -> int {
        const std::wstring key = NormalizeAutoRedactPunctuation(raw);
        auto it = textGroupMap.find(key);
        if (it != textGroupMap.end()) return it->second;
        const int id = nextGroupId++;
        textGroupMap.emplace(key, id);
        return id;
    };

    // 1. Reserve group IDs already assigned on visual detections.
    for (const auto& v : visualObjects) {
        nextGroupId = (std::max)(nextGroupId, v.groupId + 1);
    }
    for (const auto& v : visualObjects) {
        AutoRedactCandidate copy = v;
        copy.bounds = ClampRectToImage(copy.bounds, imageWidth, imageHeight);
        if (copy.bounds.right - copy.bounds.left < 3 || copy.bounds.bottom - copy.bounds.top < 3) continue;
        if (copy.groupId <= 0) copy.groupId = nextGroupId++;
        copy.autoEnabled = AutoRedactKindDefaultEnabled(copy.kind);
        merged.push_back(std::move(copy));
    }

    // 2. Append QR code detections (symmetric overlap 0.92 dedup).
    for (const RECT& qrRaw : qrBounds) {
        const RECT rc = ClampRectToImage(qrRaw, imageWidth, imageHeight);
        if (rc.right - rc.left < 8 || rc.bottom - rc.top < 8) continue;
        bool dup = false;
        for (const auto& existing : merged) {
            if (existing.kind == AutoRedactKind::QrCode && RectsSymmetricallyOverlap(existing.bounds, rc, 0.92)) {
                dup = true;
                break;
            }
        }
        if (dup) continue;
        AutoRedactCandidate qrItem;
        qrItem.bounds = rc;
        qrItem.fullLineBounds = rc;
        qrItem.kind = AutoRedactKind::QrCode;
        qrItem.groupId = nextGroupId++;
        qrItem.autoEnabled = true;
        qrItem.matchedText = L"[QRCode]";
        merged.push_back(std::move(qrItem));
    }

    // 3. Classify OCR lines & assign same-content groupIds.
    std::vector<AutoRedactCandidate> textItems =
        DetectPiiInOcrLines(lines, imageWidth, imageHeight, safeMarginPx, wholeLineFallback);
    for (auto& t : textItems) {
        t.groupId = assignTextGroupId(t.matchedText);
    }

    // 4. OCR-side promotion: promote first Text object adjacent to each Avatar (plus same-groupId Text items)
    //    to Nickname.
    for (const auto& avItem : merged) {
        if (avItem.kind != AutoRedactKind::Avatar) continue;
        const RECT& av = avItem.bounds;
        const int avW = static_cast<int>(av.right - av.left);
        const int avH = static_cast<int>(av.bottom - av.top);
        if (avW <= 0 || avH <= 0) continue;

        const int scanY1 = av.top + static_cast<int>(static_cast<double>(avH) * 0.2);
        const int scanY2 = av.top + static_cast<int>(static_cast<double>(avH) * 0.45);
        int promotedGroupId = -1;

        for (auto& t : textItems) {
            if (t.kind != AutoRedactKind::Text) continue;
            const RECT& tr = t.bounds;
            if (tr.left < av.left) continue;
            const int trH = static_cast<int>(tr.bottom - tr.top);

            const int gap1 = HorizontalGapAtScanline(av, tr, scanY1);
            const bool matchPrimary =
                gap1 != INT_MAX &&
                gap1 < static_cast<int>(static_cast<double>(avW) * 0.5) &&
                trH <= avH;

            bool matchSecondary = false;
            if (!matchPrimary) {
                const int gap2 = HorizontalGapAtScanline(av, tr, scanY2);
                const double maxH = static_cast<double>(avH) + static_cast<double>(avH) / 10.0;
                const double maxBottom = static_cast<double>(av.top) + maxH;
                matchSecondary =
                    gap2 != INT_MAX &&
                    gap2 < static_cast<int>(static_cast<double>(avW) / 2.5) &&
                    static_cast<double>(trH) <= maxH &&
                    static_cast<double>(tr.bottom) <= maxBottom;
            }

            if (matchPrimary || matchSecondary) {
                promotedGroupId = t.groupId;
                break;
            }
        }

        if (promotedGroupId > 0) {
            for (auto& t : textItems) {
                if (t.kind == AutoRedactKind::Text && t.groupId == promotedGroupId) {
                    t.kind = AutoRedactKind::Nickname;
                    t.autoEnabled = true;
                }
            }
        }
    }

    // 5. Merge text items while avoiding symmetric duplicates (>= 0.92).
    for (auto& t : textItems) {
        bool dup = false;
        for (const auto& existing : merged) {
            if (existing.kind == t.kind && RectsSymmetricallyOverlap(existing.bounds, t.bounds, 0.92)) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            merged.push_back(std::move(t));
        }
    }

    return merged;
}
