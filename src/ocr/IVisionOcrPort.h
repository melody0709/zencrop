#pragma once

#include <windows.h>
#include <functional>
#include <string>

namespace ocr {

enum class VisionOcrTask {
    TableMarkdown = 0,
    LatexFormula = 1,
};

struct VisionOcrResult {
    bool success = false;
    std::wstring content;
    std::wstring tsv;
    std::wstring html;
    std::wstring fallbackNotice;
    std::wstring error;
    bool needsConfigGuidance = false;
};

struct VisionOcrCompletionPayload {
    VisionOcrTask task = VisionOcrTask::TableMarkdown;
    VisionOcrResult result;
    RECT anchorRect = {};
};

class IVisionOcrPort {
public:
    virtual ~IVisionOcrPort() = default;
    virtual bool IsAvailable() const = 0;
    virtual void RecognizeVision(
        HBITMAP hBitmap,
        VisionOcrTask task,
        std::function<void(VisionOcrResult)> callback) = 0;
};

} // namespace ocr
