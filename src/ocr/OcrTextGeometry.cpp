#include "OcrTextGeometry.h"
#include "OcrUtils.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace {

bool IsValidRect(const RECT& r) {
    return r.right > r.left && r.bottom > r.top;
}

RECT ClampRectToSize(RECT r, int maxW, int maxH) {
    if (maxW <= 0 || maxH <= 0) return {};
    r.left = (std::clamp)(static_cast<int>(r.left), 0, maxW);
    r.top = (std::clamp)(static_cast<int>(r.top), 0, maxH);
    r.right = (std::clamp)(static_cast<int>(r.right), 0, maxW);
    r.bottom = (std::clamp)(static_cast<int>(r.bottom), 0, maxH);
    if (r.right < r.left) std::swap(r.left, r.right);
    if (r.bottom < r.top) std::swap(r.top, r.bottom);
    return r;
}

RECT ScaleRectRatio(const RECT& r, double sx, double sy, int dstW, int dstH) {
    if (!IsValidRect(r)) return {};
    RECT out = {
        static_cast<LONG>(std::floor(static_cast<double>(r.left) * sx)),
        static_cast<LONG>(std::floor(static_cast<double>(r.top) * sy)),
        static_cast<LONG>(std::ceil(static_cast<double>(r.right) * sx)),
        static_cast<LONG>(std::ceil(static_cast<double>(r.bottom) * sy))
    };
    out = ClampRectToSize(out, dstW, dstH);
    if (out.right <= out.left && dstW > 0) {
        out.right = (std::min)(static_cast<LONG>(dstW), out.left + 1);
    }
    if (out.bottom <= out.top && dstH > 0) {
        out.bottom = (std::min)(static_cast<LONG>(dstH), out.top + 1);
    }
    return out;
}

bool IsWideGlyph(wchar_t ch) {
    return (ch >= 0x1100 && ch <= 0x11FF) ||
           (ch >= 0x2E80 && ch <= 0x9FFF) ||
           (ch >= 0xAC00 && ch <= 0xD7AF) ||
           (ch >= 0xF900 && ch <= 0xFAFF) ||
           (ch >= 0xFE10 && ch <= 0xFE6F) ||
           (ch >= 0xFF01 && ch <= 0xFF60) ||
           (ch >= 0xFFE0 && ch <= 0xFFE6);
}

bool IsHighSurrogateCodeUnit(wchar_t ch) {
    return ch >= 0xD800 && ch <= 0xDBFF;
}

bool IsLowSurrogateCodeUnit(wchar_t ch) {
    return ch >= 0xDC00 && ch <= 0xDFFF;
}

double GlyphWidthWeight(wchar_t ch) {
    if (ch == L' ' || ch == L'\t') return 0.52;
    if (ch == L'i' || ch == L'l' || ch == L'I' || ch == L'!' || ch == L'.' ||
        ch == L',' || ch == L':' || ch == L';' || ch == L'\'' || ch == L'|' || ch == L'1') {
        return 0.60;
    }
    if (ch == L'm' || ch == L'w' || ch == L'M' || ch == L'W' || ch == L'@' || ch == L'%') {
        return 1.45;
    }
    if (IsWideGlyph(ch)) return 2.00;
    return 1.00;
}

bool IsWordChar(wchar_t ch) {
    if (ch == L'_') return true;
    if (ch >= L'0' && ch <= L'9') return true;
    if (ch >= L'A' && ch <= L'Z') return true;
    if (ch >= L'a' && ch <= L'z') return true;
    return false;
}

bool NeedsSpaceOnMerge(wchar_t prev, wchar_t next) {
    if (prev == L' ' || prev == L'\t' || next == L' ' || next == L'\t') return false;
    if (IsWideGlyph(prev) || IsWideGlyph(next)) return false;
    return true;
}

std::vector<RECT> ComputeUnitCharRects(const std::wstring& text, const RECT& bounds) {
    std::vector<RECT> rects(text.size(), bounds);
    if (text.empty() || !IsValidRect(bounds)) return rects;

    struct Cluster {
        size_t start = 0;
        size_t len = 1;
        double weight = 1.0;
    };
    std::vector<Cluster> clusters;
    clusters.reserve(text.size());
    double totalWeight = 0.0;
    for (size_t i = 0; i < text.size();) {
        size_t len = 1;
        double w = GlyphWidthWeight(text[i]);
        if (i + 1 < text.size() && IsHighSurrogateCodeUnit(text[i]) && IsLowSurrogateCodeUnit(text[i + 1])) {
            len = 2;
            w = 2.00;
        }
        clusters.push_back({ i, len, w });
        totalWeight += w;
        i += len;
    }
    if (totalWeight <= 0.0) totalWeight = 1.0;

    const double span = static_cast<double>(bounds.right - bounds.left);
    double accum = 0.0;
    for (const auto& c : clusters) {
        const double nextAccum = accum + c.weight;
        LONG x0 = bounds.left + static_cast<LONG>(std::floor(span * (accum / totalWeight)));
        LONG x1 = bounds.left + static_cast<LONG>(std::ceil(span * (nextAccum / totalWeight)));
        x0 = (std::clamp)(x0, bounds.left, bounds.right);
        x1 = (std::clamp)(x1, x0, bounds.right);
        if (x1 == x0 && x0 < bounds.right) x1 = x0 + 1;
        const RECT r = { x0, bounds.top, x1, bounds.bottom };
        for (size_t k = 0; k < c.len; ++k) {
            rects[c.start + k] = r;
        }
        accum = nextAccum;
    }
    return rects;
}

std::vector<RECT> BuildCharRectsForLine(const OcrTextLineBox& line) {
    if (line.text.empty() || !IsValidRect(line.bounds)) return {};
    if (!line.exactWordBounds || line.words.empty()) {
        return ComputeUnitCharRects(line.text, line.bounds);
    }

    std::vector<RECT> rects(line.text.size(), RECT{});
    std::vector<bool> assigned(line.text.size(), false);
    size_t searchPos = 0;
    for (const auto& word : line.words) {
        if (word.text.empty() || !IsValidRect(word.bounds)) continue;
        size_t found = line.text.find(word.text, searchPos);
        if (found == std::wstring::npos) {
            found = line.text.find(word.text);
        }
        if (found == std::wstring::npos) continue;

        auto subRects = ComputeUnitCharRects(word.text, word.bounds);
        for (size_t k = 0; k < subRects.size() && (found + k) < rects.size(); ++k) {
            rects[found + k] = subRects[k];
            assigned[found + k] = true;
        }
        searchPos = found + word.text.size();
    }

    // Fill gaps (spaces between words) using neighbor/line interpolation.
    auto fallbackRects = ComputeUnitCharRects(line.text, line.bounds);
    for (size_t i = 0; i < rects.size(); ++i) {
        if (assigned[i]) continue;
        LONG left = line.bounds.left;
        LONG right = line.bounds.right;
        if (i > 0 && assigned[i - 1]) {
            left = rects[i - 1].right;
        } else if (i > 0) {
            left = fallbackRects[i].left;
        }
        size_t nextAssigned = i + 1;
        while (nextAssigned < rects.size() && !assigned[nextAssigned]) ++nextAssigned;
        if (nextAssigned < rects.size()) {
            right = rects[nextAssigned].left;
        } else {
            right = fallbackRects[i].right;
        }
        if (right < left) right = left;
        rects[i] = { left, line.bounds.top, right, line.bounds.bottom };
    }
    return rects;
}

std::vector<std::wstring> SplitNonEmptyLines(const std::wstring& text) {
    std::vector<std::wstring> out;
    size_t start = 0;
    while (start <= text.size()) {
        size_t end = text.find_first_of(L"\r\n", start);
        std::wstring piece = text.substr(start, end == std::wstring::npos ? std::wstring::npos : end - start);
        while (!piece.empty() && (piece.back() == L' ' || piece.back() == L'\t')) piece.pop_back();
        size_t lead = 0;
        while (lead < piece.size() && (piece[lead] == L' ' || piece[lead] == L'\t')) ++lead;
        if (lead > 0) piece.erase(0, lead);
        if (!piece.empty()) out.push_back(std::move(piece));
        if (end == std::wstring::npos) break;
        if (text[end] == L'\r' && end + 1 < text.size() && text[end + 1] == L'\n') {
            start = end + 2;
        } else {
            start = end + 1;
        }
    }
    return out;
}

} // namespace

void EnsureLineWordBoxes(OcrTextLineBox& line) {
    if (line.text.empty() || !IsValidRect(line.bounds)) return;
    if (line.exactWordBounds && !line.words.empty()) return;

    line.words.clear();
    const auto charRects = ComputeUnitCharRects(line.text, line.bounds);
    size_t i = 0;
    while (i < line.text.size()) {
        if (line.text[i] == L' ' || line.text[i] == L'\t') {
            ++i;
            continue;
        }
        size_t end = i + 1;
        if (IsWordChar(line.text[i])) {
            while (end < line.text.size() && IsWordChar(line.text[end])) ++end;
        } else if (IsHighSurrogateCodeUnit(line.text[i]) && end < line.text.size() && IsLowSurrogateCodeUnit(line.text[end])) {
            ++end;
        }
        RECT wb = charRects[i];
        for (size_t k = i + 1; k < end; ++k) {
            wb.left = (std::min)(wb.left, charRects[k].left);
            wb.top = (std::min)(wb.top, charRects[k].top);
            wb.right = (std::max)(wb.right, charRects[k].right);
            wb.bottom = (std::max)(wb.bottom, charRects[k].bottom);
        }
        line.words.push_back({ line.text.substr(i, end - i), wb });
        i = end;
    }
}

void ScaleOcrOutputToOriginalRaster(
    OcrOutput& output,
    int sourceWidth,
    int sourceHeight,
    int canonicalWidth,
    int canonicalHeight)
{
    const int effectiveSrcW = sourceWidth > 0 ? sourceWidth : output.rasterWidth;
    const int effectiveSrcH = sourceHeight > 0 ? sourceHeight : output.rasterHeight;
    const int effectiveCanW = canonicalWidth > 0 ? canonicalWidth : output.rasterWidth;
    const int effectiveCanH = canonicalHeight > 0 ? canonicalHeight : output.rasterHeight;

    // Synthesize line boxes from blocks if engine (e.g. PaddleOCR_Doc / Cloud)
    // produced layout blocks without populating textLines yet.
    if (output.textLines.empty() && !output.blocks.empty()) {
        for (const auto& block : output.blocks) {
            if (!IsValidRect(block.bbox)) continue;
            const auto lines = SplitNonEmptyLines(block.content);
            if (lines.empty()) continue;
            const int totalH = block.bbox.bottom - block.bbox.top;
            const int n = static_cast<int>(lines.size());
            for (int idx = 0; idx < n; ++idx) {
                OcrTextLineBox lb;
                lb.text = lines[static_cast<size_t>(idx)];
                const int top = block.bbox.top + MulDiv(totalH, idx, n);
                const int bottom = (idx + 1 == n) ? block.bbox.bottom : (block.bbox.top + MulDiv(totalH, idx + 1, n));
                lb.bounds = { block.bbox.left, top, block.bbox.right, (std::max)(top + 1, bottom) };
                lb.exactWordBounds = false;
                EnsureLineWordBoxes(lb);
                output.textLines.push_back(std::move(lb));
            }
        }
    }

    if (effectiveSrcW > 0 && effectiveSrcH > 0 &&
        effectiveCanW > 0 && effectiveCanH > 0 &&
        (effectiveSrcW != effectiveCanW || effectiveSrcH != effectiveCanH)) {
        const double sx = static_cast<double>(effectiveSrcW) / static_cast<double>(effectiveCanW);
        const double sy = static_cast<double>(effectiveSrcH) / static_cast<double>(effectiveCanH);
        const double sxf = static_cast<float>(sx);
        const double syf = static_cast<float>(sy);

        for (RECT& r : output.bboxes) {
            r = ScaleRectRatio(r, sx, sy, effectiveSrcW, effectiveSrcH);
        }
        for (auto& block : output.blocks) {
            block.bbox = ScaleRectRatio(block.bbox, sx, sy, effectiveSrcW, effectiveSrcH);
            for (auto& pt : block.polygon) {
                pt.x = (std::clamp)(static_cast<float>(pt.x * sxf), 0.0f, static_cast<float>(effectiveSrcW));
                pt.y = (std::clamp)(static_cast<float>(pt.y * syf), 0.0f, static_cast<float>(effectiveSrcH));
            }
        }
        for (auto& line : output.textLines) {
            line.bounds = ScaleRectRatio(line.bounds, sx, sy, effectiveSrcW, effectiveSrcH);
            for (auto& word : line.words) {
                word.bounds = ScaleRectRatio(word.bounds, sx, sy, effectiveSrcW, effectiveSrcH);
            }
        }
        output.rasterWidth = effectiveSrcW;
        output.rasterHeight = effectiveSrcH;
    } else if (effectiveSrcW > 0 && effectiveSrcH > 0) {
        output.rasterWidth = effectiveSrcW;
        output.rasterHeight = effectiveSrcH;
    }
}

void OcrTextSelectionModel::Reset() {
    m_lines.clear();
    m_charRects.clear();
    m_imageWidth = 0;
    m_imageHeight = 0;
    m_anchor = {};
    m_active = {};
    m_dragging = false;
}

void OcrTextSelectionModel::SetLines(
    std::vector<OcrTextLineBox> lines,
    int imageWidth,
    int imageHeight,
    const std::wstring& fallbackFullText)
{
    Reset();
    m_imageWidth = (std::max)(0, imageWidth);
    m_imageHeight = (std::max)(0, imageHeight);

    for (auto& line : lines) {
        if (line.text.empty() || !IsValidRect(line.bounds)) continue;
        EnsureLineWordBoxes(line);
        m_lines.push_back(std::move(line));
    }

    if (m_lines.empty() && !fallbackFullText.empty() && m_imageWidth > 16 && m_imageHeight > 16) {
        const auto textLines = SplitNonEmptyLines(fallbackFullText);
        if (!textLines.empty()) {
            const int padX = (std::min)(12, m_imageWidth / 10);
            const int padY = (std::min)(12, m_imageHeight / 10);
            const int usableH = (std::max)(1, m_imageHeight - padY * 2);
            const int count = static_cast<int>(textLines.size());
            const int rowStep = (std::max)(16, usableH / count);
            for (int i = 0; i < count; ++i) {
                const int top = (std::min)(m_imageHeight - 2, padY + i * rowStep);
                const int bottom = (std::min)(m_imageHeight - 1, top + (std::max)(14, rowStep - 2));
                if (bottom <= top) continue;
                OcrTextLineBox lb;
                lb.text = textLines[static_cast<size_t>(i)];
                lb.bounds = { padX, top, m_imageWidth - padX, bottom };
                lb.exactWordBounds = false;
                EnsureLineWordBoxes(lb);
                m_lines.push_back(std::move(lb));
            }
        }
    }

    std::stable_sort(m_lines.begin(), m_lines.end(), [](const OcrTextLineBox& a, const OcrTextLineBox& b) {
        const int cyA = (a.bounds.top + a.bounds.bottom) / 2;
        const int cyB = (b.bounds.top + b.bounds.bottom) / 2;
        const int avgH = ((a.bounds.bottom - a.bounds.top) + (b.bounds.bottom - b.bounds.top)) / 2;
        if (std::abs(cyA - cyB) > (std::max)(4, avgH / 2)) {
            return cyA < cyB;
        }
        return a.bounds.left < b.bounds.left;
    });

    RebuildCharRects();
}

void OcrTextSelectionModel::RebuildCharRects() {
    m_charRects.clear();
    m_charRects.reserve(m_lines.size());
    for (const auto& line : m_lines) {
        m_charRects.push_back(BuildCharRectsForLine(line));
    }
}

int OcrTextSelectionModel::FindLineIndexAt(int imgX, int imgY) const {
    if (m_lines.empty()) return -1;
    for (size_t i = 0; i < m_lines.size(); ++i) {
        const RECT& b = m_lines[i].bounds;
        if (imgX >= b.left - 6 && imgX <= b.right + 6 &&
            imgY >= b.top - 4 && imgY <= b.bottom + 4) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool OcrTextSelectionModel::IsPointOverText(int imgX, int imgY) const {
    return FindLineIndexAt(imgX, imgY) >= 0;
}

OcrTextSelectionModel::TextPos OcrTextSelectionModel::HitTestPosition(int imgX, int imgY) const {
    if (m_lines.empty()) return {};

    int lineIdx = FindLineIndexAt(imgX, imgY);
    if (lineIdx < 0) {
        // Choose line nearest vertically, breaking ties horizontally.
        long long bestScore = (std::numeric_limits<long long>::max)();
        for (size_t i = 0; i < m_lines.size(); ++i) {
            const RECT& b = m_lines[i].bounds;
            const long long dy = imgY < b.top ? (b.top - imgY) : (imgY > b.bottom ? (imgY - b.bottom) : 0);
            const long long dx = imgX < b.left ? (b.left - imgX) : (imgX > b.right ? (imgX - b.right) : 0);
            const long long score = dy * 1000LL + dx;
            if (score < bestScore) {
                bestScore = score;
                lineIdx = static_cast<int>(i);
            }
        }
    }
    if (lineIdx < 0) return {};

    const auto& line = m_lines[static_cast<size_t>(lineIdx)];
    const auto& chars = m_charRects[static_cast<size_t>(lineIdx)];
    const int n = static_cast<int>(line.text.size());
    if (n <= 0 || chars.size() != static_cast<size_t>(n)) {
        return { lineIdx, 0 };
    }
    if (imgX <= line.bounds.left) return { lineIdx, 0 };
    if (imgX >= line.bounds.right) return { lineIdx, n };

    for (int i = 0; i < n; ++i) {
        const RECT& cr = chars[static_cast<size_t>(i)];
        const int mid = (cr.left + cr.right) / 2;
        if (imgX < mid) {
            // Avoid splitting UTF-16 surrogate pair
            if (i > 0 && IsLowSurrogateCodeUnit(line.text[static_cast<size_t>(i)]) &&
                IsHighSurrogateCodeUnit(line.text[static_cast<size_t>(i - 1)])) {
                return { lineIdx, i - 1 };
            }
            return { lineIdx, i };
        }
    }
    return { lineIdx, n };
}

void OcrTextSelectionModel::BeginDrag(int imgX, int imgY, bool extendSelection) {
    if (m_lines.empty()) return;
    const TextPos pos = HitTestPosition(imgX, imgY);
    if (!extendSelection || m_anchor.line < 0) {
        m_anchor = pos;
    }
    m_active = pos;
    m_dragging = true;
}

void OcrTextSelectionModel::UpdateDrag(int imgX, int imgY) {
    if (!m_dragging || m_lines.empty()) return;
    m_active = HitTestPosition(imgX, imgY);
}

void OcrTextSelectionModel::EndDrag() {
    m_dragging = false;
}

void OcrTextSelectionModel::DoubleClickAt(int imgX, int imgY) {
    if (m_lines.empty()) return;
    m_dragging = false;
    int lineIdx = FindLineIndexAt(imgX, imgY);
    if (lineIdx < 0) lineIdx = HitTestPosition(imgX, imgY).line;
    if (lineIdx < 0 || static_cast<size_t>(lineIdx) >= m_lines.size()) return;

    const auto& line = m_lines[static_cast<size_t>(lineIdx)];
    const int n = static_cast<int>(line.text.size());
    if (n <= 0) return;

    if (line.exactWordBounds && !line.words.empty()) {
        for (const auto& word : line.words) {
            if (imgX >= word.bounds.left - 2 && imgX <= word.bounds.right + 2 &&
                imgY >= word.bounds.top - 2 && imgY <= word.bounds.bottom + 2) {
                const size_t pos = line.text.find(word.text);
                if (pos != std::wstring::npos) {
                    m_anchor = { lineIdx, static_cast<int>(pos) };
                    m_active = { lineIdx, static_cast<int>(pos + word.text.size()) };
                    return;
                }
            }
        }
    }

    const TextPos hit = HitTestPosition(imgX, imgY);
    int idx = (std::clamp)(hit.charIndex, 0, n - 1);
    if (!line.exactWordBounds) {
        // Check token boundaries around hit; if whitespace or short imprecise line, select full line cleanly.
        if (IsWordChar(line.text[static_cast<size_t>(idx)])) {
            int s = idx;
            int e = idx + 1;
            while (s > 0 && IsWordChar(line.text[static_cast<size_t>(s - 1)])) --s;
            while (e < n && IsWordChar(line.text[static_cast<size_t>(e)])) ++e;
            // If estimated token is very narrow or ambiguous, select whole line per tolerance contract.
            if (e - s >= 2) {
                m_anchor = { lineIdx, s };
                m_active = { lineIdx, e };
                return;
            }
        }
        SelectLine(lineIdx);
        return;
    }

    if (IsWordChar(line.text[static_cast<size_t>(idx)])) {
        int s = idx;
        int e = idx + 1;
        while (s > 0 && IsWordChar(line.text[static_cast<size_t>(s - 1)])) --s;
        while (e < n && IsWordChar(line.text[static_cast<size_t>(e)])) ++e;
        m_anchor = { lineIdx, s };
        m_active = { lineIdx, e };
        return;
    }

    if (IsLowSurrogateCodeUnit(line.text[static_cast<size_t>(idx)]) && idx > 0) --idx;
    const int step = (IsHighSurrogateCodeUnit(line.text[static_cast<size_t>(idx)]) && idx + 1 < n) ? 2 : 1;
    m_anchor = { lineIdx, idx };
    m_active = { lineIdx, idx + step };
}

void OcrTextSelectionModel::TripleClickAt(int imgX, int imgY) {
    if (m_lines.empty()) return;
    m_dragging = false;
    int lineIdx = FindLineIndexAt(imgX, imgY);
    if (lineIdx < 0) lineIdx = HitTestPosition(imgX, imgY).line;
    SelectLine(lineIdx);
}

void OcrTextSelectionModel::SelectLine(int lineIndex) {
    if (lineIndex < 0 || static_cast<size_t>(lineIndex) >= m_lines.size()) return;
    m_anchor = { lineIndex, 0 };
    m_active = { lineIndex, static_cast<int>(m_lines[static_cast<size_t>(lineIndex)].text.size()) };
}

void OcrTextSelectionModel::SelectAll() {
    if (m_lines.empty()) return;
    m_dragging = false;
    m_anchor = { 0, 0 };
    const int lastIdx = static_cast<int>(m_lines.size()) - 1;
    m_active = { lastIdx, static_cast<int>(m_lines[static_cast<size_t>(lastIdx)].text.size()) };
}

void OcrTextSelectionModel::ClearSelection() {
    m_dragging = false;
    m_anchor = {};
    m_active = {};
}

bool OcrTextSelectionModel::HasSelection() const {
    return m_anchor.line >= 0 && m_active.line >= 0 && !(m_anchor == m_active);
}

void OcrTextSelectionModel::GetOrderedRange(TextPos& outStart, TextPos& outEnd) const {
    if (m_anchor.line < m_active.line ||
        (m_anchor.line == m_active.line && m_anchor.charIndex <= m_active.charIndex)) {
        outStart = m_anchor;
        outEnd = m_active;
    } else {
        outStart = m_active;
        outEnd = m_anchor;
    }
}

std::wstring OcrTextSelectionModel::JoinLinesSmart(const std::vector<std::wstring>& parts, bool preserveLineBreaks) {
    std::wstring out;
    for (const auto& p : parts) {
        if (p.empty()) continue;
        if (!out.empty()) {
            if (preserveLineBreaks) {
                out += L"\r\n";
            } else if (NeedsSpaceOnMerge(out.back(), p.front())) {
                out.push_back(L' ');
            }
        }
        out += p;
    }
    return out;
}

std::wstring OcrTextSelectionModel::GetSelectedText(bool preserveLineBreaks) const {
    if (!HasSelection()) return L"";
    TextPos s, e;
    GetOrderedRange(s, e);
    if (s.line < 0 || static_cast<size_t>(e.line) >= m_lines.size()) return L"";

    std::vector<std::wstring> parts;
    for (int i = s.line; i <= e.line; ++i) {
        const std::wstring& txt = m_lines[static_cast<size_t>(i)].text;
        const int startChar = (i == s.line) ? (std::clamp)(s.charIndex, 0, static_cast<int>(txt.size())) : 0;
        const int endChar = (i == e.line) ? (std::clamp)(e.charIndex, 0, static_cast<int>(txt.size())) : static_cast<int>(txt.size());
        if (endChar > startChar) {
            parts.push_back(txt.substr(static_cast<size_t>(startChar), static_cast<size_t>(endChar - startChar)));
        }
    }
    return JoinLinesSmart(parts, preserveLineBreaks);
}

std::wstring OcrTextSelectionModel::GetAllText(bool preserveLineBreaks) const {
    std::vector<std::wstring> parts;
    parts.reserve(m_lines.size());
    for (const auto& line : m_lines) {
        if (!line.text.empty()) parts.push_back(line.text);
    }
    return JoinLinesSmart(parts, preserveLineBreaks);
}

std::vector<RECT> OcrTextSelectionModel::GetSelectionHighlightRects() const {
    std::vector<RECT> rects;
    if (!HasSelection()) return rects;
    TextPos s, e;
    GetOrderedRange(s, e);
    if (s.line < 0 || static_cast<size_t>(e.line) >= m_lines.size()) return rects;

    for (int i = s.line; i <= e.line; ++i) {
        const auto& line = m_lines[static_cast<size_t>(i)];
        const auto& chars = m_charRects[static_cast<size_t>(i)];
        const int n = static_cast<int>(line.text.size());
        if (n <= 0 || chars.size() != static_cast<size_t>(n)) continue;

        const int startChar = (i == s.line) ? (std::clamp)(s.charIndex, 0, n) : 0;
        const int endChar = (i == e.line) ? (std::clamp)(e.charIndex, 0, n) : n;
        if (endChar <= startChar) continue;

        LONG left = chars[static_cast<size_t>(startChar)].left;
        LONG right = chars[static_cast<size_t>(endChar - 1)].right;
        // Tolerance policy for line-box-only engines: full/near-full line spans
        // snap cleanly to line edges to absorb proportional width drift.
        if (!line.exactWordBounds) {
            const int lineW = line.bounds.right - line.bounds.left;
            if (startChar == 0 || (right - left) * 5 >= lineW * 4) {
                if (startChar <= 1) left = line.bounds.left;
                if (endChar >= n - 1) right = line.bounds.right;
            }
        }
        left = (std::clamp)(left, line.bounds.left, line.bounds.right);
        right = (std::clamp)(right, left, line.bounds.right);
        if (right > left) {
            rects.push_back({ left, line.bounds.top, right, line.bounds.bottom });
        }
    }
    return rects;
}

RECT OcrTextSelectionModel::GetSelectionBoundingRect() const {
    const auto rects = GetSelectionHighlightRects();
    if (rects.empty()) return {};
    RECT uni = rects.front();
    for (size_t i = 1; i < rects.size(); ++i) {
        UnionRect(&uni, &uni, &rects[i]);
    }
    return uni;
}
