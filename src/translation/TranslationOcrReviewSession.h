#pragma once

#include "TranslationTypes.h"
#include "ocr/OcrUtils.h"

#include <cstdint>
#include <string>
#include <vector>

namespace translation {

// Heap payloads of the quick OCR review messages (WM_APP_OCR_REVIEW_OCR_DONE /
// WM_APP_OCR_REVIEW_TRANSLATION_DONE). The composition root takes ownership on
// receipt and hands the payload to the session with the matching id; a stale,
// cancelled or closed session simply lets it be released.
struct OcrReviewOcrCompletion {
    uint64_t sessionId = 0;
    uint64_t generation = 0;
    OcrOutput result;
};

struct OcrReviewTranslationCompletion {
    uint64_t sessionId = 0;
    uint64_t generation = 0;
    TranslationResult result;
};

// A published re-recognition handed back to the session after the composition
// root materialized assets, copied and appended history.
struct OcrReviewRecognition {
    uint64_t generation = 0;
    std::wstring text;
    std::wstring engineRoute;
    std::vector<std::wstring> localAssetReferences;
    bool hasEmbeddedAssets = false;
    DWORD elapsedMs = 0;
    bool autoCopied = false;
};

} // namespace translation
