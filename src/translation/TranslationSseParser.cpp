#include "TranslationSseParser.h"

#include "TranslationTextUtils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <utility>

namespace translation {
namespace {

using json = nlohmann::json;

bool IsWhitespaceByte(char ch) noexcept {
    return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n';
}

bool HasVisibleText(std::string_view text) noexcept {
    return std::any_of(text.begin(), text.end(), [](unsigned char ch) {
        return ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n';
    });
}

bool IsNonNullJson(const json& obj, const char* key) {
    return obj.is_object() && obj.contains(key) && !obj[key].is_null();
}

std::string StringField(const json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return {};
    return obj[key].get<std::string>();
}

bool BoolField(const json& obj, const char* key, bool fallback = false) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_boolean()) return fallback;
    return obj[key].get<bool>();
}

std::string NormalizeGeminiFinishReason(const std::string& reason) {
    if (reason == "STOP") return "stop";
    if (reason == "MAX_TOKENS") return "length";
    if (reason == "SAFETY" || reason == "RECITATION" ||
        reason == "BLOCKLIST" || reason == "PROHIBITED_CONTENT" ||
        reason == "SPII") {
        return "content_filter";
    }
    return reason;
}

} // namespace

TranslationSseParser::TranslationSseParser(
    TextProgressCallback onProgress,
    Limits limits,
    StreamWireProtocol protocol)
    : onProgress_(std::move(onProgress)),
      limits_(limits),
      protocol_(protocol),
      mode_(protocol == StreamWireProtocol::OllamaNdjson ? Mode::Ndjson : Mode::Sniffing) {}

void TranslationSseParser::Fail(ErrorCode code, std::wstring message, std::string rawErrorBody) {
    if (failed_) return;
    failed_ = true;
    errorCode_ = code;
    errorMessage_ = std::move(message);
    rawErrorBody_ = std::move(rawErrorBody);
}

bool TranslationSseParser::AppendPiece(std::string_view piece) {
    if (piece.empty()) return true;
    if (piece.size() > limits_.maxOutputTextBytes ||
        accumulatedText_.size() > limits_.maxOutputTextBytes - piece.size()) {
        Fail(ErrorCode::OutputTruncated,
             L"Streaming translation output exceeded the size budget.");
        return false;
    }
    accumulatedText_.append(piece.data(), piece.size());
    if (onProgress_) onProgress_(accumulatedText_);
    return true;
}

bool TranslationSseParser::Feed(std::string_view chunk) {
    if (failed_ || sawDone_) return false;
    if (chunk.empty()) return true;

    if (chunk.size() > limits_.maxTotalWireBytes ||
        totalWireBytes_ > limits_.maxTotalWireBytes - chunk.size()) {
        Fail(ErrorCode::OutputTruncated,
             L"Streaming response exceeded total wire byte budget.");
        return false;
    }
    totalWireBytes_ += chunk.size();

    // Strip optional leading UTF-8 BOM (0xEF 0xBB 0xBF) across arbitrary chunk splits.
    std::string bomCombined;
    std::string_view input = chunk;
    if (!bomChecked_) {
        static constexpr unsigned char kUtf8Bom[3] = {0xEF, 0xBB, 0xBF};
        size_t pos = 0;
        while (pos < input.size() && bomBuffer_.size() < 3) {
            const unsigned char b = static_cast<unsigned char>(input[pos]);
            if (b == kUtf8Bom[bomBuffer_.size()]) {
                bomBuffer_.push_back(static_cast<char>(b));
                ++pos;
                if (bomBuffer_.size() == 3) {
                    bomBuffer_.clear();
                    bomChecked_ = true;
                    input.remove_prefix(pos);
                    break;
                }
            } else {
                bomChecked_ = true;
                if (!bomBuffer_.empty()) {
                    bomCombined = bomBuffer_;
                    bomCombined.append(input.data() + pos, input.size() - pos);
                    bomBuffer_.clear();
                    input = bomCombined;
                }
                break;
            }
        }
        if (!bomChecked_) return true;
        if (input.empty()) return true;
    }

    size_t offset = 0;
    if (mode_ == Mode::Sniffing) {
        while (offset < input.size() && IsWhitespaceByte(input[offset])) {
            ++offset;
        }
        if (offset >= input.size()) return true;
        mode_ = (input[offset] == '{' || input[offset] == '[') ? Mode::PlainJson : Mode::Sse;
    }

    const std::string_view remaining = input.substr(offset);
    if (mode_ == Mode::PlainJson) {
        if (remaining.size() > limits_.maxJsonBytes ||
            plainJsonBuffer_.size() > limits_.maxJsonBytes - remaining.size()) {
            Fail(ErrorCode::OutputTruncated,
                 L"Streaming translation JSON response exceeded the byte limit.");
            return false;
        }
        plainJsonBuffer_.append(remaining.data(), remaining.size());
        return true;
    }

    ProcessLineStreamBytes(remaining);
    return !failed_ && !sawDone_;
}

void TranslationSseParser::ProcessLineStreamBytes(std::string_view bytes) {
    const size_t maxLineBytes = limits_.maxEventBytes + 64;
    size_t pos = 0;
    while (pos < bytes.size() && !failed_ && !sawDone_) {
        const size_t nl = bytes.find('\n', pos);
        if (nl == std::string_view::npos) {
            const std::string_view tail = bytes.substr(pos);
            if (tail.size() > maxLineBytes || lineBuffer_.size() > maxLineBytes - tail.size()) {
                Fail(ErrorCode::OutputTruncated,
                     L"Streaming SSE line exceeded the single-event byte limit.");
                return;
            }
            lineBuffer_.append(tail.data(), tail.size());
            return;
        }
        const std::string_view part = bytes.substr(pos, nl - pos);
        if (lineBuffer_.empty()) {
            std::string_view line = part;
            if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
            if (!ProcessLine(line)) return;
        } else {
            if (part.size() > maxLineBytes || lineBuffer_.size() > maxLineBytes - part.size()) {
                Fail(ErrorCode::OutputTruncated,
                     L"Streaming SSE line exceeded the single-event byte limit.");
                return;
            }
            lineBuffer_.append(part.data(), part.size());
            if (!lineBuffer_.empty() && lineBuffer_.back() == '\r') lineBuffer_.pop_back();
            // Process in-place without std::move so lineBuffer_ keeps its heap capacity.
            const bool keep = ProcessLine(lineBuffer_);
            lineBuffer_.clear();
            if (!keep) return;
        }
        pos = nl + 1;
    }
}

bool TranslationSseParser::ProcessLine(std::string_view line) {
    if (mode_ == Mode::Ndjson) {
        return ConsumeNdjsonLine(line);
    }
    if (line.empty()) {
        return ConsumeSseEvent();
    }
    if (line.rfind("event:", 0) == 0) {
        std::string_view ev = line.substr(6);
        while (!ev.empty() && (ev.front() == ' ' || ev.front() == '\t')) ev.remove_prefix(1);
        while (!ev.empty() && (ev.back() == ' ' || ev.back() == '\t')) ev.remove_suffix(1);
        eventName_.assign(ev.data(), ev.size());
        return true;
    }
    // SSE comments (`: keep-alive`) and non-data fields (`id:`, `retry:`)
    // are valid heartbeats/metadata; cap non-SSE garbage (e.g. HTML error page).
    if (line.rfind("data:", 0) != 0) {
        if (!sawAnyValidEvent_) {
            ignoredBytes_ += line.size() + 1;
            if (ignoredBytes_ > limits_.maxIgnoredPrefixBytes) {
                Fail(ErrorCode::SchemaMismatch,
                     L"Streaming endpoint did not return a valid SSE or JSON stream.");
                return false;
            }
        }
        return true;
    }
    std::string_view value = line.substr(5);
    if (!value.empty() && value.front() == ' ') {
        value.remove_prefix(1);
    }
    const size_t separator = hasEventData_ ? 1 : 0;
    if (value.size() > limits_.maxEventBytes ||
        eventData_.size() + separator > limits_.maxEventBytes - value.size()) {
        Fail(ErrorCode::OutputTruncated,
             L"Streaming SSE event exceeded the single-event byte limit.");
        return false;
    }
    if (hasEventData_) eventData_.push_back('\n');
    eventData_.append(value.data(), value.size());
    hasEventData_ = true;
    return true;
}

bool TranslationSseParser::ConsumeNdjsonLine(std::string_view line) {
    std::string_view trimmed = line;
    while (!trimmed.empty() && IsWhitespaceByte(trimmed.front())) trimmed.remove_prefix(1);
    while (!trimmed.empty() && IsWhitespaceByte(trimmed.back())) trimmed.remove_suffix(1);
    if (trimmed.empty()) return true;

    try {
        const json parsed = json::parse(trimmed);
        if (!parsed.is_object()) {
            Fail(ErrorCode::InvalidJson, L"Streaming Ollama NDJSON line is not a JSON object.");
            return false;
        }
        if (IsNonNullJson(parsed, "error")) {
            Fail(ErrorCode::Server, L"Streaming translation provider reported an error.",
                 std::string(trimmed));
            return false;
        }
        sawAnyValidEvent_ = true;
        if (modelUtf8_.empty()) {
            modelUtf8_ = StringField(parsed, "model");
        }
        if (parsed.contains("message") && parsed["message"].is_object()) {
            const std::string piece = StringField(parsed["message"], "content");
            if (!piece.empty() && !AppendPiece(piece)) return false;
        }
        const std::string doneReason = StringField(parsed, "done_reason");
        if (!doneReason.empty()) finishReason_ = doneReason;
        if (BoolField(parsed, "done", false)) {
            sawDone_ = true;
            if (finishReason_.empty()) finishReason_ = "stop";
            return false;
        }
        return true;
    } catch (const json::exception&) {
        Fail(ErrorCode::InvalidJson, L"Failed to parse streaming Ollama NDJSON line.");
        return false;
    }
}

bool TranslationSseParser::ConsumeSseEvent() {
    const std::string evName = eventName_;
    eventName_.clear();
    if (!hasEventData_) return true;
    hasEventData_ = false;
    struct ClearEventData {
        std::string& buf;
        ~ClearEventData() noexcept { buf.clear(); }
    } clearGuard{eventData_};

    std::string_view trimmed = eventData_;
    while (!trimmed.empty() && IsWhitespaceByte(trimmed.front())) trimmed.remove_prefix(1);
    while (!trimmed.empty() && IsWhitespaceByte(trimmed.back())) trimmed.remove_suffix(1);
    if (trimmed == "[DONE]") {
        sawAnyValidEvent_ = true;
        sawDone_ = true;
        return false;
    }
    if (trimmed.empty()) return true;

    if (evName == "error") {
        Fail(ErrorCode::Server, L"Streaming translation provider reported an error.",
             std::string(trimmed));
        return false;
    }

    try {
        const json parsed = json::parse(trimmed);
        if (!parsed.is_object()) {
            Fail(ErrorCode::InvalidJson, L"Streaming SSE event is not a JSON object.");
            return false;
        }
        sawAnyValidEvent_ = true;
        if (IsNonNullJson(parsed, "error")) {
            Fail(ErrorCode::Server, L"Streaming translation provider reported an error.",
                 std::string(trimmed));
            return false;
        }

        if (protocol_ == StreamWireProtocol::OpenAIResponsesSse) {
            const std::string type = StringField(parsed, "type");
            if (type == "response.output_text.delta") {
                const std::string delta = StringField(parsed, "delta");
                return delta.empty() ? true : AppendPiece(delta);
            }
            if (type == "response.refusal.delta" || type == "response.refusal.done") {
                finishReason_ = "content_filter";
                sawDone_ = true;
                return false;
            }
            if (type == "response.completed") {
                bool sawRefusal = false;
                if (parsed.contains("response") && parsed["response"].is_object()) {
                    const auto& resp = parsed["response"];
                    if (modelUtf8_.empty()) {
                        modelUtf8_ = StringField(resp, "model");
                    }
                    // If a proxy emitted no deltas and only delivered the final text,
                    // recover all output_text parts from response.output[].content[].text.
                    const bool recoverFromOutput = accumulatedText_.empty();
                    if (resp.contains("output") && resp["output"].is_array()) {
                        for (const auto& item : resp["output"]) {
                            if (!item.is_object() || !item.contains("content") || !item["content"].is_array()) continue;
                            for (const auto& part : item["content"]) {
                                if (!part.is_object()) continue;
                                const std::string pType = StringField(part, "type");
                                if (pType == "refusal") {
                                    sawRefusal = true;
                                } else if (recoverFromOutput && pType == "output_text") {
                                    const std::string txt = StringField(part, "text");
                                    if (!txt.empty() && !AppendPiece(txt)) return false;
                                }
                            }
                        }
                    }
                }
                finishReason_ = (sawRefusal && !HasVisibleText(accumulatedText_)) ? "content_filter" : "stop";
                sawDone_ = true;
                return false;
            }
            if (type == "response.incomplete") {
                std::string reason = "length";
                if (parsed.contains("response") && parsed["response"].is_object() &&
                    parsed["response"].contains("incomplete_details") &&
                    parsed["response"]["incomplete_details"].is_object()) {
                    const std::string detail = StringField(parsed["response"]["incomplete_details"], "reason");
                    if (detail == "content_filter") reason = "content_filter";
                    else if (detail == "max_output_tokens") reason = "length";
                }
                finishReason_ = reason;
                sawDone_ = true;
                return false;
            }
            if (type == "response.failed" || type == "error") {
                Fail(ErrorCode::Server, L"Streaming translation provider reported an error.",
                     std::string(trimmed));
                return false;
            }
            return true;
        }

        if (protocol_ == StreamWireProtocol::GeminiSse) {
            if (modelUtf8_.empty()) {
                modelUtf8_ = StringField(parsed, "modelVersion");
            }
            if (parsed.contains("promptFeedback") && parsed["promptFeedback"].is_object()) {
                const std::string blockReason = StringField(parsed["promptFeedback"], "blockReason");
                if (!blockReason.empty()) {
                    finishReason_ = "content_filter";
                    sawDone_ = true;
                    return false;
                }
            }
            if (parsed.contains("candidates") && parsed["candidates"].is_array() && !parsed["candidates"].empty()) {
                const auto& cand = parsed["candidates"][0];
                if (cand.is_object()) {
                    if (cand.contains("content") && cand["content"].is_object() &&
                        cand["content"].contains("parts") && cand["content"]["parts"].is_array()) {
                        for (const auto& part : cand["content"]["parts"]) {
                            if (!part.is_object()) continue;
                            if (BoolField(part, "thought", false)) continue;
                            const std::string txt = StringField(part, "text");
                            if (!txt.empty() && !AppendPiece(txt)) return false;
                        }
                    }
                    const std::string reason = StringField(cand, "finishReason");
                    if (!reason.empty()) {
                        finishReason_ = NormalizeGeminiFinishReason(reason);
                    }
                }
            }
            return true;
        }

        // Default: ChatCompletionsSse
        if (modelUtf8_.empty()) {
            modelUtf8_ = StringField(parsed, "model");
        }
        if (!parsed.contains("choices") || !parsed["choices"].is_array()) {
            return true;
        }
        for (const auto& choice : parsed["choices"]) {
            if (!choice.is_object()) continue;
            if (choice.contains("index") && choice["index"].is_number_integer() &&
                choice["index"].get<int>() != 0) {
                continue;
            }
            if (choice.contains("delta") && choice["delta"].is_object()) {
                const std::string txt = StringField(choice["delta"], "content");
                if (!txt.empty() && !AppendPiece(txt)) return false;
            }
            const std::string reason = StringField(choice, "finish_reason");
            if (!reason.empty()) finishReason_ = reason;
            break;
        }
        return true;
    } catch (const json::exception&) {
        Fail(ErrorCode::InvalidJson, L"Failed to parse streaming SSE event JSON.");
        return false;
    }
}

void TranslationSseParser::ParsePlainJsonBody() {
    try {
        const json root = json::parse(plainJsonBuffer_);
        if (protocol_ == StreamWireProtocol::GeminiSse && root.is_array() && !root.empty()) {
            bool sawObject = false;
            for (const auto& elem : root) {
                if (!elem.is_object()) {
                    Fail(ErrorCode::SchemaMismatch, L"Translation provider response schema is invalid.");
                    return;
                }
                sawObject = true;
                if (IsNonNullJson(elem, "error")) {
                    Fail(ErrorCode::Server, L"Translation provider reported an error.", plainJsonBuffer_);
                    return;
                }
                if (modelUtf8_.empty()) {
                    modelUtf8_ = StringField(elem, "modelVersion");
                }
                if (elem.contains("promptFeedback") && elem["promptFeedback"].is_object()) {
                    const std::string blockReason = StringField(elem["promptFeedback"], "blockReason");
                    if (!blockReason.empty()) {
                        finishReason_ = "content_filter";
                        return;
                    }
                }
                if (elem.contains("candidates") && elem["candidates"].is_array() && !elem["candidates"].empty()) {
                    const auto& cand = elem["candidates"][0];
                    if (cand.is_object()) {
                        const std::string reason = StringField(cand, "finishReason");
                        if (!reason.empty()) finishReason_ = NormalizeGeminiFinishReason(reason);
                        if (cand.contains("content") && cand["content"].is_object() &&
                            cand["content"].contains("parts") && cand["content"]["parts"].is_array()) {
                            for (const auto& part : cand["content"]["parts"]) {
                                if (!part.is_object() || BoolField(part, "thought", false)) continue;
                                const std::string txt = StringField(part, "text");
                                if (!txt.empty() && !AppendPiece(txt)) return;
                            }
                        }
                    }
                }
            }
            if (!sawObject) {
                Fail(ErrorCode::SchemaMismatch, L"Translation provider response schema is invalid.");
            }
            return;
        }
        const json* objPtr = &root;
        if (root.is_array() && root.size() == 1 && root.front().is_object()) {
            objPtr = &root.front();
        }
        if (!objPtr->is_object()) {
            Fail(ErrorCode::SchemaMismatch, L"Translation provider response schema is invalid.");
            return;
        }
        const json& parsed = *objPtr;
        if (IsNonNullJson(parsed, "error")) {
            Fail(ErrorCode::Server, L"Translation provider reported an error.", plainJsonBuffer_);
            return;
        }

        if (protocol_ == StreamWireProtocol::OpenAIResponsesSse) {
            modelUtf8_ = StringField(parsed, "model");
            const std::string status = StringField(parsed, "status");
            if (status == "failed") {
                Fail(ErrorCode::Server, L"Translation provider reported an error.", plainJsonBuffer_);
                return;
            }
            if (status == "incomplete") {
                std::string reason = "length";
                if (parsed.contains("incomplete_details") && parsed["incomplete_details"].is_object()) {
                    const std::string detail = StringField(parsed["incomplete_details"], "reason");
                    if (detail == "content_filter") reason = "content_filter";
                    else if (detail == "max_output_tokens") reason = "length";
                }
                finishReason_ = reason;
            } else if (status == "completed") {
                finishReason_ = "stop";
            }
            bool sawRefusal = false;
            if (parsed.contains("output") && parsed["output"].is_array()) {
                for (const auto& item : parsed["output"]) {
                    if (!item.is_object() || !item.contains("content") || !item["content"].is_array()) continue;
                    for (const auto& part : item["content"]) {
                        if (!part.is_object()) continue;
                        const std::string pType = StringField(part, "type");
                        if (pType == "refusal") {
                            sawRefusal = true;
                        } else if (pType == "output_text") {
                            const std::string txt = StringField(part, "text");
                            if (!txt.empty() && !AppendPiece(txt)) return;
                        }
                    }
                }
            }
            if (sawRefusal && !HasVisibleText(accumulatedText_)) {
                finishReason_ = "content_filter";
            }
            return;
        }

        if (protocol_ == StreamWireProtocol::GeminiSse) {
            modelUtf8_ = StringField(parsed, "modelVersion");
            if (parsed.contains("promptFeedback") && parsed["promptFeedback"].is_object()) {
                const std::string blockReason = StringField(parsed["promptFeedback"], "blockReason");
                if (!blockReason.empty()) {
                    finishReason_ = "content_filter";
                    return;
                }
            }
            if (parsed.contains("candidates") && parsed["candidates"].is_array() && !parsed["candidates"].empty()) {
                const auto& cand = parsed["candidates"][0];
                if (cand.is_object()) {
                    const std::string reason = StringField(cand, "finishReason");
                    if (!reason.empty()) finishReason_ = NormalizeGeminiFinishReason(reason);
                    if (cand.contains("content") && cand["content"].is_object() &&
                        cand["content"].contains("parts") && cand["content"]["parts"].is_array()) {
                        for (const auto& part : cand["content"]["parts"]) {
                            if (!part.is_object() || BoolField(part, "thought", false)) continue;
                            const std::string txt = StringField(part, "text");
                            if (!txt.empty() && !AppendPiece(txt)) return;
                        }
                    }
                }
            }
            return;
        }

        if (!parsed.contains("choices") || !parsed["choices"].is_array() || parsed["choices"].empty()) {
            if (IsNonNullJson(parsed, "code")) {
                const std::string codeStr = parsed["code"].is_string()
                    ? parsed["code"].get<std::string>()
                    : parsed["code"].dump();
                if (!codeStr.empty() && codeStr != "0") {
                    Fail(ErrorCode::Server, L"Translation provider reported an error.", plainJsonBuffer_);
                    return;
                }
            }
            Fail(ErrorCode::EmptyContent, L"Translation provider returned no choices.");
            return;
        }
        modelUtf8_ = StringField(parsed, "model");
        const auto& choice = parsed["choices"][0];
        if (!choice.is_object()) {
            Fail(ErrorCode::SchemaMismatch, L"Translation provider choice schema is invalid.");
            return;
        }
        finishReason_ = StringField(choice, "finish_reason");
        if (choice.contains("message") && choice["message"].is_object()) {
            const std::string content = StringField(choice["message"], "content");
            if (!content.empty()) {
                if (content.size() > limits_.maxOutputTextBytes) {
                    Fail(ErrorCode::OutputTruncated,
                         L"Translation output exceeded the size budget.");
                    return;
                }
                accumulatedText_ = content;
            }
        }
    } catch (const json::exception&) {
        Fail(ErrorCode::InvalidJson, L"Translation provider returned invalid JSON.");
    }
}

bool TranslationSseParser::ValidateCompletion() {
    if (finishReason_ == "length") {
        Fail(ErrorCode::OutputTruncated,
             L"Translation output was truncated. Shorten the input and try again.");
        return false;
    }
    if (finishReason_ == "content_filter") {
        Fail(ErrorCode::ContentContract,
             L"Translation output was filtered by the provider.");
        return false;
    }
    if (!finishReason_.empty() && finishReason_ != "stop") {
        Fail(ErrorCode::IncompleteCompletion,
             L"Translation did not finish normally. Try again.");
        return false;
    }
    if (!HasVisibleText(accumulatedText_)) {
        Fail(ErrorCode::EmptyContent,
             L"Translation provider returned empty content.");
        return false;
    }
    return true;
}

TranslationSseParser::Outcome TranslationSseParser::Finish() {
    if (!failed_) {
        if (mode_ == Mode::Sniffing) {
            Fail(ErrorCode::EmptyContent, L"Translation provider returned empty content.");
        } else if (mode_ == Mode::PlainJson) {
            ParsePlainJsonBody();
            if (!failed_) ValidateCompletion();
        } else {
            // Flush a trailing line or final event that omitted the final blank line.
            if (!sawDone_ && !lineBuffer_.empty()) {
                if (lineBuffer_.back() == '\r') lineBuffer_.pop_back();
                const std::string tail = std::move(lineBuffer_);
                lineBuffer_.clear();
                ProcessLine(tail);
            }
            if (mode_ == Mode::Sse && !failed_ && !sawDone_ && hasEventData_) {
                ConsumeSseEvent();
            }
            if (!failed_) {
                if (!sawDone_ && finishReason_.empty()) {
                    Fail(ErrorCode::IncompleteCompletion,
                         L"Connection interrupted before translation completed.");
                } else {
                    ValidateCompletion();
                }
            }
        }
    }

    Outcome outcome;
    outcome.success = !failed_;
    outcome.code = failed_ ? errorCode_ : ErrorCode::None;
    outcome.error = failed_ ? errorMessage_ : std::wstring();
    outcome.rawErrorBody = failed_ ? rawErrorBody_ : std::string();
    outcome.textUtf8 = accumulatedText_;
    outcome.modelUtf8 = modelUtf8_;
    outcome.finishReason = finishReason_;
    outcome.sawDone = sawDone_;
    outcome.usedJsonFallback = mode_ == Mode::PlainJson;
    return outcome;
}

} // namespace translation
