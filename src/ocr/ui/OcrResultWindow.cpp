#include "OcrResultWindow.h"

#include "translation/TranslationCoordinator.h"

OcrResultWindow::OcrResultWindow(HWND owner, const translation::OcrReviewLaunch& launch)
    : sourceImagePath_(launch.sourceImagePath), cropRect_(launch.cropRect) {
    coordinator_ = std::make_unique<translation::TranslationCoordinator>();
    // Open fills the single card from the existing recognition. The window is
    // borderless and never requires a translation configuration up front.
    if (!coordinator_->OpenOcrReview(owner, launch)) {
        coordinator_->Shutdown();
        coordinator_.reset();
    }
}

OcrResultWindow::~OcrResultWindow() {
    Shutdown();
}

bool OcrResultWindow::IsValid() const {
    return coordinator_ && coordinator_->HasResultWindow();
}

HWND OcrResultWindow::GetHwnd() const {
    return coordinator_ ? coordinator_->ResultWindowHandle() : nullptr;
}

uint64_t OcrResultWindow::SessionId() const {
    return coordinator_ ? coordinator_->SessionId() : 0;
}

std::wstring OcrResultWindow::OcrDisplayLabel() const {
    return coordinator_ ? coordinator_->OcrDisplayLabel() : std::wstring();
}

bool OcrResultWindow::BeginOcrResult(uint64_t generation) {
    return coordinator_ && coordinator_->BeginOcrReviewOcrResult(generation);
}

void OcrResultWindow::FailOcrRecognition(const std::wstring& message) {
    if (coordinator_) coordinator_->FailOcrReviewRecognition(message);
}

void OcrResultWindow::ApplyRecognition(const translation::OcrReviewRecognition& recognition) {
    if (coordinator_) coordinator_->ApplyOcrReviewRecognition(recognition);
}

void OcrResultWindow::HandleTranslationDone(
    translation::OcrReviewTranslationCompletion& completion) {
    if (!coordinator_) return;
    // HandleTranslationDone takes ownership of a heap pointer; move the
    // payload out so the completion struct stays a plain value.
    auto* heap = new translation::TranslationResult(std::move(completion.result));
    coordinator_->HandleTranslationDone(completion.generation, heap);
}

void OcrResultWindow::Shutdown() {
    if (coordinator_) coordinator_->Shutdown();
}
