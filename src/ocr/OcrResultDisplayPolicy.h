#pragma once

#include <string>
#include <string_view>
#include <vector>

// Pure display policy for the quick OCR result window (Shift+X /
// Shift+Alt+X). Independent of HWND, WebView2 and the dashboard: it decides
// how the original text opens and which parts of it may reach a translation
// provider. Shared by the first round and by every re-recognition.

enum class OcrResultInitialView {
    // Dark native EDIT: no WebView2 is created for the original text.
    SourceEdit,
    // Created on demand: OcrMarkdownPreviewHost (compactLayout = true).
    MarkdownPreview,
};

struct OcrResultLaunchSignals {
    // The route that actually ran (not the menu selection and not the
    // history-normalized engineMode).
    std::wstring_view engineRoute;
    std::wstring_view text;
    bool hasEmbeddedAssets = false;
};

// Decides the initial view of the original text only. Document routes and
// embedded assets go straight to the preview; a plain-image route gets the
// preview only when the text carries a strong rich-text or math signal.
OcrResultInitialView ResolveOcrResultInitialView(const OcrResultLaunchSignals& signals);

// Bounded scan for strong Markdown/math signals (fenced code, tables, images,
// ATX headings, standard links, display/inline math, non-currency $...$).
// `$100`, `#123` and escaped or unclosed delimiters are plain text.
bool ContainsRichMarkdownOrMathSignals(std::wstring_view text);

// Known local image references of one OCR round: engine placeholders,
// materialized loopback URLs / cache paths and preview-mapped addresses.
std::vector<std::wstring> CollectOcrLocalAssetReferences(
    const std::vector<std::wstring>& placeholders,
    const std::vector<std::wstring>& ownedFiles);

// True when the Markdown/HTML image target is one of the known local OCR
// asset references. Ordinary links and remote images are never matched.
bool IsOcrLocalAssetTarget(
    std::wstring_view target,
    const std::vector<std::wstring>& localAssetReferences);

// Returns a copy of `text` with every local OCR image expression removed:
// `![alt](target)`, `<img ...>` and the centered `<div>` a local crop is
// emitted in. The source, the clipboard and the preview keep the full text;
// only the derived translation copy is stripped. A line left empty by the
// removal loses its line break as well.
std::wstring RemoveOcrLocalAssetMarkup(
    std::wstring_view text,
    const std::vector<std::wstring>& localAssetReferences);
