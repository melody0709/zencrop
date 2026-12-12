#pragma once

#include "TranslationLaunchContext.h"
#include "TranslationTypes.h"
#include "selection/SelectionReplacementController.h"

#include <windows.h>
#include "core/GdiHandles.h"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

class OcrMarkdownPreviewHost;

namespace translation {

// Presentation label for a concrete OCR provider id. The special "current"
// route is intentionally handled by the route selector, not this helper.

class TranslationResultWindow {
public:
    struct StructuredSelectionInput {
        std::wstring token;
        uint64_t generation = 0;
        std::wstring format;
        std::wstring payload;
        std::wstring sourceUrl;
    };
    using StructuredSelectionCallback = std::function<void(
        const std::wstring&, uint64_t, bool,
        const std::wstring&, const std::wstring&)>;

    enum class Command {
        Retranslate,
        RecognizeAgain,
        OcrRouteChanged,
        ProviderChanged,
        ModelChanged,
        Cancel,
        ToggleAlwaysOnTop,
        ToggleShowSource,
        // Quick OCR review: the single card's primary "Translate" action.
        Translate,
        CheckOcrReviewDelivery,
        Close
    };
    using CommandCallback = std::function<void(Command)>;

    TranslationResultWindow(const TranslationRequest& request,
                            const TranslationLaunchContext& context,
                            CommandCallback callback);
    ~TranslationResultWindow();

    bool IsValid() const { return window_ && IsWindow(window_); }
    bool CanReuse() const;
    bool IsClosed() const { return hiddenRetained_; }
    HWND WindowHandle() const { return window_; }
    // Safe cross-thread delivery path used when the composition-root message
    // queue is unavailable. The actual UI mutation still happens in WndProc.
    static bool PostAsyncError(HWND window, uint64_t workflowGeneration,
                               const std::wstring& message, bool retryOcr);
    // Compatibility overload for callers that do not have a workflow token;
    // generation 0 is intentionally accepted as an unscoped error.
    static bool PostAsyncError(HWND window, const std::wstring& message,
                               bool retryOcr) {
        return PostAsyncError(window, 0, message, retryOcr);
    }
    // A retained position keeps the top-left coordinate fixed while content-
    // driven automatic sizing continues normally.
    void Show(HWND owner, const POINT* retainedPosition = nullptr);
    void Activate();
    void PrepareForReuse(const RECT& sourceRect);
    void BeginTextEntry(ManualEntryReason reason);
    void SetStage(const std::wstring& stage);
    void SetOcrEngineRoute(const std::wstring& route);
    void SetSourceText(const std::wstring& text);
    void SetTranslationText(const std::wstring& text, bool completed = false);
    void FinalizeStreamingPreview();
    void SetDetectedSourceLanguage(const std::wstring& sourceLanguage);
    void SetResolvedTargetLanguage(const std::wstring& targetLanguage);
    void SetShowNamingChips(bool show);
    void SetReplacementTarget(const TranslationLaunchContext& context,
                              const std::wstring& originalSelection);
    void UpdateReplacementOriginalSource(const std::wstring& originalSource);
    void SetTranslationElapsed(DWORD elapsedMs);
    void ClearTranslationElapsed();
    void BeginOcrElapsed();
    void EndOcrElapsed();
    // Translation-phase elapsed feedback. The running seconds are appended to
    // the stage label (the OCR pattern) because SetStage() hides the dedicated
    // elapsed label whenever a stage is visible, so the two cannot coexist.
    void BeginTranslationElapsed();
    void EndTranslationElapsed();
    void SetBusy(bool busy);
    void SetAlwaysOnTop(bool alwaysOnTop);
    void SetShowWindowBorder(bool show);
    void SetShowSourceText(bool show);
    void SetOcrRouteSelection(const std::wstring& route);
    void SetProviderSelection(const std::wstring& providerId);
    void SetRetryOcrMode(bool retryOcr);
    void SetWorkflowGeneration(uint64_t generation) noexcept {
        workflowGeneration_.store(generation, std::memory_order_release);
    }
    std::wstring SourceText() const;
    std::wstring SourceLanguage() const;
    std::wstring TargetLanguage() const;
    std::wstring OcrRoute() const;
    std::wstring SelectedProvider() const;
    std::wstring SelectedModel() const;
    void SetModelSelection(const std::wstring& model);
    void RefreshModelOptions();
    bool IsAlwaysOnTop() const { return alwaysOnTop_; }
    bool IsShowingSourceText() const { return showSourceText_; }
    bool IsBusy() const { return busy_; }
    void SetSourceLanguage(const std::wstring& value);
    void SetTargetLanguage(const std::wstring& value);
    bool PrepareStructuredSelection(
        const StructuredSelectionInput& input,
        StructuredSelectionCallback callback);
    bool RequestPreviewSelection(
        uint64_t generation,
        StructuredSelectionCallback callback);

    // ---- Quick OCR review (TranslationSourceMode::OcrReview) ----
    // True while the window shows the single original-text card, i.e. until
    // the first translation passes its pre-flight. The same predicate drives
    // LayoutControls, CalculateAutomaticWindowSize and WM_GETMINMAXINFO.
    bool IsOcrReviewSingleCard() const {
        return sourceMode_ == TranslationSourceMode::OcrReview && !hasTranslationStarted_;
    }
    // Publishes the initial single card: the source in the view the display
    // policy chose (the source preview host is created only for MarkdownPreview,
    // never for plain text), plus the OCR elapsed time and the real copy
    // outcome shown in the card footer.
    // Applies a re-recognition to the open card. The view follows the policy for
    // the new text: a rich result creates the preview on demand, a plain one
    // returns to the native editor.
    void ApplyOcrReviewRecognition(
        const std::wstring& text, OcrResultInitialView view,
        DWORD elapsedMs, bool autoCopied);
    // The first translation passed its pre-flight: the translation card (and
    // its preview host) joins the layout from now on and the primary action
    // moves to the translation card.
    void BeginOcrReviewTranslation();
    bool HasTranslationStarted() const { return hasTranslationStarted_; }
    // On-demand WebView2 hosts. Each returns false when the runtime is not
    // available; the native editor, copy and translate entries then remain.
    bool EnsureSourcePreviewHost();
    bool EnsureTranslationPreviewHost();

private:
    enum class SourceDisplayMode {
        Preview,
        Source,
    };

    // Which side of the source rect the window sits on. The facing edge is the
    // one kept pinned while the window resizes, so it grows away from the text
    // it translates instead of drifting sideways, drifting with its top-left or
    // swallowing the text.
    enum class SourcePlacement {
        None,
        Below,
        Above,
        Right,
        Left,
    };

    struct LanguageOption {
        std::wstring label;
        std::wstring value;
    };

    HWND window_ = nullptr;
    HWND sourceEdit_ = nullptr;
    HWND translationEdit_ = nullptr;
    std::unique_ptr<OcrMarkdownPreviewHost> sourcePreview_;
    std::unique_ptr<OcrMarkdownPreviewHost> translationPreview_;
    HWND sourceCombo_ = nullptr;
    HWND targetCombo_ = nullptr;
    HWND targetLabel_ = nullptr;
    HWND sourceCountLabel_ = nullptr;
    HWND translationCountLabel_ = nullptr;
    HWND translationElapsedLabel_ = nullptr;
    HWND stageLabel_ = nullptr;
    HWND engineLabel_ = nullptr;
    HWND showSourceToggle_ = nullptr;
    HWND providerCombo_ = nullptr;
    HWND modelCombo_ = nullptr;
    HWND copySourceButton_ = nullptr;
    HWND copyTranslationButton_ = nullptr;
    HWND speakSourceButton_ = nullptr;
    HWND speakTranslationButton_ = nullptr;
    HWND sourceEditorCancelButton_ = nullptr;
    HWND sourceEditorSaveButton_ = nullptr;
    HWND recognizeButton_ = nullptr;
    HWND retranslateButton_ = nullptr;
    HWND cancelButton_ = nullptr;
    HWND replaceOriginalButton_ = nullptr;
    selection::SelectionReplacementTarget replacementTarget_;
    bool translationCompleted_ = false;
    std::array<HWND, 5> namingChipButtons_{};
    std::array<std::wstring, 5> namingChipValues_{};
    std::array<std::wstring, 5> namingChipToolTips_{};
    std::wstring detectedSourceLanguage_;
    std::wstring resolvedTargetLanguage_;
    bool showNamingChips_ = true;
    bool namingChipsAvailable_ = false;
    // Quick OCR review: the single card's primary action and its footer status.
    HWND translateButton_ = nullptr;
    HWND sourceStatusLabel_ = nullptr;
    HWND pinButton_ = nullptr;
    HWND sourceModeButton_ = nullptr;
    HWND minimizeButton_ = nullptr;
    HWND closeButton_ = nullptr;
    HWND pinToolTip_ = nullptr;
    zencrop::ScopedHFONT font_;
    zencrop::ScopedHFONT compactFont_;
    zencrop::ScopedHFONT titleFont_;
    zencrop::ScopedHFONT textFont_;
    zencrop::ScopedHFONT sourceTextFont_;
    UINT layoutDpi_ = 0;
    TranslationSourceMode sourceMode_ = TranslationSourceMode::OcrImage;
    RECT sourceRect_ = {};
    RECT sourceCardRect_ = {};
    RECT translationCardRect_ = {};
    RECT sourceContentRect_ = {};
    RECT translationContentRect_ = {};
    RECT sourceSplitterRect_ = {};
    std::vector<LanguageOption> sourceLanguages_;
    std::vector<LanguageOption> targetLanguages_;
    std::vector<LanguageOption> ocrRoutes_;
    std::vector<LanguageOption> providerOptions_;
    std::vector<std::wstring> modelOptions_;
    // Display names for `modelOptions_`, same indices; empty means "show the id".
    // Display-only: `SelectedModel()` and every other contract read `modelOptions_`,
    // so a name can never become a request value.
    std::vector<std::wstring> modelLabels_;
    int sourceLanguageIndex_ = -1;
    int targetLanguageIndex_ = -1;
    int ocrRouteIndex_ = -1;
    std::wstring displayedOcrEngineRoute_;
    int providerIndex_ = -1;
    int modelIndex_ = -1;
    int textFontSize_ = 18;
    int sourceFontSize_ = 14;
    int sourceEditFontSize_ = 14;
    double sourcePreviewZoomFactor_ = 1.0;
    double translationPreviewZoomFactor_ = 1.0;
    // Quick OCR review: the single card is shown until the first translation
    // passes its pre-flight; the OCR elapsed time and copy outcome come from
    // the recognition that produced the current text.
    bool hasTranslationStarted_ = false;
    DWORD ocrElapsedMs_ = 0;
    bool ocrAutoCopied_ = false;
    bool showTranslationElapsed_ = false;
    bool showOcrElapsed_ = false;
    ULONGLONG ocrStartedTick_ = 0;
    // Whether the translation-phase counter is running, and its start tick.
    // The tick is set once per translation (BeginTranslation) and deliberately
    // NOT restarted by a retry, so the user sees how long the task has waited
    // rather than a counter that jumps back to zero.
    bool translationElapsedRunning_ = false;
    ULONGLONG translationElapsedTick_ = 0;
    // Stage text without the appended seconds. The timer derives from this so
    // repeated updates cannot accumulate "12.3s 13.1s".
    std::wstring lastStageText_;
    bool busy_ = false;
    bool alwaysOnTop_ = false;
    bool showWindowBorder_ = false;
    bool showSourceText_ = true;
    SourceDisplayMode sourceDisplayMode_ = SourceDisplayMode::Preview;
    bool retryOcrMode_ = false;
    bool sourcePreviewFailed_ = false;
    bool translationPreviewFailed_ = false;
    bool sourcePreviewMetricsValid_ = false;
    bool translationPreviewMetricsValid_ = false;
    bool sourcePreviewRenderReady_ = false;
    bool translationPreviewRenderReady_ = false;
    bool translationPreviewStreamSeeded_ = false;
    bool switchToSourceAfterDocumentSave_ = false;
    bool resolvingDocumentEditorSwitch_ = false;
    bool manualEntryMode_ = false;
    bool manualEntryPending_ = false;
    bool manualEntrySelectAll_ = false;
    bool manualEntryPreviousShowSource_ = true;
    bool translateAfterEditorClose_ = false;
    bool cancelManualEditorRequested_ = false;
    uint64_t manualEntryGeneration_ = 0;
    uint64_t translateEntryGeneration_ = 0;
    bool sourcePreviewEditorActive_ = false;
    size_t sourcePreviewEditorContentUnits_ = 0;
    bool sourcePreviewEditorHasText_ = false;
    int sourcePreviewContentHeight_ = 0;
    int translationPreviewContentHeight_ = 0;
    bool sourceSplitterDragging_ = false;
    bool sourceSplitterHot_ = false;
    int sourceSplitterDragOffset_ = 0;
    int sourceSplitPermille_ = -1;
    bool windowSizeMoveActive_ = false;
    bool windowSizeManuallyAdjusted_ = false;
    // The last size the automatic model asked for. Kept apart from the live
    // window rect on purpose: a running resize animation makes the two differ,
    // and comparing against the requested target (not the current rect) is what
    // turns a repeated preview metrics pass into a layout-only no-op instead of
    // another animation restart.
    SIZE requestedWindowSize_ = {};
    bool requestedWindowSizeValid_ = false;
    bool autoPositionNearSource_ = true;
    // Set once the window has been placed. Later automatic resizes only change
    // the size: re-deriving "near the source" from the new rectangle made the
    // window drift on every zoom step, so the anchored top-left is kept and only
    // nudged back when a grown window would leave the work area.
    bool positionAnchored_ = false;
    SourcePlacement sourcePlacement_ = SourcePlacement::None;
    bool resizeAnimationActive_ = false;
    RECT windowSizeMoveStartRect_ = {};
    RECT resizeAnimationStartRect_ = {};
    RECT resizeAnimationTargetRect_ = {};
    ULONGLONG resizeAnimationStartedTick_ = 0;
    bool suppressCommands_ = false;
    bool closeNotified_ = false;
    bool presentationActive_ = false;
    bool hiddenRetained_ = false;
    bool reopenLayoutPending_ = false;
    bool createdChinese_ = false;
    ULONGLONG idleDeadline_ = 0;
    enum class PreviewSelectionHost { None, Source, Translation };
    PreviewSelectionHost recentPreviewSelectionHost_ =
        PreviewSelectionHost::None;
    uint64_t sourcePreviewSelectionGeneration_ = 0;
    uint64_t translationPreviewSelectionGeneration_ = 0;
    ULONGLONG sourcePreviewSelectionTick_ = 0;
    ULONGLONG translationPreviewSelectionTick_ = 0;
    PreviewSelectionHost pendingStructuredSelectionHost_ =
        PreviewSelectionHost::None;
    std::wstring pendingStructuredSelectionToken_;
    uint64_t pendingStructuredSelectionGeneration_ = 0;
    StructuredSelectionCallback pendingStructuredSelectionCallback_;
    int popupMenuAnchorWidth_ = 0;
    bool popupMenuAnchorEngineLabel_ = false;
    std::atomic<uint64_t> workflowGeneration_{0};
    std::wstring pinToolTipText_;
    std::wstring modelToolTipText_;
    std::wstring sourceMarkdownText_;
    std::wstring translationMarkdownText_;
    CommandCallback callback_;

    static constexpr int kSourceEdit = 3101;
    static constexpr int kTranslationEdit = 3102;
    static constexpr int kSourceCombo = 3103;
    static constexpr int kTargetCombo = 3104;
    static constexpr int kStageLabel = 3105;
    static constexpr int kEngineLabel = 3114;
    static constexpr int kCopySource = 3106;
    static constexpr int kCopyTranslation = 3107;
    static constexpr int kRetranslate = 3108;
    static constexpr int kClose = 3109;
    static constexpr int kCancel = 3115;
    static constexpr int kTargetLabel = 3111;
    static constexpr int kSourceCount = 3112;
    static constexpr int kTranslationCount = 3113;
    static constexpr int kTranslationElapsed = 3118;
    static constexpr int kShowSource = 3116;
    static constexpr int kMinimize = 3117;
    static constexpr int kPin = 3119;
    static constexpr int kSourceMode = 3120;
    static constexpr int kSourceEditorCancel = 3123;
    static constexpr int kSourceEditorSave = 3124;
    static constexpr int kSourceLanguageMenuBase = 3300;
    static constexpr int kTargetLanguageMenuBase = 3320;
    static constexpr int kOcrRouteMenuBase = 3340;
    static constexpr int kProviderMenuBase = 3360;
    static constexpr int kModelMenuBase = 3500;
    static constexpr int kRecognizeAgain = 3121;
    static constexpr int kProviderCombo = 3122;
    static constexpr int kModelCombo = 3125;
    static constexpr int kTranslate = 3126;
    static constexpr int kSourceStatus = 3127;
    static constexpr int kNamingChipBase = 3130; // 3130..3134 for 5 naming styles
    static constexpr int kReplaceOriginal = 3135;
    static constexpr int kSpeakSource = 3136;
    static constexpr int kSpeakTranslation = 3137;
    static constexpr UINT_PTR kOcrElapsedTimer = 1;
    static constexpr UINT_PTR kResizeAnimationTimer = 2;
    static constexpr UINT_PTR kStructuredSelectionTimer = 3;
    // 4: 1-3 are taken by the timers above; a duplicate id would compete for
    // the same WM_TIMER dispatch.
    static constexpr UINT_PTR kTranslationElapsedTimer = 4;
    static constexpr UINT_PTR kIdleEvictionTimer = 5;
    static constexpr UINT kAsyncErrorMessage = WM_APP + 0x2A;

    static const wchar_t* ClassName();
    static void RegisterClass();
    static LRESULT CALLBACK WndProc(HWND, UINT, WPARAM, LPARAM);
    LRESULT HandleMessage(HWND, UINT, WPARAM, LPARAM);
    UINT LayoutDpi() const;
    void SetLayoutDpi(UINT dpi);
    void CreateControls(const TranslationRequest& request);
    // WebView2 hosts, created eagerly for the existing modes and on demand for
    // the quick OCR review. Each wires its callbacks; a creation failure resets
    // the host and reports it through the preview-failed flag.
    bool CreateSourcePreviewHost();
    bool CreateTranslationPreviewHost();
    // OCR engine controls (route menu, recognize button, engine badge) belong to
    // the screenshot workflow and to the quick OCR review alike.
    bool ShowsOcrControls() const {
        return sourceMode_ == TranslationSourceMode::OcrImage ||
            sourceMode_ == TranslationSourceMode::OcrReview;
    }
    // Footer status of the single card: real copy outcome plus OCR time.
    void UpdateOcrReviewStatus();
    std::wstring WindowTitleText() const;
    // Persisted zoom: the translation preferences, or the OCR runtime field for
    // the quick OCR source preview.
    void PersistPreviewZoomFactor(bool sourcePreview, double zoomFactor);
    bool HandlePreviewAccelerator(UINT virtualKey, bool ctrlDown);
    // Narrowest height this window may take: the single quick OCR card is far
    // shorter than the two-card layout.
    int MinimumWindowHeight(UINT dpi) const;
    // I18N: 语言变化时重设窗口标题与静态按钮文案（不动状态相关文本）。
    void RefreshLocalizedTexts();
    // I18N: 按当前语言重建语言/OCR 路由菜单项（显示名随语言，值 token 不变）。
    void RebuildLocalizedMenuModels();
    void UpdatePreviewSelectionState(
        PreviewSelectionHost host, bool hasSelection, uint64_t generation);
    void HandleStructuredSelectionPrepared(
        PreviewSelectionHost host,
        const std::wstring& token, uint64_t generation, bool success,
        const std::wstring& planJson, const std::wstring& errorCode);
    void CancelPendingStructuredSelection(const std::wstring& errorCode);
    // Single source of truth for "where do the language/provider selectors go".
    // LayoutControls() and CalculateAutomaticWindowSize() must agree, otherwise
    // the automatic window height is off by one control row. Every compact
    // (borderless) window keeps the selectors in the header row -- OCR only adds
    // its route combo and recognize button to that same row.
    bool SelectorsInCompactHeader() const { return !showWindowBorder_; }
    // Narrowest width this window may take. The compact OCR header needs more
    // than the shared minimum because it puts the selectors, the OCR route combo
    // and the recognize button on one row. A work area that cannot offer that
    // width caps the requirement (never below the shared minimum) so the window
    // still opens fully on screen and the shared row narrows instead; the monitor
    // defaults to the source rect's monitor, matching the automatic size.
    int MinimumWindowWidth(UINT dpi, HMONITOR monitor = nullptr) const;
    void LayoutControls(bool redraw = true);
    void RefreshFontForLayoutDpi();
    void AdjustSourceEditFontSize(int step, bool reset);
    void Paint();
    void DrawOwnerDrawControl(const DRAWITEMSTRUCT& draw);
    void ApplyDarkWindowChrome();
    void PositionNearSourceRect();
    SourcePlacement ClassifySourcePlacement(const RECT& windowRect) const;
    void FitToMonitorWorkArea(HMONITOR monitor, UINT targetDpi);
    void ClampToCurrentMonitorWorkArea();
    SIZE CalculateAutomaticWindowSize() const;
    void ResizeToAutomaticWindowSize();
    void BeginAutomaticResizeAnimation(const SIZE& desired);
    void UpdateAutomaticResizeAnimation();
    void StopAutomaticResizeAnimation(bool finish);
    void AddLanguage(std::vector<LanguageOption>& languages,
                     const wchar_t* label, const wchar_t* value);
    void ShowLanguageMenu(HWND control, bool sourceLanguage);
    void ShowOcrRouteMenu();
    void ShowProviderMenu();
    void ShowModelMenu();
    // What the model control paints for `index`: the provider's display name when
    // it reported one, else the id. Display only -- never a request value.
    std::wstring ModelDisplayText(size_t index) const;
    void UpdateModelToolTip(const std::wstring& model);
    void AddOcrRoute(const wchar_t* label, const wchar_t* value);
    void AddProviderOption(const wchar_t* label, const wchar_t* value);
    void CopyControlText(HWND control);
    void MarkDirty();
    void UpdateActionAvailability();
    void RefreshNamingChips();
    bool CanReplaceOriginalNow() const;
    void TriggerReplaceOriginal();
    void UpdatePinAccessibleState();
    void InvokeCommandSafely(Command command) noexcept;
    void NotifyClose();
    void CloseFromUser();
    void ResumeRetainedWindow();
    void EvictRetainedWindow();
    void UpdatePreviewPresentation();
    void DestroyPreviews();
    void HandleChildKey(HWND child, WPARAM key);
    void FocusRelative(HWND current, bool previous);
    void HandleEscape();
    void UpdateOcrElapsedStage();
    void UpdateTranslationElapsedStage();
    void SetSourceDisplayMode(SourceDisplayMode mode, bool focusEdit = false);
    bool ResolveDocumentEditorBeforeSourceMode();
    void UpdateSourceModeButton();
    void UpdateSourceEditorFooterActions();
    void CancelSourceDocumentEditor();
    void EndTextEntry();
    void StartPendingTextEntry();
    void CompleteTextEntryAfterEditorClose();
    void UpdateManualEntryLabels();
    void UpdateSourcePreviewVisibility();
    void UpdateTranslationPreviewVisibility();
    bool IsPointInSourceSplitter(POINT point) const;
    void UpdateSourceSplitFromPoint(int clientY);
    void ResetSourceSplit();
};

} // namespace translation
