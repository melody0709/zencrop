#pragma once

#include "core/HttpTransport.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string_view>

namespace translation {

struct AsyncHttpExecutionState;

struct HttpStreamHeaders {
    int statusCode = 0;
    std::wstring contentType;
    std::wstring finalUrl;
    std::wstring traceId;
};

// An operation wrapper owns join handles only. Request execution, WinHTTP
// handles and completion data live in a shared state captured by workers, so
// cancellation/destruction can never leave a worker using this wrapper.
class AsyncHttpRequest : public std::enable_shared_from_this<AsyncHttpRequest> {
public:
    using Callback = std::function<void(HttpResponse)>;
    // Return false to abort reading the stream body immediately (e.g. unexpected HTML).
    using StreamHeadersCallback = std::function<bool(const HttpStreamHeaders&)>;
    // Return false to stop reading immediately (e.g. parser budget exceeded).
    using StreamChunkCallback = std::function<bool(std::string_view)>;
    using Task = std::function<HttpResponse(const std::atomic<bool>& cancelled)>;

    static std::shared_ptr<AsyncHttpRequest> StartGet(
        const std::wstring& url,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        Callback callback);
    static std::shared_ptr<AsyncHttpRequest> StartPost(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        Callback callback);
    static std::shared_ptr<AsyncHttpRequest> StartPostStream(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        StreamHeadersCallback onHeaders,
        StreamChunkCallback onChunk,
        Callback callback);
    // Generic operation used by deterministic fakes. It shares the same
    // cancellation, exact-once completion and joining guarantees as WinHTTP.
    static std::shared_ptr<AsyncHttpRequest> StartTask(Task task, Callback callback);

    ~AsyncHttpRequest();

    void Cancel();
    void Join();
    // Keep a follow-up request (for example a bounded retry) attached to the
    // original operation so cancellation and joining cover the whole chain.
    void AdoptFollowUp(std::shared_ptr<AsyncHttpRequest> followUp);
    bool IsComplete() const;

private:
    struct HttpWorkerStart;
    struct TaskWorkerStart;
    struct DeadlineWorkerStart;

    explicit AsyncHttpRequest(std::shared_ptr<AsyncHttpExecutionState> state);

    void StartHttp(bool post, std::wstring url, std::string body,
                   std::vector<std::wstring> headers,
                   HttpRequestOptions options,
                   StreamHeadersCallback onHeaders,
                   StreamChunkCallback onChunk,
                   Callback callback);
    void StartTaskInternal(Task task, Callback callback);
    void WaitForWorkers();
    void CloseWorkerHandles();

    static unsigned __stdcall HttpWorker(void* opaque);
    static unsigned __stdcall TaskWorker(void* opaque);
    static unsigned __stdcall DeadlineWorker(void* opaque);

    std::shared_ptr<AsyncHttpExecutionState> state_;
    std::mutex workerMutex_;
    std::mutex joinMutex_;
    void* workerHandle_ = nullptr;
    void* deadlineHandle_ = nullptr;
    unsigned long workerThreadId_ = 0;
    unsigned long deadlineThreadId_ = 0;
};

class IAsyncHttpTransport {
public:
    virtual ~IAsyncHttpTransport() = default;
    virtual std::shared_ptr<AsyncHttpRequest> StartGet(
        const std::wstring& url,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::Callback callback) = 0;
    virtual std::shared_ptr<AsyncHttpRequest> StartPost(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::Callback callback) = 0;
    // Default fallback for test fakes that only implement StartPost: replays
    // the completed 200 body as a single stream chunk before invoking callback.
    virtual std::shared_ptr<AsyncHttpRequest> StartPostStream(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::StreamHeadersCallback onHeaders,
        AsyncHttpRequest::StreamChunkCallback onChunk,
        AsyncHttpRequest::Callback callback) {
        return StartPost(
            url, body, headers, options,
            [onHeaders = std::move(onHeaders), onChunk = std::move(onChunk),
             callback = std::move(callback)](HttpResponse response) mutable {
                if (response.error.empty() && response.statusCode >= 200 && response.statusCode < 300) {
                    if (onHeaders) {
                        onHeaders(HttpStreamHeaders{
                            response.statusCode, response.contentType, response.finalUrl, response.traceId});
                    }
                    if (onChunk && !response.body.empty()) {
                        onChunk(response.body);
                    }
                }
                if (callback) callback(std::move(response));
            });
    }
};

class WinHttpAsyncTransport final : public IAsyncHttpTransport {
public:
    std::shared_ptr<AsyncHttpRequest> StartGet(
        const std::wstring& url,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::Callback callback) override;
    std::shared_ptr<AsyncHttpRequest> StartPost(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::Callback callback) override;
    std::shared_ptr<AsyncHttpRequest> StartPostStream(
        const std::wstring& url,
        const std::string& body,
        const std::vector<std::wstring>& headers,
        const HttpRequestOptions& options,
        AsyncHttpRequest::StreamHeadersCallback onHeaders,
        AsyncHttpRequest::StreamChunkCallback onChunk,
        AsyncHttpRequest::Callback callback) override;
};

std::shared_ptr<IAsyncHttpTransport> CreateDefaultAsyncHttpTransport();

} // namespace translation
