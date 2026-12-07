#pragma once

#include "translation/LlmModelPolicy.h"
#include "translation/TranslationProviderCatalog.h"

#include <nlohmann/json.hpp>

namespace translation {

inline const char* ReasoningEffortString(TranslationReasoningMode mode) {
    switch (mode) {
    case TranslationReasoningMode::Minimal: return "minimal";
    case TranslationReasoningMode::Low: return "low";
    case TranslationReasoningMode::Medium: return "medium";
    case TranslationReasoningMode::High: return "high";
    case TranslationReasoningMode::XHigh: return "xhigh";
    case TranslationReasoningMode::Max: return "max";
    default: return nullptr;
    }
}

inline void ApplyReasoningWireFormatToJson(
    const TranslationProviderProfile& profile,
    const ProviderCapabilities& capabilities,
    nlohmann::json& body) {
    const TranslationReasoningMode mode =
        EffectiveReasoningMode(profile, capabilities);
    const char* effort = ReasoningEffortString(mode);
    switch (capabilities.reasoningWireFormat) {
    case ReasoningWireFormat::OpenAIResponses:
        body["reasoning"] = {{"effort",
            mode == TranslationReasoningMode::Off
                ? "none" : (effort ? effort : "low")}};
        break;
    case ReasoningWireFormat::GeminiThinkingBudget:
        if (mode == TranslationReasoningMode::Off) {
            body["generationConfig"]["thinkingConfig"] = {
                {"thinkingBudget", 0}, {"includeThoughts", false}};
        }
        break;
    case ReasoningWireFormat::MiniMaxThinking:
        if (mode == TranslationReasoningMode::Off) {
            body["thinking"] = {{"type", "disabled"}};
            body["reasoning_history"] = "disabled";
        }
        break;
    case ReasoningWireFormat::AlibabaThinking:
        if (mode == TranslationReasoningMode::Off) {
            body["enable_thinking"] = false;
        }
        break;
    case ReasoningWireFormat::SiliconFlowThinking:
        if (mode == TranslationReasoningMode::Off) {
            body["enable_thinking"] = false;
        } else if (effort) {
            body["enable_thinking"] = true;
            body["reasoning_effort"] = effort;
        }
        break;
    case ReasoningWireFormat::DeepSeekThinking:
        if (mode == TranslationReasoningMode::Off) {
            body["thinking"] = {{"type", "disabled"}};
        } else if (effort) {
            body["thinking"] = {{"type", "enabled"}};
            body["reasoning_effort"] = effort;
        }
        break;
    case ReasoningWireFormat::OpenRouterReasoning:
        if (mode == TranslationReasoningMode::Off) {
            body["reasoning"] = {{"enabled", false}};
        } else if (effort) {
            body["reasoning"] = {{"effort", effort}};
        }
        break;
    case ReasoningWireFormat::OllamaThink:
        if (mode == TranslationReasoningMode::Off) {
            body["think"] = false;
        } else if (effort) {
            body["think"] = effort;
        }
        break;
    case ReasoningWireFormat::ThinkingDisabled:
        if (mode == TranslationReasoningMode::Off) {
            body["thinking"] = {{"type", "disabled"}};
        }
        break;
    case ReasoningWireFormat::ThinkingAndHistoryDisabled:
        if (mode == TranslationReasoningMode::Off) {
            body["thinking"] = {{"type", "disabled"}};
            body["reasoning_history"] = "disabled";
        }
        break;
    case ReasoningWireFormat::ChatTemplateThinkingDisabled:
        if (mode == TranslationReasoningMode::Off) {
            body["chat_template_kwargs"] = {{"enable_thinking", false}};
        }
        break;
    case ReasoningWireFormat::OpenAiReasoningEffort:
        if (mode == TranslationReasoningMode::Off) {
            body["reasoning_effort"] = "none";
        } else if (effort) {
            body["reasoning_effort"] = effort;
        }
        break;
    case ReasoningWireFormat::None:
    default:
        break;
    }
}

} // namespace translation
