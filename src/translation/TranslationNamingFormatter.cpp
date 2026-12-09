#include "TranslationNamingFormatter.h"

#include <cwctype>

namespace translation {
namespace {

bool IsWordBoundary(wchar_t prev, wchar_t current, wchar_t next) noexcept {
    const bool prevDigit = iswdigit(prev) != 0;
    const bool currDigit = iswdigit(current) != 0;
    if (prevDigit != currDigit) return true;
    if (!iswupper(current)) return false;
    // Handle acronyms like `HTTPServer` -> `HTTP` + `Server`.
    return iswlower(prev) != 0 || (iswupper(prev) != 0 && next != 0 && iswlower(next) != 0);
}

std::wstring ToLowerWord(std::wstring_view word) {
    std::wstring out;
    out.reserve(word.size());
    for (const wchar_t ch : word) out.push_back(static_cast<wchar_t>(towlower(ch)));
    return out;
}

std::wstring ToUpperWord(std::wstring_view word) {
    std::wstring out;
    out.reserve(word.size());
    for (const wchar_t ch : word) out.push_back(static_cast<wchar_t>(towupper(ch)));
    return out;
}

std::wstring CapitalizeWord(std::wstring_view word) {
    if (word.empty()) return {};
    std::wstring out = ToLowerWord(word);
    out[0] = static_cast<wchar_t>(towupper(out[0]));
    return out;
}

} // namespace

std::vector<std::wstring> SplitIdentifierWords(std::wstring_view text) {
    std::vector<std::wstring> words;
    size_t start = 0;
    wchar_t prev = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        // Drop possessive `'s` cleanly instead of emitting a stray `"s"` token.
        if (ch == L'\'' && prev != 0 && i + 1 < text.size() &&
            (text[i + 1] == L's' || text[i + 1] == L'S') &&
            (i + 2 == text.size() || !iswalnum(text[i + 2]))) {
            words.emplace_back(text.substr(start, i - start));
            prev = 0;
            ++i; // Skip the trailing 's'.
            continue;
        }
        if (!iswalnum(ch)) {
            if (prev != 0) {
                words.emplace_back(text.substr(start, i - start));
            }
            prev = 0;
            continue;
        }
        const wchar_t next = (i + 1 < text.size()) ? text[i + 1] : 0;
        if (prev == 0) {
            start = i;
        } else if (IsWordBoundary(prev, ch, next)) {
            words.emplace_back(text.substr(start, i - start));
            start = i;
        }
        prev = ch;
    }
    if (prev != 0) {
        words.emplace_back(text.substr(start));
    }
    return words;
}

std::wstring FormatNamingStyle(
    const std::vector<std::wstring>& words,
    NamingStyle style) {
    if (words.empty()) return {};
    std::wstring out;
    switch (style) {
    case NamingStyle::LowerCamel:
        for (size_t i = 0; i < words.size(); ++i) {
            out += (i == 0) ? ToLowerWord(words[i]) : CapitalizeWord(words[i]);
        }
        return out;
    case NamingStyle::UpperCamel:
        for (const auto& w : words) {
            out += CapitalizeWord(w);
        }
        return out;
    case NamingStyle::Snake:
        for (size_t i = 0; i < words.size(); ++i) {
            if (i > 0) out.push_back(L'_');
            out += ToLowerWord(words[i]);
        }
        return out;
    case NamingStyle::Constant:
        for (size_t i = 0; i < words.size(); ++i) {
            if (i > 0) out.push_back(L'_');
            out += ToUpperWord(words[i]);
        }
        return out;
    case NamingStyle::Kebab:
        for (size_t i = 0; i < words.size(); ++i) {
            if (i > 0) out.push_back(L'-');
            out += ToLowerWord(words[i]);
        }
        return out;
    }
    return {};
}

const wchar_t* NamingChipTag(NamingStyle style) noexcept {
    switch (style) {
    case NamingStyle::LowerCamel: return L"aB";
    case NamingStyle::UpperCamel: return L"AB";
    case NamingStyle::Snake:      return L"a_b";
    case NamingStyle::Constant:   return L"A_B";
    case NamingStyle::Kebab:      return L"a-b";
    }
    return L"";
}

const wchar_t* NamingStyleLabel(NamingStyle style, bool chinese) noexcept {
    if (chinese) { // IsChinese
        switch (style) {
        case NamingStyle::LowerCamel: return L"小驼峰 (camelCase)";
        case NamingStyle::UpperCamel: return L"大驼峰 (PascalCase)";
        case NamingStyle::Snake:      return L"下划线 (snake_case)";
        case NamingStyle::Constant:   return L"常量 (CONSTANT_CASE)";
        case NamingStyle::Kebab:      return L"短横线 (kebab-case)";
        }
    } else {
        switch (style) {
        case NamingStyle::LowerCamel: return L"camelCase";
        case NamingStyle::UpperCamel: return L"PascalCase";
        case NamingStyle::Snake:      return L"snake_case";
        case NamingStyle::Constant:   return L"CONSTANT_CASE";
        case NamingStyle::Kebab:      return L"kebab-case";
        }
    }
    return L"";
}

bool CanOfferNamingChips(
    std::wstring_view translatedText,
    std::wstring_view resolvedTargetLanguage,
    std::vector<std::wstring>* outWords) {
    if (resolvedTargetLanguage != L"en") return false;
    // Trim outer whitespace.
    size_t start = 0;
    while (start < translatedText.size() && iswspace(translatedText[start])) ++start;
    size_t end = translatedText.size();
    while (end > start && iswspace(translatedText[end - 1])) --end;
    const std::wstring_view trimmed = translatedText.substr(start, end - start);
    if (trimmed.empty() || trimmed.size() > 80) return false;

    bool hasLetter = false;
    for (const wchar_t ch : trimmed) {
        if (ch == L'\r' || ch == L'\n') return false;
        if (ch >= 0x80) return false; // Pure ASCII English candidates only.
        const bool isAlpha = (ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z');
        const bool isDigit = (ch >= L'0' && ch <= L'9');
        if (isAlpha) {
            hasLetter = true;
        } else if (!isDigit && ch != L' ' && ch != L'\t' && ch != L'_' && ch != L'-') {
            // Reject URLs, file paths, JSON, code syntax, apostrophes, and punctuated sentences.
            return false;
        }
    }
    if (!hasLetter) return false;

    auto words = SplitIdentifierWords(trimmed);
    if (words.size() < 2 || words.size() > 8) return false;
    // Identifiers cannot start with a digit.
    if (words[0].empty() || !((words[0][0] >= L'a' && words[0][0] <= L'z') ||
                              (words[0][0] >= L'A' && words[0][0] <= L'Z'))) {
        return false;
    }
    if (outWords) *outWords = std::move(words);
    return true;
}

} // namespace translation
