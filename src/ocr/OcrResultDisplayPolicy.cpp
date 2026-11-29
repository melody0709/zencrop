#include "OcrResultDisplayPolicy.h"

#include <algorithm>
#include <cwctype>
#include <unordered_set>

namespace {

// The signal scan is bounded so a huge document cannot delay the first frame;
// the complete syntax is still rendered by the Markdown renderer afterwards.
constexpr size_t kSignalScanLimitChars = 256 * 1024;
// Preview virtual hosts the Markdown preview maps cache images onto.
constexpr std::wstring_view kImagesHost = L"zencrop-ocr-images.invalid";
constexpr std::wstring_view kAssetsHostPrefix = L"zencrop-assets-";
constexpr std::wstring_view kAssetsHostSuffix = L".invalid";

wchar_t Lower(wchar_t ch) {
    return static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
}

std::wstring LowerCopy(std::wstring_view text) {
    std::wstring lower(text);
    std::transform(lower.begin(), lower.end(), lower.begin(), Lower);
    return lower;
}

bool StartsWithNoCase(std::wstring_view text, std::wstring_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (Lower(text[i]) != Lower(prefix[i])) return false;
    }
    return true;
}

bool StartsWith(std::wstring_view text, size_t pos, std::wstring_view prefix) {
    return pos <= text.size() && StartsWithNoCase(text.substr(pos), prefix);
}

bool IsSpace(wchar_t ch) {
    return ch == L' ' || ch == L'\t';
}

bool IsDigit(wchar_t ch) {
    return ch >= L'0' && ch <= L'9';
}

bool IsHexDigit(wchar_t ch) {
    return IsDigit(ch) || (ch >= L'a' && ch <= L'f') || (ch >= L'A' && ch <= L'F');
}

// A delimiter is escaped when an odd number of backslashes precedes it.
bool IsEscaped(std::wstring_view text, size_t index) {
    size_t backslashes = 0;
    while (index > 0 && text[index - 1] == L'\\') {
        ++backslashes;
        --index;
    }
    return backslashes % 2 == 1;
}

size_t FindUnescaped(std::wstring_view text, size_t start, std::wstring_view delimiter) {
    for (size_t cursor = start; cursor + delimiter.size() <= text.size();) {
        const size_t found = text.find(delimiter, cursor);
        if (found == std::wstring_view::npos) return std::wstring_view::npos;
        if (!IsEscaped(text, found)) return found;
        cursor = found + delimiter.size();
    }
    return std::wstring_view::npos;
}

// Mirrors markdown.js findInlineDollarEnd: the closing `$` must sit on the same
// line and must not be escaped.
size_t FindInlineDollarEnd(std::wstring_view text, size_t start) {
    for (size_t cursor = start; cursor < text.size(); ++cursor) {
        const wchar_t ch = text[cursor];
        if (ch == L'\r' || ch == L'\n') return std::wstring_view::npos;
        if (ch == L'$' && !IsEscaped(text, cursor)) return cursor;
    }
    return std::wstring_view::npos;
}

// Same rule as markdown.js: a math source must carry a LaTeX-ish character, so
// `$5` stays text while `$x$` or `$a+b$` is math.
bool LooksLikeMathSource(std::wstring_view source) {
    for (const wchar_t ch : source) {
        if (ch == L'\\' || ch == L'_' || ch == L'^' || ch == L'{' || ch == L'}' ||
            ch == L'=' || ch == L'<' || ch == L'>' || ch == L'+' || ch == L'-' ||
            ch == L'*' || ch == L'/' ||
            (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z')) {
            return true;
        }
    }
    return false;
}

// A Markdown table delimiter row: cells of `:?-+:?` separated by `|`. The
// leading/trailing pipe is optional, but a row with no pipe at all is a
// thematic break (`---`), never a table.
bool IsTableDelimiterRow(std::wstring_view line) {
    if (line.find(L'|') == std::wstring_view::npos) return false;
    bool sawCell = false;
    size_t pos = 0;
    for (;;) {
        size_t end = line.find(L'|', pos);
        if (end == std::wstring_view::npos) end = line.size();
        std::wstring_view cell = line.substr(pos, end - pos);
        while (!cell.empty() && IsSpace(cell.front())) cell.remove_prefix(1);
        while (!cell.empty() && IsSpace(cell.back())) cell.remove_suffix(1);
        if (!cell.empty()) {
            size_t index = 0;
            if (cell[index] == L':') ++index;
            const size_t dashStart = index;
            while (index < cell.size() && cell[index] == L'-') ++index;
            if (index == dashStart) return false;
            if (index < cell.size() && cell[index] == L':') ++index;
            if (index != cell.size()) return false;
            sawCell = true;
        }
        if (end == line.size()) break;
        pos = end + 1;
    }
    return sawCell;
}

bool HasAtxHeading(std::wstring_view line) {
    size_t index = 0;
    while (index < line.size() && IsSpace(line[index])) ++index;
    size_t hashes = 0;
    while (index < line.size() && line[index] == L'#' && hashes < 7) {
        ++hashes;
        ++index;
    }
    if (hashes == 0 || hashes > 6) return false;
    return index == line.size() || line[index] == L' ' || line[index] == L'\t';
}

bool HasFence(std::wstring_view line) {
    size_t index = 0;
    size_t indent = 0;
    while (index < line.size() && line[index] == L' ' && indent < 4) {
        ++index;
        ++indent;
    }
    if (indent >= 4) return false;
    return StartsWith(line, index, L"```") || StartsWith(line, index, L"~~~");
}

// Finds `<tag` case-insensitively where the name ends (whitespace, `>` or `/`),
// so `<image>` never matches `<img`.
size_t FindHtmlTag(std::wstring_view text, size_t from, std::wstring_view tag) {
    size_t pos = from;
    while (pos < text.size()) {
        const size_t found = text.find(L'<', pos);
        if (found == std::wstring_view::npos) return std::wstring_view::npos;
        const size_t after = found + 1 + tag.size();
        if (StartsWith(text, found + 1, tag) &&
            (after >= text.size() || IsSpace(text[after]) || text[after] == L'>' ||
             text[after] == L'/')) {
            return found;
        }
        pos = found + 1;
    }
    return std::wstring_view::npos;
}

// Percent-decodes a URL component. Only the ASCII structure of the path
// matters for matching: generated asset names are ASCII by construction.
std::wstring PercentDecode(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == L'%' && i + 2 < text.size() && IsHexDigit(text[i + 1]) &&
            IsHexDigit(text[i + 2])) {
            const auto hex = [](wchar_t ch) -> int {
                if (ch >= L'0' && ch <= L'9') return ch - L'0';
                if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
                return ch - L'A' + 10;
            };
            const int value = hex(text[i + 1]) * 16 + hex(text[i + 2]);
            out.push_back(static_cast<wchar_t>(value < 0x80 ? value : L'?'));
            i += 2;
        } else {
            out.push_back(text[i]);
        }
    }
    return out;
}

// Final path component after the last separator, lowercased. Asset names are
// unique per OCR round, so this is the stable identity of a cache file
// whether it is referenced by a loopback URL or by the preview-mapped host.
std::wstring FileNameKey(std::wstring_view path) {
    size_t end = path.size();
    while (end > 0 && IsSpace(path[end - 1])) --end;
    path = path.substr(0, end);
    const size_t slash = path.find_last_of(L"/\\");
    const std::wstring_view name =
        slash == std::wstring_view::npos ? path : path.substr(slash + 1);
    return LowerCopy(name);
}

struct AssetReferenceKeys {
    std::unordered_set<std::wstring> exact;
    std::unordered_set<std::wstring> fileNames;
};

AssetReferenceKeys BuildKeys(const std::vector<std::wstring>& references) {
    AssetReferenceKeys keys;
    for (const std::wstring& reference : references) {
        if (reference.empty()) continue;
        keys.exact.insert(LowerCopy(reference));
        keys.fileNames.insert(FileNameKey(reference));
    }
    return keys;
}

bool IsPreviewAssetsHost(const std::wstring& host) {
    if (host == kImagesHost) return true;
    if (!StartsWithNoCase(host, kAssetsHostPrefix)) return false;
    // zencrop-assets-<32 hex>.invalid (see security.js in the preview assets).
    const size_t prefixSize = kAssetsHostPrefix.size();
    if (host.size() != prefixSize + 32 + kAssetsHostSuffix.size()) return false;
    if (!host.ends_with(kAssetsHostSuffix)) return false;
    for (size_t i = prefixSize; i < prefixSize + 32; ++i) {
        if (!IsHexDigit(host[i])) return false;
    }
    return true;
}

// Extracts the local file path a loopback or preview image URL points at, or
// an empty string when the URL is neither.
std::wstring LocalAssetPathFromUrl(std::wstring_view url) {
    const std::wstring lower = LowerCopy(url);
    const size_t schemeEnd = lower.find(L"://");
    if (schemeEnd == std::wstring::npos) return {};
    const size_t hostStart = schemeEnd + 3;
    const size_t pathStart = lower.find(L'/', hostStart);
    const bool loopback = StartsWithNoCase(url, L"http://127.0.0.1:") ||
        StartsWithNoCase(url, L"http://localhost:");
    if (loopback) {
        if (pathStart == std::wstring::npos) return {};
        const size_t param = lower.find(L"?path=", pathStart);
        if (param == std::wstring::npos) return {};
        const size_t amp = lower.find(L'&', param + 6);
        return PercentDecode(url.substr(param + 6,
            amp == std::wstring::npos ? std::wstring::npos : amp - param - 6));
    }
    const std::wstring host = pathStart == std::wstring::npos
        ? lower.substr(hostStart) : lower.substr(hostStart, pathStart - hostStart);
    if (!IsPreviewAssetsHost(host) || pathStart == std::wstring::npos) return {};
    return PercentDecode(url.substr(pathStart + 1));
}

bool MatchesKeys(std::wstring_view target, const AssetReferenceKeys& keys) {
    size_t start = 0;
    while (start < target.size() && IsSpace(target[start])) ++start;
    size_t end = target.size();
    while (end > start && IsSpace(target[end - 1])) --end;
    target = target.substr(start, end - start);
    if (target.empty() || keys.exact.empty()) return false;
    if (keys.exact.count(LowerCopy(target))) return true;
    const std::wstring localPath = LocalAssetPathFromUrl(target);
    if (localPath.empty()) return false;
    return keys.fileNames.count(FileNameKey(localPath)) != 0;
}

// Removes the centered `<div>` a local crop is emitted in when it owns this
// image; otherwise removes only the image expression.
void ExtendToRemoveEnclosingAssetDiv(
    std::wstring_view text, size_t& eraseStart, size_t& eraseEnd) {
    constexpr std::wstring_view kLocalAssetDiv =
        L"<div style=\"text-align: center;\">";
    const size_t divStart = text.rfind(L"<div", eraseStart);
    if (divStart == std::wstring_view::npos) return;
    const size_t divEnd = text.find(L"</div>", eraseEnd);
    const size_t contentStart = divStart + kLocalAssetDiv.size();
    const auto isWhitespace = [](wchar_t ch) { return IsSpace(ch) || ch == L'\r' || ch == L'\n'; };
    if (divEnd == std::wstring_view::npos || contentStart > eraseStart ||
        !StartsWith(text, divStart, kLocalAssetDiv) ||
        !std::ranges::all_of(text.substr(contentStart, eraseStart - contentStart), isWhitespace) ||
        !std::ranges::all_of(text.substr(eraseEnd, divEnd - eraseEnd), isWhitespace)) {
        return;
    }
    eraseStart = divStart;
    eraseEnd = divEnd + 6;
}

std::wstring_view MarkdownImageDestination(std::wstring_view text) {
    while (!text.empty() && IsSpace(text.front())) text.remove_prefix(1);
    if (text.starts_with(L'<')) {
        const size_t end = text.find(L'>');
        return end == std::wstring_view::npos ? std::wstring_view{} : text.substr(1, end - 1);
    }
    return text.substr(0, text.find_first_of(L" \t\r\n"));
}

// HTML attribute value: `src="..."` or `src='...'`, case-insensitive name.
std::wstring_view HtmlImgSource(std::wstring_view tag) {
    const std::wstring lower = LowerCopy(tag);
    size_t pos = 0;
    while (pos < lower.size()) {
        const size_t found = lower.find(L"src", pos);
        if (found == std::wstring::npos) return {};
        const bool nameStart = found == 0 ||
            !(iswalnum(static_cast<wint_t>(lower[found - 1])) ||
              lower[found - 1] == L'-' || lower[found - 1] == L'_');
        size_t after = found + 3;
        while (after < lower.size() && IsSpace(lower[after])) ++after;
        if (nameStart && after < lower.size() && lower[after] == L'=') {
            ++after;
            while (after < lower.size() && IsSpace(lower[after])) ++after;
            if (after >= lower.size()) return {};
            const wchar_t quote = lower[after];
            if (quote != L'"' && quote != L'\'') return {};
            const size_t valueStart = after + 1;
            const size_t valueEnd = lower.find(quote, valueStart);
            if (valueEnd == std::wstring_view::npos) return {};
            return tag.substr(valueStart, valueEnd - valueStart);
        }
        pos = found + 3;
    }
    return {};
}

// Appends `text.substr(cursor, segmentStart)` (the part before the removed
// expression) and skips one line break when the removal left an empty line, so
// stripping never accumulates blank lines.
void SkipStripped(std::wstring& out, std::wstring_view text,
    size_t segmentStart, size_t segmentEnd, size_t& cursor) {
    out.append(text.substr(cursor, segmentStart - cursor));
    // The expression started its own line when everything copied so far ends
    // with a line break (or is still empty).
    const bool atLineStart = out.empty() || out.back() == L'\n';
    size_t next = segmentEnd;
    if (atLineStart && next < text.size() && text[next] == L'\r') ++next;
    if (atLineStart && next < text.size() && text[next] == L'\n') ++next;
    cursor = next;
}

} // namespace

bool ContainsRichMarkdownOrMathSignals(std::wstring_view text) {
    if (text.empty()) return false;
    const std::wstring_view s = text.substr(0,
        (std::min)(text.size(), kSignalScanLimitChars));

    // Line based signals.
    size_t lineStart = 0;
    for (;;) {
        size_t lineEnd = s.find(L'\n', lineStart);
        if (lineEnd == std::wstring_view::npos) lineEnd = s.size();
        std::wstring_view line = s.substr(lineStart, lineEnd - lineStart);
        if (!line.empty() && line.back() == L'\r') line.remove_suffix(1);
        if (HasFence(line) || HasAtxHeading(line) || IsTableDelimiterRow(line) ||
            FindHtmlTag(line, 0, L"table") != std::wstring_view::npos ||
            FindHtmlTag(line, 0, L"img") != std::wstring_view::npos) {
            return true;
        }
        if (lineEnd == s.size()) break;
        lineStart = lineEnd + 1;
    }

    // Character based signals.
    for (size_t i = 0; i < s.size(); ++i) {
        const wchar_t ch = s[i];
        if (ch == L'\\' && !IsEscaped(s, i) && i + 1 < s.size()) {
            if (s[i + 1] == L'[' &&
                FindUnescaped(s, i + 2, L"\\]") != std::wstring_view::npos) {
                return true;
            }
            if (s[i + 1] == L'(' &&
                FindUnescaped(s, i + 2, L"\\)") != std::wstring_view::npos) {
                return true;
            }
            continue;
        }
        if (ch == L'$' && !IsEscaped(s, i)) {
            if (i + 1 < s.size() && s[i + 1] == L'$') {
                if (FindUnescaped(s, i + 2, L"$$") != std::wstring_view::npos) return true;
            } else {
                const size_t end = FindInlineDollarEnd(s, i + 1);
                if (end != std::wstring_view::npos &&
                    LooksLikeMathSource(s.substr(i + 1, end - i - 1))) {
                    return true;
                }
            }
            continue;
        }
        if (ch == L'!' && i + 1 < s.size() && s[i + 1] == L'[') {
            // An image expression is the signal; its target is irrelevant here.
            const size_t close = s.find(L']', i + 2);
            if (close != std::wstring_view::npos && close + 1 < s.size() &&
                s[close + 1] == L'(' && s.find(L')', close + 2) != std::wstring_view::npos) {
                return true;
            }
        }
        if (ch == L']' && i + 1 < s.size() && s[i + 1] == L'(' &&
            (StartsWith(s, i + 2, L"http://") || StartsWith(s, i + 2, L"https://"))) {
            return true;
        }
    }
    return false;
}

OcrResultInitialView ResolveOcrResultInitialView(const OcrResultLaunchSignals& signals) {
    const std::wstring_view route = signals.engineRoute;
    if (route == L"paddle_local_doc" || route == L"paddle_local" ||
        route == L"paddle_cloud" || signals.hasEmbeddedAssets) {
        return OcrResultInitialView::MarkdownPreview;
    }
    return ContainsRichMarkdownOrMathSignals(signals.text)
        ? OcrResultInitialView::MarkdownPreview
        : OcrResultInitialView::SourceEdit;
}

std::vector<std::wstring> CollectOcrLocalAssetReferences(
    const std::vector<std::wstring>& placeholders,
    const std::vector<std::wstring>& ownedFiles) {
    std::vector<std::wstring> references;
    references.reserve(placeholders.size() + ownedFiles.size());
    for (const std::wstring& placeholder : placeholders) {
        if (!placeholder.empty()) references.push_back(placeholder);
    }
    for (const std::wstring& file : ownedFiles) {
        if (!file.empty()) references.push_back(file);
    }
    return references;
}

bool IsOcrLocalAssetTarget(
    std::wstring_view target,
    const std::vector<std::wstring>& localAssetReferences) {
    return MatchesKeys(target, BuildKeys(localAssetReferences));
}

std::wstring RemoveOcrLocalAssetMarkup(
    std::wstring_view text,
    const std::vector<std::wstring>& localAssetReferences) {
    std::wstring out;
    out.reserve(text.size());
    if (localAssetReferences.empty()) {
        out.append(text);
        return out;
    }
    const AssetReferenceKeys keys = BuildKeys(localAssetReferences);
    size_t cursor = 0;
    size_t html = FindHtmlTag(text, cursor, L"img");
    while (cursor < text.size()) {
        const size_t markdown = text.find(L"![", cursor);
        const bool hasMarkdown = markdown != std::wstring_view::npos;
        const bool hasHtml = html != std::wstring_view::npos;
        if (!hasMarkdown && !hasHtml) break;
        size_t start = 0;
        size_t end = 0;
        bool remove = false;
        size_t skipTo = 0;
        if (hasHtml && (!hasMarkdown || html < markdown)) {
            start = html;
            const size_t tagEnd = text.find(L'>', html);
            if (tagEnd != std::wstring_view::npos) {
                end = tagEnd + 1;
                remove = MatchesKeys(
                    HtmlImgSource(text.substr(start, end - start)), keys);
                if (remove) ExtendToRemoveEnclosingAssetDiv(text, start, end);
            }
            skipTo = html + 4;
        } else {
            start = markdown;
            const size_t close = text.find(L']', markdown + 2);
            if (close != std::wstring_view::npos && close + 1 < text.size() &&
                text[close + 1] == L'(') {
                size_t targetEnd = close + 2;
                while (targetEnd < text.size() &&
                    !(text[targetEnd] == L')' && !IsEscaped(text, targetEnd))) {
                    ++targetEnd;
                }
                if (targetEnd < text.size()) {
                    end = targetEnd + 1;
                    remove = MatchesKeys(MarkdownImageDestination(
                        text.substr(close + 2, targetEnd - close - 2)), keys);
                }
            }
            skipTo = markdown + 2;
        }
        if (remove) {
            SkipStripped(out, text, start, end, cursor);
        } else {
            out.append(text.substr(cursor, skipTo - cursor));
            cursor = skipTo;
        }
        if (html < cursor) html = FindHtmlTag(text, cursor, L"img");
    }
    out.append(text.substr(cursor));
    return out;
}
