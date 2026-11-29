#include "translation/VisionOcrPortAdapter.h"

#include "core/Language.h"
#include "ocr/OcrTableUtils.h"
#include "ocr/ScreenshotTableLatexService.h"
#include "translation/AsyncHttpTransport.h"
#include "translation/TranslationReasoningWire.h"
#include "translation/TranslationTextUtils.h"

#include <gdiplus.h>
#include <nlohmann/json.hpp>
#include <objidl.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace translation {
namespace {

using json = nlohmann::json;

struct PixelSnapshot {
    int width = 0;
    int height = 0;
    std::vector<DWORD> pixelsTopDown;
};

bool SnapshotBitmapPixels(HBITMAP hBitmap, PixelSnapshot& out) {
    if (!hBitmap) return false;
    BITMAP bm = {};
    if (GetObject(hBitmap, sizeof(bm), &bm) != sizeof(bm) ||
        bm.bmWidth <= 0 || bm.bmHeight == 0) {
        return false;
    }

    std::unique_ptr<Gdiplus::Bitmap> gdip(Gdiplus::Bitmap::FromHBITMAP(hBitmap, nullptr));
    if (!gdip || gdip->GetLastStatus() != Gdiplus::Ok) {
        return false;
    }

    const UINT w = gdip->GetWidth();
    const UINT h = gdip->GetHeight();
    if (w == 0 || h == 0) return false;

    Gdiplus::Rect lockRect(0, 0, static_cast<INT>(w), static_cast<INT>(h));
    Gdiplus::BitmapData data = {};
    if (gdip->LockBits(&lockRect, Gdiplus::ImageLockModeRead, PixelFormat32bppRGB, &data) != Gdiplus::Ok) {
        return false;
    }

    out.width = static_cast<int>(w);
    out.height = static_cast<int>(h);
    out.pixelsTopDown.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
    const BYTE* srcBase = static_cast<const BYTE*>(data.Scan0);
    for (UINT y = 0; y < h; ++y) {
        const BYTE* row = srcBase + static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(data.Stride);
        std::memcpy(
            out.pixelsTopDown.data() + static_cast<size_t>(y) * static_cast<size_t>(w),
            row,
            static_cast<size_t>(w) * sizeof(DWORD));
    }
    gdip->UnlockBits(&data);
    return true;
}

bool GetPngEncoderClsid(CLSID& clsid) {
    UINT num = 0;
    UINT size = 0;
    Gdiplus::GetImageEncodersSize(&num, &size);
    if (size == 0) return false;
    std::vector<BYTE> buf(size);
    auto* info = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
    if (Gdiplus::GetImageEncoders(num, size, info) != Gdiplus::Ok) return false;
    for (UINT i = 0; i < num; ++i) {
        if (info[i].MimeType && wcscmp(info[i].MimeType, L"image/png") == 0) {
            clsid = info[i].Clsid;
            return true;
        }
    }
    return false;
}

std::string Base64Encode(const BYTE* data, size_t len) {
    static constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    for (size_t i = 0; i < len; i += 3) {
        const uint32_t b0 = data[i];
        const uint32_t b1 = (i + 1 < len) ? data[i + 1] : 0;
        const uint32_t b2 = (i + 2 < len) ? data[i + 2] : 0;
        const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
        out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
        out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
        out.push_back((i + 1 < len) ? kAlphabet[(triple >> 6) & 0x3F] : '=');
        out.push_back((i + 2 < len) ? kAlphabet[triple & 0x3F] : '=');
    }
    return out;
}

std::string EncodePixelsToPngBase64(PixelSnapshot& snap) {
    if (snap.width <= 0 || snap.height <= 0 || snap.pixelsTopDown.empty()) return {};
    CLSID pngClsid = {};
    if (!GetPngEncoderClsid(pngClsid)) return {};

    Gdiplus::Bitmap bmp(
        snap.width,
        snap.height,
        snap.width * 4,
        PixelFormat32bppRGB,
        reinterpret_cast<BYTE*>(snap.pixelsTopDown.data()));
    if (bmp.GetLastStatus() != Gdiplus::Ok) return {};

    IStream* stream = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) || !stream) return {};
    if (bmp.Save(stream, &pngClsid, nullptr) != Gdiplus::Ok) {
        stream->Release();
        return {};
    }
    HGLOBAL hMem = nullptr;
    if (FAILED(GetHGlobalFromStream(stream, &hMem)) || !hMem) {
        stream->Release();
        return {};
    }
    const SIZE_T sz = GlobalSize(hMem);
    const void* ptr = GlobalLock(hMem);
    std::string b64;
    if (ptr && sz > 0) {
        b64 = Base64Encode(static_cast<const BYTE*>(ptr), static_cast<size_t>(sz));
    }
    if (ptr) GlobalUnlock(hMem);
    stream->Release();
    return b64;
}

json BuildVisionRequestBody(
    const VisionEndpointConfig& cfg,
    const char* prompt,
    const std::string& pngBase64) {
    json body;
    if (cfg.adapterKind == TranslationAdapterKind::OllamaChat) {
        body = {
            {"model", WideToUtf8(cfg.model)},
            {"stream", false},
            {"messages", json::array({
                {
                    {"role", "user"},
                    {"content", prompt},
                    {"images", json::array({pngBase64})}
                }
            })},
            {"options", {{"temperature", 0.0}}}
        };
    } else {
        body = {
            {"model", WideToUtf8(cfg.model)},
            {"temperature", 0.0},
            {"messages", json::array({
                {
                    {"role", "user"},
                    {"content", json::array({
                        {{"type", "text"}, {"text", prompt}},
                        {{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64," + pngBase64}}}}
                    })}
                }
            })}
        };
    }
    ApplyReasoningWireFormatToJson(cfg.profile, cfg.capabilities, body);
    return body;
}

std::string ExtractVisionContentText(
    TranslationAdapterKind adapterKind,
    const json& parsed) {
    if (adapterKind == TranslationAdapterKind::OllamaChat) {
        if (parsed.contains("message") && parsed["message"].is_object()) {
            const auto& msg = parsed["message"];
            if (msg.contains("content") && msg["content"].is_string()) {
                return msg["content"].get<std::string>();
            }
        }
        return {};
    }

    if (parsed.contains("choices") && parsed["choices"].is_array() && !parsed["choices"].empty()) {
        const auto& choice = parsed["choices"][0];
        if (choice.is_object() && choice.contains("message") && choice["message"].is_object()) {
            const auto& msg = choice["message"];
            if (msg.contains("content")) {
                if (msg["content"].is_string()) {
                    return msg["content"].get<std::string>();
                }
                if (msg["content"].is_array()) {
                    std::string merged;
                    for (const auto& part : msg["content"]) {
                        if (part.is_object() && part.contains("text") && part["text"].is_string()) {
                            merged += part["text"].get<std::string>();
                        }
                    }
                    return merged;
                }
            }
        }
    }
    return {};
}

} // namespace

struct VisionOcrPortAdapter::ActiveState {
    struct WorkerEntry {
        std::shared_ptr<std::atomic<bool>> done;
        std::jthread thread;
    };

    struct InFlightRequest {
        uint64_t id = 0;
        std::shared_ptr<AsyncHttpRequest> req;
    };

    std::atomic<bool> stopping{false};
    std::mutex mtx;
    uint64_t nextReqId = 1;
    std::vector<WorkerEntry> workers;
    std::vector<InFlightRequest> inFlight;
    std::vector<uint64_t> completedBeforeInsert;
};

VisionOcrPortAdapter::VisionOcrPortAdapter(ConfigResolver resolver)
    : resolver_(std::move(resolver)),
      activeState_(std::make_shared<ActiveState>()) {}

VisionOcrPortAdapter::~VisionOcrPortAdapter() {
    if (!activeState_) return;
    activeState_->stopping.store(true, std::memory_order_release);

    std::vector<ActiveState::WorkerEntry> workersToJoin;
    std::vector<std::shared_ptr<AsyncHttpRequest>> requestsToCancel;
    {
        std::lock_guard<std::mutex> lock(activeState_->mtx);
        workersToJoin = std::move(activeState_->workers);
        requestsToCancel.reserve(activeState_->inFlight.size());
        for (const auto& item : activeState_->inFlight) {
            if (item.req) requestsToCancel.push_back(item.req);
        }
    }

    for (const auto& req : requestsToCancel) {
        req->Cancel();
    }
    for (auto& w : workersToJoin) {
        w.thread.request_stop();
        if (w.thread.joinable()) w.thread.join();
    }

    std::vector<std::shared_ptr<AsyncHttpRequest>> remainingToJoin;
    {
        std::lock_guard<std::mutex> lock(activeState_->mtx);
        remainingToJoin.reserve(activeState_->inFlight.size());
        for (const auto& item : activeState_->inFlight) {
            if (item.req) remainingToJoin.push_back(item.req);
        }
    }
    for (const auto& req : remainingToJoin) {
        req->Cancel();
        req->Join();
    }
}

bool VisionOcrPortAdapter::IsAvailable() const {
    if (!resolver_) return false;
    VisionEndpointConfig cfg;
    return resolver_(cfg) && !cfg.url.empty() && !cfg.model.empty();
}

void VisionOcrPortAdapter::RecognizeVision(
    HBITMAP hBitmap,
    ocr::VisionOcrTask task,
    std::function<void(ocr::VisionOcrResult)> callback) {
    VisionEndpointConfig cfg;
    if (!resolver_ || !resolver_(cfg) || cfg.url.empty() || cfg.model.empty()) {
        ocr::VisionOcrResult r;
        r.needsConfigGuidance = true;
        r.error = S::IsChinese()
            ? L"\u5F53\u524D\u7FFB\u8BD1 Provider \u4E0D\u652F\u6301\u89C6\u89C9\u591A\u6A21\u6001\u8F93\u5165\u6216\u672A\u914D\u7F6E API Key\u3002"
            : L"Active translation provider does not support vision input or lacks an API key.";
        if (callback) callback(std::move(r));
        return;
    }

    PixelSnapshot snapshot;
    if (!SnapshotBitmapPixels(hBitmap, snapshot)) {
        ocr::VisionOcrResult r;
        r.error = S::IsChinese() ? L"\u51C6\u5907\u56FE\u50CF\u5931\u8D25\u3002" : L"Failed to prepare image.";
        if (callback) callback(std::move(r));
        return;
    }

    auto state = activeState_;
    if (!state || state->stopping.load(std::memory_order_acquire)) {
        ocr::VisionOcrResult r;
        r.error = S::IsChinese() ? L"\u89C6\u89C9\u8BC6\u522B\u5DF2\u53D6\u6D88\u3002" : L"Vision recognition was cancelled.";
        if (callback) callback(std::move(r));
        return;
    }

    std::vector<ActiveState::WorkerEntry> finishedWorkers;
    auto workerDone = std::make_shared<std::atomic<bool>>(false);
    {
        std::lock_guard<std::mutex> lock(state->mtx);
        if (state->stopping.load(std::memory_order_acquire)) {
            ocr::VisionOcrResult r;
            r.error = S::IsChinese() ? L"\u89C6\u89C9\u8BC6\u522B\u5DF2\u53D6\u6D88\u3002" : L"Vision recognition was cancelled.";
            if (callback) callback(std::move(r));
            return;
        }
        auto it = state->workers.begin();
        while (it != state->workers.end()) {
            if (it->done && it->done->load(std::memory_order_acquire)) {
                finishedWorkers.push_back(std::move(*it));
                it = state->workers.erase(it);
            } else {
                ++it;
            }
        }

        ActiveState::WorkerEntry entry;
        entry.done = workerDone;
        entry.thread = std::jthread(
            [state, workerDone, cfg = std::move(cfg), snapshot = std::move(snapshot), task,
             cb = std::move(callback)](std::stop_token st) mutable {
                struct DoneGuard {
                    std::shared_ptr<std::atomic<bool>> flag;
                    ~DoneGuard() {
                        if (flag) flag->store(true, std::memory_order_release);
                    }
                } doneGuard{ workerDone };

                if (st.stop_requested() || state->stopping.load(std::memory_order_acquire)) {
                    ocr::VisionOcrResult r;
                    r.error = S::IsChinese() ? L"\u89C6\u89C9\u8BC6\u522B\u5DF2\u53D6\u6D88\u3002" : L"Vision recognition was cancelled.";
                    if (cb) cb(std::move(r));
                    return;
                }

                const std::string b64 = EncodePixelsToPngBase64(snapshot);
                snapshot.pixelsTopDown.clear();
                snapshot.pixelsTopDown.shrink_to_fit();
                if (b64.empty()) {
                    ocr::VisionOcrResult r;
                    r.error = S::IsChinese() ? L"\u7F16\u7801\u56FE\u50CF\u5931\u8D25\u3002" : L"Failed to encode image.";
                    if (cb) cb(std::move(r));
                    return;
                }

                const char* prompt = (task == ocr::VisionOcrTask::TableMarkdown)
                    ? "Extract the table in this image faithfully as a clean GitHub-Flavored Markdown table. Output only the Markdown table with no commentary."
                    : "Recognize the mathematical formula in this image and output valid LaTeX code only (no prose or explanation).";

                const json body = BuildVisionRequestBody(cfg, prompt, b64);
                const std::string bodyText = body.dump();

                std::vector<std::wstring> headers = { L"Content-Type: application/json" };
                if (!cfg.authHeaderName.empty() && !cfg.authHeaderValue.empty()) {
                    headers.push_back(cfg.authHeaderName + L": " + cfg.authHeaderValue);
                }

                HttpRequestOptions opts;
                opts.timeoutMs = 15000;
                opts.receiveTimeoutMs = cfg.timeoutMs > 0 ? cfg.timeoutMs : 45000;

                if (st.stop_requested() || state->stopping.load(std::memory_order_acquire)) {
                    ocr::VisionOcrResult r;
                    r.error = S::IsChinese() ? L"\u89C6\u89C9\u8BC6\u522B\u5DF2\u53D6\u6D88\u3002" : L"Vision recognition was cancelled.";
                    if (cb) cb(std::move(r));
                    return;
                }

                uint64_t reqId = 0;
                {
                    std::lock_guard<std::mutex> lock(state->mtx);
                    reqId = state->nextReqId++;
                }

                const TranslationAdapterKind adapterKind = cfg.adapterKind;
                auto httpReq = AsyncHttpRequest::StartPost(
                    cfg.url,
                    bodyText,
                    std::move(headers),
                    opts,
                    [state, reqId, adapterKind, task, cb = std::move(cb)](HttpResponse resp) mutable {
                        {
                            std::lock_guard<std::mutex> lock(state->mtx);
                            const size_t removed = std::erase_if(
                                state->inFlight,
                                [reqId](const ActiveState::InFlightRequest& item) {
                                    return item.id == reqId;
                                });
                            if (removed == 0) {
                                state->completedBeforeInsert.push_back(reqId);
                            }
                        }

                        ocr::VisionOcrResult res;
                        if (!resp.error.empty() || resp.statusCode < 200 || resp.statusCode >= 300) {
                            const std::wstring detail = ProviderErrorDetail(resp);
                            res.error = !detail.empty()
                                ? detail
                                : (!resp.error.empty()
                                    ? resp.error
                                    : (S::IsChinese() ? L"\u89C6\u89C9\u6A21\u578B\u8BF7\u6C42\u5931\u8D25\u3002" : L"Vision model request failed."));
                            if (cb) cb(std::move(res));
                            return;
                        }
                        try {
                            const json parsed = json::parse(resp.body);
                            const std::string text = ExtractVisionContentText(adapterKind, parsed);
                            const std::wstring wtext = Utf8ToWide(text);
                            if (wtext.empty()) {
                                res.error = S::IsChinese() ? L"\u89C6\u89C9\u6A21\u578B\u8FD4\u56DE\u4E3A\u7A7A\u3002" : L"Vision model returned empty content.";
                                if (cb) cb(std::move(res));
                                return;
                            }
                            res = BuildVisionOcrResultFromOcrOutput(task, true, wtext, {}, L"", false);
                        } catch (...) {
                            res.error = S::IsChinese() ? L"\u89E3\u6790\u89C6\u89C9\u6A21\u578B\u54CD\u5E94\u5931\u8D25\u3002" : L"Failed to parse vision response.";
                        }
                        if (cb) cb(std::move(res));
                    });

                bool cancelNow = false;
                {
                    std::lock_guard<std::mutex> lock(state->mtx);
                    auto doneIt = std::find(
                        state->completedBeforeInsert.begin(),
                        state->completedBeforeInsert.end(),
                        reqId);
                    if (doneIt != state->completedBeforeInsert.end()) {
                        state->completedBeforeInsert.erase(doneIt);
                    } else if (state->stopping.load(std::memory_order_acquire) || st.stop_requested()) {
                        cancelNow = true;
                    } else if (httpReq) {
                        state->inFlight.push_back(ActiveState::InFlightRequest{ reqId, httpReq });
                    }
                }
                if (cancelNow && httpReq) {
                    httpReq->Cancel();
                }
            });
        state->workers.push_back(std::move(entry));
    }
    for (auto& w : finishedWorkers) {
        if (w.thread.joinable()) w.thread.join();
    }
}

} // namespace translation
