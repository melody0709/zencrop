#include "TranslationCoordinator.h"

#include "TranslationEngineFactory.h"
#include "TranslationBudget.h"
#include "TranslationDiagnostics.h"
#include "TranslationUntranslatable.h"
#include "TranslationProviderCatalog.h"
#include "TranslationCredentialStore.h"
#include "OfflineDictionaryStore.h"
#include "MinimalTranslationOverlayWindow.h"
#include "TranslationPreflight.h"
#include "TranslationSourcePreprocessor.h"
#include "TranslationTextUtils.h"
#include "AppMessages.h"
#include "Settings.h"
#include "Strings.h"
#include "image/BitmapCodec.h"
#include "ocr/LocalRaster.h"
#include "ocr/OcrResultDisplayPolicy.h"
#include "ocr/engine/OcrEngine.h"
#include "ocr/OcrUtils.h"
#include "core/Utils.h"
#include "core/WideTextOps.h"
#include "core/GdiHandles.h"
#include "selection/SelectionTypes.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <memory>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#include <icu.h>

namespace translation {

struct OcrDeliveryGate {
    std::mutex mutex;
    bool closed = false;
};

// Publishes the first non-empty streaming snapshot immediately, then coalesces
// subsequent updates at 25 Hz (40 ms) using a one-shot threadpool timer (zero
// idle wakeups) and monotonic sequence numbers so late callbacks can never
// rewind the UI backward.
struct StreamProgressThrottler {
    using EmitFn = std::function<void(uint64_t, const std::wstring&)>;
    static constexpr DWORD kIntervalMs = 40;

    explicit StreamProgressThrottler(EmitFn emit) : emit_(std::move(emit)) {
        tpTimer_ = CreateThreadpoolTimer(&StreamProgressThrottler::OnTimer, this, nullptr);
    }

    ~StreamProgressThrottler() {
        Stop();
    }

    void Push(const std::wstring& text) {
        if (text.empty()) return;
        std::wstring immediate;
        uint64_t seq = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_) return;
            const ULONGLONG now = GetTickCount64();
            if (!emittedFirst_ || (now >= lastEmitTick_ && now - lastEmitTick_ >= kIntervalMs)) {
                emittedFirst_ = true;
                lastEmitTick_ = now;
                hasPending_ = false;
                pendingText_.clear();
                seq = ++nextSeq_;
                immediate = text;
                if (tpTimer_) SetThreadpoolTimer(tpTimer_, nullptr, 0, 0);
            } else {
                pendingText_ = text;
                const bool wasPending = hasPending_;
                hasPending_ = true;
                if (!wasPending && tpTimer_) {
                    const DWORD due = static_cast<DWORD>(kIntervalMs - (now - lastEmitTick_));
                    const LONGLONG rel100ns = -static_cast<LONGLONG>(due > 0 ? due : 1) * 10000LL;
                    FILETIME ft = {};
                    ft.dwLowDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(rel100ns) & 0xFFFFFFFFULL);
                    ft.dwHighDateTime = static_cast<DWORD>(static_cast<ULONGLONG>(rel100ns) >> 32);
                    SetThreadpoolTimer(tpTimer_, &ft, 0, 5);
                }
            }
        }
        if (!immediate.empty() && emit_) {
            emit_(seq, immediate);
        }
    }

    void Stop() {
        PTP_TIMER timerToClose = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopped_ && !tpTimer_) return;
            stopped_ = true;
            hasPending_ = false;
            pendingText_.clear();
            timerToClose = std::exchange(tpTimer_, nullptr);
        }
        if (timerToClose) {
            SetThreadpoolTimer(timerToClose, nullptr, 0, 0);
            WaitForThreadpoolTimerCallbacks(timerToClose, TRUE);
            CloseThreadpoolTimer(timerToClose);
        }
    }

private:
    static VOID CALLBACK OnTimer(PTP_CALLBACK_INSTANCE, PVOID parameter, PTP_TIMER) {
        auto* self = static_cast<StreamProgressThrottler*>(parameter);
        if (!self) return;
        std::wstring snapshot;
        uint64_t seq = 0;
        {
            std::lock_guard<std::mutex> lock(self->mutex_);
            if (self->stopped_ || !self->hasPending_) return;
            snapshot = std::move(self->pendingText_);
            self->pendingText_.clear();
            self->hasPending_ = false;
            self->lastEmitTick_ = GetTickCount64();
            seq = ++self->nextSeq_;
        }
        if (!snapshot.empty() && self->emit_) {
            self->emit_(seq, snapshot);
        }
    }

    EmitFn emit_;
    std::mutex mutex_;
    bool stopped_ = false;
    bool emittedFirst_ = false;
    bool hasPending_ = false;
    uint64_t nextSeq_ = 0;
    ULONGLONG lastEmitTick_ = 0;
    std::wstring pendingText_;
    PTP_TIMER tpTimer_ = nullptr;
};

namespace {

std::wstring InferLocalSourceLanguage(
    const std::wstring& text, const std::wstring& explicitSourceLanguage) {
    if (!explicitSourceLanguage.empty() && explicitSourceLanguage != L"auto") {
        return explicitSourceLanguage;
    }
    size_t han = 0, kana = 0, hangul = 0, latin = 0;
    for (const wchar_t ch : text) {
        const unsigned int u = static_cast<unsigned int>(ch);
        if ((u >= 0x4E00 && u <= 0x9FFF) || (u >= 0x3400 && u <= 0x4DBF)) ++han;
        else if ((u >= 0x3040 && u <= 0x30FF) || (u >= 0x31F0 && u <= 0x31FF)) ++kana;
        else if (u >= 0xAC00 && u <= 0xD7AF) ++hangul;
        else if ((u >= L'A' && u <= L'Z') || (u >= L'a' && u <= L'z')) ++latin;
    }
    if (kana > 0) return L"ja";
    if (hangul > 0) return L"ko";
    if (han > 0 && han * 3 >= latin) return L"zh-Hans";
    if (latin > 0) return L"en";
    return L"und";
}

// Screenshot translation v1 coordinator implementation.

constexpr size_t kMaxSegmentChars = 4000;
constexpr size_t kMaxBatchChars = 12000;
constexpr size_t kMaxCumulativeStreamUtf8Bytes = 256u * 1024u;
constexpr size_t kPreferredBreakSearchChars = 512;
constexpr DWORD kMinimumImageOcrWatchdogMs = 90000;
constexpr DWORD kMinimumDocumentOcrWatchdogMs = 150000;
// Content-class retry quota, independent from the transport-class quota in
// TranslationBudget::maxAttempts. The evidence for retrying a protocol/content
// failure is direct: the user's "translate again" succeeds. A strict response
// schema cannot remove these failures either, because the schema constrains the
// shape (id from an enum, text is a string) and cannot express "each id exactly
// once" or "text is non-empty".
constexpr int kContentRetryQuota = 1;

// Transmission failures: retrying is what turns "the user pressed translate
// again" into an automatic recovery. RateLimited/Server have documented
// provider meanings (429 TPM limit, 503 model overloaded).
bool IsTransportRetryableFailure(ErrorCode code) {
    switch (code) {
    case ErrorCode::Timeout:
    case ErrorCode::Network:
    case ErrorCode::Server:
    case ErrorCode::RateLimited:
        return true;
    default:
        return false;
    }
}

// Content/protocol failures: the request was delivered but the response did not
// satisfy the contract, so a resample can succeed.
bool IsContentRetryableFailure(ErrorCode code) {
    switch (code) {
    case ErrorCode::ContentContract:
    case ErrorCode::InvalidJson:
    case ErrorCode::SchemaMismatch:
    case ErrorCode::EmptyContent:
        return true;
    default:
        return false;
    }
}

std::wstring StageText(const wchar_t* chinese, const wchar_t* english) {
    return S::IsChinese() ? chinese : english;
}

struct SourceSplitPlan {
    std::vector<std::wstring> chunks;
    std::vector<std::wstring> breaksAfter;
    std::wstring leadingBreaks;
    std::wstring trailingBreaks;
};

struct CharacterBreakApi {
    // Optional system API: do not add a loader dependency that prevents startup
    // on older Windows. Missing segmentation keeps the source whole below.
    HMODULE module = LoadLibraryExW(L"icu.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    decltype(&ubrk_open) open =
        module ? reinterpret_cast<decltype(open)>(GetProcAddress(module, "ubrk_open")) : nullptr;
    decltype(&ubrk_close) close =
        module ? reinterpret_cast<decltype(close)>(GetProcAddress(module, "ubrk_close")) : nullptr;
    decltype(&ubrk_isBoundary) isBoundary =
        module ? reinterpret_cast<decltype(isBoundary)>(GetProcAddress(module, "ubrk_isBoundary")) : nullptr;
    decltype(&ubrk_preceding) preceding =
        module ? reinterpret_cast<decltype(preceding)>(GetProcAddress(module, "ubrk_preceding")) : nullptr;
    decltype(&ubrk_following) following =
        module ? reinterpret_cast<decltype(following)>(GetProcAddress(module, "ubrk_following")) : nullptr;

    ~CharacterBreakApi() {
        if (module)
            FreeLibrary(module);
    }
};

bool IsPreferredBreakAfter(wchar_t value) {
    switch (value) {
    case L'\r':
    case L'\n':
    case L' ':
    case L'\t':
    case L'.':
    case L'!':
    case L'?':
    case L';':
    case L':':
    case L',':
    case 0x3002: // ideographic full stop
    case 0xFF01: // full-width exclamation mark
    case 0xFF1F: // full-width question mark
    case 0xFF0C: // full-width comma
    case 0x3001: // ideographic comma
        return true;
    default:
        return false;
    }
}

size_t FindSafeChunkEnd(const std::wstring &text, size_t start, const CharacterBreakApi &api,
                        UBreakIterator *iterator) {
    const size_t hardEnd = (std::min)(start + kMaxSegmentChars, text.size());
    if (hardEnd >= text.size()) return text.size();

    size_t candidate = hardEnd;
    const size_t searchStart = candidate > kPreferredBreakSearchChars
        ? (std::max)(start, candidate - kPreferredBreakSearchChars) : start;
    for (size_t position = candidate; position > searchStart; --position) {
        if (IsPreferredBreakAfter(text[position - 1])) {
            candidate = position;
            break;
        }
    }
    if (!api.isBoundary(iterator, static_cast<int32_t>(candidate))) {
        const int32_t previous = api.preceding(iterator, static_cast<int32_t>(candidate));
        candidate = previous == UBRK_DONE ? start : static_cast<size_t>(previous);
    }
    if (candidate > start) return candidate;

    // A pathological grapheme sequence can be longer than the soft budget.
    // Prefer one whole sequence over emitting isolated UTF-16 code units.
    const int32_t next = api.following(iterator, static_cast<int32_t>(hardEnd));
    return next == UBRK_DONE ? text.size() : static_cast<size_t>(next);
}

void AppendSourceChunks(SourceSplitPlan& plan, const std::wstring& text) {
    if (text.empty())
        return;
    if (text.size() <= kMaxSegmentChars) {
        plan.chunks.push_back(text);
        plan.breaksAfter.emplace_back();
        return;
    }
    static const CharacterBreakApi api;
    // ponytail: missing ICU keeps the whole line; the existing batch limit
    // rejects oversized input visibly rather than guessing a character boundary.
    if (text.size() > INT32_MAX || !api.open || !api.close || !api.isBoundary || !api.preceding || !api.following) {
        plan.chunks.push_back(text);
        plan.breaksAfter.emplace_back();
        return;
    }
    const std::u16string utf16(text.begin(), text.end());
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<UBreakIterator, decltype(api.close)> iterator(
        api.open(UBRK_CHARACTER, "root", utf16.data(), static_cast<int32_t>(utf16.size()), &status), api.close);
    if (U_FAILURE(status) || !iterator) {
        plan.chunks.push_back(text);
        plan.breaksAfter.emplace_back();
        return;
    }
    for (size_t start = 0; start < text.size();) {
        const size_t end = FindSafeChunkEnd(text, start, api, iterator.get());
        if (end <= start) return;
        plan.chunks.push_back(text.substr(start, end - start));
        plan.breaksAfter.emplace_back();
        start = end;
    }
}

SourceSplitPlan SplitSourceText(const std::wstring& source, bool preserveParagraphs) {
    SourceSplitPlan plan;
    if (!preserveParagraphs) {
        // Even with paragraph preservation disabled, a local address must not
        // get merged into a provider request on expansion or retranslation.
        bool hasAddress = false;
        for (size_t start = 0; start < source.size();) {
            const size_t end = (std::min)(source.find_first_of(L"\r\n", start), source.size());
            if (IsStandaloneTranslationAddress(std::wstring_view(source).substr(start, end - start))) {
                hasAddress = true;
                break;
            }
            start = end + 1;
        }
        if (!hasAddress) {
            AppendSourceChunks(plan, source);
            return plan;
        }
    }

    std::wstring pendingBreaks;
    size_t start = 0;
    while (start < source.size()) {
        size_t end = start;
        while (end < source.size() && source[end] != L'\r' && source[end] != L'\n') {
            ++end;
        }
        const std::wstring line = source.substr(start, end - start);
        if (!line.empty()) {
            if (plan.chunks.empty()) {
                plan.leadingBreaks += pendingBreaks;
            } else {
                plan.breaksAfter.back() += pendingBreaks;
            }
            pendingBreaks.clear();
            if (IsStandaloneTranslationAddress(line)) {
                plan.chunks.push_back(line);
                plan.breaksAfter.emplace_back();
            } else {
                AppendSourceChunks(plan, line);
            }
        }

        if (end >= source.size()) break;
        if (source[end] == L'\r' && end + 1 < source.size() && source[end + 1] == L'\n') {
            ++end;
        }
        pendingBreaks += L"\r\n";
        start = end + 1;
    }
    plan.trailingBreaks = std::move(pendingBreaks);
    return plan;
}

enum class OcrDeliveryStatus {
    Delivered,
    Closed,
    Failed,
};

OcrDeliveryStatus PostOcrResult(
    const std::shared_ptr<OcrDeliveryGate>& gate,
    uint64_t generation,
    OcrOutput result,
    UINT completionMessage,
    uint64_t sessionId = 0) {
    if (!gate) return OcrDeliveryStatus::Failed;
    std::lock_guard<std::mutex> lock(gate->mutex);
    if (gate->closed) return OcrDeliveryStatus::Closed;

    // OCR callbacks are terminal for one recognition attempt. Claim the gate
    // before allocating/posting so a timeout and a late worker completion can
    // never both enter the UI queue.
    gate->closed = true;
    const HWND mainWindow = GetAppMainHwnd();
    if (!mainWindow || !IsWindow(mainWindow)) {
        return OcrDeliveryStatus::Failed;
    }
    // A quick OCR review session carries its session id in the payload so the
    // composition root can route it to the owning window; the shared messages
    // keep their generation-only shape.
    const bool sessionScoped = completionMessage == WM_APP_OCR_REVIEW_OCR_DONE;
    OcrReviewOcrCompletion* sessionHeap = nullptr;
    OcrOutput* heap = nullptr;
    try {
        if (sessionScoped) {
            sessionHeap = new OcrReviewOcrCompletion{
                sessionId, generation, std::move(result)};
        } else {
            heap = new OcrOutput(std::move(result));
        }
    } catch (...) {
        return OcrDeliveryStatus::Failed;
    }
    if (!completionMessage || !PostMessageW(mainWindow, completionMessage,
            static_cast<WPARAM>(sessionScoped ? sessionId : generation),
            reinterpret_cast<LPARAM>(sessionScoped ? static_cast<void*>(sessionHeap) : static_cast<void*>(heap)))) {
        delete sessionHeap;
        delete heap;
        return OcrDeliveryStatus::Failed;
    }
    return OcrDeliveryStatus::Delivered;
}

bool PostTranslationResult(
    uint64_t generation,
    TranslationResult result,
    UINT completionMessage,
    uint64_t sessionId = 0) {
    const HWND mainWindow = GetAppMainHwnd();
    if (!mainWindow || !IsWindow(mainWindow)) return false;
    const bool sessionScoped = completionMessage == WM_APP_OCR_REVIEW_TRANSLATION_DONE;
    OcrReviewTranslationCompletion* sessionHeap = nullptr;
    TranslationResult* heap = nullptr;
    try {
        if (sessionScoped) {
            sessionHeap = new OcrReviewTranslationCompletion{sessionId, generation, std::move(result)};
        } else {
            heap = new TranslationResult(std::move(result));
        }
    } catch (...) {
        return false;
    }
    if (!completionMessage || !PostMessageW(mainWindow, completionMessage,
            static_cast<WPARAM>(sessionScoped ? sessionId : generation),
            reinterpret_cast<LPARAM>(sessionScoped ? static_cast<void*>(sessionHeap) : static_cast<void*>(heap)))) {
        delete sessionHeap;
        delete heap;
        return false;
    }
    return true;
}

void ReportResultWindowDeliveryFailure(
    HWND resultWindow, uint64_t workflowGeneration,
    const std::wstring& message, bool retryOcr,
    const std::shared_ptr<std::atomic_bool>& reviewDeliveryFailed) {
    if (reviewDeliveryFailed) {
        reviewDeliveryFailed->store(true);
        return;
    }
    try {
        if (!TranslationResultWindow::PostAsyncError(
                resultWindow, workflowGeneration, message, retryOcr)) {
            OutputDebugStringW((L"[Translation] " + message +
                L" (result-window fallback delivery failed)\n").c_str());
        }
    } catch (...) {
        // OCR/HTTP callbacks run on worker threads. Diagnostics must never let
        // an allocation or UI-delivery exception escape into those workers.
        OutputDebugStringW(L"[Translation] result-window delivery exception\n");
    }
}

void DiscardPendingTranslationMessages(
    HWND hwnd,
    UINT ocrCompletionMessage,
    UINT translationCompletionMessage) {
    // A destroyed composition-root HWND cannot be passed to PeekMessage as a
    // filter. The caller supplies the message ids owned by this coordinator;
    // fall back to the current thread queue when the published handle is invalid.
    const HWND filter = hwnd && IsWindow(hwnd) ? hwnd : nullptr;
    MSG message = {};
    if (ocrCompletionMessage) {
        while (PeekMessageW(&message, filter,
            ocrCompletionMessage, ocrCompletionMessage, PM_REMOVE)) {
            delete reinterpret_cast<OcrOutput*>(message.lParam);
        }
    }
    if (translationCompletionMessage) {
        while (PeekMessageW(&message, filter,
            translationCompletionMessage, translationCompletionMessage, PM_REMOVE)) {
            delete reinterpret_cast<TranslationResult*>(message.lParam);
        }
    }
}

} // namespace

TranslationCoordinator::TranslationCoordinator(Dependencies dependencies)
    : dependencies_(std::move(dependencies)) {}

TranslationCoordinator::~TranslationCoordinator() {
    Shutdown();
}

bool TranslationCoordinator::Start(HWND owner, RECT sourceRect, HBITMAP hBitmap) {
    if (!hBitmap || shuttingDown_) return false;
    CleanupInvalid();
    const bool reuseWindow = sourceMode_ == TranslationSourceMode::OcrImage &&
        resultWindow_ && resultWindow_->IsValid();
    POINT retainedWindowPosition = {};
    bool retainedWindowPositionValid = false;
    if (reuseWindow) {
        RECT currentWindowRect = {};
        if (GetWindowRect(resultWindow_->WindowHandle(), &currentWindowRect)) {
            retainedWindowPosition = {
                currentWindowRect.left, currentWindowRect.top};
            retainedWindowPositionValid = true;
        }
    }
    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    if (!reuseWindow && resultWindow_) resultWindow_.reset();
    embeddedMode_ = false;
    sourceMode_ = TranslationSourceMode::OcrImage;
    embeddedSink_ = nullptr;
    ClearTranslationTextState();

    ++generation_;
    active_ = false;
    owner_ = owner;
    sourceRect_ = sourceRect;
    completionOcrMessage_ = WM_APP_SCREENSHOT_TRANSLATION_OCR_DONE;
    completionTranslationMessage_ = WM_APP_SCREENSHOT_TRANSLATION_DONE;
    settings_ = LoadTranslationSettings();
    ReleaseOcrSourceBitmap();

    if (!settings_.enabled) {
        ShowError(StageText(L"请先在设置中启用截图翻译。", L"Enable screenshot translation in Settings first."));
        return false;
    }
    const auto* provider = FindActiveTranslationProvider(settings_);
    if (!provider || !provider->enabled) {
        ShowError(StageText(L"请先在设置中配置可用的翻译 Provider。",
                            L"Configure an enabled translation provider in Settings first."));
        return false;
    }
    std::wstring providerError;
    if (!IsSupportedProviderProfile(*provider, &providerError)) {
        ShowError(providerError.empty()
            ? StageText(L"\u7ffb\u8bd1 Provider \u914d\u7f6e\u65e0\u6548\u3002",
                        L"The active translation provider configuration is invalid.")
            : providerError);
        return false;
    }
    if (!dependencies_.translationEngine &&
        TranslationAuthUsesCredential(provider->authMode) &&
        !TranslationCredentialStore::HasKeyAtTarget(provider->credentialRef)) {
        ShowError(StageText(L"请先配置当前翻译 Provider 的 API Key。",
                            L"Configure the active translation provider API key first."));
        return false;
    }

    selectedSourceLanguage_ = NormalizeLanguageCode(settings_.sourceLanguage, true);
    selectedTargetLanguage_ = NormalizeLanguageCode(settings_.targetLanguage, false);
    resolvedTargetLanguage_.clear();
    if (selectedSourceLanguage_ != L"auto" && selectedTargetLanguage_ != L"auto" &&
        selectedSourceLanguage_ == selectedTargetLanguage_) {
        ShowError(StageText(L"源语言和目标语言不能相同。",
                            L"Source and target languages must be different."));
        return false;
    }

    ocrSourceBitmap_ = DuplicateHBitmap(hBitmap);
    if (!ocrSourceBitmap_) {
        ShowError(StageText(L"无法准备截图供 OCR 使用。", L"Failed to prepare the screenshot for OCR."));
        return false;
    }

    OcrSettings ocrSettings = LoadOcrSettings();
    const auto selection = dependencies_.ocrEngine
        ? OcrEngineSelection{dependencies_.ocrEngine, dependencies_.ocrEngine->Name()}
        : SelectOcrEngineForRoute(ocrSettings, settings_.ocrRoute);
    ocrEngine_ = selection.engine;
    ocrDisplayLabel_ = selection.displayLabel;
    const bool available = ocrEngine_ &&
        (dependencies_.ocrEngine || ocrEngine_->IsAvailable() ||
            selection.displayLabel == L"ppocrv6_onnx");
    if (!available) {
        ReleaseOcrSourceBitmap();
        ShowError(StageText(L"当前 OCR 引擎不可用。", L"The selected OCR engine is not available."));
        return false;
    }

    request_ = {};
    request_.sourceLanguage = selectedSourceLanguage_;
    request_.targetLanguage = selectedTargetLanguage_;
    request_.preserveParagraphs = settings_.preserveParagraphs;

    const TranslationLaunchContext launchContext{
        TranslationSourceMode::OcrImage, sourceRect_};
    if (reuseWindow) {
        resultWindow_->PrepareForReuse(sourceRect_);
    } else {
        resultWindow_ = std::make_unique<TranslationResultWindow>(
            request_, launchContext, [this](TranslationResultWindow::Command command) {
                OnWindowCommand(command);
            });
        if (!resultWindow_ || !resultWindow_->IsValid()) {
            resultWindow_.reset();
            ShowError(StageText(L"无法创建翻译结果窗口。", L"Failed to create the translation result window."));
            ReleaseOcrSourceBitmap();
            return false;
        }
    }
    resultWindow_->SetWorkflowGeneration(generation_);
    resultWindow_->SetSourceLanguage(request_.sourceLanguage);
    resultWindow_->SetTargetLanguage(request_.targetLanguage);
    resultWindow_->SetProviderSelection(settings_.activeProviderId);
    resultWindow_->SetOcrEngineRoute(ocrDisplayLabel_);
    resultWindow_->SetOcrRouteSelection(settings_.ocrRoute);
    resultWindow_->SetAlwaysOnTop(settings_.resultOnTop);
    resultWindow_->SetShowWindowBorder(settings_.showWindowBorder);
    resultWindow_->SetShowSourceText(settings_.showSourceText);
    resultWindow_->SetBusy(true);
    resultWindow_->SetStage(StageText(L"正在识别文字…", L"Recognizing text..."));
    resultWindow_->BeginOcrElapsed();
    resultWindow_->SetRetryOcrMode(false);
    // Configure the dark, final initial state before exposing the HWND.
    resultWindow_->Show(GetAppMainHwnd(),
        retainedWindowPositionValid ? &retainedWindowPosition : nullptr);
    resultWindow_->SetReplacementTarget({}, L"");
    translationEngine_ = dependencies_.translationEngine;
    active_ = true;
    StartOcrRecognition(generation_);
    return true;
}

TranslationStartResult TranslationCoordinator::StartText(
    HWND owner,
    const TranslationLaunchContext& context,
    std::wstring sourceText) {
    selection::SelectionContent content;
    content.plainText = std::move(sourceText);
    return StartSelection(owner, context, std::move(content));
}

TranslationStartResult TranslationCoordinator::OpenOverlayResult(
    HWND owner, const TranslationLaunchContext& context, const MinimalOverlayHandover& handover) {
    if (shuttingDown_) return {false, TranslationStartError::ShuttingDown};
    TranslationLaunchContext selectedContext = context;
    selectedContext.mode = TranslationSourceMode::SelectedText;
    selectedContext.anchorRect = handover.anchorRect;
    const bool completed = handover.hasCompletedTranslation && !handover.translatedText.empty() &&
        handover.error.empty();
    if (!completed && handover.error.empty()) {
        return StartText(owner, selectedContext, handover.sourceText);
    }
    const auto sourceText = NormalizeEditText(handover.sourceText);
    const auto translatedText = NormalizeEditText(handover.translatedText);
    const auto& detectedSourceLanguage = handover.detectedSourceLanguage;
    const auto& resolvedTargetLanguage = handover.resolvedTargetLanguage;
    TranslationSettings latest = LoadTranslationSettings();
    CleanupInvalid();
    const bool reuseWindow = sourceMode_ == TranslationSourceMode::SelectedText &&
        resultWindow_ && resultWindow_->CanReuse();
    TranslationRequest windowRequest;
    windowRequest.sourceLanguage = NormalizeLanguageCode(latest.sourceLanguage, true);
    windowRequest.targetLanguage = NormalizeLanguageCode(latest.targetLanguage, false);
    windowRequest.preserveParagraphs = latest.preserveParagraphs;

    std::unique_ptr<TranslationResultWindow> nextWindow;
    if (!reuseWindow) {
        try {
            nextWindow = std::make_unique<TranslationResultWindow>(
                windowRequest, selectedContext,
                [this](TranslationResultWindow::Command command) {
                    OnWindowCommand(command);
                });
        } catch (...) {
            return {false, TranslationStartError::WindowCreationFailed};
        }
        if (!nextWindow || !nextWindow->IsValid()) {
            return {false, TranslationStartError::WindowCreationFailed};
        }
    }

    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    if (!reuseWindow) resultWindow_.reset();
    ClearTranslationTextState();
    ReleaseOcrSourceBitmap();
    ocrEngine_.reset();
    translationEngine_ = dependencies_.translationEngine;
    ocrInFlight_ = false;
    embeddedMode_ = false;
    embeddedSink_ = nullptr;
    sourceMode_ = TranslationSourceMode::SelectedText;
    owner_ = owner;
    sourceRect_ = selectedContext.anchorRect;
    completionOcrMessage_ = 0;
    completionTranslationMessage_ = selectedContext.routeToScreenshotSession
        ? WM_APP_SCREENSHOT_TRANSLATION_DONE
        : WM_APP_SELECTION_TRANSLATION_DONE;
    settings_ = std::move(latest);
    selectedSourceLanguage_ = windowRequest.sourceLanguage;
    selectedTargetLanguage_ = windowRequest.targetLanguage;
    detectedSourceLanguage_ = (detectedSourceLanguage.empty() || detectedSourceLanguage == L"und")
        ? InferLocalSourceLanguage(sourceText, selectedSourceLanguage_)
        : detectedSourceLanguage;
    resolvedTargetLanguage_ = resolvedTargetLanguage.empty()
        ? ResolveTargetLanguageForText(selectedTargetLanguage_, selectedSourceLanguage_, sourceText)
        : resolvedTargetLanguage;
    ++generation_;
    active_ = false;
    if (reuseWindow) {
        resultWindow_->PrepareForReuse(selectedContext.anchorRect);
    } else {
        resultWindow_ = std::move(nextWindow);
    }
    resultWindow_->SetWorkflowGeneration(generation_);
    resultWindow_->SetSourceLanguage(selectedSourceLanguage_);
    resultWindow_->SetTargetLanguage(selectedTargetLanguage_);
    resultWindow_->SetProviderSelection(settings_.activeProviderId);
    resultWindow_->SetAlwaysOnTop(settings_.resultOnTop);
    resultWindow_->SetShowWindowBorder(settings_.showWindowBorder);
    resultWindow_->SetShowSourceText(settings_.showSourceText);
    resultWindow_->SetRetryOcrMode(false);
    resultWindow_->ClearTranslationElapsed();
    resultWindow_->SetDetectedSourceLanguage(detectedSourceLanguage_);
    resultWindow_->SetResolvedTargetLanguage(resolvedTargetLanguage_);
    resultWindow_->SetShowNamingChips(settings_.showNamingChips);
    resultWindow_->SetBusy(false);
    resultWindow_->SetSourceText(sourceText);
    resultWindow_->SetTranslationText(translatedText, completed);
    resultWindow_->SetStage(completed ? StageText(L"就绪", L"Ready") : handover.error);
    resultWindow_->Show(GetAppMainHwnd());
    resultWindow_->SetReplacementTarget(context, sourceText);
    return {true, TranslationStartError::None};
}

TranslationStartResult TranslationCoordinator::OpenTextEntry(
    HWND owner,
    const TranslationLaunchContext& context,
    ManualEntryReason reason) {
    if (shuttingDown_) {
        return {false, TranslationStartError::ShuttingDown};
    }
    TranslationSettings latest = LoadTranslationSettings();
    const TranslationStartError preflight = ValidateTranslationPreflight(
        latest, dependencies_.translationEngine != nullptr, false);
    if (preflight != TranslationStartError::None) {
        return {false, preflight};
    }

    CleanupInvalid();
    const bool reuseWindow = sourceMode_ == TranslationSourceMode::SelectedText &&
        resultWindow_ && resultWindow_->CanReuse();
    const bool reopenWindow = reuseWindow && resultWindow_->IsClosed();
    TranslationLaunchContext selectedContext = context;
    selectedContext.mode = TranslationSourceMode::SelectedText;
    if (reuseWindow && resultWindow_->IsBusy()) {
        resultWindow_->Activate();
        return {true, TranslationStartError::None};
    }

    TranslationRequest windowRequest;
    windowRequest.sourceLanguage = NormalizeLanguageCode(latest.sourceLanguage, true);
    windowRequest.targetLanguage = NormalizeLanguageCode(latest.targetLanguage, false);
    windowRequest.preserveParagraphs = latest.preserveParagraphs;
    if (!reuseWindow) {
        try {
            resultWindow_ = std::make_unique<TranslationResultWindow>(
                windowRequest, selectedContext,
                [this](TranslationResultWindow::Command command) {
                    OnWindowCommand(command);
                });
        } catch (...) {
            resultWindow_.reset();
            return {false, TranslationStartError::WindowCreationFailed};
        }
        if (!resultWindow_ || !resultWindow_->IsValid()) {
            resultWindow_.reset();
            return {false, TranslationStartError::WindowCreationFailed};
        }
    }
    if (!reuseWindow || reopenWindow) {
        if (reopenWindow) resultWindow_->PrepareForReuse(selectedContext.anchorRect);
        sourceMode_ = TranslationSourceMode::SelectedText;
        owner_ = owner;
        sourceRect_ = selectedContext.anchorRect;
        completionOcrMessage_ = 0;
        completionTranslationMessage_ = selectedContext.routeToScreenshotSession
            ? WM_APP_SCREENSHOT_TRANSLATION_DONE
            : WM_APP_SELECTION_TRANSLATION_DONE;
        settings_ = latest;
        selectedSourceLanguage_ = windowRequest.sourceLanguage;
        selectedTargetLanguage_ = windowRequest.targetLanguage;
        resultWindow_->SetSourceLanguage(windowRequest.sourceLanguage);
        resultWindow_->SetTargetLanguage(windowRequest.targetLanguage);
        resultWindow_->SetProviderSelection(settings_.activeProviderId);
        resultWindow_->SetAlwaysOnTop(settings_.resultOnTop);
        resultWindow_->SetShowWindowBorder(settings_.showWindowBorder);
        resultWindow_->SetShowSourceText(settings_.showSourceText);
        resultWindow_->SetRetryOcrMode(false);
        resultWindow_->SetBusy(false);
        resultWindow_->BeginTextEntry(reason);
        resultWindow_->Show(GetAppMainHwnd());
    } else {
        settings_ = latest;
        resultWindow_->SetReplacementTarget({}, L"");
        resultWindow_->BeginTextEntry(reason);
        resultWindow_->Activate();
    }
    active_ = false;
    ocrInFlight_ = false;
    return {true, TranslationStartError::None};
}

TranslationStartResult TranslationCoordinator::StartSelection(
    HWND owner,
    const TranslationLaunchContext& context,
    selection::SelectionContent content) {
    if (shuttingDown_) {
        return {false, TranslationStartError::ShuttingDown};
    }

    TranslationSettings latest = LoadTranslationSettings();
    const TranslationStartError preflight = ValidateTranslationPreflight(
        latest, dependencies_.translationEngine != nullptr, false);
    if (preflight != TranslationStartError::None) {
        return {false, preflight};
    }

    content.plainText = NormalizeEditText(content.plainText);
    content.markdown = NormalizeEditText(content.markdown);
    const bool hasStructuredPayload =
        !content.structuredPlanJson.empty() ||
        !content.markdown.empty() || !content.html.empty();
    if ((!hasStructuredPayload &&
         (content.plainText.empty() ||
          SplitSourceText(content.plainText,
              latest.preserveParagraphs).chunks.empty())) ||
        (hasStructuredPayload && content.plainText.empty() &&
         content.markdown.empty() && content.html.empty() &&
         content.structuredPlanJson.empty())) {
        return {false, TranslationStartError::EmptyText};
    }

    TranslationRequest windowRequest;
    windowRequest.sourceLanguage = NormalizeLanguageCode(
        latest.sourceLanguage, true);
    windowRequest.targetLanguage = NormalizeLanguageCode(
        latest.targetLanguage, false);
    windowRequest.preserveParagraphs = latest.preserveParagraphs;

    CleanupInvalid();
    const bool reuseWindow = sourceMode_ == TranslationSourceMode::SelectedText &&
        resultWindow_ && resultWindow_->CanReuse();
    POINT retainedWindowPosition = {};
    bool retainedWindowPositionValid = false;
    if (reuseWindow && !resultWindow_->IsClosed()) {
        RECT currentWindowRect = {};
        if (GetWindowRect(resultWindow_->WindowHandle(), &currentWindowRect)) {
            retainedWindowPosition = {
                currentWindowRect.left, currentWindowRect.top};
            retainedWindowPositionValid = true;
        }
    }

    TranslationLaunchContext selectedContext = context;
    selectedContext.mode = TranslationSourceMode::SelectedText;
    std::unique_ptr<TranslationResultWindow> nextWindow;
    if (!reuseWindow) {
        try {
            nextWindow = std::make_unique<TranslationResultWindow>(
                windowRequest, selectedContext,
                [this](TranslationResultWindow::Command command) {
                    OnWindowCommand(command);
                });
        } catch (...) {
            return {false, TranslationStartError::WindowCreationFailed};
        }
        if (!nextWindow || !nextWindow->IsValid()) {
            return {false, TranslationStartError::WindowCreationFailed};
        }
    }

    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    ++generation_;
    active_ = false;
    if (!reuseWindow) resultWindow_.reset();
    ClearTranslationTextState();
    ReleaseOcrSourceBitmap();
    ocrEngine_.reset();
    translationEngine_.reset();
    ocrInFlight_ = false;
    embeddedMode_ = false;
    embeddedSink_ = nullptr;
    sourceMode_ = TranslationSourceMode::SelectedText;
    owner_ = owner;
    sourceRect_ = selectedContext.anchorRect;
    completionOcrMessage_ = 0;
    completionTranslationMessage_ = selectedContext.routeToScreenshotSession
        ? WM_APP_SCREENSHOT_TRANSLATION_DONE
        : WM_APP_SELECTION_TRANSLATION_DONE;
    settings_ = std::move(latest);
    if (reuseWindow) {
        resultWindow_->PrepareForReuse(selectedContext.anchorRect);
    } else {
        resultWindow_ = std::move(nextWindow);
    }
    resultWindow_->SetWorkflowGeneration(generation_);
    resultWindow_->SetSourceLanguage(windowRequest.sourceLanguage);
    resultWindow_->SetTargetLanguage(windowRequest.targetLanguage);
    resultWindow_->SetProviderSelection(settings_.activeProviderId);
    resultWindow_->SetAlwaysOnTop(settings_.resultOnTop);
    resultWindow_->SetShowWindowBorder(settings_.showWindowBorder);
    resultWindow_->SetShowSourceText(settings_.showSourceText);
    resultWindow_->SetBusy(true);
    resultWindow_->SetStage(StageText(
        L"\u6b63\u5728\u7ffb\u8bd1\u2026", L"Translating..."));
    resultWindow_->SetRetryOcrMode(false);
    resultWindow_->Show(GetAppMainHwnd(),
        retainedWindowPositionValid ? &retainedWindowPosition : nullptr);
    translationEngine_ = dependencies_.translationEngine;
    const bool preferStreamingSelection =
        settings_.streamingEnabled && ActiveEngineSupportsStreaming();
    resultWindow_->SetReplacementTarget(context, content.plainText);
    if (preferStreamingSelection && !content.markdown.empty()) {
        resultWindow_->UpdateReplacementOriginalSource(content.markdown);
    }
    if (!hasStructuredPayload) {
        StartTranslationForSource(content.plainText,
            settings_.sourceLanguage, settings_.targetLanguage);
        return {true, TranslationStartError::None};
    }
    if (preferStreamingSelection) {
        const std::wstring streamSource = !content.markdown.empty()
            ? content.markdown : content.plainText;
        if (!streamSource.empty() &&
            !SplitSourceText(streamSource, settings_.preserveParagraphs).chunks.empty()) {
            StartTranslationForSource(streamSource,
                settings_.sourceLanguage, settings_.targetLanguage);
            return {true, TranslationStartError::None};
        }
    }

    ++generation_;
    active_ = true;
    resultWindow_->SetWorkflowGeneration(generation_);
    if (content.requestToken.empty()) {
        content.requestToken = selection::MakeSelectionRequestToken();
    }
    if (content.requestGeneration == 0) {
        content.requestGeneration = generation_;
    }
    resultWindow_->SetTranslationText(L"");
    resultWindow_->ClearTranslationElapsed();
    resultWindow_->SetSourceText(!content.markdown.empty()
        ? content.markdown : content.plainText);
    resultWindow_->SetStage(StageText(
        L"正在保留选区格式…", L"Preserving selection formatting..."));

    if (!content.structuredPlanJson.empty()) {
        const std::wstring token = content.requestToken;
        const uint64_t planGeneration = content.requestGeneration;
        const std::wstring planJson = content.structuredPlanJson;
        HandlePreparedStructuredSelection(
            generation_, std::move(content), token,
            planGeneration, true, planJson, L"");
        return {true, TranslationStartError::None};
    }

    TranslationResultWindow::StructuredSelectionInput input;
    input.token = content.requestToken;
    input.generation = content.requestGeneration;
    input.format = content.html.empty() ? L"markdown" : L"html";
    input.payload = content.html.empty() ? content.markdown : content.html;
    input.sourceUrl = content.sourceUrl;
    const uint64_t workflowGeneration = generation_;
    resultWindow_->PrepareStructuredSelection(
        input,
        [this, workflowGeneration, content = std::move(content)](
            const std::wstring& token, uint64_t planGeneration,
            bool success, const std::wstring& planJson,
            const std::wstring& errorCode) mutable {
            HandlePreparedStructuredSelection(
                workflowGeneration, std::move(content), token,
                planGeneration, success, planJson, errorCode);
        });
    return {true, TranslationStartError::None};
}


bool TranslationCoordinator::StartEmbeddedSegments(
    HWND owner,
    RECT sourceRect,
    const std::vector<TranslationSegment>& segments,
    ITranslationEmbeddedSink* sink) {
    if (shuttingDown_ || !sink || segments.empty()) return false;

    CleanupInvalid();
    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    if (resultWindow_) resultWindow_.reset();
    ClearTranslationTextState();
    ReleaseOcrSourceBitmap();
    ocrEngine_.reset();
    translationEngine_.reset();
    ocrInFlight_ = false;

    ++generation_;
    active_ = false;
    owner_ = owner;
    sourceRect_ = sourceRect;
    completionOcrMessage_ = 0;
    completionTranslationMessage_ = WM_APP_DASHBOARD_TRANSLATION_DONE;
    embeddedMode_ = true;
    sourceMode_ = TranslationSourceMode::OcrImage;
    embeddedSink_ = sink;
    settings_ = LoadTranslationSettings();

    const auto fail = [&](const std::wstring& message) {
        ShowError(message);
        embeddedMode_ = false;
        embeddedSink_ = nullptr;
        return false;
    };
    if (!settings_.enabled) {
        return fail(StageText(L"请先在设置中启用翻译。", L"Enable translation in Settings first."));
    }
    const auto* provider = FindActiveTranslationProvider(settings_);
    if (!provider || !provider->enabled) {
        return fail(StageText(L"请先在设置中配置可用的翻译 Provider。",
                              L"Configure an enabled translation provider in Settings first."));
    }
    std::wstring providerError;
    if (!IsSupportedProviderProfile(*provider, &providerError)) {
        return fail(providerError.empty()
            ? StageText(L"翻译 Provider 配置无效。",
                        L"The active translation provider configuration is invalid.")
            : providerError);
    }
    if (!dependencies_.translationEngine &&
        TranslationAuthUsesCredential(provider->authMode) &&
        !TranslationCredentialStore::HasKeyAtTarget(provider->credentialRef)) {
        return fail(StageText(L"请先配置当前翻译 Provider 的 API Key。",
                              L"Configure the active translation provider API key first."));
    }

    selectedSourceLanguage_ = NormalizeLanguageCode(settings_.sourceLanguage, true);
    selectedTargetLanguage_ = NormalizeLanguageCode(settings_.targetLanguage, false);
    std::wstring languageDetectionText;
    for (const auto& segment : segments) {
        if (!languageDetectionText.empty()) languageDetectionText += L"\n";
        languageDetectionText += segment.text;
        if (languageDetectionText.size() >= 4096) break;
    }
    request_ = {};
    request_.sourceLanguage = selectedSourceLanguage_;
    request_.targetLanguage = ResolveTargetLanguageForText(
        selectedTargetLanguage_, selectedSourceLanguage_, languageDetectionText);
    request_.preserveParagraphs = settings_.preserveParagraphs;
    if (selectedSourceLanguage_ != L"auto" &&
        selectedSourceLanguage_ == request_.targetLanguage) {
        return fail(StageText(L"源语言和目标语言不能相同。",
                              L"Source and target languages must be different."));
    }
    request_.segments = segments;
    for (size_t i = 0; i < request_.segments.size(); ++i) {
        if (request_.segments[i].id.empty()) {
            request_.segments[i].id = L"b" + std::to_wstring(i + 1);
        }
        request_.segments[i].text = NormalizeEditText(request_.segments[i].text);
    }
    request_.segments.erase(
        std::remove_if(request_.segments.begin(), request_.segments.end(),
            [](const TranslationSegment& segment) {
                return WideTrim(segment.text).empty();
            }),
        request_.segments.end());
    if (request_.segments.empty()) {
        return fail(StageText(L"没有可翻译的 OCR 文本。",
                              L"There is no OCR text to translate."));
    }
    RefreshUntranslatableSegments();

    translationEngine_ = dependencies_.translationEngine;
    active_ = true;
    if (embeddedSink_) embeddedSink_->OnTranslationStarted(generation_);
    BeginTranslation(generation_);
    return true;
}

void TranslationCoordinator::HandleOcrDone(uint64_t generation, OcrOutput* result) {
    std::unique_ptr<OcrOutput> owned(result);
    if (!owned || shuttingDown_ || generation != generation_ || !active_ || !ocrInFlight_) return;
    CloseOcrDeliveryGate();
    ocrInFlight_ = false;
    CancelOcrWatchdog();
    if (resultWindow_ && resultWindow_->IsValid()) resultWindow_->EndOcrElapsed();

    if (!owned->success) {
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetRetryOcrMode(true);
        }
        ShowError(owned->error.empty()
            ? StageText(L"OCR 失败。", L"OCR failed.") : owned->error);
        return;
    }
    std::wstring source = owned->text;
    if (!owned->embeddedAssets.empty()) {
        source = StripOcrEmbeddedAssetMarkup(source, owned->embeddedAssets);
    }
    source = NormalizeEditText(source);
    if (source.empty()) {
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetRetryOcrMode(true);
        }
        ShowError(StageText(L"没有识别到可翻译文字。", L"No translatable text was recognized."));
        return;
    }
    SourcePreprocessOptions preprocessOpts;
    preprocessOpts.flattenNewlines = settings_.preprocessFlattenNewlines;
    preprocessOpts.splitIdentifiers = settings_.preprocessSplitIdentifiers;
    preprocessOpts.stripCodeComments = settings_.preprocessStripCodeComments;
    preprocessOpts.stripMarkdown = settings_.preprocessStripMarkdown;
    const std::wstring textForTranslation = preprocessOpts.AnyEnabled()
        ? PreprocessTranslationSource(source, preprocessOpts)
        : source;
    if (preprocessOpts.AnyEnabled() && WideTrim(textForTranslation).empty()) {
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetSourceText(source);
            resultWindow_->SetRetryOcrMode(false);
        }
        ShowError(StageText(
            L"清理后的原文为空，请修改原文或调整预处理设置。",
            L"Source text is empty after preprocessing. Adjust preprocessing settings or edit the source."));
        return;
    }

    // The result window owns user-selected values. A concrete target and any
    // provider detection are per-execution values, never replacements for
    // those selections.
    selectedSourceLanguage_ = NormalizeLanguageCode(
        resultWindow_ && resultWindow_->IsValid()
            ? resultWindow_->SourceLanguage() : selectedSourceLanguage_, true);
    selectedTargetLanguage_ = NormalizeLanguageCode(
        resultWindow_ && resultWindow_->IsValid()
            ? resultWindow_->TargetLanguage() : selectedTargetLanguage_, false);
    resolvedTargetLanguage_ = ResolveTargetLanguageForText(
        selectedTargetLanguage_, selectedSourceLanguage_, textForTranslation);
    request_.sourceLanguage = selectedSourceLanguage_;
    request_.targetLanguage = resolvedTargetLanguage_;
    if (selectedSourceLanguage_ != L"auto" && selectedSourceLanguage_ == resolvedTargetLanguage_) {
        if (resultWindow_ && resultWindow_->IsValid()) resultWindow_->SetRetryOcrMode(true);
        ShowError(StageText(L"\u6e90\u8bed\u8a00\u548c\u76ee\u6807\u8bed\u8a00\u4e0d\u80fd\u76f8\u540c\u3002",
                            L"Source and target languages must be different."));
        return;
    }

    request_.segments.clear();
    const SourceSplitPlan sourcePlan = SplitSourceText(textForTranslation, request_.preserveParagraphs);
    segmentBreaksAfter_ = sourcePlan.breaksAfter;
    translationLeadingBreaks_ = sourcePlan.leadingBreaks;
    translationTrailingBreaks_ = sourcePlan.trailingBreaks;
    for (size_t i = 0; i < sourcePlan.chunks.size(); ++i) {
        request_.segments.push_back({L"s" + std::to_wstring(i + 1), sourcePlan.chunks[i]});
    }
    RefreshUntranslatableSegments();
    if (request_.segments.empty()) {
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetRetryOcrMode(true);
        }
        ShowError(StageText(L"没有识别到可翻译文字。", L"No translatable text was recognized."));
        return;
    }
    // Keep the coordinator's retained screenshot until the result window is
    // closed so the top-bar Recognize again action can run OCR on the same
    // capture without reopening the screenshot workflow.
    ocrEngine_.reset();
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetTranslationText(L"");
        resultWindow_->SetDetectedSourceLanguage(L"");
        resultWindow_->SetResolvedTargetLanguage(resolvedTargetLanguage_);
        resultWindow_->SetShowNamingChips(settings_.showNamingChips);
        resultWindow_->ClearTranslationElapsed();
        resultWindow_->SetBusy(true);
        resultWindow_->SetStage(StageText(L"正在翻译…", L"Translating..."));
        resultWindow_->SetRetryOcrMode(false);
        resultWindow_->SetSourceText(source);
    }
    BeginTranslation(generation);
}

void TranslationCoordinator::HandleTranslationDone(
    uint64_t generation, TranslationResult* result) {
    std::unique_ptr<TranslationResult> owned(result);
    if (!owned || shuttingDown_ || generation != generation_ || !active_) return;

    const auto invalidateCurrentTranslation = [&]() {
        // A protocol violation is terminal for this request. Invalidate the
        // generation before cancelling so any callback released by Join is
        // harmless and cannot overwrite the visible error state.
        ++generation_;
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetWorkflowGeneration(generation_);
        }
        CancelActiveTranslation();
        currentBatchRequestId_.clear();
    };

    // Engines may deliver a completion more than once while a cancelled
    // operation is unwinding. A batch that has already been accepted must be
    // a harmless no-op, especially after the final batch has shown Ready.
    if (!owned->requestId.empty() &&
        completedBatchRequestIds_.find(owned->requestId) !=
            completedBatchRequestIds_.end()) {
        return;
    }

    // Async cold-start offline dictionary quick-lookup completion: if found,
    // finalize immediately; if not found in the local dictionary, seamlessly
    // fall through to the active translation engine batch.
    if (!dictQuickLookupRequestId_.empty() && owned->requestId == dictQuickLookupRequestId_) {
        dictQuickLookupRequestId_.clear();
        translationOperation_.reset();
        if (owned->success && !owned->translations.empty()) {
            detectedSourceLanguage_ = L"en";
            translatedBuffer_ += owned->translations.front().text;
            completedTranslations_.push_back(owned->translations.front());
            nextSegmentIndex_ = request_.segments.size();
            FinalizePlainTranslation(generation);
        } else if (owned->code != ErrorCode::Cancelled) {
            BeginNextTranslationBatch(generation);
        }
        return;
    }

    // Incremental streaming update: update the result window in place without
    // retiring the in-flight operation or advancing batch indices.
    if (owned->streaming) {
        if (owned->requestId.empty() || owned->requestId != currentBatchRequestId_) {
            return;
        }
        if (owned->streamSeq != 0 && owned->streamSeq <= lastStreamSeq_) {
            return;
        }
        if (owned->streamSeq != 0) lastStreamSeq_ = owned->streamSeq;
        if (resultWindow_ && resultWindow_->IsValid() && !owned->partialText.empty()) {
            if (!streamingStageShown_) {
                streamingStageShown_ = true;
                resultWindow_->SetStage(StageText(
                    L"正在生成译文…", L"Generating translation..."));
            }
            resultWindow_->SetTranslationText(translatedBuffer_ + owned->partialText);
        }
        return;
    }

    if (!owned->success) {
        // Error responses from older adapters historically omitted requestId;
        // keep those visible, but ignore a non-empty id that belongs to a
        // superseded batch.
        if (!owned->requestId.empty() &&
            owned->requestId != currentBatchRequestId_) {
            return;
        }
        // Bounded automatic retry. Deliberately here: this runs on the UI
        // thread, the failing batch is still current, and
        // translationOperation_ is only ever written on this thread. It must
        // also happen before invalidateCurrentTranslation(), which bumps
        // generation_ and would make a retry impossible.
        // Never silently retry after partial streamed text is already visible.
        if (!streamingStageShown_ && owned->partialText.empty() &&
            TryRetryFailedTranslation(*owned, generation)) {
            return;
        }
        if (!currentBatchRequestId_.empty()) {
            completedBatchRequestIds_.insert(currentBatchRequestId_);
        }
        const std::wstring preservedPartial = !owned->partialText.empty()
            ? (translatedBuffer_ + owned->partialText)
            : translatedBuffer_;
        invalidateCurrentTranslation();
        RecordTranslationDiagnostic(L"failed", true, owned->code, owned->error,
            owned->requestId);
        ShowError(owned->error.empty()
            ? StageText(L"翻译失败。", L"Translation failed.") : owned->error);
        if (resultWindow_ && resultWindow_->IsValid() && !preservedPartial.empty()) {
            resultWindow_->SetTranslationText(preservedPartial);
        }
        return;
    } else {
        // Validate against the batch that was actually sent rather than against
        // nextSegmentIndex_ arithmetic: untranslatable segments sit inside the
        // batch range but are never sent, so a position-based expectation no
        // longer matches what the provider was asked for. A short response is
        // still tolerated -- the remaining segments are re-sliced into the next
        // batch, exactly as before.
        const std::vector<TranslationSegment>& sentSegments =
            lastIssuedBatch_.request.segments;
        const bool batchMatches = lastIssuedBatch_.generation == generation &&
            !currentBatchRequestId_.empty() &&
            lastIssuedBatch_.request.requestId == currentBatchRequestId_ &&
            owned->requestId == currentBatchRequestId_;
        if (!batchMatches || owned->translations.empty() ||
            owned->translations.size() > sentSegments.size()) {
            invalidateCurrentTranslation();
            ShowError(StageText(
                L"翻译 Provider 返回了不匹配的批次结果。",
                L"The translation provider returned a mismatched batch result."));
            return;
        }
        for (size_t index = 0; index < owned->translations.size(); ++index) {
            if (owned->translations[index].id != sentSegments[index].id ||
                owned->translations[index].text.empty()) {
                invalidateCurrentTranslation();
                ShowError(StageText(
                    L"翻译 Provider 返回了无效的分段结果。",
                    L"The translation provider returned invalid segment results."));
                return;
            }
        }
        completedBatchRequestIds_.insert(currentBatchRequestId_);
    }

    // Only retire the operation after the result has passed the stale-batch
    // guard. An old callback must not reset the shared_ptr for a newer batch.
    translationOperation_.reset();

    if (owned->detectedSourceLanguage == L"mul") {
        detectedSourceLanguage_ = L"mul";
    } else if (owned->detectedSourceLanguage != L"und") {
        if (detectedSourceLanguage_ == L"und") {
            detectedSourceLanguage_ = owned->detectedSourceLanguage;
        } else if (detectedSourceLanguage_ != owned->detectedSourceLanguage) {
            detectedSourceLanguage_ = L"mul";
        }
    }

    if (structuredPlan_) {
        for (const auto& translation : owned->translations) {
            completedTranslations_.push_back(translation);
            if (!AcceptStructuredTranslation(translation)) {
                if (structuredTranslationMode_ ==
                        StructuredTranslationMode::LlmBlocks) {
                    structuredInvalidBlocks_.insert(translation.id);
                } else {
                    invalidateCurrentTranslation();
                    ShowError(StageText(
                        L"翻译 Provider 返回了无法映射到结构计划的结果。",
                        L"The translation result could not be mapped to the structured plan."));
                    return;
                }
            }
        }
        nextSegmentIndex_ += owned->translations.size();
        if (nextSegmentIndex_ < request_.segments.size()) {
            BeginNextTranslationBatch(generation);
            return;
        }
        currentBatchRequestId_.clear();
        if (structuredTranslationMode_ ==
                StructuredTranslationMode::LlmBlocks &&
            !structuredInvalidBlocks_.empty() &&
            BeginStructuredLeafRetry(generation)) {
            return;
        }
        FinalizeStructuredTranslation(!structuredInvalidBlocks_.empty());
        return;
    }

    // Assemble the batch range in source order. Untranslatable segments keep
    // their source text; the rest consume the provider's translations in order,
    // so the last one wins the position where a short response ran out.
    std::wstring translated;
    size_t index = nextSegmentIndex_;
    if (lastIssuedBatch_.mergedStreamingChunk) {
        translated = owned->translations[0].text;
        completedTranslations_.push_back(owned->translations[0]);
        if (lastIssuedBatch_.endIndex > 0 &&
            lastIssuedBatch_.endIndex - 1 < segmentBreaksAfter_.size()) {
            translated += segmentBreaksAfter_[lastIssuedBatch_.endIndex - 1];
        }
        index = lastIssuedBatch_.endIndex;
    } else {
        size_t consumed = 0;
        while (index < lastIssuedBatch_.endIndex) {
            if (IsUntranslatableIndex(index)) {
                translated += request_.segments[index].text;
                completedTranslations_.push_back(request_.segments[index]);
            } else {
                if (consumed >= owned->translations.size()) break;
                translated += owned->translations[consumed].text;
                completedTranslations_.push_back(owned->translations[consumed]);
                ++consumed;
            }
            if (index < segmentBreaksAfter_.size()) {
                translated += segmentBreaksAfter_[index];
            }
            ++index;
        }
    }
    if (translated.empty()) {
        invalidateCurrentTranslation();
        ShowError(StageText(L"翻译返回为空。", L"Translation returned no text."));
        return;
    }
    translatedBuffer_ += translated;
    nextSegmentIndex_ = index;
    if (nextSegmentIndex_ < request_.segments.size()) {
        BeginNextTranslationBatch(generation);
        return;
    }
    FinalizePlainTranslation(generation);
}

bool TranslationCoordinator::StartOcrRecognition(uint64_t generation) {
    CloseOcrDeliveryGate();
    if (!ocrSourceBitmap_ || !ocrEngine_) {
        ocrInFlight_ = false;
        return false;
    }
    const bool ocrReview = sourceMode_ == TranslationSourceMode::OcrReview;
    // Review crops are materialized from the saved original, so the engine must see that raster.
    HBITMAP copy = ocrReview ? std::exchange(ocrSourceBitmap_, nullptr) : DuplicateHBitmap(ocrSourceBitmap_);
    if (!copy) {
        ocrInFlight_ = false;
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetRetryOcrMode(true);
        }
        ShowError(StageText(L"无法准备截图供 OCR 使用。", L"Failed to prepare the screenshot for OCR."));
        return false;
    }
    if (!ocrReview && ocrDisplayLabel_ != L"paddle_cloud") {
        const OcrSettings ocrSettings = LoadOcrSettings();
        LocalRasterLimits limits;
        limits.maxPixelEdge = ocrSettings.localRasterMaxPixelEdge;
        limits.maxMegapixels = ocrSettings.localRasterMaxMegapixels;
        std::wstring rasterError;
        if (!CanonicalizeLocalRaster(copy, limits, nullptr, &rasterError)) {
            DeleteObject(copy);
            ocrInFlight_ = false;
            if (resultWindow_ && resultWindow_->IsValid()) {
                resultWindow_->SetRetryOcrMode(true);
            }
            ShowError(rasterError.empty()
                ? StageText(L"截图无法转换为 OCR 输入。", L"The screenshot could not be prepared for OCR.")
                : rasterError);
            return false;
        }
    }
    auto engine = ocrEngine_;
    CancelOcrWatchdog();
    auto deliveryGate = std::make_shared<OcrDeliveryGate>();
    ocrDeliveryGate_ = deliveryGate;
    ocrInFlight_ = true;
    const OcrSettings watchdogSettings = LoadOcrSettings();
    const bool isCloudOcr = ocrDisplayLabel_ == L"paddle_cloud";
    constexpr ULONGLONG kWatchdogGraceMs = 15000;
    const ULONGLONG configuredTimeout = isCloudOcr && watchdogSettings.timeoutMs > 0
        ? static_cast<ULONGLONG>(watchdogSettings.timeoutMs) : 60000ULL;
    const DWORD minimumWatchdog = isCloudOcr
        ? kMinimumDocumentOcrWatchdogMs : kMinimumImageOcrWatchdogMs;
    const ULONGLONG watchdogWithGrace =
        configuredTimeout > static_cast<ULONGLONG>((std::numeric_limits<DWORD>::max)()) -
            kWatchdogGraceMs
        ? static_cast<ULONGLONG>((std::numeric_limits<DWORD>::max)())
        : configuredTimeout + kWatchdogGraceMs;
    const DWORD watchdogMs = (std::max)(
        minimumWatchdog,
        static_cast<DWORD>((std::min)(
            watchdogWithGrace,
            static_cast<ULONGLONG>((std::numeric_limits<DWORD>::max)()))));
    // A review session never posts an owned payload to its result window: the
    // composition root routes by session id, so there is no HWND fallback here.
    const HWND resultWindow = ocrReview
        ? nullptr : (resultWindow_ ? resultWindow_->WindowHandle() : nullptr);
    const auto reviewDeliveryFailed = ocrReview ? ocrReviewDeliveryFailed_ : nullptr;
    ocrWatchdog_ = AsyncHttpRequest::StartTask(
        [watchdogMs](const std::atomic<bool>& cancelled) {
            const ULONGLONG deadline = GetTickCount64() + watchdogMs;
            while (!cancelled.load() && GetTickCount64() < deadline) {
                Sleep(50);
            }
            HttpResponse response;
            if (!cancelled.load()) response.error = L"OCR watchdog timeout.";
            else response.error = L"Request cancelled.";
            return response;
        },
        [deliveryGate, generation, resultWindow, reviewDeliveryFailed,
         completionMessage = completionOcrMessage_,
         sessionId = sessionId_](HttpResponse response) {
            if (response.error != L"OCR watchdog timeout.") return;
            OcrOutput timeout;
            timeout.error = L"OCR timed out. Please check the OCR provider, network, and timeout settings.";
            const OcrDeliveryStatus status = PostOcrResult(
                deliveryGate, generation, std::move(timeout), completionMessage,
                sessionId);
            if (status == OcrDeliveryStatus::Failed) {
                ReportResultWindowDeliveryFailure(
                    resultWindow, generation,
                    L"OCR timed out, but the result window could not receive the timeout notification.",
                    true, reviewDeliveryFailed);
            }
        });
    try {
        engine->Recognize(copy, [engine, deliveryGate, generation, resultWindow, reviewDeliveryFailed,
                                 completionMessage = completionOcrMessage_,
                                 sessionId = sessionId_](OcrOutput result) {
            const OcrDeliveryStatus status = PostOcrResult(
                deliveryGate, generation, std::move(result), completionMessage,
                sessionId);
            if (status == OcrDeliveryStatus::Failed) {
                ReportResultWindowDeliveryFailure(
                    resultWindow, generation,
                    L"OCR completed, but the result window could not receive the OCR result.",
                    true, reviewDeliveryFailed);
            }
        });
        // Once Recognize returns, the engine owns the bitmap and will release
        // it after the worker callback. Only the synchronous-throw path below
        // retains caller ownership.
        copy = nullptr;
    } catch (const std::exception&) {
        if (copy) DeleteObject(copy);
        ocrInFlight_ = false;
        CancelOcrWatchdog();
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetRetryOcrMode(true);
        }
        ShowError(StageText(
            L"OCR 引擎启动失败。", L"The OCR engine failed to start."));
        return false;
    } catch (...) {
        if (copy) DeleteObject(copy);
        ocrInFlight_ = false;
        CancelOcrWatchdog();
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetRetryOcrMode(true);
        }
        ShowError(StageText(
            L"OCR 引擎启动失败。", L"The OCR engine failed to start."));
        return false;
    }
    return true;
}

void TranslationCoordinator::CancelOcrWatchdog() {
    if (!ocrWatchdog_) return;
    ocrWatchdog_->Cancel();
    ocrWatchdog_->Join();
    ocrWatchdog_.reset();
}

bool TranslationCoordinator::ResultWindowRect(RECT& rect) const {
    if (!resultWindow_ || !resultWindow_->IsValid()) return false;
    return GetWindowRect(resultWindow_->WindowHandle(), &rect) != FALSE;
}

void TranslationCoordinator::CleanupInvalid() {
    if (resultWindow_ && !resultWindow_->IsValid()) {
        ++generation_;
        CancelActiveTranslation();
        CancelOcrWatchdog();
        CloseOcrDeliveryGate();
        resultWindow_.reset();
        active_ = false;
        ocrInFlight_ = false;
        ocrEngine_.reset();
        translationEngine_.reset();
        ReleaseOcrSourceBitmap();
        ClearTranslationTextState();
    }
}

void TranslationCoordinator::Shutdown() {
    if (shuttingDown_) return;
    shuttingDown_ = true;
    ++generation_;
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetWorkflowGeneration(generation_);
    }
    active_ = false;
    embeddedMode_ = false;
    embeddedSink_ = nullptr;
    ocrInFlight_ = false;
    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    // Worker callbacks may have posted a completion just before cancellation
    // joined. Drain those heap-owned payloads while the composition-root
    // window is still valid; otherwise a window teardown can discard the
    // message without a receiver to delete its lParam. A review session must
    // not do this: its completion ids are shared by every open review window,
    // and draining by id would drop another window's pending result. The
    // composition root releases a stale session payload when it finds no
    // matching session.
    if (sourceMode_ != TranslationSourceMode::OcrReview) {
        DiscardPendingTranslationMessages(
            GetAppMainHwnd(), completionOcrMessage_, completionTranslationMessage_);
    }
    resultWindow_.reset();
    ocrEngine_.reset();
    ReleaseOcrSourceBitmap();
    translationEngine_.reset();
    ClearTranslationTextState();
}

void TranslationCoordinator::ReleaseOcrSourceBitmap() {
    if (ocrSourceBitmap_) {
        DeleteObject(ocrSourceBitmap_);
        ocrSourceBitmap_ = nullptr;
    }
}

void TranslationCoordinator::ClearTranslationTextState() {
    const auto clear = [](std::wstring& value) {
        if (!value.empty()) {
            SecureZeroMemory(value.data(), value.size() * sizeof(wchar_t));
            value.clear();
        }
    };
    for (TranslationSegment& segment : request_.segments) {
        clear(segment.id);
        clear(segment.text);
    }
    request_ = {};
    clear(translatedBuffer_);
    for (std::wstring& breaks : segmentBreaksAfter_) clear(breaks);
    segmentBreaksAfter_.clear();
    untranslatableSegments_.clear();
    clear(translationLeadingBreaks_);
    clear(translationTrailingBreaks_);
    clear(detectedSourceLanguage_);
    for (TranslationSegment& segment : completedTranslations_) {
        clear(segment.id);
        clear(segment.text);
    }
    completedTranslations_.clear();
    nextSegmentIndex_ = 0;
    currentBatchRequestId_.clear();
    dictQuickLookupRequestId_.clear();
    completedBatchRequestIds_.clear();
    streamingStageShown_ = false;
    lastStreamSeq_ = 0;
    translationStartedTick_ = 0;
    structuredPlan_.reset();
    structuredTranslationMode_ = StructuredTranslationMode::None;
    clear(structuredMarkerNonce_);
    structuredBlockLeaves_.clear();
    structuredLeafMarkerIndexes_.clear();
    for (auto& [id, value] : structuredLeafTranslations_) clear(value);
    structuredLeafTranslations_.clear();
    structuredInvalidBlocks_.clear();
    structuredRetryAttempted_ = false;
}

void TranslationCoordinator::CancelActiveTranslation() {
    if (streamThrottler_) {
        streamThrottler_->Stop();
        streamThrottler_.reset();
    }
    if (translationOperation_) {
        translationOperation_->Cancel();
        translationOperation_->Join();
        translationOperation_.reset();
    }
}

bool TranslationCoordinator::ActiveEngineSupportsStreaming() const {
    if (translationEngine_) {
        return translationEngine_->SupportsStreaming();
    }
    const auto* profile = FindActiveTranslationProvider(settings_);
    if (!profile) return false;
    switch (profile->adapterKind) {
    case TranslationAdapterKind::OpenAIChatCompletions:
    case TranslationAdapterKind::DeepSeekChat:
    case TranslationAdapterKind::OpenAIResponses:
    case TranslationAdapterKind::XaiResponses:
    case TranslationAdapterKind::GeminiGenerateContent:
    case TranslationAdapterKind::OllamaChat:
        return true;
    default:
        return false;
    }
}

bool TranslationCoordinator::UsePlainTextStreaming() const {
    if (structuredPlan_ || embeddedMode_ || !settings_.streamingEnabled) {
        return false;
    }
    return translationEngine_ && translationEngine_->SupportsStreaming();
}

void TranslationCoordinator::CloseOcrDeliveryGate() {
    auto gate = std::move(ocrDeliveryGate_);
    if (!gate) return;
    std::lock_guard<std::mutex> lock(gate->mutex);
    gate->closed = true;
}

void TranslationCoordinator::ShowError(const std::wstring& message) {
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetBusy(false);
        resultWindow_->SetStage(message);
    } else if (embeddedMode_ && embeddedSink_) {
        embeddedSink_->OnTranslationFailed(generation_, message);
    } else if (owner_ && IsWindow(owner_)) {
        MessageBoxW(owner_, message.c_str(),
            (sourceMode_ == TranslationSourceMode::SelectedText
                ? StageText(L"划词翻译", L"Selection translation")
                : sourceMode_ == TranslationSourceMode::OcrReview
                    ? StageText(L"OCR 识别", L"OCR")
                    : StageText(L"截图翻译", L"Screenshot translation")).c_str(),
            MB_OK | MB_ICONERROR);
    }
}

void TranslationCoordinator::BeginTranslation(uint64_t generation) {
    if (shuttingDown_ || generation != generation_ || request_.segments.empty()) return;
    // Safe splitting may keep a long combining/ZWJ sequence whole. Reject the
    // entire input before any batch is sent, rather than retrying a local limit
    // violation or translating only the prefix. The result window retains it.
    for (size_t index = 0; index < request_.segments.size(); ++index) {
        if (!IsUntranslatableIndex(index) && request_.segments[index].text.size() > kMaxBatchChars) {
            active_ = false;
            ShowError(StageText(L"文字片段超过请求上限，且无法安全分割。请编辑原文后重试。",
                                L"A text segment exceeds the request limit and cannot be split safely. Edit the source "
                                L"and try again."));
            return;
        }
    }
    translationStartedTick_ = GetTickCount64();
    translatedBuffer_ = translationLeadingBreaks_;
    detectedSourceLanguage_ = L"und";
    nextSegmentIndex_ = 0;
    currentBatchRequestId_.clear();
    completedBatchRequestIds_.clear();
    completedTranslations_.clear();
    translationBatchCount_ = 0;
    translationTransportRetries_ = 0;
    translationContentRetries_ = 0;
    translationDiagnosticMetadata_ = {};
    if (const auto *profile = FindActiveTranslationProvider(settings_)) {
        const auto capabilities = GetCapabilities(*profile);
        translationDiagnosticMetadata_.provider = profile->presetKind;
        translationDiagnosticMetadata_.model = profile->model;
        translationDiagnosticMetadata_.adapter = static_cast<int>(profile->adapterKind);
        translationDiagnosticMetadata_.outputMode =
            capabilities.family == TranslationProviderFamily::DirectMt
                ? L"direct_mt"
                : LlmOutputModeName(EffectiveWireOutputMode(*profile, capabilities));
        translationDiagnosticMetadata_.reasoning = static_cast<int>(EffectiveReasoningMode(*profile, capabilities));
    }
    // Start the waiting-time feedback once per translation. The underlying tick
    // is deliberately not reset by a retry: the user should see total waiting
    // time, which is also how a retry becomes perceptible.
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->BeginTranslationElapsed();
    }
    // Instant local offline dictionary quick-lookup for single English words -> zh-Hans
    // when enabled and a local dictionary file is installed.
    const bool allowDictQuickLookup =
        !structuredPlan_ && !embeddedMode_ && settings_.offlineDictionaryQuickLookup &&
        (request_.sourceLanguage == L"auto" || request_.sourceLanguage == L"en") &&
        request_.targetLanguage == L"zh-Hans" && request_.segments.size() == 1 &&
        !IsUntranslatableIndex(0) &&
        IsSingleEnglishWordCandidate(request_.segments.front().text) &&
        OfflineDictionaryStore::Shared().HasDictionaryFile();
    if (allowDictQuickLookup) {
        if (OfflineDictionaryStore::Shared().IsLoaded()) {
            if (const auto entry = OfflineDictionaryStore::Shared().Lookup(request_.segments.front().text)) {
                const std::wstring md = entry->FormatAsMarkdown();
                detectedSourceLanguage_ = L"en";
                translatedBuffer_ += md;
                completedTranslations_.push_back({request_.segments.front().id, md});
                nextSegmentIndex_ = request_.segments.size();
                FinalizePlainTranslation(generation);
                return;
            }
        } else {
            // Cold-start decompression runs off the UI thread so the window paints immediately.
            const std::wstring dictReqId = L"dict-quick-" + std::to_wstring(generation);
            dictQuickLookupRequestId_ = dictReqId;
            const std::wstring word = request_.segments.front().text;
            const std::wstring segId = request_.segments.front().id;
            auto foundMd = std::make_shared<std::wstring>();
            const UINT completionMsg = completionTranslationMessage_;
            const uint64_t sessionId = sessionId_;
            translationOperation_ = AsyncHttpRequest::StartTask(
                [word, foundMd](const std::atomic<bool>& cancelled) -> HttpResponse {
                    if (cancelled.load()) return HttpResponse{0, {}, {}, {}, L"Request cancelled."};
                    if (const auto entry = OfflineDictionaryStore::Shared().Lookup(word)) {
                        *foundMd = entry->FormatAsMarkdown();
                    }
                    return HttpResponse{200, {}, {}, {}, {}};
                },
                [generation, dictReqId, segId, foundMd, completionMsg, sessionId](HttpResponse resp) {
                    TranslationResult res;
                    res.requestId = dictReqId;
                    if (!resp.error.empty()) {
                        res.code = ErrorCode::Cancelled;
                        res.error = resp.error;
                    } else if (!foundMd->empty()) {
                        res.success = true;
                        res.detectedSourceLanguage = L"en";
                        res.translations.push_back({segId, *foundMd});
                    } else {
                        res.code = ErrorCode::EmptyContent;
                    }
                    PostTranslationResult(generation, std::move(res), completionMsg, sessionId);
                });
            return;
        }
    }
    BeginNextTranslationBatch(generation);
}

void TranslationCoordinator::RefreshUntranslatableSegments() {
    untranslatableSegments_.assign(request_.segments.size(), 0);
    for (size_t index = 0; index < request_.segments.size(); ++index) {
        untranslatableSegments_[index] =
            IsUntranslatableSegment(request_.segments[index].text) ? 1 : 0;
    }
}

bool TranslationCoordinator::IsUntranslatableIndex(size_t index) const {
    // An empty flag vector means "everything is translatable", which is how the
    // structured paths keep their existing behaviour.
    return index < untranslatableSegments_.size() && untranslatableSegments_[index] != 0;
}

void TranslationCoordinator::AppendUntranslatableRange(size_t begin, size_t end) {
    for (size_t index = begin; index < end && index < request_.segments.size(); ++index) {
        if (!IsUntranslatableIndex(index)) continue;
        const TranslationSegment& segment = request_.segments[index];
        translatedBuffer_ += segment.text;
        completedTranslations_.push_back(segment);
        if (index < segmentBreaksAfter_.size()) {
            translatedBuffer_ += segmentBreaksAfter_[index];
        }
    }
}

void TranslationCoordinator::FinalizePlainTranslation(uint64_t generation) {
    translatedBuffer_ += translationTrailingBreaks_;
    currentBatchRequestId_.clear();
    if (detectedSourceLanguage_.empty() || detectedSourceLanguage_ == L"und") {
        // Infer source language locally when streaming endpoints do not return
        // a structured detectedSourceLanguage field.
        std::wstring sample;
        for (const auto& seg : request_.segments) {
            sample += seg.text;
            if (sample.size() >= 1024) break;
        }
        detectedSourceLanguage_ = InferLocalSourceLanguage(sample, selectedSourceLanguage_);
    }
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetBusy(false);
        const ULONGLONG elapsed = translationStartedTick_ == 0 ? 0 :
            GetTickCount64() - translationStartedTick_;
        resultWindow_->SetTranslationElapsed(static_cast<DWORD>(
            (std::min)(elapsed, static_cast<ULONGLONG>(MAXDWORD))));
        resultWindow_->SetDetectedSourceLanguage(detectedSourceLanguage_);
        resultWindow_->SetStage(StageText(L"就绪", L"Ready"));
        resultWindow_->SetTranslationText(translatedBuffer_, /*completed=*/true);
    }
    if (embeddedMode_ && embeddedSink_) {
        const ULONGLONG elapsed = translationStartedTick_ == 0 ? 0 :
            GetTickCount64() - translationStartedTick_;
        embeddedSink_->OnTranslationCompleted(
            generation, completedTranslations_, detectedSourceLanguage_,
            static_cast<DWORD>((std::min)(
                elapsed, static_cast<ULONGLONG>(MAXDWORD))));
    }
    RecordTranslationDiagnostic(L"ready", false, ErrorCode::None, {},
        lastIssuedBatch_.request.requestId);
}

void TranslationCoordinator::RecordTranslationDiagnostic(
    const wchar_t* outcome, bool failed, ErrorCode code,
    const std::wstring& error, const std::wstring& batchId) {
    // A clean translation is not recorded: only retries and terminal failures
    // carry information worth persisting.
    if (!failed && translationTransportRetries_ == 0 && translationContentRetries_ == 0) {
        return;
    }
    TranslationDiagnosticRecord record = translationDiagnosticMetadata_;
    record.generation = generation_;
    // Callers pass the id explicitly: the failure path clears
    // currentBatchRequestId_ before recording.
    record.batchId = batchId;
    record.segmentCount = request_.segments.size();
    record.untranslatableCount = static_cast<size_t>(std::count(
        untranslatableSegments_.begin(), untranslatableSegments_.end(), '\1'));
    record.batchCount = translationBatchCount_;
    record.transportRetries = translationTransportRetries_;
    record.contentRetries = translationContentRetries_;
    record.structured = structuredPlan_ != nullptr;
    record.elapsedMs = translationStartedTick_ == 0 ? 0 :
        GetTickCount64() - translationStartedTick_;
    record.outcome = outcome;
    if (code != ErrorCode::None) record.errorCode = ErrorCodeName(code);
    record.error = error;
    AppendTranslationDiagnostic(record);
}

void TranslationCoordinator::BeginNextTranslationBatch(uint64_t generation) {
    if (shuttingDown_ || generation != generation_ ||
        nextSegmentIndex_ >= request_.segments.size()) return;
    CancelActiveTranslation();
    if (!translationEngine_) {
        std::wstring factoryError;
        translationEngine_ = CreateTranslationEngine(settings_, factoryError);
        if (!translationEngine_) {
            if (resultWindow_ && resultWindow_->IsValid()) {
                resultWindow_->SetBusy(false);
            }
            ShowError(factoryError.empty()
                ? StageText(L"无法创建翻译 Provider。", L"Unable to create the translation provider.")
                : factoryError);
            return;
        }
    }
    TranslationRequest batch = request_;
    batch.requestId = L"translation." + std::to_wstring(generation) + L"." +
        std::to_wstring(nextSegmentIndex_);
    currentBatchRequestId_ = batch.requestId;
    batch.segments.clear();
    const auto* activeProvider = FindActiveTranslationProvider(settings_);
    const bool plainTextStream = UsePlainTextStreaming();
    const bool singleSegmentOnly = activeProvider &&
        RequiresSingleSegmentRequests(*activeProvider);
    lastIssuedBatch_.mergedStreamingChunk = false;
    streamingStageShown_ = false;
    // Slice one batch as a *range* of the global segment list. Untranslatable
    // segments belong to the range but are never sent, so they do not consume
    // the character budget. A range with no translatable segment at all is
    // completed locally instead of issuing a request that has nothing to ask for.
    if (plainTextStream) {
        for (;;) {
            size_t untranslatableEnd = nextSegmentIndex_;
            while (untranslatableEnd < request_.segments.size() &&
                   IsUntranslatableIndex(untranslatableEnd)) {
                ++untranslatableEnd;
            }
            if (untranslatableEnd > nextSegmentIndex_) {
                AppendUntranslatableRange(nextSegmentIndex_, untranslatableEnd);
                nextSegmentIndex_ = untranslatableEnd;
                if (nextSegmentIndex_ >= request_.segments.size()) {
                    FinalizePlainTranslation(generation);
                    return;
                }
                continue;
            }
            // Merge contiguous translatable segments into a single streaming chunk
            // (preserving paragraph breaks) so the LLM translates the whole block
            // in one SSE stream with full cross-line context.
            std::wstring merged;
            size_t rangeEnd = nextSegmentIndex_;
            while (rangeEnd < request_.segments.size() && !IsUntranslatableIndex(rangeEnd)) {
                std::wstring piece;
                if (rangeEnd > nextSegmentIndex_ && rangeEnd - 1 < segmentBreaksAfter_.size()) {
                    for (const wchar_t ch : segmentBreaksAfter_[rangeEnd - 1]) {
                        if (ch != L'\r') piece.push_back(ch);
                    }
                }
                piece += request_.segments[rangeEnd].text;
                if (rangeEnd > nextSegmentIndex_ &&
                    merged.size() + piece.size() > kMaxBatchChars) {
                    break;
                }
                merged += piece;
                ++rangeEnd;
                if (merged.size() >= kMaxBatchChars) break;
            }
            batch.segments.push_back({request_.segments[nextSegmentIndex_].id, std::move(merged)});
            batch.preferStreaming = true;
            batch.plainTextStreamAllowed = true;
            lastIssuedBatch_.endIndex = rangeEnd;
            lastIssuedBatch_.mergedStreamingChunk = true;
            break;
        }
    } else {
        for (;;) {
            size_t rangeEnd = nextSegmentIndex_;
            size_t characters = 0;
            size_t batchSegments = 0;
            while (rangeEnd < request_.segments.size()) {
                if (IsUntranslatableIndex(rangeEnd)) {
                    ++rangeEnd;
                    continue;
                }
                const std::wstring& text = request_.segments[rangeEnd].text;
                if (batchSegments > 0 && (singleSegmentOnly || characters + text.size() > kMaxBatchChars))
                    break;
                characters += text.size();
                ++batchSegments;
                ++rangeEnd;
                if (characters >= kMaxBatchChars)
                    break;
            }
            if (batchSegments == 0) {
                AppendUntranslatableRange(nextSegmentIndex_, rangeEnd);
                nextSegmentIndex_ = rangeEnd;
                if (nextSegmentIndex_ >= request_.segments.size()) {
                    FinalizePlainTranslation(generation);
                    return;
                }
                continue;
            }
            for (size_t index = nextSegmentIndex_; index < rangeEnd; ++index) {
                if (!IsUntranslatableIndex(index)) {
                    batch.segments.push_back(request_.segments[index]);
                }
            }
            lastIssuedBatch_.endIndex = rangeEnd;
            break;
        }
    }
    if (batch.segments.empty()) return;
    // A new batch restarts both retry quotas and the total-budget window. The
    // budget is intentionally per batch: the retry threshold only ever asks
    // "can this batch afford one more attempt", which needs just the current
    // batch's start tick (see the budget scope note in the design doc).
    translationAttempt_ = 0;
    translationContentAttempt_ = 0;
    translationBudgetStartTick_ = GetTickCount64();
    // Retrying reuses this copy rather than re-slicing, so the requestId and
    // segment set cannot diverge from what was actually sent.
    lastIssuedBatch_.request = batch;
    lastIssuedBatch_.generation = generation;
    lastIssuedBatch_.beginIndex = nextSegmentIndex_;
    ++translationBatchCount_;
    // The stage wording belongs to the caller. A structured leaf retry keeps
    // "retrying format-safe segments..."; everything else announces a fresh
    // translation. Re-applying the leaf wording here is idempotent for the batch
    // that BeginStructuredLeafRetry already announced, and it clears the "request
    // timed out, retrying..." wording that a mid-batch retry leaves behind once
    // it succeeds -- otherwise that stale wording would stick for every batch
    // that follows it in the same leaf retry.
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetStage(
            structuredTranslationMode_ == StructuredTranslationMode::LeafRetry
                ? StageText(L"正在重试格式安全分段…",
                            L"Retrying format-safe segments...")
                : StageText(L"正在翻译…", L"Translating..."));
    }
    IssueTranslationBatch(std::move(batch));
}

void TranslationCoordinator::IssueTranslationBatch(TranslationRequest batch) {
    if (shuttingDown_ || batch.segments.empty()) return;
    auto engine = translationEngine_;
    if (!engine) return;
    const uint64_t generation = generation_;
    // See StartOcrRecognition: a review session has no HWND fallback either.
    const HWND resultWindow = sourceMode_ == TranslationSourceMode::OcrReview
        ? nullptr : (resultWindow_ ? resultWindow_->WindowHandle() : nullptr);
    const auto reviewDeliveryFailed = sourceMode_ == TranslationSourceMode::OcrReview
        ? ocrReviewDeliveryFailed_ : nullptr;
    const std::wstring batchRequestId = batch.requestId;
    lastStreamSeq_ = 0;
    // Some adapters report configuration/content failures synchronously and
    // return no operation. Track that callback explicitly so a valid
    // synchronous result is not mistaken for a transport start failure.
    const auto completionObserved = std::make_shared<std::atomic<bool>>(false);
    const size_t prefixUtf8Bytes = batch.preferStreaming ? WideToUtf8(translatedBuffer_).size() : 0;
    const auto streamLimitExceeded = std::make_shared<std::atomic<bool>>(false);
    const auto lastSafeMutex = std::make_shared<std::mutex>();
    const auto lastSafePartial = std::make_shared<std::wstring>();
    const auto activeOpWeak = std::make_shared<std::weak_ptr<AsyncHttpRequest>>();
    const auto opWeakMutex = std::make_shared<std::mutex>();
    std::shared_ptr<StreamProgressThrottler> throttler;
    if (batch.preferStreaming) {
        throttler = std::make_shared<StreamProgressThrottler>(
            [generation, batchRequestId,
             completionMessage = completionTranslationMessage_,
             sessionId = sessionId_](uint64_t seq, const std::wstring& cumulativeText) {
                TranslationResult partial;
                partial.streaming = true;
                partial.streamSeq = seq;
                partial.requestId = batchRequestId;
                partial.partialText = cumulativeText;
                PostTranslationResult(generation, std::move(partial), completionMessage, sessionId);
            });
        streamThrottler_ = throttler;
    }
    try {
        auto onDone =
            [engine, generation, resultWindow, batchRequestId, completionObserved, reviewDeliveryFailed,
             throttler, streamLimitExceeded, lastSafeMutex, lastSafePartial,
             completionMessage = completionTranslationMessage_,
             sessionId = sessionId_](
                TranslationResult result) {
            if (throttler) throttler->Stop();
            completionObserved->store(true, std::memory_order_release);
            if (streamLimitExceeded->load(std::memory_order_acquire)) {
                result.success = false;
                result.streaming = false;
                result.code = ErrorCode::OutputTruncated;
                result.error = S::IsChinese()
                    ? L"译文过长，已停止生成；请缩短原文后重试。"
                    : L"Translation exceeded the 256 KiB output limit and was stopped.";
                std::lock_guard<std::mutex> lock(*lastSafeMutex);
                result.partialText = *lastSafePartial;
            }
            // A few legacy/custom adapters omit requestId on errors. The
            // coordinator already owns the batch id, so restore that
            // correlation before crossing the WM_APP boundary; stale errors
            // from an older batch can then be rejected deterministically.
            if (result.requestId.empty()) {
                try {
                    result.requestId = batchRequestId;
                } catch (...) {
                    ReportResultWindowDeliveryFailure(
                        resultWindow, generation,
                        L"Translation result could not be associated with its batch.",
                        false, reviewDeliveryFailed);
                    return;
                }
            }
            if (!PostTranslationResult(generation, std::move(result), completionMessage,
                    sessionId)) {
                ReportResultWindowDeliveryFailure(
                    resultWindow, generation,
                    L"Translation completed, but the result window could not receive the result.",
                    false, reviewDeliveryFailed);
            }
        };
        if (batch.preferStreaming && throttler) {
            translationOperation_ = engine->TranslateStreaming(
                batch,
                [throttler, prefixUtf8Bytes, streamLimitExceeded, lastSafeMutex, lastSafePartial,
                 opWeakMutex, activeOpWeak](
                    const std::wstring& /*reqId*/, const std::wstring& cumulativeText) {
                    if (streamLimitExceeded->load(std::memory_order_acquire)) return;
                    const size_t remainingBudget = prefixUtf8Bytes < kMaxCumulativeStreamUtf8Bytes
                        ? (kMaxCumulativeStreamUtf8Bytes - prefixUtf8Bytes) : 0;
                    // Fast path: worst-case UTF-8 expansion is 3 bytes per BMP UTF-16 unit.
                    // Avoid allocating a full UTF-8 string on every chunk until near the cap.
                    bool exceedsBudget = false;
                    if (cumulativeText.size() > remainingBudget / 3) {
                        const int exactBytes = cumulativeText.empty() ? 0 : WideCharToMultiByte(
                            CP_UTF8, 0, cumulativeText.data(), static_cast<int>(cumulativeText.size()),
                            nullptr, 0, nullptr, nullptr);
                        if (exactBytes < 0 || static_cast<size_t>(exactBytes) > remainingBudget) {
                            exceedsBudget = true;
                        }
                    }
                    if (exceedsBudget) {
                        streamLimitExceeded->store(true, std::memory_order_release);
                        throttler->Stop();
                        std::shared_ptr<AsyncHttpRequest> op;
                        {
                            std::lock_guard<std::mutex> lock(*opWeakMutex);
                            op = activeOpWeak->lock();
                        }
                        if (op) op->Cancel();
                        return;
                    }
                    {
                        std::lock_guard<std::mutex> lock(*lastSafeMutex);
                        *lastSafePartial = cumulativeText;
                    }
                    throttler->Push(cumulativeText);
                },
                std::move(onDone));
            std::lock_guard<std::mutex> lock(*opWeakMutex);
            *activeOpWeak = translationOperation_;
            if (streamLimitExceeded->load(std::memory_order_acquire) && translationOperation_) {
                translationOperation_->Cancel();
            }
        } else {
            translationOperation_ = engine->Translate(batch, std::move(onDone));
        }
    } catch (const std::exception&) {
        if (streamThrottler_) {
            streamThrottler_->Stop();
            streamThrottler_.reset();
        }
        translationOperation_.reset();
        if (!completionObserved->load(std::memory_order_acquire) &&
            ((resultWindow_ && resultWindow_->IsValid()) ||
             (embeddedMode_ && embeddedSink_))) {
            ShowError(StageText(
                L"无法启动翻译请求，请检查 Provider 配置后重试。",
                L"The translation request could not be started. Check the provider configuration and try again."));
        }
        return;
    } catch (...) {
        if (streamThrottler_) {
            streamThrottler_->Stop();
            streamThrottler_.reset();
        }
        translationOperation_.reset();
        if (!completionObserved->load(std::memory_order_acquire) &&
            ((resultWindow_ && resultWindow_->IsValid()) ||
             (embeddedMode_ && embeddedSink_))) {
            ShowError(StageText(
                L"无法启动翻译请求，请检查 Provider 配置后重试。",
                L"The translation request could not be started. Check the provider configuration and try again."));
        }
        return;
    }
    if (!translationOperation_) {
        if (streamThrottler_) {
            streamThrottler_->Stop();
            streamThrottler_.reset();
        }
        if (!completionObserved->load(std::memory_order_acquire) &&
            ((resultWindow_ && resultWindow_->IsValid()) ||
             (embeddedMode_ && embeddedSink_))) {
            ShowError(StageText(
                L"无法启动翻译请求，请检查 Provider 配置后重试。",
                L"The translation request could not be started. Check the provider configuration and try again."));
        }
    }
}

long long TranslationCoordinator::RemainingTranslationBudgetMs() const {
    const auto* activeProfile = FindActiveTranslationProvider(settings_);
    if (!activeProfile) return 0;
    const TranslationBudget budget = ResolveTranslationBudget(*activeProfile);
    if (translationBudgetStartTick_ == 0) return budget.requestDeadlineMs;
    const ULONGLONG elapsed = GetTickCount64() - translationBudgetStartTick_;
    const long long remaining = static_cast<long long>(budget.requestDeadlineMs) -
        static_cast<long long>(elapsed);
    return remaining > 0 ? remaining : 0;
}

bool TranslationCoordinator::TryRetryFailedTranslation(
    const TranslationResult& result, uint64_t generation) {
    // HandleTranslationDone tolerates legacy error results that omit requestId,
    // but a failure that cannot be attributed to the current batch must never
    // consume a retry. The callback wrapper in IssueTranslationBatch normalizes
    // an empty id before posting, so this is defense in depth rather than a
    // reachable path.
    if (result.requestId.empty()) return false;
    const bool transportRetryable = IsTransportRetryableFailure(result.code);
    const bool contentRetryable = IsContentRetryableFailure(result.code);
    if (!transportRetryable && !contentRetryable) return false;

    const auto* activeProfile = FindActiveTranslationProvider(settings_);
    if (!activeProfile) return false;
    // Without an engine there is nothing to re-issue, and reporting a retry
    // that never happens would leave the stage stuck on "retrying".
    if (!translationEngine_) return false;
    const TranslationBudget budget = ResolveTranslationBudget(*activeProfile);

    // The retried request must be byte-identical to the one that just failed.
    // Reusing the stored copy (instead of re-slicing) is what guarantees the
    // requestId and segment set cannot drift; the generation/requestId check
    // rejects the case where a newer batch or workflow took over meanwhile.
    if (lastIssuedBatch_.generation != generation ||
        lastIssuedBatch_.request.requestId.empty() ||
        lastIssuedBatch_.request.requestId != currentBatchRequestId_) {
        return false;
    }

    // Independent quotas per failure class, so a content failure cannot consume
    // the transport allowance and vice versa. translationAttempt_ counts retries
    // already issued, and maxAttempts counts total attempts including the first.
    // Known residual risk, not hardened further: the requestId is identical
    // across attempts, so an adapter that delivered the same failure twice would
    // consume two attempts. AsyncHttpRequest::Complete() claims the delivery
    // exactly once, and the attempt caps bound the worst case.
    if (contentRetryable) {
        if (translationContentAttempt_ >= kContentRetryQuota) return false;
    } else if (translationAttempt_ + 1 >= budget.maxAttempts) {
        return false;
    }

    // A retry that cannot fit inside the remaining budget would only produce the
    // same timeout after a longer wait, so show the original error instead.
    if (RemainingTranslationBudgetMs() < budget.attemptTimeoutMs) return false;

    if (contentRetryable) {
        ++translationContentAttempt_;
        ++translationContentRetries_;
    } else {
        ++translationAttempt_;
        ++translationTransportRetries_;
    }
    if (resultWindow_ && resultWindow_->IsValid()) {
        // Said before IssueTranslationBatch runs: that function never sets the
        // stage, so this wording survives into the elapsed-tick refresh (which
        // keeps counting up rather than restarting).
        resultWindow_->SetStage(result.code == ErrorCode::Timeout
            ? StageText(L"请求超时，正在重试…", L"Request timed out, retrying...")
            : StageText(L"翻译未完成，正在重试…",
                L"Translation incomplete, retrying..."));
    }
    // Release the finished operation before replacing it. Cancel is idempotent
    // for a completed request; this makes the lifetime explicit rather than
    // relying on the destructor's implicit Cancel+Join.
    CancelActiveTranslation();
    streamingStageShown_ = false;
    lastStreamSeq_ = 0;
    IssueTranslationBatch(lastIssuedBatch_.request);
    return true;
}

bool TranslationCoordinator::StartTranslationForSource(
    const std::wstring& source,
    const std::wstring& sourceLanguage,
    const std::wstring& targetLanguage) {
    if (shuttingDown_) return false;
    structuredPlan_.reset();
    structuredTranslationMode_ = StructuredTranslationMode::None;
    structuredBlockLeaves_.clear();
    structuredLeafMarkerIndexes_.clear();
    structuredLeafTranslations_.clear();
    structuredInvalidBlocks_.clear();
    const std::wstring normalizedSource = NormalizeLanguageCode(sourceLanguage, true);
    const std::wstring selectedTarget = NormalizeLanguageCode(targetLanguage, false);
    const std::wstring normalizedText = NormalizeEditText(source);
    SourcePreprocessOptions preprocessOpts;
    preprocessOpts.flattenNewlines = settings_.preprocessFlattenNewlines;
    preprocessOpts.splitIdentifiers = settings_.preprocessSplitIdentifiers;
    preprocessOpts.stripCodeComments = settings_.preprocessStripCodeComments;
    preprocessOpts.stripMarkdown = settings_.preprocessStripMarkdown;
    const std::wstring textForTranslation = preprocessOpts.AnyEnabled()
        ? PreprocessTranslationSource(normalizedText, preprocessOpts)
        : normalizedText;
    const SourceSplitPlan sourcePlan = SplitSourceText(textForTranslation, settings_.preserveParagraphs);
    if (sourcePlan.chunks.empty()) {
        if (resultWindow_ && resultWindow_->IsValid()) {
            if (sourceMode_ != TranslationSourceMode::OcrReview) resultWindow_->SetSourceText(normalizedText);
            resultWindow_->SetTranslationText(L"");
            resultWindow_->SetDetectedSourceLanguage(L"");
        }
        ShowError(preprocessOpts.AnyEnabled()
            ? StageText(L"清理后的原文为空，请修改原文或调整预处理设置。",
                        L"Source text is empty after preprocessing. Adjust preprocessing settings or edit the source.")
            : StageText(L"请输入要翻译的文字。", L"Enter text to translate."));
        return false;
    }

    std::wstring detectionText;
    if (selectedTarget == L"auto" && normalizedSource == L"auto") {
        for (const auto& chunk : sourcePlan.chunks) {
            if (IsUntranslatableSegment(chunk)) continue;
            if (!detectionText.empty()) detectionText += L'\n';
            detectionText += chunk;
        }
    }
    const std::wstring resolvedTarget = ResolveTargetLanguageForText(
        selectedTarget, normalizedSource, detectionText);
    if (normalizedSource != L"auto" && normalizedSource == resolvedTarget) {
        if (resultWindow_ && resultWindow_->IsValid()) {
            if (sourceMode_ != TranslationSourceMode::OcrReview) resultWindow_->SetSourceText(normalizedText);
            resultWindow_->SetTranslationText(L"");
            resultWindow_->SetDetectedSourceLanguage(L"");
        }
        ShowError(StageText(L"源语言和目标语言不能相同。",
                            L"Source and target languages must be different."));
        return false;
    }

    ++generation_;
    active_ = true;
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetWorkflowGeneration(generation_);
    }
    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    selectedSourceLanguage_ = normalizedSource;
    selectedTargetLanguage_ = selectedTarget;
    resolvedTargetLanguage_ = resolvedTarget;
    request_ = {};
    request_.sourceLanguage = selectedSourceLanguage_;
    request_.targetLanguage = resolvedTargetLanguage_;
    request_.preserveParagraphs = settings_.preserveParagraphs;
    segmentBreaksAfter_ = sourcePlan.breaksAfter;
    translationLeadingBreaks_ = sourcePlan.leadingBreaks;
    translationTrailingBreaks_ = sourcePlan.trailingBreaks;
    for (size_t i = 0; i < sourcePlan.chunks.size(); ++i) {
        request_.segments.push_back({L"s" + std::to_wstring(i + 1), sourcePlan.chunks[i]});
    }
    RefreshUntranslatableSegments();
    if (resultWindow_ && resultWindow_->IsValid()) {
        if (sourceMode_ == TranslationSourceMode::OcrReview) {
            ocrReviewDeliveryFailed_ = std::make_shared<std::atomic_bool>(false);
            resultWindow_->BeginOcrReviewTranslation();
        }
        resultWindow_->SetTranslationText(L"");
        resultWindow_->SetDetectedSourceLanguage(L"");
        resultWindow_->SetResolvedTargetLanguage(resolvedTargetLanguage_);
        resultWindow_->SetShowNamingChips(settings_.showNamingChips);
        resultWindow_->ClearTranslationElapsed();
        resultWindow_->SetBusy(true);
        resultWindow_->SetStage(StageText(L"正在翻译…", L"Translating..."));
        // The quick OCR review sends a stripped copy of its source: the window,
        // the clipboard and the preview keep the full text with its images, so
        // the source control must not be overwritten with that copy.
        if (sourceMode_ != TranslationSourceMode::OcrReview) resultWindow_->SetSourceText(normalizedText);
    }
    BeginTranslation(generation_);
    return true;
}

bool TranslationCoordinator::StartWindowTextTranslation() {
    if (!resultWindow_ || !resultWindow_->IsValid()) return false;
    TranslationSettings latest = LoadTranslationSettings();
    latest.sourceLanguage = resultWindow_->SourceLanguage();
    latest.targetLanguage = resultWindow_->TargetLanguage();
    const TranslationStartError preflight = ValidateTranslationPreflight(
        latest, dependencies_.translationEngine != nullptr, false);
    if (preflight != TranslationStartError::None) {
        ShowPreflightError(preflight);
        return false;
    }
    const std::wstring source = resultWindow_->SourceText();
    if (!selection::HasNonWhitespace(source) ||
        (sourceMode_ == TranslationSourceMode::SelectedText &&
         source.size() > selection::kMaxSelectionTextUnits) ||
        !selection::IsValidSelectionUtf16(source)) {
        ShowError(sourceMode_ == TranslationSourceMode::SelectedText &&
                  source.size() > selection::kMaxSelectionTextUnits
            ? StageText(L"文字不能超过 100,000 个 UTF-16 单元。",
                        L"Text must not exceed 100,000 UTF-16 code units.")
            : StageText(L"请输入要翻译的文字。", L"Enter text to translate."));
        return false;
    }
    settings_ = std::move(latest);
    if (!dependencies_.translationEngine) translationEngine_.reset();
    StartTranslationForSource(source,
        resultWindow_->SourceLanguage(), resultWindow_->TargetLanguage());
    return true;
}

void TranslationCoordinator::ShowPreflightError(TranslationStartError error) {
    switch (error) {
    case TranslationStartError::ProviderUnavailable:
        ShowError(StageText(L"请先配置可用的翻译 Provider。",
                            L"Configure an enabled translation provider."));
        break;
    case TranslationStartError::CredentialMissing:
        ShowError(StageText(L"当前翻译 Provider 缺少 API Key。",
                            L"The active translation provider is missing its API key."));
        break;
    case TranslationStartError::InvalidLanguages:
        ShowError(StageText(L"源语言和目标语言不能相同。",
                            L"Source and target languages must be different."));
        break;
    default:
        ShowError(StageText(L"当前翻译设置不可用。",
                            L"The current translation settings are unavailable."));
        break;
    }
}

// ---- Quick OCR review -------------------------------------------------------

namespace {

// Process-wide, monotonically increasing: a session id is never reused, so a
// completion posted for a closed window can never be mistaken for a new one.
std::atomic<uint64_t> g_nextOcrReviewSessionId{1};

} // namespace

bool TranslationCoordinator::OpenOcrReview(HWND owner, const OcrReviewLaunch& launch) {
    if (shuttingDown_) return false;
    sessionId_ = g_nextOcrReviewSessionId.fetch_add(1, std::memory_order_relaxed);
    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    if (resultWindow_) resultWindow_.reset();
    ReleaseOcrSourceBitmap();
    ClearTranslationTextState();
    ocrEngine_.reset();
    translationEngine_.reset();
    ocrInFlight_ = false;
    embeddedMode_ = false;
    embeddedSink_ = nullptr;
    ++generation_;
    active_ = false;
    owner_ = owner;
    sourceMode_ = TranslationSourceMode::OcrReview;
    sourceRect_ = launch.cropRect;
    completionOcrMessage_ = WM_APP_OCR_REVIEW_OCR_DONE;
    completionTranslationMessage_ = WM_APP_OCR_REVIEW_TRANSLATION_DONE;
    ocrReviewImagePath_ = launch.sourceImagePath;
    localAssetReferences_ = launch.localAssetReferences;
    // Opening an OCR review only uses translation settings to populate its controls.
    settings_ = LoadTranslationSettings();
    selectedSourceLanguage_ = NormalizeLanguageCode(settings_.sourceLanguage, true);
    selectedTargetLanguage_ = NormalizeLanguageCode(settings_.targetLanguage, false);
    resolvedTargetLanguage_.clear();
    request_ = {};
    request_.sourceLanguage = selectedSourceLanguage_;
    request_.targetLanguage = selectedTargetLanguage_;
    request_.preserveParagraphs = settings_.preserveParagraphs;

    TranslationLaunchContext launchContext;
    launchContext.mode = TranslationSourceMode::OcrReview;
    launchContext.anchorRect = launch.cropRect;
    try {
        resultWindow_ = std::make_unique<TranslationResultWindow>(
            request_, launchContext, [this](TranslationResultWindow::Command command) {
                OnWindowCommand(command);
            });
    } catch (...) {
        resultWindow_.reset();
        ShowError(StageText(L"无法创建 OCR 结果窗口。", L"Failed to create the OCR result window."));
        return false;
    }
    if (!resultWindow_ || !resultWindow_->IsValid()) {
        resultWindow_.reset();
        ShowError(StageText(L"无法创建 OCR 结果窗口。", L"Failed to create the OCR result window."));
        return false;
    }
    resultWindow_->SetWorkflowGeneration(generation_);
    resultWindow_->SetSourceLanguage(request_.sourceLanguage);
    resultWindow_->SetTargetLanguage(request_.targetLanguage);
    resultWindow_->SetProviderSelection(settings_.activeProviderId);
    // The badge names the engine that actually ran; the menu keeps the route
    // option the capture started with so it can be offered for re-recognition.
    ocrDisplayLabel_ = launch.engineRoute;
    resultWindow_->SetOcrEngineRoute(ocrDisplayLabel_);
    resultWindow_->SetOcrRouteSelection(launch.routeOption);
    resultWindow_->SetAlwaysOnTop(LoadOcrSettings().resultOnTop);
    resultWindow_->SetShowWindowBorder(false);
    resultWindow_->SetRetryOcrMode(false);
    resultWindow_->ApplyOcrReviewRecognition(
        launch.text, launch.initialView, launch.elapsedMs, launch.autoCopied);
    // Configure the dark single-card state before exposing the HWND.
    resultWindow_->Show(GetAppMainHwnd());
    return true;
}

void TranslationCoordinator::StartOcrReviewRecognition() {
    if (shuttingDown_ || sourceMode_ != TranslationSourceMode::OcrReview ||
        ocrInFlight_ || !resultWindow_ || !resultWindow_->IsValid()) {
        return;
    }
    if (ocrReviewImagePath_.empty()) {
        ShowError(StageText(L"原始截图已不可用。", L"The original screenshot is no longer available."));
        return;
    }
    // The screenshot is re-loaded from disk: the session keeps no bitmap of
    // its own between rounds, and the loaded copy has one clear owner.
    std::wstring decodeError;
    zencrop::ScopedHBITMAP reloaded(
        ImageCodec::LoadHBitmapFromFile(ocrReviewImagePath_, &decodeError));
    if (!reloaded) {
        ShowError(decodeError.empty()
            ? StageText(L"原始截图无法读取。", L"The original screenshot could not be loaded.")
            : decodeError);
        return;
    }
    const OcrSettings ocrSettings = LoadOcrSettings();
    const std::wstring route = resultWindow_->OcrRoute();
    const auto selection = dependencies_.ocrEngine
        ? OcrEngineSelection{dependencies_.ocrEngine, dependencies_.ocrEngine->Name()}
        : SelectOcrEngineForRoute(ocrSettings, route);
    const bool available = selection.engine &&
        (dependencies_.ocrEngine || selection.engine->IsAvailable() ||
            selection.displayLabel == L"ppocrv6_onnx");
    if (!available) {
        // The previous result stays untouched; only the stage reports it.
        ShowError(StageText(L"当前 OCR 引擎不可用。",
                            L"The selected OCR engine is not available."));
        return;
    }

    ++generation_;
    resultWindow_->SetWorkflowGeneration(generation_);
    active_ = true;
    CancelActiveTranslation();
    CancelOcrWatchdog();
    CloseOcrDeliveryGate();
    ocrEngine_.reset();
    ReleaseOcrSourceBitmap();
    ocrSourceBitmap_ = reloaded.release();
    ocrEngine_ = selection.engine;
    ocrDisplayLabel_ = selection.displayLabel;
    resultWindow_->SetOcrRouteSelection(route);
    resultWindow_->SetRetryOcrMode(false);
    resultWindow_->SetBusy(true);
    resultWindow_->SetStage(StageText(L"正在识别文字…", L"Recognizing text..."));
    resultWindow_->BeginOcrElapsed();
    ocrReviewDeliveryFailed_ = std::make_shared<std::atomic_bool>(false);
    if (!StartOcrRecognition(generation_)) {
        active_ = false;
        resultWindow_->EndOcrElapsed();
        CloseOcrDeliveryGate();
        ReleaseOcrSourceBitmap();
        ocrEngine_.reset();
    }
}

bool TranslationCoordinator::BeginOcrReviewOcrResult(uint64_t generation) {
    if (shuttingDown_ || generation != generation_ || !ocrInFlight_) return false;
    CloseOcrDeliveryGate();
    ocrInFlight_ = false;
    CancelOcrWatchdog();
    if (resultWindow_ && resultWindow_->IsValid()) resultWindow_->EndOcrElapsed();
    ReleaseOcrSourceBitmap();
    ocrEngine_.reset();
    return true;
}

void TranslationCoordinator::FailOcrReviewRecognition(const std::wstring& message) {
    active_ = false;
    if (resultWindow_ && resultWindow_->IsValid()) {
        resultWindow_->SetBusy(false);
        resultWindow_->SetStage(message.empty()
            ? StageText(L"OCR 失败，已保留上次结果。", L"OCR failed; the previous result was kept.")
            : message);
    }
}

void TranslationCoordinator::ApplyOcrReviewRecognition(
    const OcrReviewRecognition& recognition) {
    if (shuttingDown_ || recognition.generation != generation_ ||
        !resultWindow_ || !resultWindow_->IsValid()) {
        return;
    }
    localAssetReferences_ = recognition.localAssetReferences;
    resultWindow_->SetBusy(false);
    resultWindow_->SetOcrEngineRoute(recognition.engineRoute);
    resultWindow_->ApplyOcrReviewRecognition(
        recognition.text,
        ResolveOcrResultInitialView({recognition.engineRoute, recognition.text,
                                     recognition.hasEmbeddedAssets}),
        recognition.elapsedMs, recognition.autoCopied);
    if (!resultWindow_->HasTranslationStarted()) {
        // Single card: the new original simply replaces the old one.
        resultWindow_->SetStage(StageText(L"就绪", L"Ready"));
        return;
    }
    // A translation had started: the old translation is stale for the new text,
    // so clear it and re-translate with this window's own configuration. A
    // failed re-translation keeps the new original and reports the reason.
    resultWindow_->SetTranslationText(L"");
    resultWindow_->ClearTranslationElapsed();
    StartOcrReviewTranslation();
}

bool TranslationCoordinator::StartOcrReviewTranslation() {
    if (shuttingDown_ || sourceMode_ != TranslationSourceMode::OcrReview ||
        !resultWindow_ || !resultWindow_->IsValid()) {
        return false;
    }
    TranslationSettings latest = LoadTranslationSettings();
    latest.sourceLanguage = resultWindow_->SourceLanguage();
    latest.targetLanguage = resultWindow_->TargetLanguage();
    // The request follows what this window shows, never the global default
    // another window may have changed since: a stale selection is reported
    // instead of silently switching provider or model.
    latest.activeProviderId = resultWindow_->SelectedProvider();
    if (!latest.schemaSupported) {
        ShowPreflightError(TranslationStartError::UnsupportedSettings);
        return false;
    }
    auto* provider = FindActiveTranslationProvider(latest);
    if (!provider || !provider->enabled) {
        ShowError(StageText(L"所选翻译 Provider 不可用。",
                            L"The selected translation provider is not available."));
        return false;
    }
    const std::wstring model = resultWindow_->SelectedModel();
    if (!model.empty() && model != provider->model) {
        // In-memory only: the model is applied to the request, not saved as
        // the global default (the menu already persisted the user's choice).
        ApplyTranslationModelChoice(*provider, model);
    }
    const TranslationStartError preflight = ValidateTranslationPreflight(
        latest, dependencies_.translationEngine != nullptr, false);
    if (preflight != TranslationStartError::None) {
        ShowPreflightError(preflight);
        return false;
    }
    const std::wstring source = resultWindow_->SourceText();
    if (!selection::HasNonWhitespace(source) ||
        !selection::IsValidSelectionUtf16(source)) {
        ShowError(StageText(L"请输入要翻译的文字。", L"Enter text to translate."));
        return false;
    }
    // Derived copy: this round's local images never reach the provider; the
    // window, clipboard and preview keep the full text.
    const std::wstring sendText = RemoveOcrLocalAssetMarkup(source, localAssetReferences_);
    if (!selection::HasNonWhitespace(sendText)) {
        ShowError(StageText(L"没有可翻译的文字（仅包含本地图片）。",
                            L"There is no text to translate (local images only)."));
        return false;
    }
    settings_ = std::move(latest);
    // Adopt the composition root's engine override (tests, future local
    // adapters); otherwise a real engine is created lazily per batch.
    translationEngine_ = dependencies_.translationEngine;
    return StartTranslationForSource(sendText, settings_.sourceLanguage, settings_.targetLanguage);
}

void TranslationCoordinator::OnWindowCommand(TranslationResultWindow::Command command) {
    if (command == TranslationResultWindow::Command::CheckOcrReviewDelivery) {
        if (ocrReviewDeliveryFailed_ && ocrReviewDeliveryFailed_->exchange(false)) {
            OnWindowCommand(TranslationResultWindow::Command::Cancel);
            ShowError(StageText(L"无法接收结果，请重试。", L"The result could not be delivered. Try again."));
        }
        return;
    }
    if (command == TranslationResultWindow::Command::Cancel) {
        const bool retryOcr = ocrInFlight_;
        ++generation_;
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetWorkflowGeneration(generation_);
        }
        active_ = false;
        ocrInFlight_ = false;
        CancelActiveTranslation();
        CancelOcrWatchdog();
        CloseOcrDeliveryGate();
        translationEngine_.reset();
        if (!retryOcr || sourceMode_ == TranslationSourceMode::OcrReview) {
            ocrEngine_.reset();
        }
        ClearTranslationTextState();
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetBusy(false);
            resultWindow_->FinalizeStreamingPreview();
            resultWindow_->SetRetryOcrMode(retryOcr);
            resultWindow_->SetStage(StageText(L"已取消", L"Cancelled"));
        }
        return;
    }
    if (command == TranslationResultWindow::Command::ToggleAlwaysOnTop &&
        resultWindow_ && resultWindow_->IsValid()) {
        const bool requested = !resultWindow_->IsAlwaysOnTop();
        if (sourceMode_ == TranslationSourceMode::OcrReview) {
            UpdateOcrResultOnTop(requested);
            resultWindow_->SetAlwaysOnTop(requested);
            return;
        }
        TranslationSettings latest = LoadTranslationSettings();
        latest.resultOnTop = requested;
        std::wstring saveError;
        if (!SaveTranslationSettings(latest, &saveError)) {
            ShowError(saveError.empty()
                ? StageText(L"无法保存窗口置顶设置。", L"Failed to save the always-on-top preference.")
                : saveError);
            return;
        }
        settings_ = std::move(latest);
        resultWindow_->SetAlwaysOnTop(requested);
        return;
    }
    if (command == TranslationResultWindow::Command::ToggleShowSource &&
        resultWindow_ && resultWindow_->IsValid()) {
        TranslationSettings latest = LoadTranslationSettings();
        const bool requested = resultWindow_->IsShowingSourceText();
        latest.showSourceText = requested;
        std::wstring saveError;
        if (!SaveTranslationSettings(latest, &saveError)) {
            resultWindow_->SetShowSourceText(!requested);
            ShowError(saveError.empty()
                ? StageText(L"无法保存显示原文设置。", L"Failed to save the show-source preference.")
                : saveError);
            return;
        }
        settings_ = latest;
        return;
    }
    if ((sourceMode_ == TranslationSourceMode::OcrImage ||
         sourceMode_ == TranslationSourceMode::OcrReview) &&
        command == TranslationResultWindow::Command::OcrRouteChanged &&
        resultWindow_ && resultWindow_->IsValid()) {
        const std::wstring previousRoute = settings_.ocrRoute;
        TranslationSettings latest = LoadTranslationSettings();
        latest.ocrRoute = resultWindow_->OcrRoute();
        std::wstring saveError;
        if (!SaveTranslationSettings(latest, &saveError)) {
            resultWindow_->SetOcrRouteSelection(previousRoute);
            resultWindow_->SetOcrEngineRoute(ocrDisplayLabel_);
            ShowError(saveError.empty()
                ? StageText(L"无法保存 OCR 路由设置。", L"Failed to save the OCR route preference.")
                : saveError);
            return;
        }
        settings_ = latest;
        return;
    }
    if (command == TranslationResultWindow::Command::ProviderChanged &&
        resultWindow_ && resultWindow_->IsValid()) {
        const std::wstring previousProviderId = settings_.activeProviderId;
        const std::wstring requested = resultWindow_->SelectedProvider();
        if (requested.empty() || requested == previousProviderId) return;
        TranslationSettings latest = LoadTranslationSettings();
        latest.activeProviderId = requested;
        const auto* provider = FindActiveTranslationProvider(latest);
        if (!provider || !provider->enabled) {
            resultWindow_->SetProviderSelection(previousProviderId);
            ShowError(StageText(L"所选翻译 Provider 不可用。",
                                L"The selected translation provider is not available."));
            return;
        }
        std::wstring saveError;
        if (!SaveTranslationSettings(latest, &saveError)) {
            resultWindow_->SetProviderSelection(previousProviderId);
            ShowError(saveError.empty()
                ? StageText(L"无法保存翻译 Provider 设置。",
                            L"Failed to save the translation provider preference.")
                : saveError);
            return;
        }
        settings_ = latest;
        resultWindow_->RefreshModelOptions();
        // The engine is created lazily per batch from settings_. Drop the
        // cached instance so the next translation uses the new provider.
        if (!dependencies_.translationEngine) {
            translationEngine_.reset();
        }
        return;
    }
    if (command == TranslationResultWindow::Command::ModelChanged &&
        resultWindow_ && resultWindow_->IsValid()) {
        const std::wstring requested = resultWindow_->SelectedModel();
        if (requested.empty()) return;
        TranslationSettings latest = LoadTranslationSettings();
        const std::wstring providerId = resultWindow_->SelectedProvider();
        const auto provider = std::ranges::find(
            latest.providerProfiles, providerId, &TranslationProviderProfile::id);
        if (provider == latest.providerProfiles.end() || !provider->enabled) return;
        if (provider->model == requested) return;
        const std::wstring previousModel = provider->model;

        // Shared with the settings page: one place stores the id, derives
        // `customModel` from the catalog and maintains the FIFO pool. The flag
        // no longer changes the request shape by itself -- a listed id always
        // takes the model-level policy (see IsListedProviderModel).
        ApplyTranslationModelChoice(*provider, requested);

        const auto capabilities = GetCapabilities(*provider);
        if (!IsReasoningModeSupported(capabilities, provider->reasoningMode)) {
            provider->reasoningMode = capabilities.defaultReasoning;
        }

        std::wstring saveError;
        if (!SaveTranslationSettings(latest, &saveError)) {
            resultWindow_->SetModelSelection(previousModel);
            ShowError(saveError.empty()
                ? StageText(L"无法保存翻译模型设置。", L"Failed to save the translation model preference.")
                : saveError);
            return;
        }
        settings_ = latest;
        if (!dependencies_.translationEngine) {
            translationEngine_.reset();
        }
        return;
    }
    if (command == TranslationResultWindow::Command::Close) {
        ++generation_;
        if (resultWindow_ && resultWindow_->IsValid()) {
            resultWindow_->SetWorkflowGeneration(generation_);
        }
        active_ = false;
        ocrInFlight_ = false;
        CancelActiveTranslation();
        CancelOcrWatchdog();
        CloseOcrDeliveryGate();
        ocrEngine_.reset();
        translationEngine_.reset();
        ReleaseOcrSourceBitmap();
        ClearTranslationTextState();
        return;
    }
    if (sourceMode_ == TranslationSourceMode::OcrReview &&
        command == TranslationResultWindow::Command::RecognizeAgain) {
        StartOcrReviewRecognition();
        return;
    }
    if (sourceMode_ == TranslationSourceMode::OcrReview &&
        (command == TranslationResultWindow::Command::Translate ||
         command == TranslationResultWindow::Command::Retranslate)) {
        // First translation and every later one share the same entry: the
        // displayed provider, model and languages, a stripped send copy.
        StartOcrReviewTranslation();
        return;
    }
    if (sourceMode_ == TranslationSourceMode::OcrImage &&
        command == TranslationResultWindow::Command::RecognizeAgain &&
        resultWindow_ && resultWindow_->IsValid()) {
        if (!ocrSourceBitmap_) {
            ShowError(StageText(L"原始截图已不可用。", L"The original screenshot is no longer available."));
            return;
        }
        ++generation_;
        resultWindow_->SetWorkflowGeneration(generation_);
        active_ = true;
        CancelActiveTranslation();
        CancelOcrWatchdog();
        CloseOcrDeliveryGate();
        ocrEngine_.reset();

        const OcrSettings ocrSettings = LoadOcrSettings();
        const std::wstring route = resultWindow_->OcrRoute();
        const auto selection = dependencies_.ocrEngine
            ? OcrEngineSelection{dependencies_.ocrEngine, dependencies_.ocrEngine->Name()}
            : SelectOcrEngineForRoute(ocrSettings, route);
        ocrEngine_ = selection.engine;
        ocrDisplayLabel_ = selection.displayLabel;
        const bool available = ocrEngine_ &&
            (dependencies_.ocrEngine || ocrEngine_->IsAvailable() ||
                selection.displayLabel == L"ppocrv6_onnx");
        if (!available) {
            active_ = false;
            resultWindow_->SetBusy(false);
            resultWindow_->SetRetryOcrMode(false);
            ShowError(StageText(L"当前 OCR 引擎不可用。",
                                L"The selected OCR engine is not available."));
            return;
        }

        resultWindow_->SetOcrEngineRoute(ocrDisplayLabel_);
        resultWindow_->SetOcrRouteSelection(route);
        resultWindow_->SetRetryOcrMode(false);
        resultWindow_->SetTranslationText(L"");
        resultWindow_->SetDetectedSourceLanguage(L"");
        resultWindow_->SetResolvedTargetLanguage(resolvedTargetLanguage_);
        resultWindow_->SetShowNamingChips(settings_.showNamingChips);
        resultWindow_->ClearTranslationElapsed();
        resultWindow_->SetBusy(true);
        resultWindow_->SetStage(StageText(L"正在识别文字…", L"Recognizing text..."));
        resultWindow_->BeginOcrElapsed();
        StartOcrRecognition(generation_);
        return;
    }
    if (command == TranslationResultWindow::Command::Retranslate &&
        resultWindow_ && resultWindow_->IsValid()) {
        if (structuredPlan_ &&
            NormalizeEditText(resultWindow_->SourceText()) ==
                NormalizeEditText(structuredPlan_->sourceMarkdown)) {
            auto plan = structuredPlan_;
            ++generation_;
            active_ = true;
            resultWindow_->SetWorkflowGeneration(generation_);
            StartStructuredTranslation(
                std::move(plan), resultWindow_->SourceLanguage(),
                resultWindow_->TargetLanguage());
            return;
        }
        StartWindowTextTranslation();
    }
}

} // namespace translation
