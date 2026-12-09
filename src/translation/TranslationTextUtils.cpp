#include "TranslationTextUtils.h"
#include "TranslationTypes.h"

#include "core/HttpTransport.h"
#include "core/Strings.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cwctype>
#include <limits>

namespace translation {

std::string WideToUtf8(std::wstring_view value, bool strict) {
    if (value.empty() || value.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
        return {};
    const DWORD flags = strict ? WC_ERR_INVALID_CHARS : 0;
    const int length =
        WideCharToMultiByte(CP_UTF8, flags, value.data(), static_cast<int>(value.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0)
        return {};
    std::string result(static_cast<size_t>(length), '\0');
    if (WideCharToMultiByte(CP_UTF8, flags, value.data(), static_cast<int>(value.size()), result.data(), length,
                            nullptr, nullptr) != length) {
        SecureZeroMemory(result.data(), result.size());
        return {};
    }
    return result;
}

std::wstring Utf8ToWide(std::string_view value) {
    if (value.empty() || value.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
        return {};
    const int length = MultiByteToWideChar(
        CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
        static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return {};
    std::wstring result(static_cast<size_t>(length), L'\0');
    if (MultiByteToWideChar(
            CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
            static_cast<int>(value.size()), result.data(), length) != length) {
        SecureZeroMemory(result.data(), result.size() * sizeof(wchar_t));
        return {};
    }
    return result;
}

namespace {

using json = nlohmann::json;

// Provider messages can be long prose; the result window shows one line and the
// settings status label shows three, so a detail beyond this cannot be read
// anyway. Measured: OpenRouter's guardrail refusal is ~300 characters.
constexpr size_t kMaxProviderDetailChars = 200;

} // namespace

bool IsJsonContentType(std::wstring_view contentType) {
    if (contentType.empty()) return false;
    std::wstring lower(contentType);
    std::transform(lower.begin(), lower.end(), lower.begin(),
        [](wchar_t value) { return static_cast<wchar_t>(towlower(value)); });
    // Parameters start at the first ';', and servers pad the value with spaces.
    const size_t semicolon = lower.find(L';');
    if (semicolon != std::wstring::npos) lower.resize(semicolon);
    const size_t first = lower.find_first_not_of(L" \t\r\n");
    if (first == std::wstring::npos) return false;
    const size_t last = lower.find_last_not_of(L" \t\r\n");
    lower = lower.substr(first, last - first + 1);
    if (lower == L"application/json") return true;
    if (lower.rfind(L"application/", 0) != 0) return false;
    // Structured suffixes: application/vnd.api+json, application/problem+json.
    if (lower.size() > 5 && lower.compare(lower.size() - 5, 5, L"+json") == 0) {
        return true;
    }
    // `application/json+<something>`: Google's community translateHtml answers
    // `application/json+protobuf`. The `+` is load-bearing -- the machine
    // translation engine's old substring test also accepted `application/jsonp`
    // (which the DeepSeek contract requires to be rejected, and JSONP is not
    // parseable JSON anyway), so this matches the JSON type plus a subtype
    // suffix, not the bare token as a prefix.
    return lower.rfind(L"application/json+", 0) == 0;
}

std::string ExtractJsonAnswer(std::string_view content) {
    size_t searchFrom = 0;
    while (true) {
        const size_t start = content.find('{', searchFrom);
        if (start == std::string_view::npos) return std::string(content);
        int depth = 0;
        bool inString = false;
        bool escaped = false;
        bool found = false;
        for (size_t index = start; index < content.size(); ++index) {
            const char character = content[index];
            if (inString) {
                if (escaped) {
                    escaped = false;
                } else if (character == '\\') {
                    escaped = true;
                } else if (character == '"') {
                    inString = false;
                }
                continue;
            }
            if (character == '"') {
                inString = true;
                continue;
            }
            if (character == '{') {
                ++depth;
                continue;
            }
            if (character == '}') {
                --depth;
                if (depth != 0) continue;
                const std::string candidate(
                    content.substr(start, index - start + 1));
                try {
                    if (json::parse(candidate).is_object()) return candidate;
                } catch (const json::exception&) {
                    // A balanced run of braces that is not JSON -- prose such as
                    // "{see the note above}" -- must not end the search: the object
                    // the contract asked for may still follow, and returning this
                    // one would fail the caller with a message about braces rather
                    // than about the answer.
                }
                searchFrom = index + 1;
                found = true;
                break;
            }
        }
        if (!found) {
            // Unbalanced from `start` on: nothing later can close either.
            return std::string(content);
        }
    }
}

std::wstring ProviderErrorDetail(const HttpResponse& response) {
    if (response.body.empty() || !IsJsonContentType(response.contentType)) {
        return {};
    }
    try {
        const json parsed = json::parse(response.body);
        // Google's OpenAI-compatible surface wraps its error in a one-element
        // array (`[{"error":{...}}]`) while every other measured vendor sends the
        // bare object. Reading only the object shape turned Gemini's own
        // explanation -- "model ... is not found", "Missing or invalid
        // Authorization header." -- into a bare "(400)."/"(404).", which is
        // exactly the case a user cannot act on (measured 2026-10-01 with
        // anonymous probes of the public endpoint).
        const json* outer = &parsed;
        if (parsed.is_array() && parsed.size() == 1) {
            outer = &parsed.front();
        }
        std::string message;
        if (outer->is_object()) {
            if (outer->contains("error")) {
                const auto& err = (*outer)["error"];
                if (err.is_string()) {
                    message = err.get<std::string>();
                } else if (err.is_object() && err.contains("message") && err["message"].is_string()) {
                    message = err["message"].get<std::string>();
                }
            }
            if (message.empty() && outer->contains("response") &&
                (*outer)["response"].is_object() &&
                (*outer)["response"].contains("error")) {
                const auto& err = (*outer)["response"]["error"];
                if (err.is_string()) {
                    message = err.get<std::string>();
                } else if (err.is_object() && err.contains("message") && err["message"].is_string()) {
                    message = err["message"].get<std::string>();
                }
            }
            if (message.empty() && outer->contains("message") && (*outer)["message"].is_string()) {
                const bool hasFlatErrorMarker =
                    outer->contains("code") ||
                    (outer->contains("type") && (*outer)["type"].is_string() &&
                     (*outer)["type"].get<std::string>() == "error");
                if (hasFlatErrorMarker) {
                    message = (*outer)["message"].get<std::string>();
                }
            }
        }
        if (message.empty()) return {};
        std::wstring collapsed;
        bool pendingSpace = false;
        for (const wchar_t character : Utf8ToWide(message)) {
            if (character == L' ' || character == L'\t' ||
                character == L'\r' || character == L'\n') {
                pendingSpace = !collapsed.empty();
                continue;
            }
            if (pendingSpace) {
                collapsed.push_back(L' ');
                pendingSpace = false;
            }
            collapsed.push_back(character);
        }
        if (collapsed.size() > kMaxProviderDetailChars) {
            TruncateUtf16Safe(collapsed, kMaxProviderDetailChars);
            collapsed += L"...";
        }
        return collapsed;
    } catch (const json::exception&) {
        return {};
    }
}

ClassifiedProviderError ClassifyProviderApiError(
    std::wstring_view presetKind,
    int statusCode,
    bool anonymous,
    std::string_view rawBody) {
    ClassifiedProviderError out;
    out.code = ErrorCode::None;

    const auto t = [](const wchar_t* zh, const wchar_t* en) {
        return S::IsChinese() ? std::wstring(zh) : std::wstring(en);
    };

    if (anonymous) {
        if (statusCode == 401 || statusCode == 403) {
            out.matched = true;
            out.code = ErrorCode::Authentication;
            out.message = t(
                L"暂时无法匿名访问，请稍后重试或切换翻译服务。",
                L"Anonymous access is temporarily unavailable. Try again later or switch providers.");
            return out;
        }
        return out;
    }

    constexpr size_t kMaxErrorBody = 16384;
    if (!rawBody.empty() && rawBody.size() <= kMaxErrorBody) {
        try {
            const json parsed = json::parse(rawBody);
            const json* target = &parsed;
            if (parsed.is_array() && parsed.size() == 1 && parsed.front().is_object()) {
                target = &parsed.front();
            }
            if (target->is_object() && target->contains("error") && (*target)["error"].is_object()) {
                target = &(*target)["error"];
            } else if (target->is_object() && target->contains("response") &&
                       (*target)["response"].is_object() &&
                       (*target)["response"].contains("error") &&
                       (*target)["response"]["error"].is_object()) {
                target = &(*target)["response"]["error"];
            }
            if (target->is_object()) {
                std::string code;
                if (target->contains("code") && !(*target)["code"].is_null()) {
                    if ((*target)["code"].is_string()) {
                        code = (*target)["code"].get<std::string>();
                    } else {
                        code = (*target)["code"].dump();
                    }
                }
                const std::string type = target->contains("type") && (*target)["type"].is_string()
                    ? (*target)["type"].get<std::string>() : std::string{};

                if (presetKind == L"zhipu" || presetKind == L"bigmodel") {
                    if (code == "1000" || code == "1001" || code == "1003") {
                        return {true, ErrorCode::Authentication,
                                t(L"凭证无效，请检查 API 密钥设置。", L"Invalid API credentials. Check your API key.")};
                    }
                    if (code == "1113") {
                        return {true, ErrorCode::Balance,
                                t(L"账户余额不足，请前往控制台充值。", L"Insufficient account balance. Top up in the provider console.")};
                    }
                    if (code == "1211") {
                        return {true, ErrorCode::InvalidRequest,
                                t(L"模型不存在，请检查模型名称。", L"Model not found. Check the configured model name.")};
                    }
                    if (code == "1220") {
                        return {true, ErrorCode::Authentication,
                                t(L"无调用权限，请检查服务商配置。", L"Access denied. Check your provider permissions.")};
                    }
                    if (code == "1261") {
                        return {true, ErrorCode::InvalidRequest,
                                t(L"原文过长，请缩短后重试。", L"Input text exceeds the model context limit. Shorten it and try again.")};
                    }
                    if (code == "1301") {
                        return {true, ErrorCode::InvalidRequest,
                                t(L"内容被服务商安全策略拦截，请修改原文后重试。", L"Content was blocked by provider safety filters.")};
                    }
                    if (code == "1302") {
                        return {true, ErrorCode::RateLimited,
                                t(L"请求过于频繁，请稍后重试。", L"Rate limit reached. Try again shortly.")};
                    }
                    if (code == "1305") {
                        return {true, ErrorCode::Server,
                                t(L"服务暂时不可用，请稍后重试。", L"Provider service is temporarily unavailable. Try again later.")};
                    }
                    if (code == "1308" || code == "1310") {
                        return {true, ErrorCode::Balance,
                                t(L"调用额度已用完，请检查服务商控制台。", L"Quota exhausted. Check your provider console.")};
                    }
                } else if (presetKind == L"siliconflow") {
                    if (code == "20012") {
                        return {true, ErrorCode::InvalidRequest,
                                t(L"模型不存在，请检查模型名称。", L"Model not found. Check the configured model name.")};
                    }
                }

                // OpenAI / OpenAI-compatible canonical business codes.
                if (code == "invalid_api_key") {
                    return {true, ErrorCode::Authentication,
                            t(L"API 密钥无效，请检查服务商配置。", L"Invalid API key. Check your provider settings.")};
                }
                if (code == "model_not_found") {
                    return {true, ErrorCode::InvalidRequest,
                            t(L"模型不可用，请检查模型名称与调用权限。", L"Model is unavailable. Check the model name and permissions.")};
                }
                if (code == "context_length_exceeded") {
                    return {true, ErrorCode::InvalidRequest,
                            t(L"原文过长，超出模型上下文限制。", L"Input exceeds the model context length limit.")};
                }
                if (code == "credit_balance_exhausted") {
                    return {true, ErrorCode::Balance,
                            t(L"账户余额不足，请前往控制台充值。", L"Account credit balance is exhausted.")};
                }
                if (code == "insufficient_quota" ||
                    code == "organization_spend_limit_exceeded" ||
                    code == "project_spend_limit_exceeded" ||
                    code == "organization_usage_limit_exceeded" ||
                    type == "insufficient_quota") {
                    return {true, ErrorCode::Balance,
                            t(L"调用额度已用完，请检查服务商控制台。", L"API quota or spend limit has been reached.")};
                }
                if (code == "rate_limit_exceeded" || code == "slow_down") {
                    return {true, ErrorCode::RateLimited,
                            t(L"请求过于频繁，请稍后重试。", L"Rate limit reached. Try again shortly.")};
                }
                if (code == "server_is_overloaded") {
                    return {true, ErrorCode::Server,
                            t(L"服务商当前负载过高，请稍后重试。", L"Provider server is overloaded. Try again shortly.")};
                }
            }
        } catch (const json::exception&) {
        }
    }

    return out;
}

bool IsChineseUi() {
    return S::IsChinese();
}

} // namespace translation
