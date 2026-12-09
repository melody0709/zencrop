#pragma once

#include <string>
#include <string_view>

namespace translation {

struct SourcePreprocessOptions {
    bool flattenNewlines = false;
    bool splitIdentifiers = false;
    bool stripCodeComments = false;
    bool stripMarkdown = false;

    bool AnyEnabled() const noexcept {
        return flattenNewlines || splitIdentifiers || stripCodeComments || stripMarkdown;
    }
};

// Cleans plain source text before language resolution and translation.
// Returns the input unchanged when no option is enabled.
std::wstring PreprocessTranslationSource(
    std::wstring_view input,
    const SourcePreprocessOptions& options);

} // namespace translation
