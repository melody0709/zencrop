#pragma once

#include <windows.h>

#include <cstdint>
#include <memory>

#include "translation/TranslationLaunchContext.h"
#include "translation/TranslationOcrReviewSession.h"

namespace translation {
class TranslationCoordinator;
}

// One quick OCR review session (Shift+X / Shift+Alt+X): the single-card result
// window plus the coordinator that drives it. Sessions are independent, never
// reused, and the composition root keeps them until their window closes.
class OcrResultWindow {
public:
    OcrResultWindow(HWND owner, const translation::OcrReviewLaunch& launch);
    ~OcrResultWindow();

    bool IsValid() const;
    HWND GetHwnd() const;
    uint64_t SessionId() const;
    const std::wstring& SourceImagePath() const { return sourceImagePath_; }
    RECT CropRect() const { return cropRect_; }
    std::wstring OcrDisplayLabel() const;

    // Composition-root side of a verified OCR completion payload. The first
    // two only touch the in-flight state; the caller publishes (materialize,
    // copy, history) in between and then applies the recognition.
    bool BeginOcrResult(uint64_t generation);
    void FailOcrRecognition(const std::wstring& message);
    void ApplyRecognition(const translation::OcrReviewRecognition& recognition);
    void HandleTranslationDone(translation::OcrReviewTranslationCompletion& completion);
    // Invalidates the current generation, closes the delivery gate and cancels
    // any in-flight work. Idempotent.
    void Shutdown();

private:
    std::wstring sourceImagePath_;
    RECT cropRect_;
    std::unique_ptr<translation::TranslationCoordinator> coordinator_;
};
