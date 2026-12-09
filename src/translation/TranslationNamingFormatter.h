#pragma once

#include <array>
#include <string>
#include <string_view>
#include <vector>

namespace translation {

enum class NamingStyle {
    LowerCamel = 0,
    UpperCamel = 1,
    Snake = 2,
    Constant = 3,
    Kebab = 4,
};

inline constexpr std::array<NamingStyle, 5> kAllNamingStyles = {
    NamingStyle::LowerCamel,
    NamingStyle::UpperCamel,
    NamingStyle::Snake,
    NamingStyle::Constant,
    NamingStyle::Kebab,
};

// Splits an identifier or English phrase into words on spaces, `_`, `-`,
// camelCase/acronym boundaries (`HTTPServer` -> `HTTP`, `Server`), and
// letter/digit transitions.
std::vector<std::wstring> SplitIdentifierWords(std::wstring_view text);

// Formats words in the requested programming naming style.
std::wstring FormatNamingStyle(
    const std::vector<std::wstring>& words,
    NamingStyle style);

// Compact chip badge text (`aB`, `AB`, `a_b`, `A_B`, `a-b`).
const wchar_t* NamingChipTag(NamingStyle style) noexcept;

// Localized descriptive label for tooltips.
const wchar_t* NamingStyleLabel(NamingStyle style, bool chinese) noexcept;

// Returns true when `translatedText` is a concise single-line English phrase
// suitable for one-click variable-name conversion chips. Optionally populates
// `outWords` so callers do not have to split a second time.
bool CanOfferNamingChips(
    std::wstring_view translatedText,
    std::wstring_view resolvedTargetLanguage,
    std::vector<std::wstring>* outWords = nullptr);

} // namespace translation
