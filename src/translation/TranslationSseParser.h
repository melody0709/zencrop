#pragma once

#include "TranslationTypes.h"

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>

namespace translation {

enum class StreamWireProtocol {
    ChatCompletionsSse, // OpenAI Chat Completions / DeepSeek / Bilibili Index-Translate
    OpenAIResponsesSse, // OpenAI / xAI Responses API SSE
    GeminiSse,          // Gemini :streamGenerateContent?alt=sse
    OllamaNdjson,       // Ollama /api/chat newline-delimited JSON
};

// Incremental LLM streaming parser supporting Chat Completions SSE, OpenAI/xAI
// Responses SSE, Gemini SSE, and Ollama NDJSON (with plain JSON fallback on SSE).
class TranslationSseParser {
public:
    struct Limits {
        size_t maxJsonBytes = 1024u * 1024u;       // 1 MiB
        size_t maxEventBytes = 1024u * 1024u;      // 1 MiB
        size_t maxOutputTextBytes = 1024u * 1024u; // 1 MiB
        size_t maxTotalWireBytes = 16u * 1024u * 1024u; // 16 MiB total stream cap
        size_t maxIgnoredPrefixBytes = 64u * 1024u;     // Reject HTML/non-SSE after 64 KiB
    };

    struct Outcome {
        bool success = false;
        ErrorCode code = ErrorCode::None;
        std::wstring error;
        std::string rawErrorBody; // Non-empty when an inline JSON/SSE error object arrived.
        std::string textUtf8;     // Cumulative text received so far (preserved on failure).
        std::string modelUtf8;
        std::string finishReason;
        bool sawDone = false;
        bool usedJsonFallback = false;
    };

    using TextProgressCallback = std::function<void(std::string_view cumulativeTextUtf8)>;

    explicit TranslationSseParser(
        TextProgressCallback onProgress = {},
        Limits limits = {},
        StreamWireProtocol protocol = StreamWireProtocol::ChatCompletionsSse);

    // Feeds an arbitrary byte chunk from the HTTP stream.
    // Returns false when parsing has reached a terminal state (done or failed)
    // and the caller should stop reading further bytes.
    bool Feed(std::string_view chunk);

    // Finalizes the stream after EOF or transport failure.
    // Safe to call even if Feed already hit an error or `[DONE]`.
    Outcome Finish();

    const std::string& AccumulatedTextUtf8() const noexcept { return accumulatedText_; }
    bool HasFailed() const noexcept { return failed_; }
    bool IsDone() const noexcept { return sawDone_; }

private:
    enum class Mode {
        Sniffing,
        PlainJson,
        Sse,
        Ndjson,
    };

    void ProcessLineStreamBytes(std::string_view bytes);
    bool ProcessLine(std::string_view line);
    bool ConsumeSseEvent();
    bool ConsumeNdjsonLine(std::string_view line);
    bool AppendPiece(std::string_view piece);
    void ParsePlainJsonBody();
    void Fail(ErrorCode code, std::wstring message, std::string rawErrorBody = {});
    bool ValidateCompletion();

    TextProgressCallback onProgress_;
    Limits limits_;
    StreamWireProtocol protocol_ = StreamWireProtocol::ChatCompletionsSse;
    Mode mode_ = Mode::Sniffing;
    std::string bomBuffer_;
    bool bomChecked_ = false;
    size_t totalWireBytes_ = 0;
    size_t ignoredBytes_ = 0;
    bool sawAnyValidEvent_ = false;
    std::string plainJsonBuffer_;
    std::string lineBuffer_;
    std::string eventName_;
    std::string eventData_;
    bool hasEventData_ = false;
    std::string accumulatedText_;
    std::string modelUtf8_;
    std::string finishReason_;
    bool sawDone_ = false;
    bool failed_ = false;
    ErrorCode errorCode_ = ErrorCode::None;
    std::wstring errorMessage_;
    std::string rawErrorBody_;
};

} // namespace translation
