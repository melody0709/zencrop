#pragma once

#include "ocr/IVisionOcrPort.h"
#include "translation/TranslationProviderCatalog.h"
#include <functional>
#include <memory>
#include <string>

namespace translation {

struct VisionEndpointConfig {
    std::wstring url;
    std::wstring model;
    std::wstring authHeaderName;
    std::wstring authHeaderValue;
    TranslationAdapterKind adapterKind = TranslationAdapterKind::OpenAIChatCompletions;
    TranslationProviderProfile profile;
    ProviderCapabilities capabilities;
    int timeoutMs = 45000;
};

class VisionOcrPortAdapter final : public ocr::IVisionOcrPort {
public:
    using ConfigResolver = std::function<bool(VisionEndpointConfig&)>;

    explicit VisionOcrPortAdapter(ConfigResolver resolver);
    ~VisionOcrPortAdapter() override;

    bool IsAvailable() const override;
    void RecognizeVision(
        HBITMAP hBitmap,
        ocr::VisionOcrTask task,
        std::function<void(ocr::VisionOcrResult)> callback) override;

private:
    struct ActiveState;
    ConfigResolver resolver_;
    std::shared_ptr<ActiveState> activeState_;
};

} // namespace translation
