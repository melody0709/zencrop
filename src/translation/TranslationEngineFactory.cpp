#include "core/Settings.h"
#include "TranslationEngineFactory.h"

#include "MachineTranslationEngine.h"
#include "OpenAICompatibleTranslationEngine.h"
#include "TranslationProviderCatalog.h"
#include "VisionOcrPortAdapter.h"

namespace translation {

std::shared_ptr<ITranslationEngine> CreateTranslationEngine(
    const TranslationSettings& settings,
    std::wstring& error,
    std::shared_ptr<IAsyncHttpTransport> transport,
    std::shared_ptr<ITranslationCredentialProvider> credentialProvider) {
    error.clear();
    const auto* profile = FindActiveTranslationProvider(settings);
    if (!profile || !profile->enabled) {
        error = L"The active translation provider profile is missing or disabled.";
        return {};
    }
    if (!IsSupportedProviderProfile(*profile, &error)) return {};
    if (TranslationAuthUsesCredential(profile->authMode) &&
        !TranslationCredentialStore::HasKeyAtTarget(profile->credentialRef) &&
        !credentialProvider) {
        error = L"Configure an API key for the active translation provider.";
        return {};
    }
    switch (profile->adapterKind) {
    case TranslationAdapterKind::DeepSeekChat:
    case TranslationAdapterKind::OpenAIChatCompletions:
    case TranslationAdapterKind::OpenAIResponses:
    case TranslationAdapterKind::GeminiGenerateContent:
    case TranslationAdapterKind::XaiResponses:
    case TranslationAdapterKind::OllamaChat:
        return std::make_shared<OpenAICompatibleTranslationEngine>(
            settings, std::move(transport), std::move(credentialProvider));
    case TranslationAdapterKind::MachineTranslation:
        return std::make_shared<MachineTranslationEngine>(
            settings, std::move(transport), std::move(credentialProvider));
    default:
        error = L"The translation provider adapter is unsupported.";
        return {};
    }
}

std::shared_ptr<ocr::IVisionOcrPort> CreateTranslationVisionOcrPort() {
    return std::make_shared<VisionOcrPortAdapter>([](VisionEndpointConfig& out) -> bool {
        const TranslationSettings settings = LoadTranslationSettings();
        const auto* profile = FindActiveTranslationProvider(settings);
        if (!profile || !profile->enabled) return false;
        if (profile->adapterKind != TranslationAdapterKind::OpenAIChatCompletions &&
            profile->adapterKind != TranslationAdapterKind::OllamaChat) {
            return false;
        }
        if (profile->presetKind == L"deepseek") {
            return false;
        }
        std::wstring err;
        out.url = ResolveProviderEndpoint(*profile, &err);
        if (out.url.empty()) return false;
        out.model = RequestModelId(*profile);
        if (out.model.empty()) return false;
        if (TranslationAuthUsesCredential(profile->authMode)) {
            std::wstring key;
            if (!TranslationCredentialStore::ReadKeyAtTarget(profile->credentialRef, key, err) || key.empty()) {
                return false;
            }
            if (profile->authMode == TranslationAuthMode::ApiKey) {
                out.authHeaderName = L"api-key";
                out.authHeaderValue = key;
            } else {
                out.authHeaderName = L"Authorization";
                out.authHeaderValue = L"Bearer " + key;
            }
        }
        out.adapterKind = profile->adapterKind;
        out.profile = *profile;
        out.capabilities = GetCapabilities(*profile);
        out.timeoutMs = 45000;
        return true;
    });
}

} // namespace translation
