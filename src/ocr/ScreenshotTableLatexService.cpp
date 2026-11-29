#include "ocr/ScreenshotTableLatexService.h"

#include "core/ClipboardUtils.h"
#include "core/GdiHandles.h"
#include "core/Language.h"
#include "ocr/LocalRaster.h"
#include "ocr/OcrTableUtils.h"

#include <algorithm>
#include <cmath>
#include <format>
#include <mutex>
#include <utility>

namespace {

std::mutex g_visionPortMutex;
std::shared_ptr<ocr::IVisionOcrPort> g_visionPort;

std::wstring TrimWide(std::wstring_view s) {
    size_t a = 0;
    while (a < s.size() && (s[a] == L' ' || s[a] == L'\t' || s[a] == L'\r' || s[a] == L'\n')) ++a;
    size_t b = s.size();
    while (b > a && (s[b - 1] == L' ' || s[b - 1] == L'\t' || s[b - 1] == L'\r' || s[b - 1] == L'\n')) --b;
    return std::wstring(s.substr(a, b - a));
}

std::wstring EscapeHtmlLocal(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size() + 16);
    for (wchar_t ch : s) {
        switch (ch) {
        case L'&': out += L"&amp;"; break;
        case L'<': out += L"&lt;"; break;
        case L'>': out += L"&gt;"; break;
        case L'"': out += L"&quot;"; break;
        default: out.push_back(ch); break;
        }
    }
    return out;
}

std::wstring EscapeMarkdownCellLocal(std::wstring_view s) {
    std::wstring out;
    out.reserve(s.size() + 8);
    for (wchar_t ch : s) {
        if (ch == L'|') out += L"\\|";
        else if (ch == L'\r' || ch == L'\n') out += L' ';
        else out.push_back(ch);
    }
    return TrimWide(out);
}

std::string WideToUtf8Local(std::wstring_view s) {
    if (s.empty()) return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0, nullptr, nullptr);
    if (len <= 0) return {};
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len, nullptr, nullptr);
    return out;
}

std::wstring MarkdownTableToTsv(const std::wstring& markdown) {
    std::wstring tsv;
    size_t pos = 0;
    bool sawSeparator = false;
    while (pos < markdown.size()) {
        size_t nl = markdown.find(L'\n', pos);
        if (nl == std::wstring::npos) nl = markdown.size();
        std::wstring line = TrimWide(std::wstring_view(markdown).substr(pos, nl - pos));
        pos = nl + 1;
        if (line.size() < 2 || line.front() != L'|') continue;

        bool isSep = true;
        for (wchar_t ch : line) {
            if (ch != L'|' && ch != L'-' && ch != L':' && ch != L' ') {
                isSep = false;
                break;
            }
        }
        if (isSep) {
            sawSeparator = true;
            continue;
        }
        (void)sawSeparator;

        if (!tsv.empty()) tsv += L"\r\n";
        size_t cellStart = 1;
        bool firstCell = true;
        while (cellStart < line.size()) {
            size_t bar = line.find(L'|', cellStart);
            if (bar == std::wstring::npos) break;
            if (!firstCell) tsv += L'\t';
            firstCell = false;
            tsv += TrimWide(std::wstring_view(line).substr(cellStart, bar - cellStart));
            cellStart = bar + 1;
        }
    }
    return tsv;
}

std::wstring TableGridToHtml(const std::vector<std::vector<std::wstring>>& grid) {
    if (grid.empty()) return {};
    std::wstring html = L"<table>\n";
    for (size_t r = 0; r < grid.size(); ++r) {
        html += L"  <tr>";
        const wchar_t* tag = (r == 0) ? L"th" : L"td";
        for (const auto& cell : grid[r]) {
            html += L"<";
            html += tag;
            html += L">";
            html += EscapeHtmlLocal(cell);
            html += L"</";
            html += tag;
            html += L">";
        }
        html += L"</tr>\n";
    }
    html += L"</table>";
    return html;
}

std::wstring MarkdownTableToHtmlFallback(const std::wstring& markdown) {
    std::vector<std::vector<std::wstring>> grid;
    size_t pos = 0;
    while (pos < markdown.size()) {
        size_t nl = markdown.find(L'\n', pos);
        if (nl == std::wstring::npos) nl = markdown.size();
        std::wstring line = TrimWide(std::wstring_view(markdown).substr(pos, nl - pos));
        pos = nl + 1;
        if (line.size() < 2 || line.front() != L'|') continue;
        bool isSep = true;
        for (wchar_t ch : line) {
            if (ch != L'|' && ch != L'-' && ch != L':' && ch != L' ') {
                isSep = false;
                break;
            }
        }
        if (isSep) continue;
        std::vector<std::wstring> row;
        size_t cellStart = 1;
        while (cellStart < line.size()) {
            size_t bar = line.find(L'|', cellStart);
            if (bar == std::wstring::npos) break;
            row.push_back(TrimWide(std::wstring_view(line).substr(cellStart, bar - cellStart)));
            cellStart = bar + 1;
        }
        if (!row.empty()) grid.push_back(std::move(row));
    }
    return TableGridToHtml(grid);
}

} // namespace

TableClusterResult ClusterTextLinesToTable(const std::vector<OcrTextLineBox>& inputLines) {
    TableClusterResult res;
    struct CellItem {
        RECT rc = {};
        double centerX = 0.0;
        double centerY = 0.0;
        std::wstring text;
    };

    std::vector<CellItem> items;
    std::vector<int> heights;
    for (const auto& rawLine : inputLines) {
        if (TrimWide(rawLine.text).empty()) continue;
        OcrTextLineBox line = rawLine;
        EnsureLineWordBoxes(line);
        // Merge very close horizontally adjacent words in the same segment if gap < 0.75 * lineHeight;
        // split wider gaps as distinct columns.
        const int lineH = (std::max)(8, static_cast<int>(line.bounds.bottom - line.bounds.top));
        heights.push_back(lineH);

        if (line.words.empty()) {
            items.push_back(CellItem{
                line.bounds,
                (line.bounds.left + line.bounds.right) * 0.5,
                (line.bounds.top + line.bounds.bottom) * 0.5,
                TrimWide(line.text)
            });
            continue;
        }

        std::vector<OcrWordBox> words = line.words;
        std::sort(words.begin(), words.end(), [](const OcrWordBox& a, const OcrWordBox& b) {
            return a.bounds.left < b.bounds.left;
        });

        const double splitGap = (std::max)(6.0, lineH * 0.85);
        RECT curRc = words[0].bounds;
        std::wstring curText = TrimWide(words[0].text);
        for (size_t i = 1; i < words.size(); ++i) {
            const std::wstring wt = TrimWide(words[i].text);
            if (wt.empty()) continue;
            const double gap = static_cast<double>(words[i].bounds.left - curRc.right);
            if (gap <= splitGap) {
                if (!curText.empty()) curText += L" ";
                curText += wt;
                curRc.left = (std::min)(curRc.left, words[i].bounds.left);
                curRc.top = (std::min)(curRc.top, words[i].bounds.top);
                curRc.right = (std::max)(curRc.right, words[i].bounds.right);
                curRc.bottom = (std::max)(curRc.bottom, words[i].bounds.bottom);
            } else {
                if (!curText.empty()) {
                    items.push_back(CellItem{
                        curRc,
                        (curRc.left + curRc.right) * 0.5,
                        (curRc.top + curRc.bottom) * 0.5,
                        curText
                    });
                }
                curRc = words[i].bounds;
                curText = wt;
            }
        }
        if (!curText.empty()) {
            items.push_back(CellItem{
                curRc,
                (curRc.left + curRc.right) * 0.5,
                (curRc.top + curRc.bottom) * 0.5,
                curText
            });
        }
    }

    if (items.empty()) return res;

    std::sort(heights.begin(), heights.end());
    const int medianH = heights[heights.size() / 2];
    const double rowTolY = (std::max)(6.0, medianH * 0.55);

    std::sort(items.begin(), items.end(), [](const CellItem& a, const CellItem& b) {
        return a.centerY < b.centerY;
    });

    std::vector<std::vector<CellItem>> rows;
    for (const auto& item : items) {
        if (rows.empty()) {
            rows.push_back({ item });
            continue;
        }
        double meanY = 0.0;
        for (const auto& c : rows.back()) meanY += c.centerY;
        meanY /= static_cast<double>(rows.back().size());
        if (std::abs(item.centerY - meanY) <= rowTolY) {
            rows.back().push_back(item);
        } else {
            rows.push_back({ item });
        }
    }

    // Build column intervals from all items sorted by left X.
    struct ColInterval { LONG left; LONG right; double center; int count; };
    std::vector<ColInterval> cols;
    std::vector<const CellItem*> byLeft;
    byLeft.reserve(items.size());
    for (const auto& it : items) byLeft.push_back(&it);
    std::sort(byLeft.begin(), byLeft.end(), [](const CellItem* a, const CellItem* b) {
        return a->rc.left < b->rc.left;
    });

    const double colMergeTol = (std::max)(8.0, medianH * 0.8);
    for (const CellItem* it : byLeft) {
        int bestCol = -1;
        double bestDist = 1e18;
        for (size_t c = 0; c < cols.size(); ++c) {
            const bool overlaps = it->rc.left <= cols[c].right && it->rc.right >= cols[c].left;
            const double dist = std::abs(static_cast<double>(it->rc.left) - static_cast<double>(cols[c].left));
            if ((overlaps || dist <= colMergeTol) && dist < bestDist) {
                bestDist = dist;
                bestCol = static_cast<int>(c);
            }
        }
        if (bestCol < 0) {
            cols.push_back(ColInterval{ it->rc.left, it->rc.right, it->centerX, 1 });
        } else {
            auto& col = cols[static_cast<size_t>(bestCol)];
            col.left = (std::min)(col.left, it->rc.left);
            col.right = (std::max)(col.right, it->rc.right);
            col.center = (col.center * col.count + it->centerX) / static_cast<double>(col.count + 1);
            col.count += 1;
        }
    }

    std::sort(cols.begin(), cols.end(), [](const ColInterval& a, const ColInterval& b) {
        return a.left < b.left;
    });

    const int nRows = static_cast<int>(rows.size());
    const int nCols = static_cast<int>(cols.size());
    res.rows = nRows;
    res.cols = nCols;
    res.grid.assign(static_cast<size_t>(nRows), std::vector<std::wstring>(static_cast<size_t>(nCols)));

    for (size_t r = 0; r < rows.size(); ++r) {
        auto rowItems = rows[r];
        std::sort(rowItems.begin(), rowItems.end(), [](const CellItem& a, const CellItem& b) {
            return a.rc.left < b.rc.left;
        });
        for (const auto& cell : rowItems) {
            int bestCol = 0;
            double bestScore = 1e18;
            for (int c = 0; c < nCols; ++c) {
                const auto& col = cols[static_cast<size_t>(c)];
                const double overlap = static_cast<double>((std::max)(0L, (std::min)(cell.rc.right, col.right) - (std::max)(cell.rc.left, col.left)));
                const double dist = std::abs(static_cast<double>(cell.rc.left - col.left));
                const double score = overlap > 0.0 ? -overlap : dist;
                if (score < bestScore) {
                    bestScore = score;
                    bestCol = c;
                }
            }
            std::wstring& dst = res.grid[r][static_cast<size_t>(bestCol)];
            if (!dst.empty()) dst += L" ";
            dst += cell.text;
        }
    }

    for (int r = 0; r < nRows; ++r) {
        if (r > 0) res.tsv += L"\r\n";
        res.markdown += L"|";
        for (int c = 0; c < nCols; ++c) {
            if (c > 0) res.tsv += L'\t';
            const std::wstring& cell = res.grid[static_cast<size_t>(r)][static_cast<size_t>(c)];
            res.tsv += cell;
            res.markdown += L" " + EscapeMarkdownCellLocal(cell) + L" |";
        }
        res.markdown += L"\n";
        if (r == 0) {
            res.markdown += L"|";
            for (int c = 0; c < nCols; ++c) {
                res.markdown += L" --- |";
            }
            res.markdown += L"\n";
        }
    }
    res.html = TableGridToHtml(res.grid);
    return res;
}

LatexFormatResult FormatLatexResult(std::wstring_view rawOutput) {
    LatexFormatResult res;
    std::wstring s = TrimWide(rawOutput);
    if (s.rfind(L"```", 0) == 0) {
        const size_t firstNl = s.find(L'\n');
        if (firstNl != std::wstring::npos) {
            s = TrimWide(std::wstring_view(s).substr(firstNl + 1));
        }
        const size_t closeFence = s.rfind(L"```");
        if (closeFence != std::wstring::npos) {
            s = TrimWide(std::wstring_view(s).substr(0, closeFence));
        }
    }
    if (s.size() >= 4 && s.rfind(L"$$", 0) == 0 && s.substr(s.size() - 2) == L"$$") {
        s = TrimWide(std::wstring_view(s).substr(2, s.size() - 4));
    } else if (s.size() >= 2 && s.front() == L'$' && s.back() == L'$') {
        s = TrimWide(std::wstring_view(s).substr(1, s.size() - 2));
    } else if (s.size() >= 4 && s.rfind(L"\\[", 0) == 0 && s.substr(s.size() - 2) == L"\\]") {
        s = TrimWide(std::wstring_view(s).substr(2, s.size() - 4));
    } else if (s.size() >= 4 && s.rfind(L"\\(", 0) == 0 && s.substr(s.size() - 2) == L"\\)") {
        s = TrimWide(std::wstring_view(s).substr(2, s.size() - 4));
    }
    res.rawTex = s;
    res.inlineDollar = s.empty() ? L"" : (L"$" + s + L"$");
    res.blockDollar = s.empty() ? L"" : (L"$$\n" + s + L"\n$$");
    res.previewMarkdown = res.blockDollar;
    return res;
}

std::string BuildClipboardHtmlFragmentUtf8(std::wstring_view htmlTable) {
    const std::string body = WideToUtf8Local(htmlTable);
    if (body.empty()) return {};
    const std::string prefix = "<html>\r\n<body>\r\n<!--StartFragment-->";
    const std::string suffix = "<!--EndFragment-->\r\n</body>\r\n</html>";
    const std::string headerTemplate =
        "Version:0.9\r\n"
        "StartHTML:0000000000\r\n"
        "EndHTML:0000000000\r\n"
        "StartFragment:0000000000\r\n"
        "EndFragment:0000000000\r\n";

    const size_t startHtml = headerTemplate.size();
    const size_t startFragment = startHtml + prefix.size();
    const size_t endFragment = startFragment + body.size();
    const size_t endHtml = endFragment + suffix.size();

    const std::string header = std::format(
        "Version:0.9\r\n"
        "StartHTML:{:010d}\r\n"
        "EndHTML:{:010d}\r\n"
        "StartFragment:{:010d}\r\n"
        "EndFragment:{:010d}\r\n",
        startHtml, endHtml, startFragment, endFragment);
    return header + prefix + body + suffix;
}

bool CopyTableToClipboard(HWND owner, const std::wstring& tsv, const std::wstring& htmlTable) {
    if (tsv.empty() && htmlTable.empty()) return false;
    if (htmlTable.empty()) {
        return ::CopyTextToClipboard(owner, tsv);
    }

    const std::string cfHtml = BuildClipboardHtmlFragmentUtf8(htmlTable);
    if (!OpenClipboard(owner)) return false;
    EmptyClipboard();

    bool copied = false;
    if (!tsv.empty()) {
        const SIZE_T bytes = (tsv.size() + 1) * sizeof(wchar_t);
        HGLOBAL hText = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hText) {
            void* ptr = GlobalLock(hText);
            if (ptr) {
                memcpy(ptr, tsv.c_str(), bytes);
                GlobalUnlock(hText);
                if (SetClipboardData(CF_UNICODETEXT, hText)) {
                    hText = nullptr;
                    copied = true;
                }
            }
            if (hText) GlobalFree(hText);
        }
    }

    const UINT htmlFmt = RegisterClipboardFormatW(L"HTML Format");
    if (htmlFmt != 0 && !cfHtml.empty()) {
        const SIZE_T bytes = cfHtml.size() + 1;
        HGLOBAL hHtml = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if (hHtml) {
            void* ptr = GlobalLock(hHtml);
            if (ptr) {
                memcpy(ptr, cfHtml.c_str(), bytes);
                GlobalUnlock(hHtml);
                if (SetClipboardData(htmlFmt, hHtml)) {
                    hHtml = nullptr;
                    copied = true;
                }
            }
            if (hHtml) GlobalFree(hHtml);
        }
    }

    CloseClipboard();
    return copied;
}

void ScreenshotTableLatexService::ConfigureVisionOcrPort(std::shared_ptr<ocr::IVisionOcrPort> port) {
    std::lock_guard<std::mutex> lock(g_visionPortMutex);
    g_visionPort = std::move(port);
}

bool ScreenshotTableLatexService::HasVisionOcrPort() {
    std::lock_guard<std::mutex> lock(g_visionPortMutex);
    return g_visionPort && g_visionPort->IsAvailable();
}

ocr::VisionOcrResult BuildVisionOcrResultFromOcrOutput(
    ocr::VisionOcrTask task,
    bool ocrSuccess,
    std::wstring_view ocrText,
    const std::vector<OcrTextLineBox>& textLines,
    std::wstring_view ocrError,
    bool tableClusterFallback) {
    ocr::VisionOcrResult r;
    if (!ocrSuccess) {
        r.error = std::wstring(ocrError);
        return r;
    }

    const std::wstring textStr(ocrText);
    if (task == ocr::VisionOcrTask::TableMarkdown) {
        if (!tableClusterFallback &&
            (textStr.find(L"<fcel>") != std::wstring::npos ||
             textStr.find(L"<ecel>") != std::wstring::npos)) {
            r.content = ConvertOTSLToMarkdown(textStr);
            r.html = ConvertOTSLToHTML(textStr);
            r.tsv = MarkdownTableToTsv(r.content);
            r.success = !r.content.empty();
        } else {
            const TableClusterResult clustered = ClusterTextLinesToTable(textLines);
            if (clustered.rows > 0 && clustered.cols > 0) {
                r.content = clustered.markdown;
                r.tsv = clustered.tsv;
                r.html = clustered.html;
                r.success = true;
            } else if (!tableClusterFallback && !TrimWide(textStr).empty()) {
                r.content = textStr;
                r.tsv = MarkdownTableToTsv(textStr);
                r.html = MarkdownTableToHtmlFallback(textStr);
                r.success = true;
            }
        }
    } else {
        const LatexFormatResult lf = FormatLatexResult(textStr);
        r.content = lf.rawTex;
        r.success = !r.content.empty();
    }

    if (!r.success && r.error.empty()) {
        if (tableClusterFallback) {
            r.error = S::IsChinese() ? L"\u672A\u8BC6\u522B\u5230\u8868\u683C\u5185\u5BB9\u3002" : L"No table content detected.";
        } else {
            r.error = S::IsChinese() ? L"\u672A\u8BC6\u522B\u5230\u7ED3\u679C\u3002" : L"No structured content recognized.";
        }
    }
    return r;
}

void ScreenshotTableLatexService::ExecuteAsync(
    ocr::VisionOcrTask task,
    HBITMAP copiedBitmapOwned,
    std::shared_ptr<ocr::IVisionOcrPort> docOrCloudPort,
    std::shared_ptr<ocr::IVisionOcrPort> fallbackTablePort,
    std::function<void(ocr::VisionOcrResult)> callback) {
    zencrop::ScopedHBITMAP owned(copiedBitmapOwned);
    if (!owned) {
        if (callback) {
            ocr::VisionOcrResult r;
            r.error = S::IsChinese() ? L"\u51C6\u5907\u56FE\u50CF\u5931\u8D25\u3002" : L"Failed to prepare image.";
            callback(std::move(r));
        }
        return;
    }

    std::shared_ptr<ocr::IVisionOcrPort> visionPort;
    {
        std::lock_guard<std::mutex> lock(g_visionPortMutex);
        visionPort = g_visionPort;
    }

    enum class PortStage {
        DocOrCloud = 0,
        VisionModel = 1,
        ClusterFallback = 2,
    };
    struct PortCandidate {
        std::shared_ptr<ocr::IVisionOcrPort> port;
        PortStage stage = PortStage::DocOrCloud;
    };

    std::vector<PortCandidate> chain;
    if (docOrCloudPort && docOrCloudPort->IsAvailable()) {
        chain.push_back({ std::move(docOrCloudPort), PortStage::DocOrCloud });
    }
    if (visionPort && visionPort->IsAvailable()) {
        chain.push_back({ std::move(visionPort), PortStage::VisionModel });
    }
    if (task == ocr::VisionOcrTask::TableMarkdown &&
        fallbackTablePort && fallbackTablePort->IsAvailable()) {
        chain.push_back({ std::move(fallbackTablePort), PortStage::ClusterFallback });
    }

    if (chain.empty()) {
        if (callback) {
            ocr::VisionOcrResult r;
            r.needsConfigGuidance = true;
            r.error = (task == ocr::VisionOcrTask::TableMarkdown)
                ? (S::IsChinese()
                    ? L"\u8868\u683C\u8BC6\u522B\u9700\u8981\u5728\u8BBE\u7F6E\u4E2D\u914D\u7F6E OCR \u5F15\u64CE\uFF08\u6216 PaddleOCR-VL / Cloud OCR / \u591A\u6A21\u6001\u89C6\u89C9\u7FFB\u8BD1 Provider\uFF09\u3002"
                    : L"Table recognition requires configuring an OCR engine (or PaddleOCR-VL / Cloud OCR / multimodal vision translation provider) in Settings.")
                : (S::IsChinese()
                    ? L"\u516C\u5F0F (LaTeX) \u8BC6\u522B\u9700\u8981\u5728\u8BBE\u7F6E\u4E2D\u914D\u7F6E PaddleOCR-VL / Cloud OCR \u6216\u591A\u6A21\u6001\u89C6\u89C9\u7FFB\u8BD1 Provider\u3002"
                    : L"LaTeX recognition requires configuring PaddleOCR-VL / Cloud OCR or a multimodal vision translation provider in Settings.");
            callback(std::move(r));
        }
        return;
    }

    struct CascadeState : public std::enable_shared_from_this<CascadeState> {
        ocr::VisionOcrTask task = ocr::VisionOcrTask::TableMarkdown;
        zencrop::ScopedHBITMAP bitmap;
        std::vector<PortCandidate> candidates;
        size_t index = 0;
        bool hadPrimaryFailure = false;
        PortStage failedPrimaryStage = PortStage::DocOrCloud;
        std::wstring firstError;
        std::function<void(ocr::VisionOcrResult)> callback;

        void RunNext() {
            if (index >= candidates.size() || !bitmap) {
                if (callback) {
                    ocr::VisionOcrResult r;
                    r.error = !firstError.empty()
                        ? firstError
                        : (S::IsChinese() ? L"\u8BC6\u522B\u5931\u8D25\u3002" : L"Recognition failed.");
                    bitmap.reset();
                    callback(std::move(r));
                }
                return;
            }
            const auto current = candidates[index];
            auto self = shared_from_this();
            current.port->RecognizeVision(bitmap.get(), task, [self, idx = index, stage = current.stage](ocr::VisionOcrResult r) {
                if (r.success) {
                    if (self->hadPrimaryFailure && r.fallbackNotice.empty()) {
                        if (stage == PortStage::ClusterFallback) {
                            r.fallbackNotice = S::IsChinese()
                                ? L"\u4E3B\u8BC6\u522B\u670D\u52A1\u5931\u8D25\uFF0C\u5DF2\u964D\u7EA7\u4E3A\u672C\u5730\u8868\u683C\u805A\u7C7B\u5B8C\u6210\u8BC6\u522B"
                                : L"Primary recognition failed; fell back to local table clustering";
                        } else if (stage == PortStage::VisionModel && self->failedPrimaryStage == PortStage::DocOrCloud) {
                            if (self->task == ocr::VisionOcrTask::LatexFormula) {
                                r.fallbackNotice = S::IsChinese()
                                    ? L"\u6587\u6863\u8BC6\u522B\u5931\u8D25\uFF0C\u5DF2\u81EA\u52A8\u5207\u6362\u89C6\u89C9\u6A21\u578B\u5B8C\u6210\u516C\u5F0F\u8BC6\u522B"
                                    : L"Doc OCR failed; completed LaTeX with multimodal vision model";
                            } else {
                                r.fallbackNotice = S::IsChinese()
                                    ? L"\u6587\u6863\u8BC6\u522B\u5931\u8D25\uFF0C\u5DF2\u81EA\u52A8\u5207\u6362\u89C6\u89C9\u6A21\u578B\u5B8C\u6210\u8868\u683C\u8BC6\u522B"
                                    : L"Doc OCR failed; completed with multimodal vision model";
                            }
                        }
                    }
                    self->bitmap.reset();
                    if (self->callback) self->callback(std::move(r));
                    return;
                }

                if (!self->hadPrimaryFailure) {
                    self->hadPrimaryFailure = true;
                    self->failedPrimaryStage = stage;
                    self->firstError = r.error;
                } else if (self->firstError.empty() && !r.error.empty()) {
                    self->firstError = r.error;
                }

                if (idx + 1 < self->candidates.size()) {
                    self->index = idx + 1;
                    self->RunNext();
                    return;
                }

                if (r.error.empty() || !self->firstError.empty()) {
                    r.error = !self->firstError.empty() ? self->firstError : r.error;
                }
                self->bitmap.reset();
                if (self->callback) self->callback(std::move(r));
            });
        }
    };

    auto runner = std::make_shared<CascadeState>();
    runner->task = task;
    runner->bitmap = std::move(owned);
    runner->candidates = std::move(chain);
    runner->callback = std::move(callback);
    runner->RunNext();
}
