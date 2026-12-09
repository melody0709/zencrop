#define WIN32_LEAN_AND_MEAN
#include "MachineTranslationEngine.h"

#include "OfflineDictionaryStore.h"
#include "TranslationProviderCatalog.h"
#include "TranslationTextUtils.h"

#include <bcrypt.h>
#include <nlohmann/json.hpp>
#include <objbase.h>

#include <algorithm>
#include <array>
#include <cwctype>
#include <unordered_set>

namespace translation {
namespace {

using json = nlohmann::json;

constexpr int kTimeoutMs = 30000;
constexpr int kDeadlineMs = 60000;
constexpr size_t kMaxInputChars = 200000;
constexpr size_t kMaxResponseBytes = 8u * 1024u * 1024u;

// Community Google protocol parameters are implementation constants rather
// than user credentials. Keep the single copy in this private implementation
// unit and never persist or include them in diagnostics/cache fingerprints.
constexpr wchar_t kGoogleCommunityApiKey[] = L"AIzaSyATBXajvzQLTDHEQbcpq0Ihe0vWDHmO520";
constexpr char kGoogleCommunityClient[] = "wt_lib";

// These callers reject invalid UTF-16; the shared default replaces it.
std::string WideToUtf8(const std::wstring& value) {
    return translation::WideToUtf8(value, true);
}

std::wstring NewRequestId() {
    GUID guid = {};
    if (FAILED(CoCreateGuid(&guid))) return L"translation-request";
    wchar_t text[40] = {};
    StringFromGUID2(guid, text, static_cast<int>(std::size(text)));
    return text;
}

void SecureClear(std::wstring& value) {
    if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
    value.clear();
}

void SecureClearHeaders(std::vector<std::wstring>& headers) {
    for (auto& header : headers) SecureClear(header);
    headers.clear();
}

TranslationResult Failure(
    ErrorCode code, const std::wstring& message, const std::wstring& requestId) {
    TranslationResult result;
    result.code = code;
    result.error = message;
    result.requestId = requestId;
    return result;
}

ErrorCode TransportError(const std::wstring& message) {
    std::wstring lower = message;
    std::transform(lower.begin(), lower.end(), lower.begin(), towlower);
    if (lower.find(L"cancel") != std::wstring::npos) return ErrorCode::Cancelled;
    if (lower.find(L"timeout") != std::wstring::npos ||
        lower.find(L"timed out") != std::wstring::npos ||
        lower.find(L"(12002)") != std::wstring::npos ||
        lower.find(L"deadline") != std::wstring::npos) return ErrorCode::Timeout;
    return ErrorCode::Network;
}

ErrorCode HttpError(int status) {
    if (status == 401 || status == 403) return ErrorCode::Authentication;
    if (status == 429) return ErrorCode::RateLimited;
    if (status == 408 || status == 504) return ErrorCode::Timeout;
    if (status >= 500) return ErrorCode::Server;
    return ErrorCode::InvalidRequest;
}

// The MIME gate is the shared `translation::IsJsonContentType()` now
// (TranslationTextUtils.h). This file used to test for `application/json` and
// `+json` as substrings anywhere in the value, which accepted values such as
// `text/plain; note=application/json`; the strict form is what the two LLM
// engines already required and no MT preset returns anything else.

std::string UrlEncode(const std::wstring& value) {
    static constexpr char hex[] = "0123456789ABCDEF";
    const std::string utf8 = WideToUtf8(value);
    std::string encoded;
    encoded.reserve(utf8.size() * 3);
    for (const unsigned char ch : utf8) {
        if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
            (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' ||
            ch == '.' || ch == '~') {
            encoded.push_back(static_cast<char>(ch));
        } else {
            encoded.push_back('%');
            encoded.push_back(hex[ch >> 4]);
            encoded.push_back(hex[ch & 0x0f]);
        }
    }
    return encoded;
}

std::wstring LanguageFor(
    MachineTranslationProtocol protocol,
    const std::wstring& language,
    bool source) {
    if (language == L"auto") {
        return protocol == MachineTranslationProtocol::GoogleCommunity ||
                protocol == MachineTranslationProtocol::DeepLX
            ? L"auto" : L"";
    }
    switch (protocol) {
    case MachineTranslationProtocol::DeepLJson:
        if (language == L"zh-Hans") return source ? L"ZH" : L"ZH-HANS";
        if (language == L"zh-Hant") return source ? L"ZH" : L"ZH-HANT";
        if (language == L"en") return L"EN";
        if (language == L"ja") return L"JA";
        if (language == L"ko") return L"KO";
        return {};
    case MachineTranslationProtocol::GoogleCloudV2:
    case MachineTranslationProtocol::GoogleCommunity:
        if (language == L"zh-Hans") return L"zh-CN";
        if (language == L"zh-Hant") return L"zh-TW";
        return language;
    case MachineTranslationProtocol::DeepLX: {
        if (language == L"zh-Hans") return L"ZH";
        if (language == L"zh-Hant") return L"ZH-HANT";
        std::wstring upper = language;
        std::transform(upper.begin(), upper.end(), upper.begin(), towupper);
        return upper;
    }
    case MachineTranslationProtocol::MicrosoftCommunity:
    case MachineTranslationProtocol::AzureV3:
    default:
        return language;
    }
}

std::wstring NormalizeDetected(const std::string& language) {
    std::wstring value = Utf8ToWide(language);
    if (value == L"zh" || value == L"zh-CN" || value == L"ZH" ||
        value == L"zh-CHS" || value == L"ZH_CN") {
        value = L"zh-Hans";
    }
    if (value == L"zh-TW" || value == L"zh-CHT" || value == L"ZH_TW") {
        value = L"zh-Hant";
    }
    if (value == L"EN") value = L"en";
    if (value == L"JA") value = L"ja";
    if (value == L"KO") value = L"ko";
    return NormalizeDetectedLanguageCode(value);
}

void AppendCodePoint(std::wstring& output, unsigned long value) {
    if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) return;
    if (value <= 0xffff) {
        output.push_back(static_cast<wchar_t>(value));
        return;
    }
    value -= 0x10000;
    output.push_back(static_cast<wchar_t>(0xd800 + (value >> 10)));
    output.push_back(static_cast<wchar_t>(0xdc00 + (value & 0x3ff)));
}

std::wstring DecodeHtmlEntitiesOnce(const std::wstring& input) {
    std::wstring output;
    output.reserve(input.size());
    for (size_t index = 0; index < input.size();) {
        if (input[index] != L'&') {
            output.push_back(input[index++]);
            continue;
        }
        const size_t semicolon = input.find(L';', index + 1);
        if (semicolon == std::wstring::npos || semicolon - index > 12) {
            output.push_back(input[index++]);
            continue;
        }
        const std::wstring entity = input.substr(index + 1, semicolon - index - 1);
        if (entity == L"amp") output.push_back(L'&');
        else if (entity == L"lt") output.push_back(L'<');
        else if (entity == L"gt") output.push_back(L'>');
        else if (entity == L"quot") output.push_back(L'"');
        else if (entity == L"apos" || entity == L"#39") output.push_back(L'\'');
        else if (entity.size() > 1 && entity[0] == L'#') {
            wchar_t* end = nullptr;
            const bool hex = entity.size() > 2 && (entity[1] == L'x' || entity[1] == L'X');
            const wchar_t* start = entity.c_str() + (hex ? 2 : 1);
            const unsigned long value = wcstoul(start, &end, hex ? 16 : 10);
            if (!end || *end != L'\0') {
                output.append(input, index, semicolon - index + 1);
            } else {
                AppendCodePoint(output, value);
            }
        } else {
            output.append(input, index, semicolon - index + 1);
        }
        index = semicolon + 1;
    }
    return output;
}

std::wstring EscapeHtmlText(const std::wstring& input) {
    std::wstring output;
    output.reserve(input.size());
    for (const wchar_t ch : input) {
        switch (ch) {
        case L'&': output += L"&amp;"; break;
        case L'<': output += L"&lt;"; break;
        case L'>': output += L"&gt;"; break;
        case L'"': output += L"&quot;"; break;
        case L'\'': output += L"&#39;"; break;
        default: output.push_back(ch); break;
        }
    }
    return output;
}

void MergeDetected(std::wstring& aggregate, const std::wstring& detected) {
    if (detected == L"und") return;
    if (aggregate == L"und") aggregate = detected;
    else if (aggregate != detected) aggregate = L"mul";
}

bool ComputeMd5Raw(std::string_view input, std::array<unsigned char, 16>& digest) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0) == 0) {
            ok = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<char*>(input.data())),
                                static_cast<ULONG>(input.size()), 0) == 0 &&
                BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) == 0;
            BCryptDestroyHash(hash);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

std::string ComputeMd5Hex(std::string_view input) {
    std::array<unsigned char, 16> digest{};
    if (!ComputeMd5Raw(input, digest)) return {};
    static constexpr char kHex[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(32);
    for (const unsigned char b : digest) {
        hex.push_back(kHex[b >> 4]);
        hex.push_back(kHex[b & 0x0F]);
    }
    return hex;
}

bool DecodeUrlSafeBase64(std::string_view input, std::vector<unsigned char>& out) {
    out.clear();
    static constexpr int8_t kTable[128] = {
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,
        -1,-1,-1,-1,-1,-1,-1,-1,-1,-1,-1,62,-1,62,-1,63,
        52,53,54,55,56,57,58,59,60,61,-1,-1,-1,-2,-1,-1,
        -1, 0, 1, 2, 3, 4, 5, 6, 7, 8, 9,10,11,12,13,14,
        15,16,17,18,19,20,21,22,23,24,25,-1,-1,-1,-1,63,
        -1,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,
        41,42,43,44,45,46,47,48,49,50,51,-1,-1,-1,-1,-1,
    };
    uint32_t accum = 0;
    int bits = 0;
    for (const char ch : input) {
        if (ch == ' ' || ch == '\r' || ch == '\n' || ch == '\t') continue;
        if (ch == '=') break;
        const unsigned char uc = static_cast<unsigned char>(ch);
        if (uc >= 128) return false;
        const int8_t val = kTable[uc];
        if (val < 0) return false;
        accum = (accum << 6) | static_cast<uint32_t>(val);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(static_cast<unsigned char>((accum >> bits) & 0xFF));
        }
    }
    return !out.empty();
}

bool DecryptAes128CbcPkcs7(
    const std::array<unsigned char, 16>& key,
    const std::array<unsigned char, 16>& iv,
    const std::vector<unsigned char>& ciphertext,
    std::string& plaintextOut) {
    plaintextOut.clear();
    if (ciphertext.empty() || (ciphertext.size() % 16) != 0) return false;
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_KEY_HANDLE keyHandle = nullptr;
    bool ok = false;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0) == 0) {
        if (BCryptSetProperty(alg, BCRYPT_CHAINING_MODE,
                              reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
                              static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_CBC)), 0) == 0 &&
            BCryptGenerateSymmetricKey(alg, &keyHandle, nullptr, 0,
                                       const_cast<PUCHAR>(key.data()),
                                       static_cast<ULONG>(key.size()), 0) == 0) {
            std::array<unsigned char, 16> ivCopy = iv;
            ULONG plainLen = 0;
            std::vector<unsigned char> plain(ciphertext.size());
            if (BCryptDecrypt(keyHandle,
                              const_cast<PUCHAR>(ciphertext.data()),
                              static_cast<ULONG>(ciphertext.size()),
                              nullptr, ivCopy.data(), static_cast<ULONG>(ivCopy.size()),
                              plain.data(), static_cast<ULONG>(plain.size()),
                              &plainLen, BCRYPT_BLOCK_PADDING) == 0) {
                plaintextOut.assign(reinterpret_cast<const char*>(plain.data()), plainLen);
                ok = true;
            }
            BCryptDestroyKey(keyHandle);
        }
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}

std::string YoudaoWebLanguageCode(const std::wstring& code, bool source) {
    if (code == L"auto") return source ? "auto" : "zh-CHS";
    if (code == L"zh-Hans") return "zh-CHS";
    if (code == L"zh-Hant") return "zh-CHT";
    if (code == L"en") return "en";
    if (code == L"ja") return "ja";
    if (code == L"ko") return "ko";
    return source ? "auto" : "zh-CHS";
}

std::wstring TrimWideCopy(std::wstring_view text) {
    size_t start = 0;
    while (start < text.size() && iswspace(text[start])) ++start;
    size_t end = text.size();
    while (end > start && iswspace(text[end - 1])) --end;
    return std::wstring(text.substr(start, end - start));
}

std::string JsonStringField(const json& obj, const char* key) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_string()) return {};
    return obj[key].get<std::string>();
}

int JsonIntField(const json& obj, const char* key, int fallback) {
    if (!obj.is_object() || !obj.contains(key) || !obj[key].is_number_integer()) return fallback;
    return obj[key].get<int>();
}

std::string CurrentEpochMsString() {
    FILETIME ft = {};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER uli = {};
    uli.LowPart = ft.dwLowDateTime;
    uli.HighPart = ft.dwHighDateTime;
    constexpr unsigned long long kEpochDiff = 116444736000000000ULL;
    const unsigned long long ms = uli.QuadPart >= kEpochDiff
        ? (uli.QuadPart - kEpochDiff) / 10000ULL : 0ULL;
    return std::to_string(ms);
}

TranslationResult ParseYoudaoWebSentenceResponse(
    const TranslationRequest& request,
    const std::string& aesKeyStr,
    const std::string& aesIvStr,
    const HttpResponse& transResp) {
    if (!transResp.error.empty()) {
        return Failure(TransportError(transResp.error), transResp.error, request.requestId);
    }
    if (transResp.statusCode != 200 || transResp.body.empty()) {
        return Failure(HttpError(transResp.statusCode),
            L"Youdao web translation failed (" + std::to_wstring(transResp.statusCode) + L").",
            request.requestId);
    }

    std::array<unsigned char, 16> aesKey{};
    std::array<unsigned char, 16> aesIv{};
    std::vector<unsigned char> cipher;
    std::string plainJson;
    if (!ComputeMd5Raw(aesKeyStr, aesKey) || !ComputeMd5Raw(aesIvStr, aesIv) ||
        !DecodeUrlSafeBase64(transResp.body, cipher) ||
        !DecryptAes128CbcPkcs7(aesKey, aesIv, cipher, plainJson)) {
        return Failure(ErrorCode::SchemaMismatch,
            IsChineseUi()
                ? L"有道网页翻译解密失败，上游协议可能已变更。"
                : L"Failed to decrypt Youdao web translation response.",
            request.requestId);
    }

    try {
        const json parsed = json::parse(plainJson);
        if (!parsed.is_object() || JsonIntField(parsed, "code", -1) != 0 ||
            !parsed.contains("translateResult") || !parsed["translateResult"].is_array()) {
            return Failure(ErrorCode::SchemaMismatch,
                L"Youdao web translation payload schema is invalid.", request.requestId);
        }
        std::wstring combined;
        for (const auto& para : parsed["translateResult"]) {
            if (!para.is_array()) continue;
            std::wstring paraText;
            for (const auto& sent : para) {
                if (sent.is_object() && sent.contains("tgt") && sent["tgt"].is_string()) {
                    paraText += Utf8ToWide(sent["tgt"].get<std::string>());
                }
            }
            if (!paraText.empty()) {
                if (!combined.empty()) combined += L"\n";
                combined += paraText;
            }
        }
        if (combined.empty()) {
            return Failure(ErrorCode::EmptyContent,
                L"Youdao web translation returned empty text.", request.requestId);
        }
        TranslationResult res;
        res.success = true;
        res.requestId = request.requestId;
        res.detectedSourceLanguage = L"und";
        res.translations.push_back({request.segments.front().id, combined});
        res.inputCharacters = request.segments.front().text.size();
        res.outputCharacters = combined.size();
        const std::string typeStr = JsonStringField(parsed, "type");
        const size_t sep = typeStr.find('2');
        if (sep != std::string::npos && sep > 0) {
            res.detectedSourceLanguage = NormalizeDetected(typeStr.substr(0, sep));
        }
        return res;
    } catch (const json::exception&) {
        return Failure(ErrorCode::InvalidJson,
            L"Youdao web decrypted response was not valid JSON.", request.requestId);
    }
}

std::shared_ptr<AsyncHttpRequest> StartYoudaoWebSentenceTranslationAsync(
    const std::shared_ptr<IAsyncHttpTransport>& transport,
    const TranslationRequest& request,
    const TranslationBudget& budget,
    ITranslationEngine::Callback callback) {
    if (!transport) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, L"Translation transport is unavailable.", request.requestId));
        return {};
    }
    const std::vector<std::wstring> commonHeaders = {
        L"Referer: https://fanyi.youdao.com/",
        L"User-Agent: Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36",
        L"Cookie: OUTFOX_SEARCH_USER_ID=-1@10.110.96.154; OUTFOX_SEARCH_USER_ID_NCOO=123456789.123456",
    };

    HttpRequestOptions opts;
    opts.timeoutMs = budget.attemptTimeoutMs;
    opts.receiveTimeoutMs = budget.attemptTimeoutMs;
    opts.deadlineMs = budget.requestDeadlineMs;
    opts.maxResponseBytes = 2u * 1024u * 1024u;
    opts.allowRedirects = false;

    const std::string ms1 = CurrentEpochMsString();
    const std::string sign1 = ComputeMd5Hex(
        "client=fanyideskweb&mysticTime=" + ms1 + "&product=webfanyi&key=yU5nT5dK3eZ1pI4j");
    if (sign1.empty()) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Server, L"MD5 signing is unavailable on this system.", request.requestId));
        return {};
    }
    const std::wstring keyUrl =
        L"https://dict.youdao.com/webtranslate/key?keyid=webfanyi-key-getter-2025"
        L"&client=fanyideskweb&product=webfanyi&appVersion=1.0.0&vendor=web"
        L"&pointParam=client,mysticTime,product&mysticTime=" + Utf8ToWide(ms1) +
        L"&keyfrom=fanyi.web&mid=1&screen=1&model=1&network=wifi&abtest=0&yduuid=abcdefg&sign=" +
        Utf8ToWide(sign1);

    struct ChainSlot {
        std::mutex mutex;
        bool bound = false;
        std::weak_ptr<AsyncHttpRequest> parent;
        std::shared_ptr<AsyncHttpRequest> pendingChild;
    };
    auto slot = std::make_shared<ChainSlot>();

    auto keyOp = transport->StartGet(
        keyUrl, commonHeaders, opts,
        [transport, request, commonHeaders, opts, slot,
         callback = std::move(callback)](HttpResponse keyResp) mutable {
            if (!keyResp.error.empty()) {
                InvokeTranslationCallbackSafely(callback, Failure(
                    TransportError(keyResp.error), keyResp.error, request.requestId));
                return;
            }
            if (keyResp.statusCode != 200) {
                InvokeTranslationCallbackSafely(callback, Failure(
                    HttpError(keyResp.statusCode),
                    IsChineseUi()
                        ? L"有道网页翻译会话初始化失败，请稍后重试或切换其他服务。"
                        : L"Youdao web translation session initialization failed. Try again or switch providers.",
                    request.requestId));
                return;
            }

            std::string secretKey;
            std::string aesKeyStr;
            std::string aesIvStr;
            try {
                const json parsed = json::parse(keyResp.body);
                if (!parsed.is_object() || JsonIntField(parsed, "code", -1) != 0 ||
                    !parsed.contains("data") || !parsed["data"].is_object()) {
                    InvokeTranslationCallbackSafely(callback, Failure(
                        ErrorCode::Server,
                        IsChineseUi()
                            ? L"有道网页翻译返回了无效密钥响应。"
                            : L"Youdao web translation returned an invalid key response.",
                        request.requestId));
                    return;
                }
                const auto& data = parsed["data"];
                secretKey = JsonStringField(data, "secretKey");
                aesKeyStr = JsonStringField(data, "aesKey");
                aesIvStr = JsonStringField(data, "aesIv");
            } catch (const json::exception&) {
                InvokeTranslationCallbackSafely(callback, Failure(
                    ErrorCode::InvalidJson,
                    L"Youdao web key response was not valid JSON.", request.requestId));
                return;
            }
            if (secretKey.empty() || aesKeyStr.empty() || aesIvStr.empty()) {
                InvokeTranslationCallbackSafely(callback, Failure(
                    ErrorCode::Server, L"Youdao web session keys are incomplete.", request.requestId));
                return;
            }

            const std::string ms2 = CurrentEpochMsString();
            const std::string sign2 = ComputeMd5Hex(
                "client=fanyideskweb&mysticTime=" + ms2 + "&product=webfanyi&key=" + secretKey);
            if (sign2.empty()) {
                InvokeTranslationCallbackSafely(callback, Failure(
                    ErrorCode::Server, L"MD5 signing is unavailable on this system.", request.requestId));
                return;
            }
            const std::string fromLang = YoudaoWebLanguageCode(request.sourceLanguage, true);
            const std::string toLang = YoudaoWebLanguageCode(request.targetLanguage, false);
            const std::string formBody =
                "i=" + UrlEncode(request.segments.front().text) +
                "&from=" + fromLang + "&to=" + toLang +
                "&useTerm=false&dictResult=false&keyid=webfanyi&sign=" + sign2 +
                "&client=fanyideskweb&product=webfanyi&appVersion=1.0.0&vendor=web"
                "&pointParam=client,mysticTime,product&mysticTime=" + ms2 +
                "&keyfrom=fanyi.web&mid=1&screen=1&model=1&network=wifi&abtest=0&yduuid=abcdefg";

            std::vector<std::wstring> postHeaders = commonHeaders;
            postHeaders.push_back(L"Content-Type: application/x-www-form-urlencoded");
            auto postOp = transport->StartPost(
                L"https://dict.youdao.com/webtranslate", formBody, postHeaders, opts,
                [request, aesKeyStr = std::move(aesKeyStr), aesIvStr = std::move(aesIvStr),
                 callback = std::move(callback)](HttpResponse transResp) mutable {
                    InvokeTranslationCallbackSafely(
                        callback,
                        ParseYoudaoWebSentenceResponse(request, aesKeyStr, aesIvStr, transResp));
                });

            std::shared_ptr<AsyncHttpRequest> parent;
            bool shouldCancel = false;
            {
                std::lock_guard<std::mutex> lock(slot->mutex);
                if (slot->bound) {
                    parent = slot->parent.lock();
                    if (!parent) shouldCancel = true;
                } else {
                    slot->pendingChild = postOp;
                }
            }
            if (parent) {
                parent->AdoptFollowUp(std::move(postOp));
            } else if (shouldCancel && postOp) {
                postOp->Cancel();
            }
        });

    std::shared_ptr<AsyncHttpRequest> pendingChild;
    {
        std::lock_guard<std::mutex> lock(slot->mutex);
        slot->parent = keyOp;
        slot->bound = true;
        pendingChild = std::move(slot->pendingChild);
    }
    if (pendingChild) {
        if (keyOp) keyOp->AdoptFollowUp(std::move(pendingChild));
        else pendingChild->Cancel();
    }
    return keyOp;
}

std::string BuildYoudaoWebDictFormBody(const std::wstring& word) {
    // Youdao Web V4 dictionary endpoint form parameters.
    const std::string wordUtf8 = WideToUtf8(word);
    const std::string keyFrom = "webdict";
    const std::string salted = wordUtf8 + keyFrom;
    const std::string tVal = std::to_string(salted.size() % 10);
    std::string seed = "uL1GrRjYUMbJTt36SotGGD33pUtqh6kM";
    std::reverse(seed.begin(), seed.end());
    const std::string innerHash = ComputeMd5Hex(salted);
    const std::string sign = innerHash.empty()
        ? std::string{}
        : ComputeMd5Hex("web" + wordUtf8 + tVal + seed + innerHash);
    if (sign.empty()) return {};
    return "q=" + UrlEncode(word) +
        "&le=en&client=web&t=" + tVal +
        "&sign=" + sign +
        "&keyfrom=" + keyFrom;
}

TranslationResult ParseYoudaoWebDictResponse(
    const TranslationRequest& request,
    const HttpResponse& response) {
    if (!response.error.empty()) {
        return Failure(TransportError(response.error), response.error, request.requestId);
    }
    if (response.statusCode != 200) {
        return Failure(HttpError(response.statusCode),
            L"Youdao dictionary request failed (" + std::to_wstring(response.statusCode) + L").",
            request.requestId);
    }
    if (!response.contentType.empty() && !IsJsonContentType(response.contentType)) {
        return Failure(ErrorCode::SchemaMismatch,
            L"Youdao dictionary response is not JSON.", request.requestId);
    }
    try {
        const json parsed = json::parse(response.body);
        if (!parsed.is_object() || !parsed.contains("ec") || !parsed["ec"].is_object() ||
            !parsed["ec"].contains("word") || !parsed["ec"]["word"].is_object()) {
            return Failure(ErrorCode::EmptyContent,
                IsChineseUi() ? L"有道词典未找到该词条。" : L"Word not found in Youdao dictionary.",
                request.requestId);
        }
        const auto& wordObj = parsed["ec"]["word"];
        const std::wstring queryWord = request.segments.front().text;
        std::wstring md = L"### " + queryWord + L"\n";
        const std::wstring ukPhone = wordObj.contains("ukphone") && wordObj["ukphone"].is_string()
            ? Utf8ToWide(wordObj["ukphone"].get<std::string>()) : L"";
        const std::wstring usPhone = wordObj.contains("usphone") && wordObj["usphone"].is_string()
            ? Utf8ToWide(wordObj["usphone"].get<std::string>()) : L"";
        if (!ukPhone.empty() || !usPhone.empty()) {
            if (!ukPhone.empty()) md += std::wstring(IsChineseUi() ? L"英 " : L"UK ") + L"`/" + ukPhone + L"/` ";
            if (!usPhone.empty()) md += std::wstring(IsChineseUi() ? L"美 " : L"US ") + L"`/" + usPhone + L"/`";
            md += L"\n\n";
        } else {
            md += L"\n";
        }
        size_t defCount = 0;
        if (wordObj.contains("trs") && wordObj["trs"].is_array()) {
            for (const auto& entry : wordObj["trs"]) {
                if (!entry.is_object()) continue;
                const std::wstring pos = entry.contains("pos") && entry["pos"].is_string()
                    ? Utf8ToWide(entry["pos"].get<std::string>()) : L"";
                const std::wstring tran = entry.contains("tran") && entry["tran"].is_string()
                    ? Utf8ToWide(entry["tran"].get<std::string>()) : L"";
                if (tran.empty()) continue;
                if (!pos.empty()) md += L"- **" + pos + L"** " + tran + L"\n";
                else md += L"- " + tran + L"\n";
                ++defCount;
            }
        }
        if (defCount == 0) {
            return Failure(ErrorCode::EmptyContent,
                IsChineseUi() ? L"有道词典未找到该词条释义。" : L"No definitions found in Youdao dictionary.",
                request.requestId);
        }
        if (parsed.contains("blng_sents_part") && parsed["blng_sents_part"].is_object() &&
            parsed["blng_sents_part"].contains("sentence-pair") &&
            parsed["blng_sents_part"]["sentence-pair"].is_array()) {
            size_t added = 0;
            for (const auto& pair : parsed["blng_sents_part"]["sentence-pair"]) {
                if (!pair.is_object() || added >= 3) break;
                const std::wstring src = pair.contains("sentence") && pair["sentence"].is_string()
                    ? Utf8ToWide(pair["sentence"].get<std::string>()) : L"";
                const std::wstring dst = pair.contains("sentence-translation") && pair["sentence-translation"].is_string()
                    ? Utf8ToWide(pair["sentence-translation"].get<std::string>()) : L"";
                if (src.empty()) continue;
                if (added == 0) md += L"\n";
                md += L"> " + src + L"\n";
                if (!dst.empty()) md += L"> " + dst + L"\n";
                ++added;
            }
        }
        while (!md.empty() && md.back() == L'\n') md.pop_back();
        TranslationResult res;
        res.success = true;
        res.requestId = request.requestId;
        res.detectedSourceLanguage = L"en";
        res.translations.push_back({request.segments.front().id, md});
        res.inputCharacters = queryWord.size();
        res.outputCharacters = md.size();
        return res;
    } catch (const json::exception&) {
        return Failure(ErrorCode::InvalidJson, L"Youdao dictionary returned invalid JSON.", request.requestId);
    }
}

json BuildBody(
    MachineTranslationProtocol protocol,
    const TranslationRequest& request) {
    json body;
    const std::wstring source = LanguageFor(protocol, request.sourceLanguage, true);
    const std::wstring target = LanguageFor(protocol, request.targetLanguage, false);
    switch (protocol) {
    case MachineTranslationProtocol::GoogleCloudV2:
        body = {{"q", json::array()}, {"target", WideToUtf8(target)}, {"format", "text"}};
        for (const auto& segment : request.segments) {
            body["q"].push_back(WideToUtf8(segment.text));
        }
        if (!source.empty()) body["source"] = WideToUtf8(source);
        return body;
    case MachineTranslationProtocol::DeepLJson:
        body = {{"text", json::array()}, {"target_lang", WideToUtf8(target)}};
        for (const auto& segment : request.segments) {
            body["text"].push_back(WideToUtf8(segment.text));
        }
        if (!source.empty()) body["source_lang"] = WideToUtf8(source);
        return body;
    case MachineTranslationProtocol::AzureV3:
        body = json::array();
        for (const auto& segment : request.segments) {
            body.push_back({{"Text", WideToUtf8(segment.text)}});
        }
        return body;
    case MachineTranslationProtocol::MicrosoftCommunity:
        body = json::array();
        for (const auto& segment : request.segments) {
            body.push_back(WideToUtf8(EscapeHtmlText(segment.text)));
        }
        return body;
    case MachineTranslationProtocol::GoogleCommunity: {
        json texts = json::array();
        for (const auto& segment : request.segments) {
            texts.push_back(WideToUtf8(EscapeHtmlText(segment.text)));
        }
        return json::array({
            json::array({texts, WideToUtf8(source), WideToUtf8(target)}),
            kGoogleCommunityClient,
        });
    }
    case MachineTranslationProtocol::DeepLX:
        if (request.segments.size() != 1) return json();
        return {
            {"text", WideToUtf8(request.segments.front().text)},
            {"source_lang", source.empty() ? "auto" : WideToUtf8(source)},
            {"target_lang", WideToUtf8(target)},
        };
    default:
        return json();
    }
}

TranslationResult ParseResponse(
    MachineTranslationProtocol protocol,
    const TranslationRequest& request,
    const HttpResponse& response) {
    if (!response.error.empty()) {
        return Failure(TransportError(response.error), response.error, request.requestId);
    }
    if (response.statusCode < 200 || response.statusCode >= 300) {
        std::wstring message = L"Translation provider request failed (" + std::to_wstring(response.statusCode) + L").";
        const std::wstring detail = ProviderErrorDetail(response);
        if (!detail.empty())
            message += L" " + detail;
        return Failure(HttpError(response.statusCode), message, request.requestId);
    }
    if (!IsJsonContentType(response.contentType)) {
        return Failure(ErrorCode::SchemaMismatch,
            L"Translation provider response is not JSON.", request.requestId);
    }
    try {
        const json root = json::parse(response.body);
        const json* translations = nullptr;
        json normalizedTranslations;
        if (protocol == MachineTranslationProtocol::GoogleCloudV2) {
            if (!root.is_object() || !root.contains("data") ||
                !root["data"].is_object() ||
                !root["data"].contains("translations")) {
                return Failure(ErrorCode::SchemaMismatch,
                    L"Google Cloud translation response schema is invalid.", request.requestId);
            }
            translations = &root["data"]["translations"];
        } else if (protocol == MachineTranslationProtocol::DeepLJson) {
            if (!root.is_object() || !root.contains("translations")) {
                return Failure(ErrorCode::SchemaMismatch,
                    L"DeepL translation response schema is invalid.", request.requestId);
            }
            translations = &root["translations"];
        } else if (protocol == MachineTranslationProtocol::AzureV3) {
            translations = &root;
        } else if (protocol == MachineTranslationProtocol::MicrosoftCommunity) {
            translations = &root;
        } else if (protocol == MachineTranslationProtocol::GoogleCommunity) {
            if (!root.is_array() || root.empty() || !root[0].is_array()) {
                return Failure(ErrorCode::SchemaMismatch,
                    L"Google Community translation response schema is invalid.",
                    request.requestId);
            }
            translations = &root[0];
        } else if (protocol == MachineTranslationProtocol::DeepLX) {
            if (!root.is_object() || !root.contains("data") ||
                !root["data"].is_string()) {
                return Failure(ErrorCode::SchemaMismatch,
                    L"DeepLX translation response schema is invalid.", request.requestId);
            }
            normalizedTranslations = json::array({root["data"]});
            translations = &normalizedTranslations;
        }
        if (!translations || !translations->is_array() ||
            translations->size() != request.segments.size()) {
            return Failure(ErrorCode::ContentContract,
                L"Translation result count does not match the request.", request.requestId);
        }
        TranslationResult result;
        result.success = true;
        result.requestId = request.requestId;
        result.detectedSourceLanguage = L"und";
        result.translations.reserve(request.segments.size());
        for (size_t index = 0; index < request.segments.size(); ++index) {
            const auto& item = (*translations)[index];
            std::string text;
            std::string detected;
            if (protocol == MachineTranslationProtocol::GoogleCloudV2) {
                if (!item.is_object() || !item.contains("translatedText") ||
                    !item["translatedText"].is_string()) {
                    return Failure(ErrorCode::SchemaMismatch,
                        L"Google Cloud translation item is invalid.", request.requestId);
                }
                text = item["translatedText"].get<std::string>();
                detected = item.value("detectedSourceLanguage", std::string{});
            } else if (protocol == MachineTranslationProtocol::DeepLJson) {
                if (!item.is_object() || !item.contains("text") || !item["text"].is_string()) {
                    return Failure(ErrorCode::SchemaMismatch,
                        L"DeepL translation item is invalid.", request.requestId);
                }
                text = item["text"].get<std::string>();
                detected = item.value("detected_source_language", std::string{});
            } else if (protocol == MachineTranslationProtocol::AzureV3 ||
                       protocol == MachineTranslationProtocol::MicrosoftCommunity) {
                if (!item.is_object() || !item.contains("translations") ||
                    !item["translations"].is_array() || item["translations"].size() != 1 ||
                    !item["translations"][0].is_object() ||
                    !item["translations"][0].contains("text") ||
                    !item["translations"][0]["text"].is_string()) {
                    return Failure(ErrorCode::SchemaMismatch,
                        L"Azure translation item is invalid.", request.requestId);
                }
                text = item["translations"][0]["text"].get<std::string>();
                if (item.contains("detectedLanguage") && item["detectedLanguage"].is_object()) {
                    detected = item["detectedLanguage"].value("language", std::string{});
                }
            } else if (protocol == MachineTranslationProtocol::GoogleCommunity ||
                       protocol == MachineTranslationProtocol::DeepLX) {
                if (!item.is_string()) {
                    return Failure(ErrorCode::SchemaMismatch,
                        L"Community translation item is invalid.", request.requestId);
                }
                text = item.get<std::string>();
            }
            std::wstring translated = Utf8ToWide(text);
            if (protocol == MachineTranslationProtocol::GoogleCloudV2 ||
                protocol == MachineTranslationProtocol::GoogleCommunity ||
                protocol == MachineTranslationProtocol::MicrosoftCommunity) {
                translated = DecodeHtmlEntitiesOnce(translated);
            }
            if (translated.empty()) {
                return Failure(ErrorCode::ContentContract,
                    L"Translation provider returned empty text.", request.requestId);
            }
            result.translations.push_back({request.segments[index].id, translated});
            result.inputCharacters += request.segments[index].text.size();
            result.outputCharacters += translated.size();
            MergeDetected(result.detectedSourceLanguage, NormalizeDetected(detected));
        }
        return result;
    } catch (const json::parse_error&) {
        return Failure(ErrorCode::InvalidJson,
            L"Translation provider returned invalid JSON.", request.requestId);
    } catch (const json::exception&) {
        return Failure(ErrorCode::SchemaMismatch,
            L"Translation provider response schema is invalid.", request.requestId);
    }
}

} // namespace

MachineTranslationEngine::MachineTranslationEngine(
    const TranslationSettings& settings,
    std::shared_ptr<IAsyncHttpTransport> transport,
    std::shared_ptr<ITranslationCredentialProvider> credentialProvider)
    : settings_(settings),
      transport_(transport ? std::move(transport) : CreateDefaultAsyncHttpTransport()),
      credentialProvider_(credentialProvider
          ? std::move(credentialProvider)
          : CreateDefaultTranslationCredentialProvider()) {}

std::wstring MachineTranslationEngine::Name() const {
    const auto* profile = FindActiveTranslationProvider(settings_);
    return profile ? profile->displayName : L"Machine translation";
}

std::shared_ptr<AsyncHttpRequest> MachineTranslationEngine::Translate(
    const TranslationRequest& request,
    Callback callback) {
    return TranslateInternal(request, std::move(callback),
        TranslationBudget{kTimeoutMs, kDeadlineMs, 1});
}

std::shared_ptr<AsyncHttpRequest> MachineTranslationEngine::TranslateInternal(
    const TranslationRequest& request,
    Callback callback,
    const TranslationBudget& budget) {
    const auto* profile = FindActiveTranslationProvider(settings_);
    if (!profile) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, L"Active translation provider is missing.", request.requestId));
        return {};
    }
    std::wstring profileError;
    if (!IsSupportedProviderProfile(*profile, &profileError)) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, profileError, request.requestId));
        return {};
    }
    const auto capabilities = GetCapabilities(*profile);
    if (capabilities.family != TranslationProviderFamily::DirectMt ||
        capabilities.machineProtocol == MachineTranslationProtocol::None) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, L"Machine translation protocol is missing.", request.requestId));
        return {};
    }
    TranslationRequest normalized = request;
    normalized.sourceLanguage = NormalizeLanguageCode(normalized.sourceLanguage, true);
    normalized.targetLanguage = NormalizeLanguageCode(normalized.targetLanguage, false);
    if (normalized.requestId.empty()) normalized.requestId = NewRequestId();
    if (!IsSupportedSourceLanguage(normalized.sourceLanguage) ||
        !IsConcreteTargetLanguage(normalized.targetLanguage) ||
        normalized.sourceLanguage == normalized.targetLanguage) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, L"Source and target languages are invalid or identical.",
            normalized.requestId));
        return {};
    }
    size_t characters = 0;
    std::unordered_set<std::wstring> ids;
    for (const auto& segment : normalized.segments) {
        if (segment.id.empty() || segment.text.empty() || !ids.insert(segment.id).second) {
            InvokeTranslationCallbackSafely(callback, Failure(
                ErrorCode::ContentContract,
                L"Translation segments must have unique ids and non-empty text.",
                normalized.requestId));
            return {};
        }
        characters += segment.text.size();
    }
    if (normalized.segments.empty() || characters > kMaxInputChars) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::ContentContract, L"Translation text is empty or too long.",
            normalized.requestId));
        return {};
    }
    if (capabilities.maxSegmentsPerRequest > 0 &&
        normalized.segments.size() > capabilities.maxSegmentsPerRequest) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::ContentContract,
            L"This translation provider accepts fewer segments per request.",
            normalized.requestId));
        return {};
    }
    std::wstring endpoint = ResolveProviderEndpoint(*profile, &profileError);
    if (endpoint.empty()) {
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, profileError, normalized.requestId));
        return {};
    }
    if (capabilities.machineProtocol == MachineTranslationProtocol::OfflineDictionary) {
        const std::wstring query = normalized.segments.front().text;
        auto sharedResult = std::make_shared<TranslationResult>();
        return AsyncHttpRequest::StartTask(
            [normalized, query, sharedResult](const std::atomic<bool>& cancelled) -> HttpResponse {
                if (cancelled.load()) {
                    return HttpResponse{0, {}, {}, {}, L"Request cancelled."};
                }
                if (!IsSingleEnglishWordCandidate(query)) {
                    *sharedResult = Failure(
                        ErrorCode::ContentContract,
                        IsChineseUi()
                            ? L"离线词典仅支持单个英文单词查询，句子请切换其他翻译服务。"
                            : L"Offline dictionary supports single English words only. Switch providers for sentences.",
                        normalized.requestId);
                    return HttpResponse{200, {}, {}, {}, {}};
                }
                if (!OfflineDictionaryStore::Shared().HasDictionaryFile()) {
                    *sharedResult = Failure(
                        ErrorCode::Configuration,
                        IsChineseUi()
                            ? L"未检测到离线词典文件（ecdict.csv.gz），请放置于 dict 目录后重试。"
                            : L"Offline dictionary file (ecdict.csv.gz) was not found in the dict directory.",
                        normalized.requestId);
                    return HttpResponse{200, {}, {}, {}, {}};
                }
                const auto entry = OfflineDictionaryStore::Shared().Lookup(query);
                if (cancelled.load()) {
                    return HttpResponse{0, {}, {}, {}, L"Request cancelled."};
                }
                if (!entry.has_value()) {
                    *sharedResult = Failure(
                        ErrorCode::EmptyContent,
                        IsChineseUi() ? L"离线词典未收录该单词。" : L"Word not found in offline dictionary.",
                        normalized.requestId);
                    return HttpResponse{200, {}, {}, {}, {}};
                }
                const std::wstring md = entry->FormatAsMarkdown();
                TranslationResult res;
                res.success = true;
                res.requestId = normalized.requestId;
                res.detectedSourceLanguage = L"en";
                res.translations.push_back({normalized.segments.front().id, md});
                res.inputCharacters = query.size();
                res.outputCharacters = md.size();
                *sharedResult = std::move(res);
                return HttpResponse{200, {}, {}, {}, {}};
            },
            [normalized, sharedResult, callback = std::move(callback)](HttpResponse response) mutable {
                if (!response.error.empty()) {
                    InvokeTranslationCallbackSafely(callback, Failure(
                        TransportError(response.error), response.error, normalized.requestId));
                    return;
                }
                InvokeTranslationCallbackSafely(callback, std::move(*sharedResult));
            });
    }

    if (capabilities.machineProtocol == MachineTranslationProtocol::YoudaoWeb) {
        const std::wstring query = TrimWideCopy(normalized.segments.front().text);
        if (IsSingleEnglishWordCandidate(query) && normalized.targetLanguage == L"zh-Hans") {
            const std::string formBody = BuildYoudaoWebDictFormBody(query);
            if (formBody.empty()) {
                InvokeTranslationCallbackSafely(callback, Failure(
                    ErrorCode::Server, L"MD5 signing is unavailable on this system.", normalized.requestId));
                return {};
            }
            TranslationRequest dictReq = normalized;
            dictReq.segments.front().text = query;
            std::vector<std::wstring> headers = {
                L"Content-Type: application/x-www-form-urlencoded",
                L"Referer: https://fanyi.youdao.com",
                L"User-Agent: Mozilla/5.0",
                L"Accept: application/json",
            };
            HttpRequestOptions options;
            options.timeoutMs = budget.attemptTimeoutMs;
            options.deadlineMs = budget.requestDeadlineMs;
            options.maxResponseBytes = 2u * 1024u * 1024u;
            options.allowRedirects = false;
            struct DictFallbackSlot {
                std::mutex mutex;
                bool bound = false;
                std::weak_ptr<AsyncHttpRequest> parent;
                std::shared_ptr<AsyncHttpRequest> pendingChild;
            };
            auto slot = std::make_shared<DictFallbackSlot>();
            auto transport = transport_;
            auto dictOp = transport_->StartPost(
                endpoint, formBody, headers, options,
                [dictReq, budget, transport, slot, callback = std::move(callback)](HttpResponse response) mutable {
                    TranslationResult parsed = ParseYoudaoWebDictResponse(dictReq, response);
                    if (parsed.success || parsed.code != ErrorCode::EmptyContent) {
                        InvokeTranslationCallbackSafely(callback, std::move(parsed));
                        return;
                    }
                    // Unlisted single word (e.g. technical term): fall back to Youdao sentence API.
                    auto fallbackOp = StartYoudaoWebSentenceTranslationAsync(
                        transport, dictReq, budget, std::move(callback));
                    if (!fallbackOp) return;
                    std::shared_ptr<AsyncHttpRequest> parent;
                    bool shouldCancel = false;
                    {
                        std::lock_guard<std::mutex> lock(slot->mutex);
                        if (slot->bound) {
                            parent = slot->parent.lock();
                            if (!parent) shouldCancel = true;
                        } else {
                            slot->pendingChild = fallbackOp;
                        }
                    }
                    if (parent) parent->AdoptFollowUp(std::move(fallbackOp));
                    else if (shouldCancel) fallbackOp->Cancel();
                });
            std::shared_ptr<AsyncHttpRequest> pendingChild;
            {
                std::lock_guard<std::mutex> lock(slot->mutex);
                slot->parent = dictOp;
                slot->bound = true;
                pendingChild = std::move(slot->pendingChild);
            }
            if (pendingChild) {
                if (dictOp) dictOp->AdoptFollowUp(std::move(pendingChild));
                else pendingChild->Cancel();
            }
            return dictOp;
        }
        return StartYoudaoWebSentenceTranslationAsync(
            transport_, normalized, budget, std::move(callback));
    }

    if (capabilities.machineProtocol == MachineTranslationProtocol::AzureV3) {
        const std::wstring target = LanguageFor(
            capabilities.machineProtocol, normalized.targetLanguage, false);
        endpoint += L"&to=" + Utf8ToWide(UrlEncode(target));
        const std::wstring source = LanguageFor(
            capabilities.machineProtocol, normalized.sourceLanguage, true);
        if (!source.empty()) endpoint += L"&from=" + Utf8ToWide(UrlEncode(source));
    } else if (capabilities.machineProtocol ==
               MachineTranslationProtocol::MicrosoftCommunity) {
        const std::wstring source = LanguageFor(
            capabilities.machineProtocol, normalized.sourceLanguage, true);
        const std::wstring target = LanguageFor(
            capabilities.machineProtocol, normalized.targetLanguage, false);
        endpoint += L"?from=" + Utf8ToWide(UrlEncode(source)) +
            L"&to=" + Utf8ToWide(UrlEncode(target)) +
            L"&isEnterpriseClient=false";
    }
    std::wstring key;
    std::wstring credentialError;
    if (TranslationAuthUsesCredential(profile->authMode) &&
        (!credentialProvider_ || !credentialProvider_->ReadCredential(
            profile->credentialRef, key, credentialError))) {
        SecureClear(key);
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, credentialError, normalized.requestId));
        return {};
    }
    std::vector<std::wstring> headers = {
        capabilities.machineProtocol == MachineTranslationProtocol::GoogleCommunity
            ? L"Content-Type: application/json+protobuf"
            : L"Content-Type: application/json",
        L"Accept: application/json"};
    switch (capabilities.machineProtocol) {
    case MachineTranslationProtocol::GoogleCloudV2:
        headers.insert(headers.begin(), L"X-Goog-Api-Key: " + key);
        break;
    case MachineTranslationProtocol::DeepLJson:
        headers.insert(headers.begin(), L"Authorization: DeepL-Auth-Key " + key);
        break;
    case MachineTranslationProtocol::AzureV3:
        headers.insert(headers.begin(), L"Ocp-Apim-Subscription-Key: " + key);
        if (!profile->region.empty()) {
            headers.insert(headers.begin() + 1,
                L"Ocp-Apim-Subscription-Region: " + profile->region);
        }
        break;
    case MachineTranslationProtocol::GoogleCommunity:
        headers.insert(headers.begin(),
            std::wstring(L"X-Goog-API-Key: ") + kGoogleCommunityApiKey);
        break;
    case MachineTranslationProtocol::DeepLX:
        if (profile->authMode == TranslationAuthMode::BearerApiKey) {
            headers.insert(headers.begin(), L"Authorization: Bearer " + key);
        }
        break;
    default:
        break;
    }
    const json requestBody = BuildBody(capabilities.machineProtocol, normalized);
    if (requestBody.is_null()) {
        SecureClear(key);
        SecureClearHeaders(headers);
        InvokeTranslationCallbackSafely(callback, Failure(
            ErrorCode::Configuration, L"Machine translation protocol is unsupported.",
            normalized.requestId));
        return {};
    }
    std::string body = requestBody.dump();
    HttpRequestOptions options;
    // TestConnection passes the diagnostics budget; a real translation passes
    // the production constants, so this is the only place the two differ.
    options.timeoutMs = budget.attemptTimeoutMs;
    options.deadlineMs = budget.requestDeadlineMs;
    options.maxResponseBytes = kMaxResponseBytes;
    options.allowRedirects = false;
    const auto protocol = capabilities.machineProtocol;
    auto operation = transport_->StartPost(
        endpoint, body, headers, options,
        [normalized, protocol, callback = std::move(callback)](HttpResponse response) mutable {
            InvokeTranslationCallbackSafely(
                callback, ParseResponse(protocol, normalized, response));
        });
    SecureClear(key);
    if (!body.empty()) SecureZeroMemory(body.data(), body.size());
    body.clear();
    SecureClearHeaders(headers);
    return operation;
}

std::shared_ptr<AsyncHttpRequest> MachineTranslationEngine::TestConnection(
    Callback callback) {
    // Same production path as Translate(), smallest payload, diagnostics
    // budget. There is no cheaper honest probe for direct-MT vendors: the
    // unofficial Google/Microsoft community endpoints can only be shown to be
    // alive by a real request, so the probe keeps issuing one (one short
    // segment, which is what a vendor bills for).
    TranslationRequest request;
    request.sourceLanguage = L"en";
    request.targetLanguage = L"zh-Hans";
    std::wstring probeText = L"Hello world.";
    if (const auto* profile = FindActiveTranslationProvider(settings_)) {
        const ProviderCapabilities caps = GetCapabilities(*profile);
        if (caps.machineProtocol == MachineTranslationProtocol::OfflineDictionary ||
            caps.machineProtocol == MachineTranslationProtocol::YoudaoWeb) {
            probeText = L"hello";
        }
    }
    request.segments.push_back({L"test", std::move(probeText)});
    return TranslateInternal(request, std::move(callback),
        kConnectionProbeBudget);
}

} // namespace translation
