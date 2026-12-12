#include "TranslationSourcePreprocessor.h"

#include "TranslationNamingFormatter.h"
#include "TranslationUntranslatable.h"

#include <algorithm>
#include <cwctype>
#include <string>
#include <vector>

namespace translation {
namespace {

enum class CommentDialect {
    Mixed,
    Slash,
    Hash,
    Python,
};

bool IsCjkChar(wchar_t ch) noexcept {
    const unsigned int cp = static_cast<unsigned int>(ch);
    return (cp >= 0x3000 && cp <= 0x30FF) ||
           (cp >= 0x3400 && cp <= 0x4DBF) ||
           (cp >= 0x4E00 && cp <= 0x9FFF) ||
           (cp >= 0xF900 && cp <= 0xFAFF) ||
           (cp >= 0xFF00 && cp <= 0xFFEF);
}

bool IsAsciiAlpha(wchar_t ch) noexcept {
    return (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
}

bool IsAsciiAlnum(wchar_t ch) noexcept {
    return IsAsciiAlpha(ch) || (ch >= L'0' && ch <= L'9');
}

std::wstring TrimWide(std::wstring_view text) {
    size_t start = 0;
    while (start < text.size() && iswspace(text[start])) ++start;
    size_t end = text.size();
    while (end > start && iswspace(text[end - 1])) --end;
    return std::wstring(text.substr(start, end - start));
}

std::wstring NormalizeLineEndings(std::wstring_view input) {
    std::wstring out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        const wchar_t ch = input[i];
        if (ch == L'\r') {
            if (i + 1 < input.size() && input[i + 1] == L'\n') ++i;
            out.push_back(L'\n');
        } else if (ch == L'\u0085' || ch == L'\u2028' || ch == L'\u2029') {
            out.push_back(L'\n');
        } else {
            out.push_back(ch);
        }
    }
    return out;
}

bool StartsWithAt(std::wstring_view text, size_t pos, std::wstring_view prefix) noexcept {
    return pos + prefix.size() <= text.size() &&
           text.compare(pos, prefix.size(), prefix) == 0;
}

bool IsCPreprocessorDirective(std::wstring_view marker) noexcept {
    static constexpr std::wstring_view kDirectives[] = {
        L"#define", L"#elif", L"#else", L"#endif", L"#error", L"#if",
        L"#ifdef", L"#ifndef", L"#include", L"#line", L"#pragma", L"#undef", L"#warning"
    };
    for (const auto d : kDirectives) {
        if (marker.size() >= d.size() && marker.compare(0, d.size(), d) == 0) {
            if (marker.size() == d.size() || !IsAsciiAlnum(marker[d.size()])) return true;
        }
    }
    return false;
}

bool LooksLikeUrlAt(std::wstring_view text, size_t pos) noexcept {
    // Detect `http://`, `https://`, `ws://`, `s3://`, `file://`, etc. before `//` is read as a comment.
    if (pos < 2 || !StartsWithAt(text, pos, L"://")) return false;
    size_t s = pos;
    while (s > 0 && (IsAsciiAlnum(text[s - 1]) || text[s - 1] == L'+' ||
                     text[s - 1] == L'.' || text[s - 1] == L'-')) {
        --s;
    }
    return s + 2 <= pos && IsAsciiAlpha(text[s]);
}

bool IsFenceLine(std::wstring_view line, wchar_t& fenceChar, size_t& fenceLen, std::wstring& langTag) {
    size_t i = 0;
    while (i < line.size() && i < 3 && (line[i] == L' ' || line[i] == L'\t')) ++i;
    if (i >= line.size() || (line[i] != L'`' && line[i] != L'~')) return false;
    const wchar_t ch = line[i];
    size_t count = 0;
    while (i + count < line.size() && line[i + count] == ch) ++count;
    if (count < 3) return false;
    const std::wstring_view restRaw = line.substr(i + count);
    // CommonMark §4.5: backtick fence info strings cannot contain backticks
    // (so single-line inline code like ```` ```foo``` ```` is not an open fence).
    if (ch == L'`' && restRaw.find(L'`') != std::wstring_view::npos) return false;
    std::wstring rest = TrimWide(restRaw);
    std::wstring lower;
    for (const wchar_t c : rest) {
        if (c == L' ' || c == L'\t') break;
        lower.push_back(static_cast<wchar_t>(towlower(c)));
    }
    fenceChar = ch;
    fenceLen = count;
    langTag = std::move(lower);
    return true;
}

CommentDialect DialectForFenceTag(std::wstring_view tag) noexcept {
    if (tag == L"py" || tag == L"python" || tag == L"python3") return CommentDialect::Python;
    if (tag == L"sh" || tag == L"bash" || tag == L"zsh" || tag == L"shell" ||
        tag == L"fish" || tag == L"rb" || tag == L"ruby" || tag == L"yaml" ||
        tag == L"yml" || tag == L"toml" || tag == L"ps1" || tag == L"pwsh") {
        return CommentDialect::Hash;
    }
    if (tag == L"c" || tag == L"c++" || tag == L"cpp" || tag == L"csharp" || tag == L"cs" ||
        tag == L"go" || tag == L"golang" || tag == L"java" || tag == L"js" ||
        tag == L"javascript" || tag == L"ts" || tag == L"typescript" || tag == L"rust" ||
        tag == L"rs" || tag == L"swift" || tag == L"kotlin" || tag == L"kt") {
        return CommentDialect::Slash;
    }
    return CommentDialect::Mixed;
}

std::wstring StripBlockCommentBody(std::wstring_view body) {
    // Remove doc-comment leading `*` on each line while preserving prose indentation.
    std::wstring result;
    result.reserve(body.size());
    size_t pos = 0;
    bool firstLine = true;
    while (pos <= body.size()) {
        const size_t nl = body.find(L'\n', pos);
        const std::wstring_view line = nl == std::wstring_view::npos
            ? body.substr(pos)
            : body.substr(pos, nl - pos);
        size_t i = 0;
        while (i < line.size() && (line[i] == L' ' || line[i] == L'\t')) ++i;
        if (i < line.size() && line[i] == L'*') {
            ++i;
            if (i < line.size() && (line[i] == L' ' || line[i] == L'\t')) ++i;
        }
        if (!firstLine) result.push_back(L'\n');
        result.append(line.substr(i));
        firstLine = false;
        if (nl == std::wstring_view::npos) break;
        pos = nl + 1;
    }
    return TrimWide(result);
}

std::wstring StripCommentsFromBlock(std::wstring_view text, CommentDialect dialect, bool stripMarkdown) {
    std::wstring out;
    out.reserve(text.size());
    const bool allowSlash = dialect == CommentDialect::Mixed || dialect == CommentDialect::Slash;
    const bool allowHash = dialect != CommentDialect::Slash;

    size_t i = 0;
    while (i < text.size()) {
        const wchar_t ch = text[i];

        // Protect triple-quoted strings.
        if (StartsWithAt(text, i, L"\"\"\"") || StartsWithAt(text, i, L"'''")) {
            const std::wstring_view delim = text.substr(i, 3);
            out.append(delim);
            i += 3;
            while (i < text.size()) {
                if (text[i] == L'\\' && i + 1 < text.size()) {
                    out.push_back(text[i]);
                    out.push_back(text[i + 1]);
                    i += 2;
                    continue;
                }
                if (StartsWithAt(text, i, delim)) {
                    out.append(delim);
                    i += 3;
                    break;
                }
                out.push_back(text[i++]);
            }
            continue;
        }

        // Protect C++ raw string literals `R"delim(...)delim"` (with optional encoding prefix).
        if (ch == L'R' && i + 1 < text.size() && text[i + 1] == L'"') {
            const bool validPrefix = (i == 0 || !IsAsciiAlnum(text[i - 1]) ||
                text[i - 1] == L'L' || text[i - 1] == L'u' || text[i - 1] == L'U' ||
                (i >= 2 && text[i - 2] == L'u' && text[i - 1] == L'8'));
            const size_t openParen = validPrefix ? text.find(L'(', i + 2) : std::wstring_view::npos;
            if (openParen != std::wstring_view::npos && openParen - (i + 2) <= 16) {
                const std::wstring_view delim = text.substr(i + 2, openParen - (i + 2));
                const bool delimValid = std::all_of(delim.begin(), delim.end(), [](wchar_t c) {
                    return !iswspace(c) && c != L'(' && c != L')' && c != L'\\';
                });
                if (delimValid) {
                    const std::wstring closer = L")" + std::wstring(delim) + L"\"";
                    const size_t closePos = text.find(closer, openParen + 1);
                    if (closePos != std::wstring_view::npos) {
                        const size_t endPos = closePos + closer.size();
                        out.append(text.substr(i, endPos - i));
                        i = endPos;
                        continue;
                    }
                }
            }
        }

        // Protect double-quoted string literals.
        if (ch == L'"') {
            out.push_back(ch);
            ++i;
            while (i < text.size()) {
                if (text[i] == L'\\' && i + 1 < text.size() && text[i + 1] != L'\n') {
                    out.push_back(text[i]);
                    out.push_back(text[i + 1]);
                    i += 2;
                    continue;
                }
                out.push_back(text[i]);
                if (text[i] == L'"' || text[i] == L'\n') {
                    ++i;
                    break;
                }
                ++i;
            }
            continue;
        }

        // Protect single-quoted literals ONLY when not an English apostrophe / digit separator
        // and a matching closing quote exists on the same line.
        if (ch == L'\'') {
            const bool betweenLetters = i > 0 && i + 1 < text.size() &&
                IsAsciiAlpha(text[i - 1]) && IsAsciiAlpha(text[i + 1]);
            const bool betweenDigits = i > 0 && i + 1 < text.size() &&
                iswdigit(text[i - 1]) && iswdigit(text[i + 1]);
            if (!betweenLetters && !betweenDigits) {
                size_t scan = i + 1;
                size_t closePos = std::wstring_view::npos;
                while (scan < text.size() && text[scan] != L'\n') {
                    if (text[scan] == L'\\' && scan + 1 < text.size() && text[scan + 1] != L'\n') {
                        scan += 2;
                        continue;
                    }
                    if (text[scan] == L'\'') {
                        closePos = scan;
                        break;
                    }
                    ++scan;
                }
                if (closePos != std::wstring_view::npos) {
                    out.append(text.substr(i, closePos - i + 1));
                    i = closePos + 1;
                    continue;
                }
            }
        }

        // Protect matched inline backtick spans on the same line (unmatched backtick won't eat rest of doc).
        if (ch == L'`') {
            size_t ticks = 0;
            while (i + ticks < text.size() && text[i + ticks] == L'`') ++ticks;
            const std::wstring delim(ticks, L'`');
            const size_t lineEnd = text.find(L'\n', i + ticks);
            const size_t limit = (lineEnd == std::wstring_view::npos) ? text.size() : lineEnd;
            const size_t closePos = text.substr(0, limit).find(delim, i + ticks);
            if (closePos != std::wstring_view::npos) {
                out.append(text.substr(i, closePos + ticks - i));
                i = closePos + ticks;
                continue;
            }
            out.append(delim);
            i += ticks;
            continue;
        }

        // Protect URLs like `https://example.com/a/b`.
        if (ch == L':' && LooksLikeUrlAt(text, i)) {
            while (i < text.size() && !iswspace(text[i]) && text[i] != L'"' &&
                   text[i] != L'\'' && text[i] != L'<' && text[i] != L'>') {
                out.push_back(text[i++]);
            }
            continue;
        }

        // Slash line comments `//...` and block comments `/*...*/`.
        if (allowSlash && ch == L'/' && i + 1 < text.size()) {
            if (text[i + 1] == L'/') {
                // Skip Python floor division like `a // 2` in Mixed mode ONLY when
                // preceded by an operand token (not line indentation or `;`).
                const bool numericFloorDiv = dialect == CommentDialect::Mixed && [&]() {
                    size_t back = i;
                    while (back > 0 && (text[back - 1] == L' ' || text[back - 1] == L'\t')) --back;
                    if (back == 0) return false;
                    const wchar_t opLeft = text[back - 1];
                    if (!IsAsciiAlnum(opLeft) && opLeft != L')' && opLeft != L']') return false;
                    size_t k = i + 2;
                    while (k < text.size() && (text[k] == L' ' || text[k] == L'\t')) ++k;
                    return k < text.size() && (text[k] >= L'0' && text[k] <= L'9');
                }();
                if (!numericFloorDiv) {
                    size_t end = text.find(L'\n', i + 2);
                    if (end == std::wstring_view::npos) end = text.size();
                    size_t bodyStart = i + 2;
                    while (bodyStart < end && text[bodyStart] == L'/') ++bodyStart;
                    if (bodyStart + 1 < end && text[bodyStart] == L'!' && text[bodyStart + 1] == L' ') {
                        bodyStart += 2;
                    }
                    const std::wstring body = TrimWide(text.substr(bodyStart, end - bodyStart));
                    if (!body.empty()) {
                        if (!out.empty() && !iswspace(out.back())) out.push_back(L' ');
                        out.append(body);
                    }
                    i = end;
                    continue;
                }
            } else if (text[i + 1] == L'*') {
                const size_t close = text.find(L"*/", i + 2);
                if (close != std::wstring_view::npos) {
                    size_t bodyStart = i + 2;
                    if (bodyStart < close && text[bodyStart] == L'*' &&
                        (bodyStart + 1 >= close || text[bodyStart + 1] != L'*')) {
                        ++bodyStart;
                    }
                    const std::wstring body = StripBlockCommentBody(text.substr(bodyStart, close - bodyStart));
                    if (!body.empty()) {
                        if (!out.empty() && !iswspace(out.back())) out.push_back(L' ');
                        out.append(body);
                        if (close + 2 < text.size() && !iswspace(text[close + 2])) {
                            out.push_back(L' ');
                        }
                    }
                    i = close + 2;
                    continue;
                }
            }
        }

        // Hash comments `#...` (preserving `#!`, C directives, Markdown headings,
        // and inline prose tags like `#42` or `#FF0000` in Mixed mode).
        if (allowHash && ch == L'#') {
            const bool atLineStart = (i == 0 || text[i - 1] == L'\n');
            const bool atLineOrSpace = atLineStart || text[i - 1] == L' ' || text[i - 1] == L'\t';
            if (atLineOrSpace) {
                size_t end = text.find(L'\n', i);
                if (end == std::wstring_view::npos) end = text.size();
                const std::wstring_view marker = text.substr(i, end - i);
                const bool shebang = StartsWithAt(marker, 0, L"#!");
                const bool directive = dialect == CommentDialect::Mixed && IsCPreprocessorDirective(marker);
                const bool mdHeading = stripMarkdown && dialect == CommentDialect::Mixed && [&]() {
                    size_t k = 0;
                    while (k < marker.size() && k < 6 && marker[k] == L'#') ++k;
                    return k >= 1 && k < marker.size() && (marker[k] == L' ' || marker[k] == L'\t');
                }();
                // In Mixed mode, require `#` to be followed by whitespace, `#`, or EOL
                // so `#42`, `#FF0000`, `#tag` in prose are not stripped as comments.
                const bool looksLikeProseTag = dialect == CommentDialect::Mixed && !atLineStart &&
                    marker.size() > 1 && marker[1] != L' ' && marker[1] != L'\t' && marker[1] != L'#';
                if (!shebang && !directive && !mdHeading && !looksLikeProseTag) {
                    size_t bodyStart = i;
                    while (bodyStart < end && text[bodyStart] == L'#') ++bodyStart;
                    const std::wstring body = TrimWide(text.substr(bodyStart, end - bodyStart));
                    if (!body.empty()) {
                        if (!out.empty() && !iswspace(out.back())) out.push_back(L' ');
                        out.append(body);
                    }
                    i = end;
                    continue;
                }
            }
        }

        out.push_back(ch);
        ++i;
    }
    return out;
}

constexpr int kMaxMarkdownInlineDepth = 16;

std::wstring StripMarkdownInlineImpl(
    std::wstring_view line, int depth, size_t& scanBudget) {
    if (depth >= kMaxMarkdownInlineDepth || line.empty()) {
        return std::wstring(line);
    }
    std::wstring out;
    out.reserve(line.size());
    const bool hasLinkPattern = (line.find(L"](") != std::wstring_view::npos);
    bool noMoreTilde = false;
    bool noMoreStar[4] = {};
    bool noMoreUnder[3] = {};
    bool noMoreTick[9] = {};

    auto chargeScan = [&](size_t steps) noexcept -> bool {
        if (steps >= scanBudget) {
            scanBudget = 0;
            return false;
        }
        scanBudget -= steps;
        return true;
    };

    size_t i = 0;
    while (i < line.size()) {
        // Escaped punctuation `\*` -> `*`.
        if (line[i] == L'\\' && i + 1 < line.size() && iswpunct(line[i + 1])) {
            out.push_back(line[i + 1]);
            i += 2;
            continue;
        }
        // Inline code `` `code` `` -> `code` (exact backtick run length matching).
        if (line[i] == L'`') {
            size_t ticks = 0;
            while (i + ticks < line.size() && line[i + ticks] == L'`') ++ticks;
            const bool knownMissing = (ticks < 9 && noMoreTick[ticks]);
            if (!knownMissing && scanBudget > 0) {
                size_t scan = i + ticks;
                size_t close = std::wstring_view::npos;
                size_t steps = 0;
                while (scan < line.size()) {
                    if (++steps > scanBudget) break;
                    if (line[scan] == L'`') {
                        size_t run = 0;
                        while (scan + run < line.size() && line[scan + run] == L'`') ++run;
                        if (run == ticks) {
                            close = scan;
                            break;
                        }
                        scan += run;
                    } else {
                        ++scan;
                    }
                }
                chargeScan(steps);
                if (close != std::wstring_view::npos) {
                    out.append(line.substr(i + ticks, close - (i + ticks)));
                    i = close + ticks;
                    continue;
                }
                if (scan >= line.size() && ticks < 9) {
                    noMoreTick[ticks] = true;
                }
            }
            out.append(line.substr(i, ticks));
            i += ticks;
            continue;
        }
        // Image or link `![alt](url)` / `[text](url)` -> `alt` / `text`,
        // with balanced nested brackets (badges) and balanced URL parentheses.
        if (hasLinkPattern && scanBudget > 0 &&
            ((line[i] == L'!' && i + 1 < line.size() && line[i + 1] == L'[') || line[i] == L'[')) {
            const size_t labelStart = line[i] == L'!' ? i + 2 : i + 1;
            int bracketDepth = 1;
            size_t scan = labelStart;
            size_t labelEnd = std::wstring_view::npos;
            size_t steps = 0;
            while (scan < line.size()) {
                if (++steps > scanBudget) break;
                if (line[scan] == L'\\' && scan + 1 < line.size()) {
                    scan += 2;
                    continue;
                }
                if (line[scan] == L'[') ++bracketDepth;
                else if (line[scan] == L']') {
                    --bracketDepth;
                    if (bracketDepth == 0) {
                        labelEnd = scan;
                        break;
                    }
                }
                ++scan;
            }
            chargeScan(steps);
            if (labelEnd != std::wstring_view::npos && labelEnd + 1 < line.size() &&
                line[labelEnd + 1] == L'(' && scanBudget > 0) {
                int parenDepth = 1;
                size_t urlScan = labelEnd + 2;
                size_t urlEnd = std::wstring_view::npos;
                size_t urlSteps = 0;
                while (urlScan < line.size()) {
                    if (++urlSteps > scanBudget) break;
                    if (line[urlScan] == L'\\' && urlScan + 1 < line.size()) {
                        urlScan += 2;
                        continue;
                    }
                    if (line[urlScan] == L'(') ++parenDepth;
                    else if (line[urlScan] == L')') {
                        --parenDepth;
                        if (parenDepth == 0) {
                            urlEnd = urlScan;
                            break;
                        }
                    }
                    ++urlScan;
                }
                chargeScan(urlSteps);
                if (urlEnd != std::wstring_view::npos) {
                    out.append(StripMarkdownInlineImpl(
                        line.substr(labelStart, labelEnd - labelStart), depth + 1, scanBudget));
                    i = urlEnd + 1;
                    continue;
                }
            }
        }
        // Strikethrough `~~text~~`.
        if (!noMoreTilde && scanBudget > 0 && StartsWithAt(line, i, L"~~")) {
            const size_t close = line.find(L"~~", i + 2);
            const size_t scanned = (close == std::wstring_view::npos) ? (line.size() - (i + 2)) : (close - (i + 2));
            chargeScan(scanned + 1);
            if (close == std::wstring_view::npos) {
                noMoreTilde = true;
            } else if (close > i + 2) {
                out.append(StripMarkdownInlineImpl(line.substr(i + 2, close - (i + 2)), depth + 1, scanBudget));
                i = close + 2;
                continue;
            }
        }
        // Paired `*` emphasis (`**bold**`, `*italic*`).
        if (line[i] == L'*') {
            size_t count = 0;
            while (i + count < line.size() && line[i + count] == L'*') ++count;
            if (count <= 3 && !noMoreStar[count] && scanBudget > 0 &&
                i + count < line.size() && !iswspace(line[i + count])) {
                const std::wstring delim(count, L'*');
                const size_t close = line.find(delim, i + count);
                const size_t scanned = (close == std::wstring_view::npos) ? (line.size() - (i + count)) : (close - (i + count));
                chargeScan(scanned + 1);
                if (close == std::wstring_view::npos) {
                    noMoreStar[count] = true;
                } else if (close > i + count && !iswspace(line[close - 1])) {
                    out.append(StripMarkdownInlineImpl(line.substr(i + count, close - (i + count)), depth + 1, scanBudget));
                    i = close + count;
                    continue;
                }
            }
            out.append(line.substr(i, count));
            i += count;
            continue;
        }
        // Paired `_` emphasis only on Unicode word boundaries (preserves `snake_case` and `变量_foo_值`).
        if (line[i] == L'_') {
            auto isWordChar = [](wchar_t c) noexcept {
                return iswalnum(c) != 0 || IsCjkChar(c);
            };
            const bool prevBoundary = (i == 0 || !isWordChar(line[i - 1]));
            size_t count = 0;
            while (i + count < line.size() && line[i + count] == L'_') ++count;
            if (prevBoundary && count <= 2 && !noMoreUnder[count] && scanBudget > 0 &&
                i + count < line.size() && !iswspace(line[i + count])) {
                const std::wstring delim(count, L'_');
                const size_t close = line.find(delim, i + count);
                const size_t scanned = (close == std::wstring_view::npos) ? (line.size() - (i + count)) : (close - (i + count));
                chargeScan(scanned + 1);
                if (close == std::wstring_view::npos) {
                    noMoreUnder[count] = true;
                } else {
                    const bool nextBoundary = (close + count >= line.size() || !isWordChar(line[close + count]));
                    if (nextBoundary && close > i + count && !iswspace(line[close - 1])) {
                        out.append(StripMarkdownInlineImpl(line.substr(i + count, close - (i + count)), depth + 1, scanBudget));
                        i = close + count;
                        continue;
                    }
                }
            }
            out.append(line.substr(i, count));
            i += count;
            continue;
        }
        out.push_back(line[i++]);
    }
    return out;
}

std::wstring StripMarkdownInline(std::wstring_view line) {
    size_t scanBudget = (std::max<size_t>)(line.size() * 4, 4096);
    return StripMarkdownInlineImpl(line, 0, scanBudget);
}

bool IsHorizontalRule(std::wstring_view line) noexcept {
    wchar_t marker = 0;
    size_t count = 0;
    for (const wchar_t ch : line) {
        if (ch == L' ' || ch == L'\t') continue;
        if (ch != L'*' && ch != L'-' && ch != L'_') return false;
        if (marker == 0) marker = ch;
        else if (ch != marker) return false;
        ++count;
    }
    return count >= 3;
}

std::wstring StripMarkdownFromBlock(std::wstring_view text) {
    std::wstring out;
    out.reserve(text.size());
    size_t pos = 0;
    bool first = true;
    while (pos <= text.size()) {
        const size_t nl = text.find(L'\n', pos);
        std::wstring_view line = nl == std::wstring_view::npos
            ? text.substr(pos)
            : text.substr(pos, nl - pos);

        // Strip leading blockquote markers `> `.
        while (true) {
            size_t i = 0;
            while (i < line.size() && i < 3 && (line[i] == L' ' || line[i] == L'\t')) ++i;
            if (i < line.size() && line[i] == L'>') {
                ++i;
                if (i < line.size() && (line[i] == L' ' || line[i] == L'\t')) ++i;
                line.remove_prefix(i);
            } else {
                break;
            }
        }

        std::wstring cleaned;
        if (!IsHorizontalRule(line)) {
            size_t i = 0;
            while (i < line.size() && i < 3 && (line[i] == L' ' || line[i] == L'\t')) ++i;
            // Heading `## Title ##`.
            size_t hashes = 0;
            while (i + hashes < line.size() && hashes < 6 && line[i + hashes] == L'#') ++hashes;
            if (hashes >= 1 && i + hashes < line.size() && (line[i + hashes] == L' ' || line[i + hashes] == L'\t')) {
                line.remove_prefix(i + hashes + 1);
                while (!line.empty() && (line.back() == L' ' || line.back() == L'\t')) line.remove_suffix(1);
                size_t trail = line.size();
                while (trail > 0 && line[trail - 1] == L'#') --trail;
                if (trail < line.size() && (trail == 0 || line[trail - 1] == L' ' || line[trail - 1] == L'\t')) {
                    line = line.substr(0, trail);
                }
            } else {
                // Unordered or ordered list marker (`- `, `* `, `+ `, `1. `, `- [x] `).
                size_t p = 0;
                while (p < line.size() && (line[p] == L' ' || line[p] == L'\t')) ++p;
                bool matchedList = false;
                if (p + 1 < line.size() && (line[p] == L'-' || line[p] == L'*' || line[p] == L'+') &&
                    (line[p + 1] == L' ' || line[p + 1] == L'\t')) {
                    p += 2;
                    matchedList = true;
                } else {
                    size_t d = p;
                    while (d < line.size() && d - p < 9 && line[d] >= L'0' && line[d] <= L'9') ++d;
                    if (d > p && d + 1 < line.size() && (line[d] == L'.' || line[d] == L')') &&
                        (line[d + 1] == L' ' || line[d + 1] == L'\t')) {
                        p = d + 2;
                        matchedList = true;
                    }
                }
                if (matchedList) {
                    while (p < line.size() && (line[p] == L' ' || line[p] == L'\t')) ++p;
                    if (p + 3 < line.size() && line[p] == L'[' &&
                        (line[p + 1] == L' ' || line[p + 1] == L'x' || line[p + 1] == L'X') &&
                        line[p + 2] == L']' && (line[p + 3] == L' ' || line[p + 3] == L'\t')) {
                        p += 4;
                    }
                    line.remove_prefix(p);
                }
            }
            cleaned = StripMarkdownInline(line);
        }

        if (!first) out.push_back(L'\n');
        out.append(cleaned);
        first = false;
        if (nl == std::wstring_view::npos) break;
        pos = nl + 1;
    }
    return out;
}

std::wstring CleanCodeAndMarkdown(std::wstring_view text, const SourcePreprocessOptions& options) {
    // Split around fenced code blocks so fenced language tags select comment style
    // and code inside fences does not undergo Markdown emphasis stripping.
    std::vector<std::wstring> blocks;
    std::wstring current;
    bool hasLineInBlock = false;
    bool inFence = false;
    wchar_t activeFenceChar = 0;
    size_t activeFenceLen = 0;
    CommentDialect dialect = CommentDialect::Mixed;

    auto flushBlock = [&]() {
        if (!hasLineInBlock) return;
        std::wstring processed = current;
        if (options.stripCodeComments) {
            processed = StripCommentsFromBlock(processed, dialect, options.stripMarkdown && !inFence);
        }
        if (options.stripMarkdown && !inFence) {
            processed = StripMarkdownFromBlock(processed);
        }
        blocks.push_back(std::move(processed));
        current.clear();
        hasLineInBlock = false;
    };

    size_t pos = 0;
    while (pos <= text.size()) {
        const size_t nl = text.find(L'\n', pos);
        const std::wstring_view line = nl == std::wstring_view::npos
            ? text.substr(pos)
            : text.substr(pos, nl - pos);
        wchar_t fChar = 0;
        size_t fLen = 0;
        std::wstring fTag;
        const bool fence = IsFenceLine(line, fChar, fLen, fTag);
        if (fence && (!inFence || (fChar == activeFenceChar && fLen >= activeFenceLen && fTag.empty()))) {
            flushBlock();
            if (!options.stripMarkdown) {
                blocks.emplace_back(line);
            }
            if (!inFence) {
                inFence = true;
                activeFenceChar = fChar;
                activeFenceLen = fLen;
                dialect = DialectForFenceTag(fTag);
            } else {
                inFence = false;
                activeFenceChar = 0;
                activeFenceLen = 0;
                dialect = CommentDialect::Mixed;
            }
        } else {
            if (hasLineInBlock) current.push_back(L'\n');
            current.append(line);
            hasLineInBlock = true;
        }
        if (nl == std::wstring_view::npos) break;
        pos = nl + 1;
    }
    flushBlock();

    std::wstring joined;
    for (size_t i = 0; i < blocks.size(); ++i) {
        if (i > 0) joined.push_back(L'\n');
        joined.append(blocks[i]);
    }
    return joined;
}

std::wstring FlattenSoftNewlines(std::wstring_view text) {
    // Keep blank-line paragraph breaks (`\n\n`); merge single line breaks inside paragraphs.
    std::wstring out;
    out.reserve(text.size());
    size_t pos = 0;
    bool inParagraph = false;
    bool pendingBlankLine = false;
    while (pos <= text.size()) {
        const size_t nl = text.find(L'\n', pos);
        const std::wstring_view rawLine = nl == std::wstring_view::npos
            ? text.substr(pos)
            : text.substr(pos, nl - pos);
        const std::wstring trimmed = TrimWide(rawLine);
        if (trimmed.empty()) {
            if (inParagraph) pendingBlankLine = true;
        } else {
            if (pendingBlankLine) {
                out.append(L"\n\n");
                pendingBlankLine = false;
            } else if (inParagraph && !out.empty()) {
                // Rejoin PDF hyphenated line-breaks (`trans-\nlation` -> `translation`).
                if (out.size() >= 2 && out.back() == L'-' &&
                    IsAsciiAlpha(out[out.size() - 2]) && IsAsciiAlpha(trimmed.front())) {
                    out.pop_back();
                } else if (!IsCjkChar(out.back()) || !IsCjkChar(trimmed.front())) {
                    out.push_back(L' ');
                }
            }
            out.append(trimmed);
            inParagraph = true;
        }
        if (nl == std::wstring_view::npos) break;
        pos = nl + 1;
    }
    return out;
}

bool LooksLikeUuidToken(std::wstring_view token) noexcept {
    if (token.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        const wchar_t c = token[i];
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (c != L'-') return false;
        } else if (!((c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f') || (c >= L'A' && c <= L'F'))) {
            return false;
        }
    }
    return true;
}

bool IsSplittableIdentifierToken(std::wstring_view token) noexcept {
    if (token.size() < 2) return false;
    // Preserve CLI flags (`--max-retry`), leading underscores (`_private`), and UUIDs.
    if (token.front() == L'-' || token.front() == L'_' || LooksLikeUuidToken(token)) return false;
    bool hasInteriorUpper = false;
    bool hasLower = false;
    bool hasInteriorSep = false;
    bool hasLetter = false;
    bool hasDigit = false;
    for (size_t i = 0; i < token.size(); ++i) {
        const wchar_t ch = token[i];
        if (ch == L'_' || ch == L'-') {
            if (i > 0 && i + 1 < token.size()) hasInteriorSep = true;
        } else if (ch >= L'A' && ch <= L'Z') {
            if (i > 0) hasInteriorUpper = true;
            hasLetter = true;
        } else if (ch >= L'a' && ch <= L'z') {
            hasLower = true;
            hasLetter = true;
        } else if (ch >= L'0' && ch <= L'9') {
            hasDigit = true;
        } else {
            return false;
        }
    }
    if (!hasLetter) return false;
    // Keep short standard labels like `UTF-8`, `Win32`, `HTTP2` intact unless they also
    // carry snake_case / camelCase structure.
    if (!hasInteriorSep && !hasInteriorUpper && hasDigit) return false;
    if (hasInteriorSep && hasDigit && !hasLower && token.size() <= 8) return false;
    return hasInteriorSep || (hasInteriorUpper && hasLower);
}

size_t MatchUrlSpanAt(std::wstring_view text, size_t pos) noexcept {
    if (pos >= text.size()) return 0;
    // Match `scheme://...` (RFC 3986 scheme: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ), 2..16 chars).
    const wchar_t first = text[pos];
    if (!((first >= L'a' && first <= L'z') || (first >= L'A' && first <= L'Z'))) return 0;
    size_t schemeEnd = pos + 1;
    while (schemeEnd < text.size() && schemeEnd - pos < 16) {
        const wchar_t c = text[schemeEnd];
        if ((c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
            (c >= L'0' && c <= L'9') || c == L'+' || c == L'-' || c == L'.') {
            ++schemeEnd;
        } else {
            break;
        }
    }
    size_t end = 0;
    if (schemeEnd - pos >= 2 && schemeEnd + 2 < text.size() &&
        text[schemeEnd] == L':' && text[schemeEnd + 1] == L'/' && text[schemeEnd + 2] == L'/') {
        end = schemeEnd + 3;
    } else if (pos + 4 < text.size() &&
               (text[pos] == L'w' || text[pos] == L'W') &&
               (text[pos + 1] == L'w' || text[pos + 1] == L'W') &&
               (text[pos + 2] == L'w' || text[pos + 2] == L'W') &&
               text[pos + 3] == L'.') {
        end = pos + 4;
    } else {
        return 0;
    }
    while (end < text.size()) {
        const wchar_t c = text[end];
        if (iswspace(c) || c == L'"' || c == L'\'' || c == L'<' || c == L'>' ||
            c == L'(' || c == L')' || c == L'[' || c == L']' || c == L'{' || c == L'}') {
            break;
        }
        ++end;
    }
    return end - pos;
}

std::wstring SplitCodeIdentifiers(std::wstring_view text) {
    // Split identifier tokens in-place while preserving URLs, filesystem paths,
    // whitespace, and punctuation. Do NOT treat bare `:` as a path/URL delimiter
    // so C++ (`std::get_user_info`) and JSON/YAML/TS (`user_name: val`) still split.
    std::wstring out;
    out.reserve(text.size() + 16);
    size_t i = 0;
    while (i < text.size()) {
        if (const size_t urlLen = MatchUrlSpanAt(text, i); urlLen > 0) {
            out.append(text.substr(i, urlLen));
            i += urlLen;
            continue;
        }
        if (IsAsciiAlnum(text[i]) || text[i] == L'_' || text[i] == L'-') {
            const bool precededByPath = (i > 0 && (text[i - 1] == L'/' || text[i - 1] == L'\\'));
            size_t end = i;
            while (end < text.size() && (IsAsciiAlnum(text[end]) || text[end] == L'_' || text[end] == L'-')) {
                ++end;
            }
            const bool followedByDriveSlash =
                (end + 1 < text.size() && text[end] == L':' &&
                 (text[end + 1] == L'\\' || text[end + 1] == L'/'));
            const bool followedByPath =
                (end < text.size() && (text[end] == L'/' || text[end] == L'\\')) ||
                followedByDriveSlash;
            const std::wstring_view token = text.substr(i, end - i);
            if (!precededByPath && !followedByPath && IsSplittableIdentifierToken(token)) {
                const auto words = SplitIdentifierWords(token);
                if (words.size() > 1) {
                    for (size_t w = 0; w < words.size(); ++w) {
                        if (w > 0) out.push_back(L' ');
                        out.append(words[w]);
                    }
                } else {
                    out.append(token);
                }
            } else {
                out.append(token);
            }
            i = end;
        } else {
            out.push_back(text[i++]);
        }
    }
    return out;
}

std::wstring PreprocessBlock(std::wstring_view input, const SourcePreprocessOptions& options) {
    std::wstring text = NormalizeLineEndings(input);
    if (options.stripCodeComments || options.stripMarkdown) {
        text = CleanCodeAndMarkdown(text, options);
    }
    if (options.flattenNewlines) {
        text = FlattenSoftNewlines(text);
    }
    if (options.splitIdentifiers) {
        text = SplitCodeIdentifiers(text);
    }
    return TrimWide(text);
}

} // namespace

std::wstring PreprocessTranslationSource(
    std::wstring_view input, const SourcePreprocessOptions& options) {
    if (!options.AnyEnabled() || input.empty()) return std::wstring(input);

    // Preserve an address and its surrounding line breaks verbatim. Clean only
    // contiguous blocks of prose, so PDF reflow cannot send the address too.
    std::wstring out;
    size_t block = 0;
    constexpr std::wstring_view breaks = L"\r\n\u0085\u2028\u2029";
    for (size_t begin = 0; begin < input.size();) {
        const size_t end = (std::min)(input.find_first_of(breaks, begin), input.size());
        const size_t next = (std::min)(input.find_first_not_of(breaks, end), input.size());
        if (IsStandaloneTranslationAddress(input.substr(begin, end - begin))) {
            size_t gap = begin;
            while (gap > block && breaks.find(input[gap - 1]) != std::wstring_view::npos) --gap;
            out += PreprocessBlock(input.substr(block, gap - block), options);
            out.append(input.substr(gap, next - gap));
            block = next;
        }
        begin = next;
    }
    out += PreprocessBlock(input.substr(block), options);
    return out;
}

} // namespace translation
