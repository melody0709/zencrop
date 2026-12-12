#pragma once

#include <windows.h>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>
#include "ocr/OcrResultDisplayPolicy.h"

namespace browser_companion { struct ExpectedDocumentTarget; }

namespace selection { struct NativeSelectionRange; }

namespace translation {

enum class TranslationSourceMode {
    OcrImage,
    SelectedText,
    // Shift+X / Shift+Alt+X quick OCR popup: no translation until asked, single
    // card first, WebView2 created on demand.
    OcrReview,
};

enum class ManualEntryReason {
    NoReadableSelection,
    CopyUnavailable,
    SyntheticCopySuppressed,
};

// Quick OCR review session input. The window opens on an existing recognition
// and only ever receives presentation data: the source screenshot path is kept
// for the re-recognition workflow, the asset references for stripping local
// images out of the translation copy.
struct OcrReviewLaunch {
    std::wstring text;
    // The route that actually ran (e.g. "paddle_local" even when the menu
    // offered "paddle_local_doc"), shown in the engine badge.
    std::wstring engineRoute;
    // The route option the menu selected; kept so the menu can offer it again
    // for re-recognition.
    std::wstring routeOption;
    std::wstring sourceImagePath;
    // Engine placeholders plus the files this round materialized.
    std::vector<std::wstring> localAssetReferences;
    bool hasEmbeddedAssets = false;
    RECT cropRect = {};
    DWORD elapsedMs = 0;
    bool autoCopied = false;
    OcrResultInitialView initialView = OcrResultInitialView::SourceEdit;
};

struct TranslationLaunchContext {
    TranslationSourceMode mode = TranslationSourceMode::OcrImage;
    RECT anchorRect = {};
    bool routeToScreenshotSession = false;
    // Optional origin window metadata for one-click replacement back into
    // the source application after selection translation completes.
    HWND replacementTopLevel = nullptr;
    HWND replacementFocus = nullptr;
    DWORD replacementProcessId = 0;
    std::shared_ptr<const browser_companion::ExpectedDocumentTarget> replacementDocument;
    std::shared_ptr<const selection::NativeSelectionRange> replacementNativeRange;
};

enum class TranslationStartError {
    None,
    ProviderUnavailable,
    CredentialMissing,
    InvalidLanguages,
    UnsupportedSettings,
    EmptyText,
    ShuttingDown,
    WindowCreationFailed,
};

struct TranslationStartResult {
    bool started = false;
    TranslationStartError error = TranslationStartError::None;
};

} // namespace translation
