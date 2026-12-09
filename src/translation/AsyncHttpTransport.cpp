#include "AsyncHttpTransport.h"

#include <windows.h>
#include <winhttp.h>
#include <process.h>

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cwctype>
#include <exception>
#include <limits>
#include <memory>
#include <utility>

#pragma comment(lib, "winhttp.lib")

namespace translation {

struct AsyncHttpExecutionState {
    std::atomic<bool> cancelled{false};
    std::atomic<bool> deadlineExpired{false};
    std::atomic<bool> idleTimeoutExpired{false};
    std::atomic<bool> complete{false};
    std::atomic<bool> completionClaimed{false};

    // Activity watchdog state for streaming responses (single atomic deadline
    // eliminates torn-pair races when transitioning between phases).
    std::atomic<bool> activityMode{false};
    std::atomic<ULONGLONG> activityDeadlineTick{0};
    HANDLE activityChangedEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);

    std::mutex handleMutex;
    HINTERNET session = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET request = nullptr;
    bool requestCallbacksRegistered = false;

    // The HTTP worker alone issues APIs and closes handles. Native callbacks
    // only signal completed I/O; cancellation wakes the worker without closing
    // a handle underneath an API call.
    HANDLE stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HANDLE ioEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::mutex ioMutex;
    std::condition_variable callbacksChanged;
    std::atomic<unsigned> callbacksRunning{0};
    bool requestClosed = false;
    DWORD ioStatus = 0;
    DWORD ioError = 0;
    DWORD readBytes = 0;
    DWORD availableBytes = 0;
    std::array<char, 16384> readBuffer{};

    std::mutex callbackMutex;
    AsyncHttpRequest::Callback callback;
    AsyncHttpRequest::StreamHeadersCallback streamHeadersCallback;
    AsyncHttpRequest::StreamChunkCallback streamChunkCallback;
    HANDLE completionEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);

    std::mutex followUpMutex;
    std::shared_ptr<AsyncHttpRequest> followUp;

    ~AsyncHttpExecutionState() {
        HINTERNET requestToClose = nullptr;
        HINTERNET connectToClose = nullptr;
        HINTERNET sessionToClose = nullptr;
        {
            std::lock_guard<std::mutex> lock(handleMutex);
            requestToClose = request;
            connectToClose = connect;
            sessionToClose = session;
            request = nullptr;
            connect = nullptr;
            session = nullptr;
        }
        if (requestToClose) WinHttpCloseHandle(requestToClose);
        if (connectToClose) WinHttpCloseHandle(connectToClose);
        if (sessionToClose) WinHttpCloseHandle(sessionToClose);
        if (completionEvent) CloseHandle(completionEvent);
        if (activityChangedEvent) CloseHandle(activityChangedEvent);
        if (stopEvent)
            CloseHandle(stopEvent);
        if (ioEvent)
            CloseHandle(ioEvent);
    }
};

namespace {

constexpr int kDefaultDeadlineMs = 60000;

HANDLE AsHandle(void* value) {
    return reinterpret_cast<HANDLE>(value);
}

void* AsPointer(HANDLE value) {
    return reinterpret_cast<void*>(value);
}

bool IsStopped(const std::shared_ptr<AsyncHttpExecutionState>& state) {
    return state->cancelled.load() || state->deadlineExpired.load() ||
        state->idleTimeoutExpired.load();
}

std::wstring StopError(const std::shared_ptr<AsyncHttpExecutionState>& state) {
    if (state->cancelled.load()) return L"Request cancelled.";
    if (state->idleTimeoutExpired.load()) return L"Streaming generation idle timeout.";
    if (state->deadlineExpired.load()) return L"Request deadline exceeded.";
    return {};
}

void ResetActivityWatchdog(const std::shared_ptr<AsyncHttpExecutionState>& state, DWORD waitMs) {
    if (!state || !state->activityMode.load(std::memory_order_acquire) || waitMs == 0) return;
    const ULONGLONG nextDeadline = GetTickCount64() + static_cast<ULONGLONG>(waitMs);
    const ULONGLONG prevDeadline = state->activityDeadlineTick.exchange(nextDeadline, std::memory_order_acq_rel);
    // Only wake DeadlineWorker if the deadline moved earlier (or was unset);
    // extending forward will naturally be observed when the current sleep wakes.
    if ((prevDeadline == 0 || nextDeadline < prevDeadline) && state->activityChangedEvent) {
        SetEvent(state->activityChangedEvent);
    }
}

void SecureClear(std::string& value) {
    if (!value.empty()) SecureZeroMemory(value.data(), value.size());
    value.clear();
}

void SecureClear(std::wstring& value) {
    if (!value.empty()) SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
    value.clear();
}

void SecureClearHeaders(std::vector<std::wstring>& headers) {
    for (std::wstring& header : headers) SecureClear(header);
    headers.clear();
}

bool IsLoopbackHost(std::wstring host) {
    std::transform(host.begin(), host.end(), host.begin(),
        [](wchar_t value) { return static_cast<wchar_t>(towlower(value)); });
    while (!host.empty() && host.back() == L'.') host.pop_back();
    if (host.size() >= 2 && host.front() == L'[' && host.back() == L']') {
        host = host.substr(1, host.size() - 2);
    }
    return host == L"127.0.0.1" || host == L"localhost" || host == L"::1";
}

void CALLBACK HttpStatusCallback(HINTERNET, DWORD_PTR context, DWORD status, void *information,
                                 DWORD informationLength) noexcept {
    auto *state = reinterpret_cast<AsyncHttpExecutionState *>(context);
    if (!state)
        return;
    state->callbacksRunning.fetch_add(1);
    std::lock_guard lock(state->ioMutex);
    if (status == WINHTTP_CALLBACK_STATUS_HANDLE_CLOSING) {
        state->requestClosed = true;
    } else if (status == WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE ||
               status == WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE ||
               status == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE ||
               status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE ||
               status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
        state->ioStatus = status;
        state->ioError = 0;
        state->readBytes = status == WINHTTP_CALLBACK_STATUS_READ_COMPLETE ? informationLength : 0;
        if (status == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE) {
            state->availableBytes = (information && informationLength >= sizeof(DWORD))
                                        ? *static_cast<DWORD *>(information)
                                        : 0;
        }
        if (status == WINHTTP_CALLBACK_STATUS_REQUEST_ERROR) {
            state->ioError = information && informationLength >= sizeof(WINHTTP_ASYNC_RESULT)
                                 ? static_cast<WINHTTP_ASYNC_RESULT *>(information)->dwError
                                 : ERROR_WINHTTP_INTERNAL_ERROR;
        }
        SetEvent(state->ioEvent);
    }
    state->callbacksRunning.fetch_sub(1);
    state->callbacksChanged.notify_all();
}

void CloseActiveHandles(const std::shared_ptr<AsyncHttpExecutionState>& state) {
    if (!state) return;
    HINTERNET request = nullptr;
    HINTERNET connect = nullptr;
    HINTERNET session = nullptr;
    {
        std::lock_guard<std::mutex> lock(state->handleMutex);
        request = state->request;
        connect = state->connect;
        session = state->session;
        state->request = nullptr;
        state->connect = nullptr;
        state->session = nullptr;
    }
    if (request) {
        WinHttpCloseHandle(request);
        if (state->requestCallbacksRegistered) {
            // HANDLE_CLOSING is the last native callback. Keep the context,
            // POST body and read buffer alive until every callback has left.
            std::unique_lock lock(state->ioMutex);
            state->callbacksChanged.wait(lock,
                                         [&] { return state->requestClosed && state->callbacksRunning.load() == 0; });
            state->requestCallbacksRegistered = false;
        }
    }
    if (connect) WinHttpCloseHandle(connect);
    if (session) WinHttpCloseHandle(session);
}

bool StoreHandle(const std::shared_ptr<AsyncHttpExecutionState>& state,
                 HINTERNET AsyncHttpExecutionState::*slot,
                 HINTERNET handle) {
    if (!handle) return false;
    bool keep = false;
    {
        std::lock_guard<std::mutex> lock(state->handleMutex);
        if (!IsStopped(state)) {
            state.get()->*slot = handle;
            keep = true;
        }
    }
    if (!keep) WinHttpCloseHandle(handle);
    return keep;
}

std::wstring QueryHeader(HINTERNET request, DWORD query) {
    DWORD bytes = 0;
    WinHttpQueryHeaders(request, query, WINHTTP_HEADER_NAME_BY_INDEX,
        WINHTTP_NO_OUTPUT_BUFFER, &bytes, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(wchar_t)) return {};
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(request, query, WINHTTP_HEADER_NAME_BY_INDEX,
        value.data(), &bytes, WINHTTP_NO_HEADER_INDEX)) return {};
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    return value;
}

// Reads a response header by name. A missing header is a normal outcome
// (ERROR_WINHTTP_HEADER_NOT_FOUND) and yields an empty string rather than an
// error, because troubleshooting headers are provider-specific and optional.
std::wstring QueryNamedHeader(HINTERNET request, const wchar_t* name) {
    DWORD bytes = 0;
    WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name,
        WINHTTP_NO_OUTPUT_BUFFER, &bytes, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || bytes < sizeof(wchar_t)) return {};
    std::wstring value(bytes / sizeof(wchar_t), L'\0');
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_CUSTOM, name,
        value.data(), &bytes, WINHTTP_NO_HEADER_INDEX)) return {};
    while (!value.empty() && value.back() == L'\0') value.pop_back();
    return value;
}

void Complete(const std::shared_ptr<AsyncHttpExecutionState>& state, HttpResponse response) {
    if (!state || state->completionClaimed.exchange(true)) return;

    if (state->cancelled.load()) {
        response.statusCode = 0;
        SecureClear(response.body);
        response.contentType.clear();
        response.error = L"Request cancelled.";
    } else if (state->idleTimeoutExpired.load()) {
        response.statusCode = 0;
        SecureClear(response.body);
        response.contentType.clear();
        response.error = L"Streaming generation idle timeout.";
    } else if (state->deadlineExpired.load()) {
        response.statusCode = 0;
        SecureClear(response.body);
        response.contentType.clear();
        response.error = L"Request deadline exceeded.";
    } else if (!response.error.empty()) {
        // A body/read/protocol failure must never be mistaken for a successful
        // HTTP response with consumable partial JSON.
        SecureClear(response.body);
    }

    state->complete.store(true);
    if (state->completionEvent) SetEvent(state->completionEvent);

    AsyncHttpRequest::Callback callback;
    {
        std::lock_guard<std::mutex> lock(state->callbackMutex);
        callback = std::move(state->callback);
        state->streamHeadersCallback = nullptr;
        state->streamChunkCallback = nullptr;
    }
    if (callback) {
        // The transport is the last exception boundary before a worker thread
        // returns through _beginthreadex. A provider/UI callback is external
        // to the HTTP state machine and must never be allowed to escape this
        // thread (for example, a bad_alloc while posting a result payload).
        try {
            callback(std::move(response));
        } catch (const std::exception&) {
            OutputDebugStringW(L"[Translation] Async HTTP callback threw an exception.\n");
        } catch (...) {
            OutputDebugStringW(L"[Translation] Async HTTP callback threw an unknown exception.\n");
        }
    }
}

bool AwaitHttpCompletion(const std::shared_ptr<AsyncHttpExecutionState> &state, DWORD expectedStatus,
                         const wchar_t *api, std::wstring &error, DWORD *readBytes = nullptr) {
    // The worker issues only one outstanding I/O operation per request. Consume
    // its completion before starting the next; this slot is not a callback queue.
    const HANDLE events[] = {state->stopEvent, state->ioEvent};
    const DWORD wait = WaitForMultipleObjects(2, events, FALSE, INFINITE);
    if (IsStopped(state)) {
        error = StopError(state);
        return false;
    }
    if (wait != WAIT_OBJECT_0 + 1) {
        error = L"HTTP completion wait failed.";
        return false;
    }
    std::lock_guard lock(state->ioMutex);
    if (state->ioStatus == expectedStatus) {
        if (readBytes) {
            *readBytes = expectedStatus == WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE
                             ? state->availableBytes
                             : state->readBytes;
        }
        return true;
    }
    error = state->ioError == ERROR_WINHTTP_TIMEOUT
                ? L"Request timed out."
                : std::wstring(api) + L" failed (" + std::to_wstring(state->ioError) + L")";
    return false;
}

bool ReadBody(HINTERNET request, size_t limit,
              const std::shared_ptr<AsyncHttpExecutionState>& state,
              std::string& body, std::wstring& error,
              bool truncateAtLimit = false,
              DWORD idleTimeoutMs = 0) {
    body.clear();
    for (;;) {
        if (IsStopped(state)) {
            error = StopError(state);
            body.clear();
            return false;
        }
        if (!WinHttpReadData(request, state->readBuffer.data(), static_cast<DWORD>(state->readBuffer.size()),
                             nullptr)) {
            error = IsStopped(state) ? StopError(state)
                                     : L"WinHttpReadData failed (" + std::to_wstring(GetLastError()) + L")";
            body.clear();
            return false;
        }
        DWORD read = 0;
        if (!AwaitHttpCompletion(state, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, L"WinHttpReadData", error, &read)) {
            body.clear();
            return false;
        }
        if (read == 0)
            return true;
        if (idleTimeoutMs > 0) {
            ResetActivityWatchdog(state, idleTimeoutMs);
        }
        if (body.size() > limit || static_cast<size_t>(read) > limit - body.size()) {
            if (truncateAtLimit) {
                if (body.size() < limit) {
                    body.append(state->readBuffer.data(), limit - body.size());
                }
                return true;
            }
            error = L"HTTP response exceeded the configured byte limit.";
            body.clear();
            return false;
        }
        body.append(state->readBuffer.data(), read);
    }
}

bool ReadStreamBody(HINTERNET request,
                    const std::shared_ptr<AsyncHttpExecutionState>& state,
                    const AsyncHttpRequest::StreamChunkCallback& onChunk,
                    DWORD idleTimeoutMs,
                    std::wstring& error) {
    for (;;) {
        if (IsStopped(state)) {
            error = StopError(state);
            return false;
        }
        // Query available bytes first so WinHTTP yields each arrived SSE chunk
        // immediately instead of buffering until the full 16 KiB buffer fills.
        if (!WinHttpQueryDataAvailable(request, nullptr)) {
            error = IsStopped(state) ? StopError(state)
                                     : L"WinHttpQueryDataAvailable failed (" + std::to_wstring(GetLastError()) + L")";
            return false;
        }
        DWORD available = 0;
        if (!AwaitHttpCompletion(state, WINHTTP_CALLBACK_STATUS_DATA_AVAILABLE,
                                 L"WinHttpQueryDataAvailable", error, &available)) {
            return false;
        }
        if (available == 0) {
            return true;
        }
        const DWORD toRead = (std::min)(available, static_cast<DWORD>(state->readBuffer.size()));
        if (!WinHttpReadData(request, state->readBuffer.data(), toRead, nullptr)) {
            error = IsStopped(state) ? StopError(state)
                                     : L"WinHttpReadData failed (" + std::to_wstring(GetLastError()) + L")";
            return false;
        }
        DWORD read = 0;
        if (!AwaitHttpCompletion(state, WINHTTP_CALLBACK_STATUS_READ_COMPLETE, L"WinHttpReadData", error, &read)) {
            return false;
        }
        if (read == 0)
            return true;
        if (idleTimeoutMs > 0) {
            ResetActivityWatchdog(state, idleTimeoutMs);
        }
        if (onChunk) {
            bool keepReading = true;
            try {
                keepReading = onChunk(std::string_view(state->readBuffer.data(), read));
            } catch (const std::exception&) {
                error = L"Streaming chunk handler failed.";
                return false;
            } catch (...) {
                error = L"Streaming chunk handler failed.";
                return false;
            }
            if (!keepReading) {
                return true;
            }
        }
    }
}

void RunHttp(const std::shared_ptr<AsyncHttpExecutionState>& state,
             bool post, std::wstring url, std::string body,
             std::vector<std::wstring> headers, HttpRequestOptions options) {
    HttpResponse response;
    std::wstring allHeaders;
    const auto release = [&](AsyncHttpExecutionState *) {
        CloseActiveHandles(state);
        SecureClear(body);
        SecureClearHeaders(headers);
        SecureClear(allHeaders);
        SecureZeroMemory(state->readBuffer.data(), state->readBuffer.size());
    };
    // Also runs on exceptions before HttpWorker's terminal callback boundary.
    std::unique_ptr<AsyncHttpExecutionState, decltype(release)> cleanup(state.get(), release);
    const auto finish = [&] {
        cleanup.reset();
        Complete(state, std::move(response));
    };
    if (IsStopped(state)) {
        response.error = StopError(state);
        finish();
        return;
    }

    URL_COMPONENTS components = {};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = 1;
    components.dwHostNameLength = 1;
    components.dwUrlPathLength = 1;
    components.dwExtraInfoLength = 1;
    if (!WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &components)) {
        response.error = L"Invalid URL.";
        finish();
        return;
    }
    const std::wstring host(components.lpszHostName, components.dwHostNameLength);
    std::wstring path(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.lpszExtraInfo && components.dwExtraInfoLength) {
        path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    }
    const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;

    const DWORD accessType = IsLoopbackHost(host)
        ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_DEFAULT_PROXY;
    HINTERNET session =
        WinHttpOpen(L"ZenCrop/1.0", accessType, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, WINHTTP_FLAG_ASYNC);
    if (!session) {
        response.error = IsStopped(state) ? StopError(state) : L"WinHttpOpen failed.";
        finish();
        return;
    }
    if (!StoreHandle(state, &AsyncHttpExecutionState::session, session)) {
        response.error = StopError(state);
        finish();
        return;
    }
    // Resolve / connect / send keep the short connect budget; only the receive
    // timeout can be raised independently. A non-streaming LLM response does
    // not send its headers until generation has finished, so a single shared
    // value silently turned dwReceiveTimeout into "the whole generation must
    // finish within the connect timeout".
    const int connectTimeoutMs = options.timeoutMs > 0 ? options.timeoutMs : 15000;
    const int receiveTimeoutMs = options.receiveTimeoutMs > 0
        ? options.receiveTimeoutMs : connectTimeoutMs;
    WinHttpSetTimeouts(session, connectTimeoutMs, connectTimeoutMs,
        connectTimeoutMs, receiveTimeoutMs);

    if (IsStopped(state)) {
        response.error = StopError(state);
        finish();
        return;
    }
    HINTERNET connect = WinHttpConnect(session, host.c_str(), components.nPort, 0);
    if (!connect) {
        response.error = IsStopped(state) ? StopError(state) :
            L"WinHttpConnect failed (" + std::to_wstring(GetLastError()) + L")";
        finish();
        return;
    }
    if (!StoreHandle(state, &AsyncHttpExecutionState::connect, connect)) {
        response.error = StopError(state);
        finish();
        return;
    }

    HINTERNET request = WinHttpOpenRequest(connect, post ? L"POST" : L"GET", path.c_str(),
        nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!request) {
        response.error = IsStopped(state) ? StopError(state) :
            L"WinHttpOpenRequest failed (" + std::to_wstring(GetLastError()) + L")";
        finish();
        return;
    }
    if (!StoreHandle(state, &AsyncHttpExecutionState::request, request)) {
        response.error = StopError(state);
        finish();
        return;
    }
    DWORD_PTR context = reinterpret_cast<DWORD_PTR>(state.get());
    // Closing can happen before SendRequest (cancel, option failure, exception).
    // Install context now so HANDLE_CLOSING can still complete the drain.
    if (!WinHttpSetOption(request, WINHTTP_OPTION_CONTEXT_VALUE, &context, sizeof(context)) ||
        WinHttpSetStatusCallback(request, HttpStatusCallback,
                                 WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS | WINHTTP_CALLBACK_FLAG_HANDLES,
                                 0) == WINHTTP_INVALID_STATUS_CALLBACK) {
        response.error = L"Failed to configure HTTP completion callbacks.";
        finish();
        return;
    }
    state->requestCallbacksRegistered = true;
    if (!options.allowRedirects) {
        DWORD policy = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        if (!WinHttpSetOption(request, WINHTTP_OPTION_REDIRECT_POLICY, &policy, sizeof(policy))) {
            response.error = IsStopped(state) ? StopError(state) :
                L"Failed to disable HTTP redirects.";
            finish();
            return;
        }
    }

    for (const auto& header : headers) allHeaders += header + L"\r\n";
    if (IsStopped(state)) {
        response.error = StopError(state);
        finish();
        return;
    }
    if (!WinHttpSendRequest(
            request, allHeaders.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : allHeaders.c_str(),
            static_cast<DWORD>(allHeaders.size()), post ? const_cast<char *>(body.data()) : WINHTTP_NO_REQUEST_DATA,
            post ? static_cast<DWORD>(body.size()) : 0, post ? static_cast<DWORD>(body.size()) : 0, context)) {
        response.error = IsStopped(state) ? StopError(state) :
            L"WinHttpSendRequest failed (" + std::to_wstring(GetLastError()) + L")";
        finish();
        return;
    }
    if (!AwaitHttpCompletion(state, WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, L"WinHttpSendRequest",
                             response.error)) {
        finish();
        return;
    }
    if (!WinHttpReceiveResponse(request, nullptr)) {
        response.error = IsStopped(state) ? StopError(state) :
            L"WinHttpReceiveResponse failed (" + std::to_wstring(GetLastError()) + L")";
        finish();
        return;
    }
    if (!AwaitHttpCompletion(state, WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, L"WinHttpReceiveResponse",
                             response.error)) {
        finish();
        return;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize, WINHTTP_NO_HEADER_INDEX)) {
        response.error = IsStopped(state) ? StopError(state) :
            L"WinHttpQueryHeaders failed (" + std::to_wstring(GetLastError()) + L")";
        finish();
        return;
    }
    response.statusCode = static_cast<int>(status);
    response.contentType = QueryHeader(request, WINHTTP_QUERY_CONTENT_TYPE);
    {
        DWORD urlBytes = 0;
        WinHttpQueryOption(request, WINHTTP_OPTION_URL, nullptr, &urlBytes);
        if (GetLastError() == ERROR_INSUFFICIENT_BUFFER && urlBytes >= sizeof(wchar_t)) {
            std::wstring finalUrl(urlBytes / sizeof(wchar_t), L'\0');
            if (WinHttpQueryOption(request, WINHTTP_OPTION_URL, finalUrl.data(), &urlBytes)) {
                while (!finalUrl.empty() && finalUrl.back() == L'\0') finalUrl.pop_back();
                response.finalUrl = std::move(finalUrl);
            }
        }
    }
    // Provider troubleshooting id (SiliconFlow). Read on every response so a
    // failure path can quote an identifier the provider can look up.
    response.traceId = QueryNamedHeader(request, L"x-siliconcloud-trace-id");

    AsyncHttpRequest::StreamHeadersCallback onHeaders;
    AsyncHttpRequest::StreamChunkCallback onChunk;
    {
        std::lock_guard<std::mutex> lock(state->callbackMutex);
        onHeaders = state->streamHeadersCallback;
        onChunk = state->streamChunkCallback;
    }
    const DWORD effectiveIdleMs = options.idleTimeoutMs > 0
        ? static_cast<DWORD>(options.idleTimeoutMs) : 30000;
    const DWORD effectiveFirstByteMs = options.firstByteTimeoutMs > 0
        ? static_cast<DWORD>(options.firstByteTimeoutMs) : effectiveIdleMs;
    if (state->activityMode.load(std::memory_order_acquire)) {
        // Headers arrived; switch watchdog to the first-body-byte budget.
        ResetActivityWatchdog(state, effectiveFirstByteMs);
        // Prevent WinHTTP's own receive timeout from firing earlier than our
        // activity watchdog (first-byte or idle timeout).
        const DWORD maxReadWait = (std::max)(effectiveFirstByteMs, effectiveIdleMs);
        DWORD winhttpReadTimeout = maxReadWait + 5000;
        WinHttpSetOption(request, WINHTTP_OPTION_RECEIVE_TIMEOUT,
                         &winhttpReadTimeout, sizeof(winhttpReadTimeout));
    }

    if (onChunk && response.statusCode >= 200 && response.statusCode < 300) {
        bool continueReading = true;
        if (onHeaders) {
            try {
                continueReading = onHeaders(HttpStreamHeaders{
                    response.statusCode, response.contentType, response.finalUrl, response.traceId});
            } catch (...) {
                OutputDebugStringW(L"[Translation] Async HTTP stream headers callback threw.\n");
            }
        }
        if (continueReading) {
            ReadStreamBody(request, state, onChunk, effectiveIdleMs, response.error);
        }
    } else if (onChunk) {
        const size_t errorLimit = options.maxErrorBodyBytes > 0
            ? options.maxErrorBodyBytes : static_cast<size_t>(16384);
        ReadBody(request, errorLimit, state, response.body, response.error,
                 /*truncateAtLimit=*/true, effectiveIdleMs);
    } else {
        const DWORD nonStreamIdleMs =
            state->activityMode.load(std::memory_order_acquire) ? effectiveIdleMs : 0;
        ReadBody(request, options.maxResponseBytes, state, response.body, response.error,
                 /*truncateAtLimit=*/false, nonStreamIdleMs);
    }
    finish();
}

} // namespace

struct AsyncHttpRequest::HttpWorkerStart {
    std::shared_ptr<AsyncHttpExecutionState> state;
    bool post = false;
    std::wstring url;
    std::string body;
    std::vector<std::wstring> headers;
    HttpRequestOptions options;
};

struct AsyncHttpRequest::TaskWorkerStart {
    std::shared_ptr<AsyncHttpExecutionState> state;
    Task task;
};

struct AsyncHttpRequest::DeadlineWorkerStart {
    std::shared_ptr<AsyncHttpExecutionState> state;
    DWORD deadlineMs = 0;
};

AsyncHttpRequest::AsyncHttpRequest(std::shared_ptr<AsyncHttpExecutionState> state)
    : state_(std::move(state)) {}

std::shared_ptr<AsyncHttpRequest> AsyncHttpRequest::StartGet(
    const std::wstring& url,
    const std::vector<std::wstring>& headers,
    const HttpRequestOptions& options,
    Callback callback) {
    auto operation = std::shared_ptr<AsyncHttpRequest>(
        new AsyncHttpRequest(std::make_shared<AsyncHttpExecutionState>()));
    operation->StartHttp(false, url, {}, headers, options, {}, {}, std::move(callback));
    return operation;
}

std::shared_ptr<AsyncHttpRequest> AsyncHttpRequest::StartPost(
    const std::wstring& url,
    const std::string& body,
    const std::vector<std::wstring>& headers,
    const HttpRequestOptions& options,
    Callback callback) {
    auto operation = std::shared_ptr<AsyncHttpRequest>(
        new AsyncHttpRequest(std::make_shared<AsyncHttpExecutionState>()));
    operation->StartHttp(true, url, body, headers, options, {}, {}, std::move(callback));
    return operation;
}

std::shared_ptr<AsyncHttpRequest> AsyncHttpRequest::StartPostStream(
    const std::wstring& url,
    const std::string& body,
    const std::vector<std::wstring>& headers,
    const HttpRequestOptions& options,
    StreamHeadersCallback onHeaders,
    StreamChunkCallback onChunk,
    Callback callback) {
    auto operation = std::shared_ptr<AsyncHttpRequest>(
        new AsyncHttpRequest(std::make_shared<AsyncHttpExecutionState>()));
    operation->StartHttp(
        true, url, body, headers, options,
        std::move(onHeaders), std::move(onChunk), std::move(callback));
    return operation;
}

std::shared_ptr<AsyncHttpRequest> AsyncHttpRequest::StartTask(Task task, Callback callback) {
    auto operation = std::shared_ptr<AsyncHttpRequest>(
        new AsyncHttpRequest(std::make_shared<AsyncHttpExecutionState>()));
    operation->StartTaskInternal(std::move(task), std::move(callback));
    return operation;
}

void AsyncHttpRequest::StartHttp(bool post, std::wstring url, std::string body,
                                 std::vector<std::wstring> headers,
                                 HttpRequestOptions options,
                                 StreamHeadersCallback onHeaders,
                                 StreamChunkCallback onChunk,
                                 Callback callback) {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->callbackMutex);
        state_->callback = std::move(callback);
        state_->streamHeadersCallback = std::move(onHeaders);
        state_->streamChunkCallback = std::move(onChunk);
    }
    if (!state_->completionEvent || !state_->stopEvent || !state_->ioEvent ||
        !state_->activityChangedEvent) {
        Complete(state_, HttpResponse{0, {}, {}, {}, L"Failed to create HTTP completion event."});
        return;
    }

    const bool useActivityWatchdog =
        options.firstByteTimeoutMs > 0 || options.idleTimeoutMs > 0;
    const DWORD deadlineMs = static_cast<DWORD>(
        options.deadlineMs > 0 ? options.deadlineMs : kDefaultDeadlineMs);
    if (useActivityWatchdog) {
        const DWORD connectMs = static_cast<DWORD>(options.timeoutMs > 0 ? options.timeoutMs : 15000);
        const DWORD receiveMs = static_cast<DWORD>(options.receiveTimeoutMs > 0 ? options.receiveTimeoutMs : 30000);
        const DWORD headerPhaseWait = connectMs + receiveMs + 5000;
        state_->activityDeadlineTick.store(
            GetTickCount64() + static_cast<ULONGLONG>(headerPhaseWait),
            std::memory_order_release);
        state_->activityMode.store(true, std::memory_order_release);
    }
    auto deadlineStart = std::make_unique<DeadlineWorkerStart>();
    deadlineStart->state = state_;
    deadlineStart->deadlineMs = deadlineMs;
    unsigned deadlineThreadId = 0;
    const uintptr_t deadlineThread = _beginthreadex(nullptr, 0, &AsyncHttpRequest::DeadlineWorker,
        deadlineStart.get(), 0, &deadlineThreadId);
    if (deadlineThread == 0) {
        Complete(state_, HttpResponse{0, {}, {}, {}, L"Failed to start HTTP deadline watchdog."});
        return;
    }
    deadlineStart.release();
    {
        std::lock_guard<std::mutex> lock(workerMutex_);
        deadlineHandle_ = AsPointer(reinterpret_cast<HANDLE>(deadlineThread));
        deadlineThreadId_ = deadlineThreadId;
    }

    auto start = std::make_unique<HttpWorkerStart>();
    start->state = state_;
    start->post = post;
    start->url = std::move(url);
    start->body = std::move(body);
    start->headers = std::move(headers);
    start->options = options;
    unsigned workerThreadId = 0;
    const uintptr_t workerThread = _beginthreadex(nullptr, 0, &AsyncHttpRequest::HttpWorker,
        start.get(), 0, &workerThreadId);
    if (workerThread == 0) {
        Complete(state_, HttpResponse{0, {}, {}, {}, L"Failed to start HTTP worker."});
        return;
    }
    start.release();
    {
        std::lock_guard<std::mutex> lock(workerMutex_);
        workerHandle_ = AsPointer(reinterpret_cast<HANDLE>(workerThread));
        workerThreadId_ = workerThreadId;
    }
}

void AsyncHttpRequest::StartTaskInternal(Task task, Callback callback) {
    if (!state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->callbackMutex);
        state_->callback = std::move(callback);
    }
    auto start = std::make_unique<TaskWorkerStart>();
    start->state = state_;
    start->task = std::move(task);
    unsigned workerThreadId = 0;
    const uintptr_t workerThread = _beginthreadex(nullptr, 0, &AsyncHttpRequest::TaskWorker,
        start.get(), 0, &workerThreadId);
    if (workerThread == 0) {
        Complete(state_, HttpResponse{0, {}, {}, {}, L"Failed to start asynchronous task."});
        return;
    }
    start.release();
    std::lock_guard<std::mutex> lock(workerMutex_);
    workerHandle_ = AsPointer(reinterpret_cast<HANDLE>(workerThread));
    workerThreadId_ = workerThreadId;
}

unsigned __stdcall AsyncHttpRequest::HttpWorker(void* opaque) {
    std::unique_ptr<HttpWorkerStart> start(static_cast<HttpWorkerStart*>(opaque));
    if (!start || !start->state) return 0;
    try {
        RunHttp(start->state, start->post, std::move(start->url), std::move(start->body),
            std::move(start->headers), start->options);
    } catch (const std::exception&) {
        Complete(start->state, HttpResponse{0, {}, {}, {}, L"HTTP worker failed."});
    } catch (...) {
        Complete(start->state, HttpResponse{0, {}, {}, {}, L"HTTP worker failed."});
    }
    return 0;
}

unsigned __stdcall AsyncHttpRequest::TaskWorker(void* opaque) {
    std::unique_ptr<TaskWorkerStart> start(static_cast<TaskWorkerStart*>(opaque));
    if (!start || !start->state) return 0;
    HttpResponse response;
    try {
        if (start->task) response = start->task(start->state->cancelled);
    } catch (const std::exception&) {
        response.error = L"Async task failed.";
    } catch (...) {
        response.error = L"Async task failed.";
    }
    Complete(start->state, std::move(response));
    return 0;
}

unsigned __stdcall AsyncHttpRequest::DeadlineWorker(void* opaque) {
    std::unique_ptr<DeadlineWorkerStart> start(static_cast<DeadlineWorkerStart*>(opaque));
    if (!start || !start->state || !start->state->completionEvent) return 0;
    const auto& state = start->state;
    if (!state->activityMode.load(std::memory_order_acquire)) {
        const DWORD wait = WaitForSingleObject(state->completionEvent, start->deadlineMs);
        if (wait == WAIT_TIMEOUT && !state->complete.load()) {
            state->deadlineExpired.store(true);
            SetEvent(state->stopEvent);
        }
        return 0;
    }
    const HANDLE events[] = {state->completionEvent, state->activityChangedEvent};
    for (;;) {
        if (state->complete.load() || state->cancelled.load()) return 0;
        const ULONGLONG now = GetTickCount64();
        const ULONGLONG deadline = state->activityDeadlineTick.load(std::memory_order_acquire);
        if (deadline > 0 && now >= deadline) {
            if (!state->complete.load()) {
                state->idleTimeoutExpired.store(true);
                SetEvent(state->stopEvent);
            }
            return 0;
        }
        const ULONGLONG diff = (deadline > now) ? (deadline - now) : 1000ULL;
        const DWORD remaining = static_cast<DWORD>((std::min)(diff, static_cast<ULONGLONG>(600000ULL)));
        const DWORD wait = WaitForMultipleObjects(2, events, FALSE, remaining);
        if (wait == WAIT_OBJECT_0) return 0;
        if (wait == WAIT_OBJECT_0 + 1) continue;
        if (wait == WAIT_TIMEOUT) {
            const ULONGLONG afterNow = GetTickCount64();
            const ULONGLONG afterDeadline = state->activityDeadlineTick.load(std::memory_order_acquire);
            if (afterDeadline == 0 || afterNow < afterDeadline) continue;
            if (!state->complete.load()) {
                state->idleTimeoutExpired.store(true);
                SetEvent(state->stopEvent);
            }
            return 0;
        }
        return 0;
    }
}

void AsyncHttpRequest::Cancel() {
    if (!state_) return;
    state_->cancelled.store(true);
    if (state_->stopEvent)
        SetEvent(state_->stopEvent);
    std::shared_ptr<AsyncHttpRequest> followUp;
    {
        std::lock_guard<std::mutex> lock(state_->followUpMutex);
        followUp = state_->followUp;
    }
    if (followUp) followUp->Cancel();
}

void AsyncHttpRequest::WaitForWorkers() {
    const DWORD currentThreadId = GetCurrentThreadId();
    std::lock_guard<std::mutex> joinLock(joinMutex_);
    const auto waitAndClose = [&](bool worker) {
        HANDLE handle = nullptr;
        DWORD threadId = 0;
        {
            std::lock_guard<std::mutex> lock(workerMutex_);
            handle = AsHandle(worker ? workerHandle_ : deadlineHandle_);
            threadId = worker ? workerThreadId_ : deadlineThreadId_;
        }
        if (!handle || threadId == currentThreadId) return;
        WaitForSingleObject(handle, INFINITE);
        std::lock_guard<std::mutex> lock(workerMutex_);
        void*& stored = worker ? workerHandle_ : deadlineHandle_;
        unsigned long& storedThreadId = worker ? workerThreadId_ : deadlineThreadId_;
        if (AsHandle(stored) == handle) {
            CloseHandle(handle);
            stored = nullptr;
            storedThreadId = 0;
        }
    };
    waitAndClose(true);
    waitAndClose(false);
}

void AsyncHttpRequest::Join() {
    WaitForWorkers();
    if (!state_) return;
    std::shared_ptr<AsyncHttpRequest> followUp;
    {
        std::lock_guard<std::mutex> lock(state_->followUpMutex);
        followUp = state_->followUp;
    }
    if (followUp && followUp.get() != this) followUp->Join();
}

void AsyncHttpRequest::CloseWorkerHandles() {
    HANDLE worker = nullptr;
    HANDLE deadline = nullptr;
    {
        std::lock_guard<std::mutex> lock(workerMutex_);
        worker = AsHandle(workerHandle_);
        deadline = AsHandle(deadlineHandle_);
        workerHandle_ = nullptr;
        deadlineHandle_ = nullptr;
        workerThreadId_ = 0;
        deadlineThreadId_ = 0;
    }
    if (worker) CloseHandle(worker);
    if (deadline) CloseHandle(deadline);
}

void AsyncHttpRequest::AdoptFollowUp(std::shared_ptr<AsyncHttpRequest> followUp) {
    if (!followUp || !state_) return;
    {
        std::lock_guard<std::mutex> lock(state_->followUpMutex);
        state_->followUp = followUp;
    }
    if (IsStopped(state_)) followUp->Cancel();
}

bool AsyncHttpRequest::IsComplete() const {
    return state_ && state_->complete.load();
}

AsyncHttpRequest::~AsyncHttpRequest() {
    Cancel();
    Join();
    // The worker only owns shared execution state, not this wrapper. Closing a
    // current-thread handle here is safe because no C++ thread object is
    // abandoned;
    // external Shutdown/Join callers still wait for every operation chain.
    CloseWorkerHandles();
}

std::shared_ptr<AsyncHttpRequest> WinHttpAsyncTransport::StartGet(
    const std::wstring& url,
    const std::vector<std::wstring>& headers,
    const HttpRequestOptions& options,
    AsyncHttpRequest::Callback callback) {
    return AsyncHttpRequest::StartGet(url, headers, options, std::move(callback));
}

std::shared_ptr<AsyncHttpRequest> WinHttpAsyncTransport::StartPost(
    const std::wstring& url,
    const std::string& body,
    const std::vector<std::wstring>& headers,
    const HttpRequestOptions& options,
    AsyncHttpRequest::Callback callback) {
    return AsyncHttpRequest::StartPost(url, body, headers, options, std::move(callback));
}

std::shared_ptr<AsyncHttpRequest> WinHttpAsyncTransport::StartPostStream(
    const std::wstring& url,
    const std::string& body,
    const std::vector<std::wstring>& headers,
    const HttpRequestOptions& options,
    AsyncHttpRequest::StreamHeadersCallback onHeaders,
    AsyncHttpRequest::StreamChunkCallback onChunk,
    AsyncHttpRequest::Callback callback) {
    return AsyncHttpRequest::StartPostStream(
        url, body, headers, options,
        std::move(onHeaders), std::move(onChunk), std::move(callback));
}

std::shared_ptr<IAsyncHttpTransport> CreateDefaultAsyncHttpTransport() {
    return std::make_shared<WinHttpAsyncTransport>();
}

} // namespace translation
