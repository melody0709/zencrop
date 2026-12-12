#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "selection/SelectionReplacementController.h"
#include "selection/ScintillaSelection.h"
#include "selection/SelectionTypes.h"
#include "translation/AsyncHttpTransport.h"
#include "translation/LocalGatewayDiscovery.h"
#include "translation/MinimalTranslationOverlayWindow.h"
#include "translation/OfflineDictionaryStore.h"
#include "translation/OpenAICompatibleTranslationEngine.h"
#include "translation/TranslationNamingFormatter.h"
#include "translation/TranslationProviderCatalog.h"
#include "translation/TranslationSettingsCodec.h"
#include "translation/TranslationSourcePreprocessor.h"
#include "translation/TranslationSseParser.h"
#include "translation/TranslationTextUtils.h"
#include "core/Settings.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace {

using namespace translation;
using json = nlohmann::json;

struct FakeCredProvider final : public ITranslationCredentialProvider {
    std::wstring key = L"test-secret-key";
    bool ReadCredential(const std::wstring&, std::wstring& out, std::wstring&) override {
        out = key;
        return true;
    }
};

struct FakeStreamTransport final : public IAsyncHttpTransport {
    std::wstring lastUrl;
    std::string lastBody;
    std::vector<std::wstring> lastHeaders;
    HttpRequestOptions lastOptions;
    bool usedStream = false;
    std::vector<std::string> streamChunks;
    HttpResponse finalResponse;

    std::shared_ptr<AsyncHttpRequest> StartGet(
        const std::wstring&,
        const std::vector<std::wstring>&,
        const HttpRequestOptions&,
        AsyncHttpRequest::Callback cb) override {
        return AsyncHttpRequest::StartTask([r = finalResponse](const std::atomic<bool>&) { return r; }, std::move(cb));
    }

    std::shared_ptr<AsyncHttpRequest> StartPost(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::Callback cb) override {
        lastUrl = url;
        lastBody = body;
        lastHeaders = headers;
        lastOptions = options;
        usedStream = false;
        return AsyncHttpRequest::StartTask([r = finalResponse](const std::atomic<bool>&) { return r; }, std::move(cb));
    }

    std::shared_ptr<AsyncHttpRequest> StartPostStream(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::StreamHeadersCallback onHeaders,
        AsyncHttpRequest::StreamChunkCallback onChunk,
        AsyncHttpRequest::Callback cb) override {
        lastUrl = url;
        lastBody = body;
        lastHeaders = headers;
        lastOptions = options;
        usedStream = true;
        auto chunks = streamChunks;
        auto resp = finalResponse;
        return AsyncHttpRequest::StartTask(
            [chunks = std::move(chunks), resp = std::move(resp),
             onHeaders = std::move(onHeaders), onChunk = std::move(onChunk)](
                const std::atomic<bool>& cancelled) mutable {
                if (resp.statusCode >= 200 && resp.statusCode < 300) {
                    bool keepReading = true;
                    if (onHeaders) {
                        keepReading = onHeaders(HttpStreamHeaders{resp.statusCode, resp.contentType, resp.finalUrl, resp.traceId});
                    }
                    if (keepReading) {
                        for (const auto& c : chunks) {
                            if (cancelled.load()) {
                                resp.error = L"Request cancelled.";
                                break;
                            }
                            if (onChunk && !onChunk(c)) break;
                        }
                    }
                }
                return resp;
            },
            std::move(cb));
    }
};

int TestSseParserContract() {
    // 1. Multi-chunk SSE split mid-line and mid-UTF-8 + ignoring reasoning_content & comments.
    {
        std::vector<std::string> snapshots;
        TranslationSseParser parser([&](std::string_view text) {
            snapshots.emplace_back(text);
        });
        const std::string full =
            ": keep-alive\r\n"
            "data: {\"id\":\"1\",\"model\":\"Index-Translate-35B-A3B\",\"choices\":[{\"index\":0,\"delta\":{\"role\":\"assistant\",\"reasoning_content\":\"thinking...\"}}]}\r\n\r\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\xE4\xBD\xA0\"}}]}\n\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\xE5\xA5\xBD\"}}]}\n"
            "\n"
            "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\xE4\xB8\x96\xE7\x95\x8C\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        // Feed 7 bytes at a time to exercise arbitrary TCP framing splits.
        for (size_t i = 0; i < full.size(); i += 7) {
            const bool cont = parser.Feed(std::string_view(full).substr(i, (std::min)(size_t{7}, full.size() - i)));
            if (!cont && i + 7 < full.size()) break;
        }
        const auto outcome = parser.Finish();
        if (!outcome.success) return 101;
        if (outcome.textUtf8 != "\xE4\xBD\xA0\xE5\xA5\xBD\xE4\xB8\x96\xE7\x95\x8C") return 102;
        if (outcome.modelUtf8 != "Index-Translate-35B-A3B") return 103;
        if (!outcome.sawDone || outcome.usedJsonFallback) return 104;
        if (snapshots.size() != 3) return 105;
    }

    // 2. Leading whitespace + `{` plain JSON fallback (relay ignores stream=true).
    {
        TranslationSseParser parser;
        const std::string body =
            "  \r\n  {\"model\":\"gpt-4o-mini\",\"choices\":[{\"finish_reason\":\"stop\",\"message\":{\"content\":\"Hello world\"}}]}";
        if (!parser.Feed(body)) return 110;
        const auto outcome = parser.Finish();
        if (!outcome.success || !outcome.usedJsonFallback) return 111;
        if (outcome.textUtf8 != "Hello world") return 112;
    }

    // 3. Truncated EOF without [DONE] or finish_reason must fail AND preserve partial text.
    {
        TranslationSseParser parser;
        parser.Feed("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Partial \"}}]}\n\n");
        parser.Feed("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"answer\"}}]}\n\n");
        const auto outcome = parser.Finish();
        if (outcome.success) return 120;
        if (outcome.code != ErrorCode::IncompleteCompletion) return 121;
        if (outcome.textUtf8 != "Partial answer") return 122;
    }

    // 4. finish_reason == "length" reports OutputTruncated while keeping accumulated text.
    {
        TranslationSseParser parser;
        parser.Feed("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Cut off\"},\"finish_reason\":\"length\"}]}\n\n");
        parser.Feed("data: [DONE]\n\n");
        const auto outcome = parser.Finish();
        if (outcome.success || outcome.code != ErrorCode::OutputTruncated) return 130;
        if (outcome.textUtf8 != "Cut off") return 131;
    }

    // 5. Output text size budget stops stream early while keeping safe prefix.
    {
        TranslationSseParser::Limits limits;
        limits.maxOutputTextBytes = 10;
        TranslationSseParser parser({}, limits);
        if (!parser.Feed("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"123456\"}}]}\n\n")) return 140;
        if (parser.Feed("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"789012\"}}]}\n\n")) return 141;
        const auto outcome = parser.Finish();
        if (outcome.success || outcome.code != ErrorCode::OutputTruncated) return 142;
        if (outcome.textUtf8 != "123456") return 143;
    }

    // 6. Inline SSE error preserves partial text and exposes rawErrorBody.
    {
        TranslationSseParser parser;
        parser.Feed("data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Before error\"}}]}\n\n");
        parser.Feed("data: {\"error\":{\"code\":\"insufficient_quota\",\"message\":\"quota\"}}\n\n");
        const auto outcome = parser.Finish();
        if (outcome.success || outcome.textUtf8 != "Before error" || outcome.rawErrorBody.empty()) return 150;
    }

    return 0;
}

int TestProviderErrorClassifierContract() {
    {
        const auto err = ClassifyProviderApiError(L"index-translate", 403, true, "{}");
        if (!err.matched || err.code != ErrorCode::Authentication) return 201;
    }
    {
        const auto err = ClassifyProviderApiError(
            L"openai", 429, false, "{\"error\":{\"code\":\"insufficient_quota\",\"type\":\"insufficient_quota\"}}");
        if (!err.matched || err.code != ErrorCode::Balance) return 202;
    }
    {
        const auto err = ClassifyProviderApiError(
            L"zhipu", 400, false, "{\"error\":{\"code\":\"1113\",\"message\":\"balance\"}}");
        if (!err.matched || err.code != ErrorCode::Balance) return 203;
    }
    {
        const auto err = ClassifyProviderApiError(
            L"siliconflow", 400, false, "{\"code\":20012,\"message\":\"model not found\"}");
        if (!err.matched || err.code != ErrorCode::InvalidRequest) return 204;
    }
    return 0;
}

int TestIndexTranslateStreamingEngineContract() {
    TranslationSettings settings;
    settings.enabled = true;
    settings.streamingEnabled = true;
    settings.activeProviderId = kIndexTranslateProviderId;

    auto transport = std::make_shared<FakeStreamTransport>();
    transport->finalResponse.statusCode = 200;
    transport->finalResponse.contentType = L"text/event-stream";
    transport->streamChunks = {
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\xE4\xBD\xA0\xE5\xA5\xBD\"}}]}\n\n",
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"\xEF\xBC\x8C\xE4\xB8\x96\xE7\x95\x8C\"},\"finish_reason\":\"stop\"}]}\n\n",
        "data: [DONE]\n\n",
    };

    OpenAICompatibleTranslationEngine engine(settings, transport, std::make_shared<FakeCredProvider>());
    if (!engine.SupportsStreaming()) return 301;

    TranslationRequest req;
    req.requestId = L"req-stream-1";
    req.sourceLanguage = L"en";
    req.targetLanguage = L"zh-Hans";
    req.preferStreaming = true;
    req.plainTextStreamAllowed = true;
    req.segments.push_back({L"s1", L"Hello, world"});

    std::vector<std::wstring> progress;
    TranslationResult finalRes;
    auto op = engine.TranslateStreaming(
        req,
        [&](const std::wstring&, const std::wstring& text) { progress.push_back(text); },
        [&](TranslationResult res) { finalRes = std::move(res); });
    if (!op) return 302;
    op->Join();

    if (!transport->usedStream) return 303;
    const json sent = json::parse(transport->lastBody);
    if (!sent.value("stream", false)) return 304;
    if (!sent.contains("chat_template_kwargs") ||
        sent["chat_template_kwargs"].value("enable_thinking", true) != false) {
        return 305;
    }
    if (!sent.contains("messages") || sent["messages"].size() != 1 ||
        sent["messages"][0].value("role", "") != "user") {
        return 306;
    }
    if (progress.size() != 2) return 307;
    if (!finalRes.success || finalRes.translations.size() != 1) return 308;
    if (finalRes.translations[0].text != L"\u4F60\u597D\uFF0C\u4E16\u754C") return 309;

    // TestConnection must stay non-streaming (`stream: false`).
    transport->usedStream = false;
    transport->finalResponse.statusCode = 200;
    transport->finalResponse.contentType = L"application/json";
    transport->finalResponse.body =
        "{\"choices\":[{\"finish_reason\":\"stop\",\"message\":{\"content\":"
        "\"{\\\"detectedSourceLanguage\\\":\\\"en\\\",\\\"targetLanguage\\\":\\\"zh-Hans\\\","
        "\\\"translations\\\":[{\\\"id\\\":\\\"test\\\",\\\"text\\\":\\\"\\u4f60\\u597d\\\"}]}\"}}]}";
    TranslationResult probeRes;
    auto probeOp = engine.TestConnection([&](TranslationResult res) { probeRes = std::move(res); });
    if (!probeOp) return 310;
    probeOp->Join();
    if (transport->usedStream) return 311;
    const json probeSent = json::parse(transport->lastBody);
    if (probeSent.value("stream", true) != false) return 312;
    if (!probeRes.success) return 313;

    // Stream timeout must preserve partial text.
    transport->finalResponse = {};
    transport->finalResponse.statusCode = 200;
    transport->finalResponse.error = L"Streaming generation idle timeout.";
    transport->streamChunks = {
        "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Halfway\"}}]}\n\n",
    };
    TranslationResult timeoutRes;
    auto timeoutOp = engine.TranslateStreaming(req, {}, [&](TranslationResult res) { timeoutRes = std::move(res); });
    if (!timeoutOp) return 314;
    timeoutOp->Join();
    if (timeoutRes.success || timeoutRes.code != ErrorCode::Timeout) return 315;
    if (timeoutRes.partialText != L"Halfway") return 316;

    return 0;
}

int TestLoopbackWinHttpStreamingContract() {
    WSADATA wsa = {};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 400;

    auto runServer = [](std::function<void(SOCKET)> handler) -> std::pair<unsigned short, std::thread> {
        SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr = {};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
        int len = sizeof(addr);
        getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &len);
        const unsigned short port = ntohs(addr.sin_port);
        listen(listenSock, 1);
        std::thread serverThread([listenSock, handler = std::move(handler)]() {
            SOCKET client = accept(listenSock, nullptr, nullptr);
            if (client != INVALID_SOCKET) {
                char reqBuf[4096];
                recv(client, reqBuf, sizeof(reqBuf), 0);
                handler(client);
                closesocket(client);
            }
            closesocket(listenSock);
        });
        return {port, std::move(serverThread)};
    };

    // 1. Multi-chunk live WinHTTP SSE stream + activity keep-alive across heartbeats.
    {
        auto [port, server] = runServer([](SOCKET client) {
            const char* hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            send(client, hdr, static_cast<int>(strlen(hdr)), 0);
            const char* c1 = "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Alpha \"}}]}\n\n";
            send(client, c1, static_cast<int>(strlen(c1)), 0);
            Sleep(120);
            const char* hb = ": heartbeat\n\n";
            send(client, hb, static_cast<int>(strlen(hb)), 0);
            Sleep(120);
            const char* c2 = "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Beta\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
            send(client, c2, static_cast<int>(strlen(c2)), 0);
        });

        TranslationSseParser parser;
        int chunkEvents = 0;
        HttpRequestOptions opts;
        opts.timeoutMs = 5000;
        opts.receiveTimeoutMs = 5000;
        opts.firstByteTimeoutMs = 2000;
        opts.idleTimeoutMs = 300; // Heartbeat at 120ms keeps this alive past 240ms.
        HttpResponse doneResp;
        auto op = AsyncHttpRequest::StartPostStream(
            L"http://127.0.0.1:" + std::to_wstring(port) + L"/v1/chat/completions",
            "{}",
            {L"Content-Type: application/json", L"Accept: text/event-stream"},
            opts,
            {},
            [&](std::string_view chunk) {
                ++chunkEvents;
                return parser.Feed(chunk);
            },
            [&](HttpResponse r) { doneResp = std::move(r); });
        op->Join();
        server.join();

        const auto outcome = parser.Finish();
        if (!doneResp.error.empty() || doneResp.statusCode != 200) {
            WSACleanup();
            return 401;
        }
        if (!outcome.success || outcome.textUtf8 != "Alpha Beta" || chunkEvents < 2) {
            std::cerr << "diag402 success=" << outcome.success
                      << " code=" << static_cast<int>(outcome.code)
                      << " text=[" << outcome.textUtf8 << "]"
                      << " chunks=" << chunkEvents << "\n";
            WSACleanup();
            return 402;
        }
    }

    // 2. Idle timeout fires when stream stalls mid-generation, keeping received prefix.
    {
        std::atomic<bool> releaseServer{false};
        auto [port, server] = runServer([&](SOCKET client) {
            const char* hdr =
                "HTTP/1.1 200 OK\r\n"
                "Content-Type: text/event-stream\r\n"
                "Connection: close\r\n\r\n";
            send(client, hdr, static_cast<int>(strlen(hdr)), 0);
            const char* c1 = "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Stalled\"}}]}\n\n";
            send(client, c1, static_cast<int>(strlen(c1)), 0);
            for (int i = 0; i < 40 && !releaseServer.load(); ++i) Sleep(50);
        });

        TranslationSseParser parser;
        HttpRequestOptions opts;
        opts.timeoutMs = 5000;
        opts.receiveTimeoutMs = 5000;
        opts.firstByteTimeoutMs = 2000;
        opts.idleTimeoutMs = 200;
        HttpResponse doneResp;
        auto op = AsyncHttpRequest::StartPostStream(
            L"http://127.0.0.1:" + std::to_wstring(port) + L"/v1/chat/completions",
            "{}",
            {L"Content-Type: application/json", L"Accept: text/event-stream"},
            opts,
            {},
            [&](std::string_view chunk) { return parser.Feed(chunk); },
            [&](HttpResponse r) { doneResp = std::move(r); });
        op->Join();
        releaseServer.store(true);
        server.join();

        if (doneResp.error.find(L"timeout") == std::wstring::npos) {
            WSACleanup();
            return 410;
        }
        if (parser.AccumulatedTextUtf8() != "Stalled") {
            WSACleanup();
            return 411;
        }
    }

    WSACleanup();
    return 0;
}

int TestSourcePreprocessorContract() {
    // 1. PDF/OCR newline flattening (preserves paragraph breaks, rejoins hyphens, CJK without extra spaces).
    {
        SourcePreprocessOptions opts;
        opts.flattenNewlines = true;
        const std::wstring pdf = L"This is a trans-\nlation test.\n\nSecond\nparagraph.";
        if (PreprocessTranslationSource(pdf, opts) != L"This is a translation test.\n\nSecond paragraph.") {
            return 501;
        }
        const std::wstring zh = L"\u4E2D\u6587\u7B2C\u4E00\u884C\n\u7B2C\u4E8C\u884C";
        if (PreprocessTranslationSource(zh, opts) != L"\u4E2D\u6587\u7B2C\u4E00\u884C\u7B2C\u4E8C\u884C") {
            return 502;
        }
    }

    // 2. Code comment stripping protects URLs, strings, C directives, and strips // and /* */.
    {
        SourcePreprocessOptions opts;
        opts.stripCodeComments = true;
        const std::wstring code =
            L"#include <string>\n"
            L"const char* url = \"https://example.com//not-a-comment\"; // fetch endpoint\n"
            L"/*\n * Doc comment line\n */";
        const std::wstring out = PreprocessTranslationSource(code, opts);
        if (out.find(L"#include <string>") == std::wstring::npos) return 510;
        if (out.find(L"\"https://example.com//not-a-comment\"") == std::wstring::npos) return 511;
        if (out.find(L"fetch endpoint") == std::wstring::npos || out.find(L"// fetch") != std::wstring::npos) {
            return 512;
        }
        if (out.find(L"Doc comment line") == std::wstring::npos || out.find(L"/*") != std::wstring::npos) {
            return 513;
        }
    }

    // 3. Markdown stripping removes wrappers while preserving snake_case identifiers.
    {
        SourcePreprocessOptions opts;
        opts.stripMarkdown = true;
        const std::wstring md = L"## **Hello** _world_\n- [x] Call `get_user_info` at [docs](https://example.com)";
        const std::wstring out = PreprocessTranslationSource(md, opts);
        if (out != L"Hello world\nCall get_user_info at docs") return 520;
    }

    // 4. Identifier splitting breaks camelCase / acronyms / snake_case / kebab-case without breaking URLs.
    {
        SourcePreprocessOptions opts;
        opts.splitIdentifiers = true;
        if (PreprocessTranslationSource(L"HTTPServerConfig", opts) != L"HTTP Server Config") return 530;
        if (PreprocessTranslationSource(L"get_user_info2", opts) != L"get user info 2") return 531;
        if (PreprocessTranslationSource(L"https://example.com/get_user", opts) != L"https://example.com/get_user") {
            return 532;
        }
    }

    return 0;
}

int TestNamingFormatterContract() {
    const auto words = SplitIdentifierWords(L"HTTPServer user_id 2");
    if (words.size() != 5) return 601;
    if (FormatNamingStyle(words, NamingStyle::LowerCamel) != L"httpServerUserId2") return 602;
    if (FormatNamingStyle(words, NamingStyle::UpperCamel) != L"HttpServerUserId2") return 603;
    if (FormatNamingStyle(words, NamingStyle::Snake) != L"http_server_user_id_2") return 604;
    if (FormatNamingStyle(words, NamingStyle::Constant) != L"HTTP_SERVER_USER_ID_2") return 605;
    if (FormatNamingStyle(words, NamingStyle::Kebab) != L"http-server-user-id-2") return 606;

    if (!CanOfferNamingChips(L"get user info", L"en")) return 610;
    if (CanOfferNamingChips(L"get user info", L"zh-Hans")) return 611;
    if (CanOfferNamingChips(L"line1\nline2", L"en")) return 612;
    if (CanOfferNamingChips(L"\u4E2D\u6587", L"en")) return 613;
    if (CanOfferNamingChips(L"one two three four five six seven eight nine", L"en")) return 614;
    return 0;
}

int TestNativeSelectionIdentity() {
    selection::NativeSelectionRange edit;
    std::wstring text = L"测试 测试";
    if (!edit.FinishEditorRange(text, true, text) || edit.start != 0 || edit.end != 5) return 751;
    edit.start = 3;
    text = L"测试";
    if (!edit.FinishEditorRange(L"测试 测试", true, text) || edit.end != 5) return 752;
    if (edit.FinishEditorRange(L"测试 不同", false, text) ||
        edit.FinishEditorRange(L"测试 不同", true, text) ||
        edit.FinishEditorRange(L"测试 测试!", true, text)) return 753;
    text.clear();
    if (edit.FinishEditorRange(L"测试 测试", true, text) ||
        !edit.FinishEditorRange(L"测试 测试", false, text) || text != L"测试") return 754;

    // Exercise the scalar-only Scintilla contract without opening a user's file.
    struct Editor {
        std::string bytes = "\xe6\xb5\x8b\xe8\xaf\x95 \xe6\xb5\x8b\xe8\xaf\x95";
        int doc = 17, start = 7, length = 6, count = 1, readOnly = 0, mode = 0;
    } state;
    WNDCLASSW wc{};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"Scintilla";
    wc.lpfnWndProc = [](HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) -> LRESULT {
        auto* e = reinterpret_cast<Editor*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (e) {
            switch (msg) {
            case 2357: return e->doc;
            case 2143: return e->start;
            case 2145: return e->start + e->length;
            case 2570: return e->count;
            case 2140: return e->readOnly;
            case 2423: return e->mode;
            case 2581: case 2583: return 0;
            case 2137: return CP_UTF8;
            case 2007: return wp < e->bytes.size() ? static_cast<unsigned char>(e->bytes[wp]) : 0;
            }
        }
        return DefWindowProcW(hwnd, msg, wp, lp);
    };
    if (!RegisterClassW(&wc)) return 755;
    const HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", WS_POPUP, 0, 0, 1, 1,
                                      nullptr, nullptr, wc.hInstance, nullptr);
    if (!hwnd) return 756;
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&state));
    selection::SelectionReplacementTarget target{hwnd, hwnd, GetCurrentProcessId(), text, text, {},
        std::make_shared<selection::NativeSelectionRange>(selection::NativeSelectionRange{{}, 7, 13, 17})};
    const auto matches = [&] { return selection::VerifyScintillaSelection(target, {}); };
    bool ok = matches();
    for (int* field : {&state.doc, &state.start, &state.count, &state.readOnly, &state.mode}) {
        const int before = *field;
        *field = field == &state.start ? 0 : before + 1;
        ok = ok && !matches();
        *field = before;
    }
    state.bytes.back() = static_cast<char>(0x96);
    ok = ok && !matches();
    state.length = 8193;
    state.bytes.assign(state.start + state.length, 'a');
    target.originalSelectionText.assign(state.length, L'a');
    target.nativeRange = std::make_shared<selection::NativeSelectionRange>(
        selection::NativeSelectionRange{{}, 7, 8200, 17});
    ok = ok && matches();
    state.length = 40000;
    state.bytes.assign(state.start + state.length, 'a');
    target.originalSelectionText.assign(state.length, L'a');
    target.nativeRange = std::make_shared<selection::NativeSelectionRange>(
        selection::NativeSelectionRange{{}, 7, 40007, 17});
    ok = ok && !matches();
    DestroyWindow(hwnd);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return ok ? 0 : 757;
}

int TestMinimalOverlayAndReplacementContract() {
    if (const int status = TestNativeSelectionIdentity()) return status;
    // 1. Placement below anchor, flipping above near bottom edge, and clamping on negative-coordinate monitor.
    {
        const RECT negMonitor{-1920, 0, 0, 1080};
        const RECT anchorNearTop{-1800, 100, -1700, 124};
        const RECT below = ComputeMinimalOverlayRect(negMonitor, anchorNearTop, 300, 120, 8);
        if (below.left != -1800 || below.top != 132 || below.right != -1500 || below.bottom != 252) return 701;

        const RECT anchorNearBottom{-200, 1010, -50, 1040};
        const RECT flipped = ComputeMinimalOverlayRect(negMonitor, anchorNearBottom, 300, 120, 8);
        if (flipped.bottom > anchorNearBottom.top || flipped.right > negMonitor.right || flipped.left < negMonitor.left) {
            return 702;
        }
    }

    // 2. Replacement target validation rejects pinned window, edited source, and dead HWND.
    {
        HWND dummy = CreateWindowExW(0, L"STATIC", L"dummy", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, nullptr, nullptr);
        if (!dummy) return 710;
        selection::SelectionReplacementTarget target;
        target.topLevelWindow = dummy;
        target.focusWindow = dummy;
        target.processId = GetCurrentProcessId();
        target.originalSourceText = L"Hello";
        if (selection::CanApplySelectionReplacement(target, L"Hello", false)) return 715;
        target.originalSelectionText = L"Hello";
        if (selection::CanApplySelectionReplacement(target, L"Hello", false)) return 718;
        target.nativeRange = std::make_shared<selection::NativeSelectionRange>(
            selection::NativeSelectionRange{{1}, 0, 5});
        HWND other = CreateWindowExW(0, L"STATIC", L"other", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr, nullptr, nullptr);
        if (!other) return 716;
        target.focusWindow = other;
        if (selection::CanApplySelectionReplacement(target, L"Hello", false)) return 717;
        DestroyWindow(other);
        target.focusWindow = dummy;

        if (!selection::CanApplySelectionReplacement(target, L"Hello", false)) {
            DestroyWindow(dummy);
            return 711;
        }
        if (selection::CanApplySelectionReplacement(target, L"Hello edited", false)) {
            DestroyWindow(dummy);
            return 712;
        }
        if (selection::CanApplySelectionReplacement(target, L"Hello", true)) {
            DestroyWindow(dummy);
            return 713;
        }
        DestroyWindow(dummy);
        if (selection::CanApplySelectionReplacement(target, L"Hello", false)) return 714;
    }

    // 3. Minimal overlay manager supports coexisting windows and caps at kMaxCoexistingOverlays.
    {
        struct InstantFakeEngine final : public ITranslationEngine {
            std::vector<std::wstring> sent;
            size_t calls = 0;
            bool duplicate = false;
            bool wrongId = false;
            bool streaming = false;
            size_t streamed = 0;
            std::wstring target;
            bool SupportsStreaming() const override { return streaming; }
            std::shared_ptr<AsyncHttpRequest> TranslateStreaming(
                const TranslationRequest& req, ProgressCallback progress, Callback cb) override {
                ++streamed;
                progress(req.requestId, L"partial");
                return Translate(req, std::move(cb));
            }
            std::shared_ptr<AsyncHttpRequest> Translate(const TranslationRequest& req, Callback cb) override {
                TranslationResult res;
                res.success = true;
                res.requestId = req.requestId;
                ++calls;
                target = req.targetLanguage;
                for (const auto& segment : req.segments) {
                    sent.push_back(segment.text);
                    res.translations.push_back({wrongId ? L"wrong" : segment.id, L"Translated: " + segment.text});
                }
                if (duplicate) InvokeTranslationCallbackSafely(cb, res);
                InvokeTranslationCallbackSafely(cb, std::move(res));
                return {};
            }
            std::shared_ptr<AsyncHttpRequest> TestConnection(Callback cb) override {
                InvokeTranslationCallbackSafely(cb, TranslationResult{true});
                return {};
            }
            std::wstring Name() const override { return L"Fake"; }
        };
        MinimalTranslationOverlayManager mgr;
        TranslationSettings settings;
        settings.enabled = true;
        settings.streamingEnabled = false;
        auto fake = std::make_shared<InstantFakeEngine>();
        const TranslationLaunchContext context{TranslationSourceMode::SelectedText, {100, 100, 150, 120}};
        for (size_t i = 0; i < MinimalTranslationOverlayManager::kMaxCoexistingOverlays + 2; ++i) {
            HWND h = mgr.ShowTranslation(L"Line " + std::to_wstring(i), context, settings, {}, fake);
            if (!h || !IsWindow(h)) return 720;
        }
        if (mgr.ActiveCount() != MinimalTranslationOverlayManager::kMaxCoexistingOverlays) return 721;
        mgr.CloseAll();
        if (mgr.ActiveCount() != 0) return 722;

        // 4. Zero-button gestures: double-click hands over completed text & closes; right-click closes.
        MinimalOverlayHandover receivedHandover;
        bool expanded = false;
        HWND h1 = mgr.ShowTranslation(
            L"Hello", context, settings,
            [&](const MinimalOverlayHandover& ho) {
                expanded = true;
                receivedHandover = ho;
            },
            fake);
        if (!h1 || !IsWindow(h1)) return 723;
        const auto ctrlClick = [](HWND h) {
            SendMessageW(h, WM_LBUTTONDOWN, MK_LBUTTON | MK_CONTROL, MAKELPARAM(12, 12));
            SendMessageW(h, WM_LBUTTONUP, MK_CONTROL, MAKELPARAM(12, 12));
        };
        const DWORD clipboardBefore = GetClipboardSequenceNumber();
        ctrlClick(h1); // Still pending. Never queue a replacement for a future result.
        MSG msg = {};
        while (PeekMessageW(&msg, h1, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        // An ordinary page selection has no editable identity. Ctrl+click must
        // cancel even an already queued copy timer without expanding or closing.
        SendMessageW(h1, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(12, 12));
        SendMessageW(h1, WM_LBUTTONUP, 0, MAKELPARAM(12, 12));
        ctrlClick(h1);
        SendMessageW(h1, WM_TIMER, 1, 0);
        SendMessageW(h1, WM_LBUTTONDBLCLK, MK_LBUTTON | MK_CONTROL, MAKELPARAM(12, 12));
        if (expanded || !IsWindow(h1) || GetClipboardSequenceNumber() != clipboardBefore) return 737;
        SendMessageW(h1, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(12, 12));
        if (!expanded || !receivedHandover.hasCompletedTranslation ||
            receivedHandover.translatedText != L"Translated: Hello" ||
            mgr.ActiveCount() != 0) {
            return 724;
        }

        auto expandResult = [&](const std::wstring& source, const std::wstring& expected) {
            fake->sent.clear();
            fake->calls = fake->streamed = 0;
            receivedHandover = {};
            HWND overlay = mgr.ShowTranslation(source, context, settings,
                [&](const MinimalOverlayHandover& ho) { receivedHandover = ho; }, fake);
            if (!overlay) return false;
            while (PeekMessageW(&msg, overlay, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            SendMessageW(overlay, WM_LBUTTONDBLCLK, MK_LBUTTON, MAKELPARAM(12, 12));
            return receivedHandover.hasCompletedTranslation &&
                receivedHandover.sourceText == source && receivedHandover.translatedText == expected;
        };
        const std::wstring local = L"https://example.org/report?q=private\r\nC:\\work\\report.pdf";
        if (!expandResult(local, local) || !fake->sent.empty()) return 727;
        if (!expandResult(L"First line\nSecond line\r\n" + local + L"\n\nLast line",
                          L"Translated: First line\nSecond line\r\n" + local + L"\n\nTranslated: Last line") ||
            fake->sent != std::vector<std::wstring>{L"First line\nSecond line", L"Last line"}) return 728;

        if (fake->calls != 1) return 729;
        for (const auto& text : {std::wstring(L"Привет мир"), std::wstring(L"مرحبا بالعالم"),
                                 std::wstring(L"Καλημέρα κόσμε"), std::wstring(L"नमस्ते दुनिया")}) {
            if (!expandResult(text, L"Translated: " + text) || fake->sent != std::vector{text}) return 730;
        }

        settings.preprocessFlattenNewlines = true;
        settings.preprocessStripMarkdown = true;
        settings.preprocessStripCodeComments = true;
        settings.preprocessSplitIdentifiers = true;
        const std::wstring protectedLines = L"\r\n  https://example.org/private?q=hidden#part  \r\n\tC:\\work\\my_report.pdf\r\n";
        if (!expandResult(L"请点击\n链接" + protectedLines + L"谢谢",
                          L"Translated: 请点击链接" + protectedLines + L"Translated: 谢谢") ||
            fake->sent != std::vector<std::wstring>{L"请点击链接", L"谢谢"} || fake->target != L"en") return 731;
        settings = TranslationSettings{};
        settings.enabled = true;
        fake->streaming = true;
        fake->duplicate = true;
        std::wstring subtitles, translated;
        for (int i = 0; i < 150; ++i) {
            auto stamp = std::to_wstring(i + 10) + L"\n00:00:01,000 --> 00:00:02,000\n";
            subtitles += stamp + L"This is the next line.\n\n";
            translated += stamp + L"Translated: This is the next line.\n\n";
        }
        if (!expandResult(subtitles, translated) || fake->calls != 3 ||
            fake->sent.size() != 150 || fake->streamed) return 732;
        const auto* single = FindTranslationProviderPreset(L"deeplx-custom");
        if (!single) return 733;
        settings.providerProfiles = {CreateTranslationProviderProfile(*single, settings.activeProviderId)};
        std::wstring input, output;
        for (int i = 0; i < 8; ++i) {
            input += L"Hello\n42\n";
            output += L"Translated: Hello\n42\n";
        }
        if (!expandResult(input, output) || fake->calls != 8 || fake->streamed != 8) return 734;
        if (expandResult(input + L"More", L"") || receivedHandover.hasCompletedTranslation ||
            receivedHandover.error.empty() || fake->calls != 0) return 735;
        fake->wrongId = true;
        if (expandResult(L"Hello", L"") || receivedHandover.hasCompletedTranslation || fake->calls != 1) return 736;
        fake->wrongId = fake->duplicate = false;
        HWND h2 = mgr.ShowTranslation(L"Bye", context, settings, {}, fake);
        if (!h2 || !IsWindow(h2)) return 725;
        SendMessageW(h2, WM_RBUTTONDOWN, MK_RBUTTON, MAKELPARAM(12, 12));
        SendMessageW(h2, WM_RBUTTONUP, 0, MAKELPARAM(12, 12));
        if (mgr.ActiveCount() != 0) return 726;
    }

    return 0;
}

int TestOfflineDictionaryAndLocalGatewayContract() {
    // 1. Offline dictionary lookup, POS formatting, and idle memory eviction.
    {
        OfflineDictionaryStore store(150); // 150ms idle eviction for deterministic test.
        const std::string csv =
            "# ECDICT sample\n"
            "ephemeral,ɪ'femərəl,\"adj. 短暂的，转瞬即逝的\nn. 短生植物\"\n"
            "hello,hə'ləʊ,int. 你好\n";
        if (!store.LoadFromCsvUtf8(csv)) return 801;
        if (!store.IsLoaded() || store.EntryCount() != 2) return 802;

        const auto hit = store.Lookup(L"Ephemeral");
        if (!hit.has_value()) return 803;
        if (hit->word != L"ephemeral" || hit->definitions.size() != 2) return 804;
        if (hit->definitions[0].label != L"adj.") return 805;
        const std::wstring md = hit->FormatAsMarkdown();
        if (md.find(L"### ephemeral") == std::wstring::npos ||
            md.find(L"**adj.**") == std::wstring::npos) {
            return 806;
        }
        if (store.Lookup(L"notaword").has_value()) return 807;
        if (IsSingleEnglishWordCandidate(L"two words")) return 808;

        // Wait past 150ms idle deadline and verify automatic memory release.
        for (int i = 0; i < 20 && store.IsLoaded(); ++i) Sleep(40);
        if (store.IsLoaded() || store.EntryCount() != 0) return 809;
    }

    // 2. Local gateway auto-discovery: Magpie `/api/hello` + `/v1/models` with reasoning_levels,
    //    and strict rejection of HTTP 302 redirects.
    {
        WSADATA wsa = {};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return 820;

        auto startMockServer = [](std::function<void(SOCKET, const std::string&)> respond, int expectedReqs) {
            SOCKET listenSock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in addr = {};
            addr.sin_family = AF_INET;
            addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            addr.sin_port = 0;
            bind(listenSock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
            int len = sizeof(addr);
            getsockname(listenSock, reinterpret_cast<sockaddr*>(&addr), &len);
            const unsigned short port = ntohs(addr.sin_port);
            listen(listenSock, 4);
            std::thread t([listenSock, respond = std::move(respond), expectedReqs]() {
                for (int i = 0; i < expectedReqs; ++i) {
                    SOCKET client = accept(listenSock, nullptr, nullptr);
                    if (client == INVALID_SOCKET) break;
                    char buf[4096] = {};
                    const int n = recv(client, buf, sizeof(buf) - 1, 0);
                    respond(client, n > 0 ? std::string(buf, static_cast<size_t>(n)) : std::string{});
                    closesocket(client);
                }
                closesocket(listenSock);
            });
            return std::pair<unsigned short, std::thread>{port, std::move(t)};
        };

        auto [magpiePort, magpieThread] = startMockServer([](SOCKET c, const std::string& req) {
            if (req.find("GET /api/hello ") != std::string::npos) {
                const char* resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n{\"name\":\"magpie\"}";
                send(c, resp, static_cast<int>(strlen(resp)), 0);
            } else {
                const char* resp =
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
                    "{\"data\":[{\"id\":\"qwen-fast\",\"reasoning_levels\":[\"none\",\"low\"]},{\"id\":\"r1-think\",\"reasoning_levels\":[\"high\"]}]}";
                send(c, resp, static_cast<int>(strlen(resp)), 0);
            }
        }, 2);

        auto [redirectPort, redirectThread] = startMockServer([](SOCKET c, const std::string&) {
            const char* resp = "HTTP/1.1 302 Found\r\nLocation: http://example.invalid/\r\nConnection: close\r\n\r\n";
            send(c, resp, static_cast<int>(strlen(resp)), 0);
        }, 1);

        const auto found = DiscoverLocalLlmGateways({
            {LocalGatewayKind::Magpie, magpiePort},
            {LocalGatewayKind::OpenAICompatible, redirectPort},
        });
        magpieThread.join();
        redirectThread.join();
        WSACleanup();

        if (found.size() != 1) return 821;
        if (found[0].kind != LocalGatewayKind::Magpie || found[0].port != magpiePort) return 822;
        if (found[0].models.size() != 2 || found[0].models[0] != L"qwen-fast") return 823;
        if (found[0].modelsSupportingNoReasoning.size() != 1 ||
            found[0].modelsSupportingNoReasoning[0] != L"qwen-fast") {
            return 824;
        }
    }

    // 3. New presets exist in catalog and pass profile validation, and all new
    //    TranslationSettings fields round-trip cleanly through JSON codec.
    {
        if (!FindTranslationProviderPreset(L"offline-dictionary")) return 830;
        if (!FindTranslationProviderPreset(L"youdao-web-community")) return 831;

        TranslationSettings s;
        s.streamingEnabled = false;
        s.preprocessFlattenNewlines = true;
        s.preprocessSplitIdentifiers = true;
        s.preprocessStripCodeComments = true;
        s.preprocessStripMarkdown = true;
        s.showNamingChips = false;
        s.minimalOverlayMode = true;
        s.minimalOverlayAutoHideOnBlur = true;
        s.offlineDictionaryQuickLookup = false;
        const std::wstring serialized = SerializeTranslationSection(s);
        TranslationSettings decoded;
        std::wstring err;
        if (!ParseTranslationSection(serialized, decoded, &err)) return 832;
        if (decoded.streamingEnabled != false ||
            decoded.preprocessFlattenNewlines != true ||
            decoded.preprocessSplitIdentifiers != true ||
            decoded.preprocessStripCodeComments != true ||
            decoded.preprocessStripMarkdown != true ||
            decoded.showNamingChips != false ||
            decoded.minimalOverlayMode != true ||
            decoded.minimalOverlayAutoHideOnBlur != true ||
            decoded.offlineDictionaryQuickLookup != false) {
            return 833;
        }

        // 4. CommitSettingsPatch must merge, persist, and update shared settings for all 9 new bools.
        wchar_t tempRoot[MAX_PATH] = {};
        if (!GetTempPathW(MAX_PATH, tempRoot)) return 834;
        const std::wstring tempDir = std::wstring(tempRoot) + L"zencrop_enh_commit_" +
            std::to_wstring(GetCurrentProcessId()) + L"_" + std::to_wstring(GetTickCount64());
        if (!CreateDirectoryW(tempDir.c_str(), nullptr)) return 835;
        struct EnvRestore {
            std::wstring prevDataDir;
            bool hadPrev = false;
            std::wstring dir;
            ~EnvRestore() {
                SetEnvironmentVariableW(L"ZENCROP_DATA_DIR", hadPrev ? prevDataDir.c_str() : nullptr);
                DeleteFileW((dir + L"\\settings.json").c_str());
                RemoveDirectoryW(dir.c_str());
            }
        } envRestore;
        envRestore.dir = tempDir;
        wchar_t prevBuf[MAX_PATH * 2] = {};
        const DWORD prevLen = GetEnvironmentVariableW(L"ZENCROP_DATA_DIR", prevBuf, static_cast<DWORD>(std::size(prevBuf)));
        if (prevLen > 0 && prevLen < std::size(prevBuf)) {
            envRestore.hadPrev = true;
            envRestore.prevDataDir.assign(prevBuf, prevLen);
        }
        SetEnvironmentVariableW(L"ZENCROP_DATA_DIR", tempDir.c_str());

        // Fresh-install check: UpdateMinimalOverlayFontDip & UpdateMinimalOverlayMode
        // must materialize a valid schema-8 translation section with enabled=true and
        // preserve default built-in providers (never falling into legacy v1 DeepSeek).
        UpdateMinimalOverlayFontDip(19);
        {
            const TranslationSettings f1 = LoadTranslationSettings();
            if (f1.minimalOverlayFontDip != 19 || !f1.enabled ||
                f1.activeProviderId != kDefaultTranslationProviderId) {
                return 8351;
            }
        }
        DeleteFileW((tempDir + L"\\settings.json").c_str());
        if (!UpdateMinimalOverlayMode(true)) return 8352;
        {
            const TranslationSettings f2 = LoadTranslationSettings();
            if (!f2.minimalOverlayMode || !f2.enabled ||
                f2.activeProviderId != kDefaultTranslationProviderId) {
                return 8353;
            }
        }
        // Unsupported future schema guard: must refuse mutation without clobbering.
        {
            const std::wstring futurePath = tempDir + L"\\settings.json";
            HANDLE hf = CreateFileW(futurePath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (hf != INVALID_HANDLE_VALUE) {
                const char* futureJson = "{\n  \"translation\": { \"schemaVersion\": 99, \"enabled\": true }\n}\n";
                DWORD written = 0;
                WriteFile(hf, futureJson, static_cast<DWORD>(strlen(futureJson)), &written, nullptr);
                CloseHandle(hf);
            }
            std::wstring schemaErr;
            if (UpdateMinimalOverlayMode(false, &schemaErr)) return 8354;
        }
        DeleteFileW((tempDir + L"\\settings.json").c_str());

        SettingsDraft draft;
        draft.baseline.translation = TranslationSettings{};
        draft.baseline.translation.enabled = true;
        s.enabled = true;
        s.activeProviderId = kIndexTranslateProviderId;
        draft.pending.translation = s;
        SettingsDraft updated;
        const SettingsCommitResult commit = CommitSettingsPatch(draft, &updated);
        if (commit.status != SettingsCommitStatus::Success) return 836;
        const TranslationSettings reloaded = LoadTranslationSettings();
        if (!reloaded.enabled ||
            reloaded.activeProviderId != kIndexTranslateProviderId ||
            reloaded.streamingEnabled != false ||
            reloaded.preprocessFlattenNewlines != true ||
            reloaded.preprocessSplitIdentifiers != true ||
            reloaded.preprocessStripCodeComments != true ||
            reloaded.preprocessStripMarkdown != true ||
            reloaded.showNamingChips != false ||
            reloaded.minimalOverlayMode != true ||
            reloaded.minimalOverlayAutoHideOnBlur != true ||
            reloaded.offlineDictionaryQuickLookup != false) {
            return 837;
        }
        if (updated.pending.translation.minimalOverlayMode != true ||
            updated.pending.translation.preprocessFlattenNewlines != true ||
            updated.pending.translation.preprocessStripMarkdown != true) {
            return 838;
        }
        UpdateMinimalOverlayFontDip(18);
        if (LoadTranslationSettings().minimalOverlayFontDip != 18) return 839;
    }

    // 5. Multi-protocol streaming parser: OpenAI Responses SSE, Gemini SSE, Ollama NDJSON.
    {
        std::vector<std::string> respProgress;
        TranslationSseParser respParser(
            [&](std::string_view text) { respProgress.emplace_back(text); },
            {}, StreamWireProtocol::OpenAIResponsesSse);
        respParser.Feed(
            "event: response.output_text.delta\n"
            "data: {\"type\":\"response.output_text.delta\",\"delta\":\"\xE4\xBD\xA0\"}\n\n"
            "data: {\"type\":\"response.output_text.delta\",\"delta\":\"\xE5\xA5\xBD\"}\n\n"
            "data: {\"type\":\"response.completed\",\"response\":{\"model\":\"gpt-5.4-mini\"}}\n\n");
        const auto respOut = respParser.Finish();
        if (!respOut.success || respOut.textUtf8 != "\xE4\xBD\xA0\xE5\xA5\xBD" ||
            respOut.modelUtf8 != "gpt-5.4-mini" || respProgress.size() != 2) {
            return 840;
        }

        TranslationSseParser geminiParser({}, {}, StreamWireProtocol::GeminiSse);
        geminiParser.Feed(
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"thought\":true,\"text\":\"internal\"},{\"text\":\"Hello \"}]}}],\"modelVersion\":\"gemini-3.8-flash\"}\n\n"
            "data: {\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"world\"}]},\"finishReason\":\"STOP\"}]}\n\n");
        const auto geminiOut = geminiParser.Finish();
        if (!geminiOut.success || geminiOut.textUtf8 != "Hello world" ||
            geminiOut.modelUtf8 != "gemini-3.8-flash") {
            return 841;
        }

        TranslationSseParser ollamaParser({}, {}, StreamWireProtocol::OllamaNdjson);
        ollamaParser.Feed(
            "{\"model\":\"qwen3:8b\",\"message\":{\"role\":\"assistant\",\"thinking\":\"...\",\"content\":\"\xE6\xB5\x8B\"},\"done\":false}\n"
            "{\"model\":\"qwen3:8b\",\"message\":{\"role\":\"assistant\",\"content\":\"\xE8\xAF\x95\"},\"done\":true,\"done_reason\":\"stop\"}\n");
        const auto ollamaOut = ollamaParser.Finish();
        if (!ollamaOut.success || ollamaOut.textUtf8 != "\xE6\xB5\x8B\xE8\xAF\x95" ||
            ollamaOut.modelUtf8 != "qwen3:8b") {
            return 842;
        }
    }

    // 6. Bundled MIT ECDICT asset decompression and lookup resolved portably from CMake source root.
    {
        const std::wstring bundled = std::wstring(ZENCROP_TEST_REPO_ROOT) + L"/assets/dict/ecdict.csv.gz";
        if (GetFileAttributesW(bundled.c_str()) == INVALID_FILE_ATTRIBUTES) {
            return 843;
        }
        OfflineDictionaryStore bundledStore(0);
        bundledStore.SetDictionaryPath(bundled);
        std::atomic<int> hits = 0;
        {
            std::vector<std::jthread> lookups;
            for (int i = 0; i < 4; ++i) {
                lookups.emplace_back([&] {
                    if (bundledStore.Lookup(L"algorithm")) ++hits;
                });
            }
        }
        if (hits != 4 || bundledStore.EntryCount() < 40000) {
            return 844;
        }
    }

    return 0;
}

int TestAuditRegressionContract() {
    // 1. SSE parser: UTF-8 BOM, explicit null fields, event:error, Responses refusal, Gemini blockReason.
    {
        TranslationSseParser bomParser;
        bomParser.Feed("\xEF\xBB");
        bomParser.Feed("\xBF" "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"OK\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n");
        const auto out = bomParser.Finish();
        if (!out.success || out.textUtf8 != "OK") return 901;

        TranslationSseParser errEvParser;
        errEvParser.Feed("event: error\ndata: {\"message\":\"rate limited\"}\n\n");
        const auto errOut = errEvParser.Finish();
        if (errOut.success || errOut.rawErrorBody.empty()) return 902;

        TranslationSseParser nullOllama({}, {}, StreamWireProtocol::OllamaNdjson);
        nullOllama.Feed("{\"model\":null,\"message\":{\"content\":\"Hi\"},\"done\":true,\"done_reason\":null}\n");
        const auto nullOut = nullOllama.Finish();
        if (!nullOut.success || nullOut.textUtf8 != "Hi") return 903;

        TranslationSseParser respRefusal({}, {}, StreamWireProtocol::OpenAIResponsesSse);
        respRefusal.Feed("data: {\"type\":\"response.completed\",\"response\":{\"output\":[{\"content\":[{\"type\":\"refusal\",\"refusal\":\"no\"}]}]}}\n\n");
        const auto refOut = respRefusal.Finish();
        if (refOut.success || refOut.code != ErrorCode::ContentContract) return 904;

        TranslationSseParser gemBlocked({}, {}, StreamWireProtocol::GeminiSse);
        gemBlocked.Feed("data: {\"promptFeedback\":{\"blockReason\":\"SAFETY\"}}\n\n");
        const auto gemOut = gemBlocked.Finish();
        if (gemOut.success || gemOut.code != ErrorCode::ContentContract) return 905;

        TranslationSseParser arrErr;
        arrErr.Feed("[{\"error\":{\"message\":\"bad key\"}}]");
        const auto arrOut = arrErr.Finish();
        if (arrOut.success || arrOut.rawErrorBody.empty()) return 906;
    }

    // 2. Source preprocessor: apostrophe, C++ raw string, indented numeric comment, prose #42,
    //    balanced Markdown link parens, inline triple-backtick code, UUID & CLI flag preservation.
    {
        SourcePreprocessOptions codeOpts;
        codeOpts.stripCodeComments = true;
        const std::wstring s1 = PreprocessTranslationSource(L"It's fine // comment\n    // 1. step\nSee issue #42", codeOpts);
        if (s1.find(L"//") != std::wstring::npos || s1.find(L"comment") == std::wstring::npos ||
            s1.find(L"1. step") == std::wstring::npos || s1.find(L"#42") == std::wstring::npos) {
            return 910;
        }
        const std::wstring sRaw = PreprocessTranslationSource(L"const char* p = R\"(a // b)\"; // real", codeOpts);
        if (sRaw.find(L"R\"(a // b)\"") == std::wstring::npos || sRaw.find(L"// real") != std::wstring::npos) {
            return 911;
        }

        SourcePreprocessOptions mdOpts;
        mdOpts.stripMarkdown = true;
        const std::wstring sLink = PreprocessTranslationSource(
            L"[C](https://en.wikipedia.org/wiki/C_(programming_language))", mdOpts);
        if (sLink != L"C") return 912;

        const std::wstring sInlineCode = PreprocessTranslationSource(
            L"Use ```foo``` and **bold**", mdOpts);
        if (sInlineCode != L"Use foo and bold") return 913;

        SourcePreprocessOptions idOpts;
        idOpts.splitIdentifiers = true;
        const std::wstring sPreserve = PreprocessTranslationSource(
            L"Pass --max-retry for Win32 UUID 550e8400-e29b-41d4-a716-446655440000", idOpts);
        if (sPreserve.find(L"--max-retry") == std::wstring::npos ||
            sPreserve.find(L"Win32") == std::wstring::npos ||
            sPreserve.find(L"550e8400-e29b-41d4-a716-446655440000") == std::wstring::npos) {
            return 914;
        }
    }

    // 3. Naming chips strictness and possessive handling.
    {
        const auto w = SplitIdentifierWords(L"user's profile");
        if (w.size() != 2 || FormatNamingStyle(w, NamingStyle::LowerCamel) != L"userProfile") return 920;
        if (CanOfferNamingChips(L"hello", L"en")) return 921;
        if (CanOfferNamingChips(L"https://example.com", L"en")) return 922;
        if (CanOfferNamingChips(L"3D model", L"en")) return 923;
        if (CanOfferNamingChips(L"Hello, world!", L"en")) return 924;
    }

    // 4. Minimal overlay keeps WS_EX_NOACTIVATE (zero focus steal), ignores unpaired
    //    RBUTTONUP, protects pinned overlays from Esc, and closes unpinned overlays on Esc.
    {
        struct FakeDoneEngine final : public ITranslationEngine {
            std::shared_ptr<AsyncHttpRequest> Translate(const TranslationRequest& req, Callback cb) override {
                TranslationResult r;
                r.success = true;
                r.translations.push_back({req.segments.front().id, L"Done"});
                InvokeTranslationCallbackSafely(cb, std::move(r));
                return {};
            }
            std::shared_ptr<AsyncHttpRequest> TestConnection(Callback cb) override {
                InvokeTranslationCallbackSafely(cb, TranslationResult{true});
                return {};
            }
            std::wstring Name() const override { return L"Fake"; }
        };
        MinimalTranslationOverlayManager mgr;
        TranslationSettings s;
        s.enabled = true;
        s.streamingEnabled = false;
        const TranslationLaunchContext context{TranslationSourceMode::SelectedText, {100, 100, 150, 120}};
        HWND h = mgr.ShowTranslation(L"Test", context, s, {}, std::make_shared<FakeDoneEngine>());
        if (!h || !IsWindow(h)) return 940;
        const LONG_PTR ex = GetWindowLongPtrW(h, GWL_EXSTYLE);
        if ((ex & WS_EX_NOACTIVATE) == 0) return 941;
        if (SendMessageW(h, WM_MOUSEACTIVATE, 0, MAKELPARAM(HTCLIENT, WM_LBUTTONDOWN)) != MA_NOACTIVATE) return 942;
        // Unpaired right-button-up must not close the overlay.
        SendMessageW(h, WM_RBUTTONUP, 0, 0);
        if (mgr.ActiveCount() != 1) return 943;
        // Paired middle-click pins the overlay; Esc must not close a pinned overlay.
        SendMessageW(h, WM_MBUTTONDOWN, 0, 0);
        SendMessageW(h, WM_MBUTTONUP, 0, 0);
        SendMessageW(h, WM_KEYDOWN, VK_ESCAPE, 0);
        if (mgr.ActiveCount() != 1) return 944;
        // Unpin via paired middle-click, then Esc closes cleanly.
        SendMessageW(h, WM_MBUTTONDOWN, 0, 0);
        SendMessageW(h, WM_MBUTTONUP, 0, 0);
        SendMessageW(h, WM_KEYDOWN, VK_ESCAPE, 0);
        if (mgr.ActiveCount() != 0) return 945;
    }

    // 5. OfflineDictionaryStore rejects corrupted gzip CRC32 and handles stray spaces after CSV closing quote.
    {
        OfflineDictionaryStore store(0);
        const uint8_t badGzip[24] = {0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0, 0, 0x03, 0x00, 0xDE, 0xAD, 0xBE, 0xEF, 1, 0, 0, 0};
        if (store.LoadFromGzipBytes(badGzip, sizeof(badGzip))) return 950;
        if (!store.LoadFromCsvUtf8("\"alpha\" ,a,\"n. first\"\n\"beta\",b,\"n. second\"\n")) return 951;
        if (!store.Lookup(L"alpha").has_value() || !store.Lookup(L"beta").has_value()) return 952;
    }

    // 6. Round-2 audit regressions: BOM mismatch non-duplication, Responses multi-part recovery,
    //    Gemini multi-chunk JSON array, flat/Ollama ProviderErrorDetail, local gateway non-anonymous
    //    error surfacing, HTML abort priority, throwing onProgress safety, preprocessor O(N)/URLs,
    //    and cooperative local gateway discovery cancellation.
    {
        // BOM mismatch inside same chunk & across chunks must not duplicate prefix bytes.
        {
            TranslationSseParser p1;
            p1.Feed("\xEF\xBC\x88not-bom\n"
                    "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"A\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n");
            const auto o1 = p1.Finish();
            if (!o1.success || o1.textUtf8 != "A") return 960;

            TranslationSseParser p2;
            p2.Feed("\xEF");
            p2.Feed("\xBBx\ndata: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"B\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n");
            const auto o2 = p2.Finish();
            if (!o2.success || o2.textUtf8 != "B") return 961;
        }

        // OpenAI Responses response.completed non-delta recovery must concatenate ALL output_text parts.
        {
            TranslationSseParser respMulti({}, {}, StreamWireProtocol::OpenAIResponsesSse);
            respMulti.Feed(
                "data: {\"type\":\"response.completed\",\"response\":{\"model\":\"gpt-4.1\","
                "\"output\":[{\"content\":[{\"type\":\"output_text\",\"text\":\"Part1 \"},"
                "{\"type\":\"output_text\",\"text\":\"Part2\"}]}]}}\n\n");
            const auto out = respMulti.Finish();
            if (!out.success || out.textUtf8 != "Part1 Part2") return 962;
        }

        // Gemini multi-element JSON array response must concatenate all chunks.
        {
            TranslationSseParser gemArr({}, {}, StreamWireProtocol::GeminiSse);
            gemArr.Feed(
                "[{\"modelVersion\":\"gemini-2.5-flash\",\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"Foo \"}]}}]},"
                "{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"Bar\"}]},\"finishReason\":\"STOP\"}]}]");
            const auto out = gemArr.Finish();
            if (!out.success || out.textUtf8 != "Foo Bar" || out.modelUtf8 != "gemini-2.5-flash") return 963;
        }

        // ProviderErrorDetail handles Ollama string `"error"` and flat error JSON.
        {
            HttpResponse r1;
            r1.contentType = L"application/json";
            r1.body = "{\"error\":\"model 'foo' not found\"}";
            if (ProviderErrorDetail(r1).find(L"model 'foo' not found") == std::wstring::npos) return 964;

            HttpResponse r2;
            r2.contentType = L"application/json";
            r2.body = "{\"type\":\"error\",\"code\":\"bad_req\",\"message\":\"flat responses error\"}";
            if (ProviderErrorDetail(r2).find(L"flat responses error") == std::wstring::npos) return 965;

            HttpResponse r3;
            r3.contentType = L"application/json";
            r3.body = "{\"code\":20015,\"message\":\"flat siliconflow error\"}";
            if (ProviderErrorDetail(r3).find(L"flat siliconflow error") == std::wstring::npos) return 966;
        }

        // Ollama (authMode=None) must NOT suppress server error details or OpenAI error classification.
        {
            TranslationSettings ollamaSettings;
            ollamaSettings.enabled = true;
            ollamaSettings.streamingEnabled = false;
            const auto* ollamaPreset = FindTranslationProviderPreset(L"ollama");
            if (!ollamaPreset) return 967;
            auto ollamaProf = CreateTranslationProviderProfile(*ollamaPreset, L"test.ollama");
            ollamaProf.enabled = true;
            ollamaProf.model = L"missing-model";
            ollamaSettings.providerProfiles.push_back(ollamaProf);
            ollamaSettings.activeProviderId = ollamaProf.id;

            auto transport = std::make_shared<FakeStreamTransport>();
            transport->finalResponse.statusCode = 404;
            transport->finalResponse.contentType = L"application/json";
            transport->finalResponse.body = "{\"error\":\"model 'missing-model' not found\"}";
            OpenAICompatibleTranslationEngine eng(ollamaSettings, transport, std::make_shared<FakeCredProvider>());
            TranslationRequest req;
            req.requestId = L"ollama-err";
            req.sourceLanguage = L"en";
            req.targetLanguage = L"zh-Hans";
            req.segments.push_back({L"s1", L"hello"});
            TranslationResult res;
            auto op = eng.Translate(req, [&](TranslationResult r) { res = std::move(r); });
            if (op) op->Join();
            if (res.success || res.error.find(L"missing-model") == std::wstring::npos) return 968;
        }

        // Streaming HTML rejection aborts body read & beats non-cancel transport errors;
        // throwing onProgress must not drop terminal callback.
        {
            TranslationSettings idxSettings;
            idxSettings.enabled = true;
            idxSettings.streamingEnabled = true;
            idxSettings.activeProviderId = kIndexTranslateProviderId;

            auto htmlTransport = std::make_shared<FakeStreamTransport>();
            htmlTransport->finalResponse.statusCode = 200;
            htmlTransport->finalResponse.contentType = L"text/html; charset=utf-8";
            htmlTransport->finalResponse.error = L"Read timed out";
            OpenAICompatibleTranslationEngine eng(idxSettings, htmlTransport, std::make_shared<FakeCredProvider>());
            TranslationRequest req;
            req.requestId = L"html-abort";
            req.sourceLanguage = L"en";
            req.targetLanguage = L"zh-Hans";
            req.preferStreaming = true;
            req.plainTextStreamAllowed = true;
            req.segments.push_back({L"s1", L"Hello"});
            TranslationResult res;
            auto op = eng.TranslateStreaming(req, nullptr, [&](TranslationResult r) { res = std::move(r); });
            if (op) op->Join();
            if (res.success || res.code != ErrorCode::SchemaMismatch) return 969;

            auto throwTransport = std::make_shared<FakeStreamTransport>();
            throwTransport->finalResponse.statusCode = 200;
            throwTransport->finalResponse.contentType = L"text/event-stream";
            throwTransport->streamChunks = {
                "data: {\"choices\":[{\"index\":0,\"delta\":{\"content\":\"Safe\"},\"finish_reason\":\"stop\"}]}\n\n",
                "data: [DONE]\n\n",
            };
            OpenAICompatibleTranslationEngine eng2(idxSettings, throwTransport, std::make_shared<FakeCredProvider>());
            TranslationResult res2;
            auto op2 = eng2.TranslateStreaming(
                req,
                [](const std::wstring&, const std::wstring&) { throw std::runtime_error("boom"); },
                [&](TranslationResult r) { res2 = std::move(r); });
            if (op2) op2->Join();
            if (!res2.success || res2.translations.empty() || res2.translations[0].text != L"Safe") return 970;
        }

        // Preprocessor: O(N) pathological Markdown + recursion cap; URL preservation + `:` code splitting.
        {
            SourcePreprocessOptions mdOpts;
            mdOpts.stripMarkdown = true;
            const std::wstring pathological(8000, L'[');
            const auto t0 = std::chrono::steady_clock::now();
            const std::wstring outPath = PreprocessTranslationSource(pathological, mdOpts);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (outPath.size() != 8000 || ms > 500) return 971;

            std::wstring deeplyNested;
            for (int d = 0; d < 120; ++d) deeplyNested += L"[";
            deeplyNested += L"core";
            for (int d = 0; d < 120; ++d) deeplyNested += L"](https://x.test)";
            const std::wstring outNested = PreprocessTranslationSource(deeplyNested, mdOpts);
            if (outNested.find(L"core") == std::wstring::npos) return 972;

            SourcePreprocessOptions idOpts;
            idOpts.splitIdentifiers = true;
            const std::wstring urlAndCode = PreprocessTranslationSource(
                L"See https://api.my-service.com/v1/items?user_id=test_val#section_one and std::get_user_info and user_name: \"Alice\"",
                idOpts);
            if (urlAndCode.find(L"https://api.my-service.com/v1/items?user_id=test_val#section_one") == std::wstring::npos) return 973;
            if (urlAndCode.find(L"std::get user info") == std::wstring::npos) return 974;
            if (urlAndCode.find(L"user name: \"Alice\"") == std::wstring::npos) return 975;
        }

        // Cooperative cancellation of DiscoverLocalLlmGateways returns immediately.
        {
            std::atomic<bool> cancelled{true};
            const auto t0 = std::chrono::steady_clock::now();
            const auto empty = DiscoverLocalLlmGateways({}, &cancelled);
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            if (!empty.empty() || ms > 200) return 976;
        }

        // Minimal overlay font zoom / resize preserves Z-order below a newer topmost
        // window (e.g. screenshot OverlayWindow) and CancelPendingSingleClickCopies is safe.
        {
            struct FakeDoneEngine2 final : public ITranslationEngine {
                std::shared_ptr<AsyncHttpRequest> Translate(const TranslationRequest& req, Callback cb) override {
                    TranslationResult r;
                    r.success = true;
                    r.translations.push_back({req.segments.front().id, L"OverlayText"});
                    InvokeTranslationCallbackSafely(cb, std::move(r));
                    return {};
                }
                std::shared_ptr<AsyncHttpRequest> TestConnection(Callback cb) override {
                    InvokeTranslationCallbackSafely(cb, TranslationResult{true});
                    return {};
                }
                std::wstring Name() const override { return L"Fake2"; }
            };
            MinimalTranslationOverlayManager mgr;
            TranslationSettings s;
            s.enabled = true;
            s.streamingEnabled = false;
            const TranslationLaunchContext context{TranslationSourceMode::SelectedText, {100, 100, 160, 120}};
            HWND overlay = mgr.ShowTranslation(L"Hello", context, s, {}, std::make_shared<FakeDoneEngine2>());
            if (!overlay || !IsWindow(overlay)) return 977;
            // Create a newer topmost window simulating ZenCrop Screenshot OverlayWindow.
            HWND screenshotSim = CreateWindowExW(
                WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                L"STATIC", L"", WS_POPUP | WS_VISIBLE,
                80, 80, 260, 160, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
            if (!screenshotSim) return 978;
            SetWindowPos(screenshotSim, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            // Trigger resize via Ctrl+Wheel zoom message on the minimal overlay.
            SendMessageW(overlay, WM_APP + 0x53, static_cast<WPARAM>(WHEEL_DELTA), 0);
            // Verify screenshotSim is STILL above overlay in Z-order (walk GW_HWNDNEXT from screenshotSim).
            bool overlayBelowScreenshot = false;
            for (HWND cur = GetWindow(screenshotSim, GW_HWNDNEXT); cur; cur = GetWindow(cur, GW_HWNDNEXT)) {
                if (cur == overlay) {
                    overlayBelowScreenshot = true;
                    break;
                }
            }
            DestroyWindow(screenshotSim);
            if (!overlayBelowScreenshot) return 979;
            // Arm a pending single-click copy and cancel it before CloseAll.
            SendMessageW(overlay, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10));
            SendMessageW(overlay, WM_LBUTTONUP, 0, MAKELPARAM(10, 10));
            mgr.CancelPendingSingleClickCopies();
            mgr.CloseAll();
            if (mgr.ActiveCount() != 0) return 980;
        }
    }

    return 0;
}

} // namespace

int main() {
    if (const int r = TestSseParserContract(); r != 0) {
        std::cerr << "SSE parser contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestProviderErrorClassifierContract(); r != 0) {
        std::cerr << "Provider error classifier contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestIndexTranslateStreamingEngineContract(); r != 0) {
        std::cerr << "Index-Translate streaming engine contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestLoopbackWinHttpStreamingContract(); r != 0) {
        std::cerr << "Loopback WinHTTP streaming contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestSourcePreprocessorContract(); r != 0) {
        std::cerr << "Source preprocessor contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestNamingFormatterContract(); r != 0) {
        std::cerr << "Naming formatter contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestMinimalOverlayAndReplacementContract(); r != 0) {
        std::cerr << "Minimal overlay & replacement contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestOfflineDictionaryAndLocalGatewayContract(); r != 0) {
        std::cerr << "Offline dictionary & local gateway contract failed: " << r << "\n";
        return r;
    }
    if (const int r = TestAuditRegressionContract(); r != 0) {
        std::cerr << "Audit regression contract failed: " << r << "\n";
        return r;
    }
    std::cout << "translation enhancements Phase 1+2+3+4 + audit regression contract ok\n";
    return 0;
}
