#pragma once
#include "Utils.h"
#include "Settings.h"
#include "SmartDetector.h"
#include "SmartDetectorThread.h"
#include "screenshot/ScreenshotTypes.h"
#include "screenshot/ScreenshotAnnotationLegacy.h"
#include "screenshot/ScreenshotOverlayRuntime.h"
#include "screenshot/HoverMagnifierWidget.h"
#include "screenshot/ScreenshotColorPickerPolicy.h"
#include "screenshot/AutoMosaicSessionController.h"
#include "screenshot/InPlaceOcrOverlay.h"
#include "screenshot/ScreenshotFontCache.h"
#include "screenshot/annotation/AnnotationHistory.h"
#include "screenshot/annotation/AnnotationModel.h"
#include "screenshot/annotation/AnnotationEditSession.h"
#include "screenshot/editor/ScreenshotEditorState.h"
#include "screenshot/editor/ScreenshotAnnotationSelection.h"
#include "ocr/QrCodeDetector.h"
#include "ocr/AutoRedactDetector.h"
#include <vector>
#include <mutex>
#include <cmath>
#include <memory>
#include <optional>
#include <string>
#include <thread>

// Persistent SV-plane pixels are keyed only by (hue, width, height). The
// color-picker surface owns rebuild and blit behavior; OverlayWindow only
// contains this typed render cache for the surface lifetime.
struct ScreenshotShortcutHintMeasuredRowCache {
    std::vector<int> chipWidths;
    int labelW = 0;
    int totalChipsW = 0;
};

struct ScreenshotShortcutHintSpriteCache {
    int stage = 0;
    bool hasHoveredWindow = false;
    bool hasSmartRect = false;
    bool browserFallback = false;
    bool colorPickerEnabled = false;
    bool colorPickerShowCoord = true;
    bool annotationSelected = false;
    bool drawingBrokenLinePath = false;
    bool keepAspectRatio = false;
    int doubleClickAction = 1;
    bool undoRedoShortcutEnabled = false;
    bool hasLastSelection = false;
    int dpi = 0;
    bool isChinese = false;

    int maxPanelW = 0;
    int maxPanelH = 0;
    int maxChipsW = 0;
    int panelW = 0;
    int panelH = 0;
    int cachedLineHeight = 0;
    int cachedChipH = 0;
    int cachedFooterH = 0;
    size_t cachedVisibleRows = 0;
    bool measureValid = false;
    std::vector<ScreenshotShortcutHintMeasuredRowCache> measuredRows;

    int width = 0;
    int height = 0;
    int panelOffsetX = 0;
    int panelOffsetY = 0;
    std::vector<DWORD> pixels;
};

struct PinnedAnnotationSessionPayload;
struct OverlayQrWorkerState;

class OverlayWindow {
public:
    // copyOnly=true: OCR silent copy path (Shift+C). Same crop bitmap, no result
    // window / history — caller must treat it like screenshot Copy OCR.
    using CropCallback = std::function<void(HWND, RECT, HBITMAP, bool /*copyOnly*/)>;
    using ScreenshotCommandCallback =
        std::function<bool(ScreenshotToolbarCommand, HWND, RECT, HBITMAP, bool)>;
    using PinPayloadCallback = std::function<bool(
        HWND,
        RECT,
        HBITMAP,
        bool,
        std::unique_ptr<PinnedAnnotationSessionPayload>)>;
    using ClosedCallback = std::function<void()>;
    using InPlaceOcrRequestCallback = std::function<bool(HWND, RECT, HBITMAP, uint64_t)>;
    using TextTranslateRequestCallback = std::function<bool(HWND, RECT, const std::wstring&)>;

    // enableSilentOcrCopy: OCR crop sessions only — Adjust-state Shift+C runs the
    // silent copy path (copyOnly=true). Other crop modes leave Shift+C inert.
    OverlayWindow(HWND targetWindow, CropCallback onCropped, bool enableSilentOcrCopy = false);
    explicit OverlayWindow(ScreenshotCommandCallback onScreenshotCommand);
    ~OverlayWindow();

    void Show();
    bool IsValid() const { return m_window && IsWindow(m_window); }
    HWND GetHwnd() const { return m_window; }
    bool DeliverInPlaceOcrResult(uint64_t requestId, OcrOutput out);
    void DeliverAutoRedactResult(uint64_t generation, AutoRedactOverlayResult payload);
    void SetClosedCallback(ClosedCallback cb) { m_onClosed = std::move(cb); }
    void SetInPlaceOcrCallbacks(
        InPlaceOcrRequestCallback onInPlaceOcr,
        TextTranslateRequestCallback onTranslateText) {
        m_onInPlaceOcrRequest = std::move(onInPlaceOcr);
        m_onTranslateTextRequest = std::move(onTranslateText);
    }
    using AutoRedactRequestCallback = std::function<bool(
        HWND targetWindow,
        UINT completionMessage,
        uint64_t generation,
        RECT sourceRect,
        HBITMAP croppedBitmap,
        bool wholeLine,
        int mosaicMode)>;
    using AutoRedactCancelCallback = std::function<void(HWND targetWindow)>;
    void SetAutoRedactCallback(AutoRedactRequestCallback cb) {
        m_onAutoRedactRequest = std::move(cb);
    }
    void SetAutoRedactCancelCallback(AutoRedactCancelCallback cb) {
        m_onAutoRedactCancel = std::move(cb);
    }
    void SetPinPayloadCallback(PinPayloadCallback cb) {
        m_onPinPayload = std::move(cb);
    }
    void SetLastSelectionRect(const RECT& rect) {
        m_lastSelectionRect = rect;
        m_hasLastSelectionRect = (rect.right > rect.left && rect.bottom > rect.top);
    }

private:
    HWND m_window = nullptr;
    HWND m_targetWindow = nullptr;
    CropCallback m_onCropped;
    ScreenshotCommandCallback m_onScreenshotCommand;
    PinPayloadCallback m_onPinPayload;
    bool m_enableSilentOcrCopy = false;
    // S-B-23: isScreenshotMode sole on m_editorState.

    OverlayState m_state = OverlayState::Hover;


    HWND m_hoveredWindow = nullptr;


    // S-B-27: adjust session (anchor + start rect) sole on m_editorState.

    // S-B-26: smartRect sole on m_editorState.
    // S-B-14: hasSmartRect sole on m_editorState.

    void StartRectAnimation(RECT fromRect, RECT newRect);
    void PumpRectAnimationFrame(bool force = false);
    void CommitOverlay(const RECT* dirtyScreenRect = nullptr);

    // S-B-16: lastSmartDetectionRequest sole on m_editorState.
    // S-B-25: smartSelectionSuppressed sole on m_editorState.

    // S-B-14: needFullRedraw sole on m_editorState.
    // S-B-14: wheelSelectionLocked sole on m_editorState.

public:
    using ScreenshotAnnotationHandle = ::ScreenshotAnnotationHandle;

private:
    // S-E-14: ScreenshotAnnotationHitIntent moved to pure free type in ScreenshotAnnotationHelpers.h.

    // S-B-13: toolbarRect sole on m_editorState.
    std::vector<ScreenshotToolbarButton> m_screenshotToolbarButtons;
    std::vector<RECT> m_screenshotToolbarAvoidRectsLocal;
    ScreenshotShortcutHintSpriteCache m_screenshotHintSpriteCache;
    RECT m_screenshotHintPanelRectLocal = {};
    RECT m_screenshotHintDirtyRectLocal = {};
    RECT m_screenshotHintWorkAreaLocal = {};
    RECT m_screenshotHintToastRectLocal = {};
    SIZE m_screenshotHintPanelSize = {};
    HMONITOR m_screenshotHintLastMonitor = nullptr;
    int m_screenshotHintDpi = 96;
    int m_screenshotHintCornerOrdinal = 0;
    bool m_screenshotHintLastObscured = false;
    bool m_screenshotHintVisible = false;
    bool m_screenshotHintUserHidden = false;
    ClosedCallback m_onClosed;
    InPlaceOcrRequestCallback m_onInPlaceOcrRequest;
    TextTranslateRequestCallback m_onTranslateTextRequest;
    using AutoRedactRequestCallback = std::function<bool(
        HWND targetWindow,
        UINT completionMessage,
        uint64_t generation,
        RECT sourceRect,
        HBITMAP croppedBitmap,
        bool wholeLine,
        int mosaicMode)>;
    AutoRedactRequestCallback m_onAutoRedactRequest;
    AutoRedactCancelCallback m_onAutoRedactCancel;
    InPlaceOcrOverlay m_inPlaceOcr;
    RECT m_inPlaceOcrCrop = {};
    RECT m_cropLabelRectLocal = {};
    RECT m_lastSelectionRect = {};
    bool m_hasLastSelectionRect = false;
    int m_screenshotDoubleClickAction = 1;
    QrDetectionResult m_qrResult;
    bool m_qrExpanded = false;
    RECT m_qrBadgeRectLocal = {};
    RECT m_qrCardRectLocal = {};
    RECT m_qrCopyRectLocal = {};
    RECT m_qrOpenRectLocal = {};
    uint64_t m_qrSessionId = 1;
    uint64_t m_qrSelectionGen = 0;
    std::shared_ptr<OverlayQrWorkerState> m_qrState;
    AutoMosaicSessionController m_autoMosaicCtrl;
    uint64_t m_autoRedactGen = 0;
    std::optional<ScreenshotToolbarCommand> m_pendingAutoMosaicExportCommand;
    uint64_t m_pendingAutoMosaicExportGen = 0;
    POINT m_hoverCrosshairLocal = { -1, -1 };
    bool m_hoverCrosshairDrawn = false;
    // S-E-EXIT E3: Host projection member deleted. Document = sole store;
    // ephemeral ProjectOrdered(Document, draft) for render/hit/export.
    // S-E-7..9: Document sole store.
    AnnotationDocument m_annotationDocument;
    AnnotationHistory m_annotationHistory;
    // S-E-CLOSE-1: EditSession owns before-snapshot (was m_annotationModifyBefore).
    // Document = committed model; session = in-flight modify transaction.
    AnnotationEditSession m_annotationEditSession;
    // S-B-8: pendingTextAnnotationCreateId sole on m_editorState.
    // Stage 2 S-B: pure editor aggregate. S-B-22: tool/selection sole on m_editorState.
    ScreenshotEditorState m_editorState;
    // S-B-10: isDrawingAnnotation sole on m_editorState.
    // S-B-10: isDrawingBrokenLinePath sole on m_editorState.
    std::vector<POINT> m_screenshotBrokenLinePoints;
    std::vector<POINT> m_screenshotFreehandPoints;
    // S-B-10: isHoldingRefresh sole on m_editorState.
    // S-B-7: morePanelOpen sole on m_editorState.
    // S-B-7: openToolGroup sole on m_editorState.
    // S-B-7: openTertiary sole on m_editorState.

    ScreenshotColorPickerSvCache m_screenshotColorPickerSvCache;

    // PERF-1: toolbar font cache. Persists across frames so the toolbar hot
    // path avoids CreateFontW/DeleteObject entirely in steady state. Keyed by
    // (devicePixelHeight, weight) where devicePixelHeight already encodes the
    // current DPI via S(logicalPx) — different DPIs produce different keys and
    // naturally segregate; stale entries from old DPIs accumulate very slowly
    // (a handful per DPI change) and are acceptable.
    ScreenshotFontCache m_toolbarFontCache;
    // S-B-8: editingTextIndex sole on m_editorState.
    // S-B-8: textCaretIndex sole on m_editorState.
    // S-B-8: textSelectionAnchor sole on m_editorState.
    // S-B-22: selectedAnnotationIndex sole on m_editorState.
    // S-B-10: isMovingAnnotation sole on m_editorState.
    // S-B-10: isResizingAnnotation sole on m_editorState.
    // S-B-10: isRotatingAnnotation sole on m_editorState.
    // S-B-11: activeAnnotationHandle sole on m_editorState.
    // S-B-11: activeAnnotationPointIndex sole on m_editorState.
    // S-B-19: annotationRotateStartMouseAngle sole on m_editorState.
    // S-B-9: slider drag sole on m_editorState.
    // S-B-9: color-picker drag sole on m_editorState.
    // S-B-12: toolSettingsDirty sole on m_editorState.
    // Hover magnifier color picker.
    // Tracks the M-key user toggle. When false, WM_MOUSEMOVE
    // will not auto-show the magnifier even if the cursor is inside the crop.
    // Reset to true on ESC / Adjust-state exit so the next session starts fresh.
    HoverMagnifierWidget m_hoverMagnifier;
    bool m_magnifierFramePending = false;
    ScreenshotCursorNudgeState m_cursorNudgeState;
    ScreenshotShiftTapState m_shiftTapState;
    bool m_hasPendingNudgePoint = false;
    POINT m_pendingNudgePoint = {};
    // S-B-17: last hover-magnifier cache sole on m_editorState.
    // Toast (non-modal transient text, e.g. "Color Copied").
    // S-B-11: toastText sole on m_editorState.
    // S-B-11: toastStartTick sole on m_editorState.
    // S-B-11: hoveredSideButton sole on m_editorState.
    // S-B-11: hoveredToolbarButton sole on m_editorState.
    // S-B-15: hovered toolbar chrome sole on m_editorState.
    // S-B-11: toolbarTooltipVisible sole on m_editorState.

    HDC m_memDc = nullptr;
    HBITMAP m_bitmap = nullptr;
    HBITMAP m_oldBitmap = nullptr;
    DWORD* m_pixels = nullptr;
    int m_bitmapWidth = 0;
    int m_bitmapHeight = 0;
    ScreenshotOverlayRuntime m_runtime;

    // Async detection for browser DOM and native application accessibility.
    std::unique_ptr<SmartDetectorThread> m_detectorThread;
    bool m_browserWindowFallback = false;

    OverlaySettings m_overlaySettings;

    void EnsureBitmap(int width, int height);
    void FreeBitmap();

    // S-E-6: GetCropRect deleted; pure ScreenshotEditorCropDragRect sole.
    struct HoverBoxLocal {
        bool hasBox = false;
        bool dashed = false;
        RECT rect = {};
    };
    HoverBoxLocal ResolveHoverBoxLocal(
        int surfaceWidth,
        int surfaceHeight,
        RECT* outScreenRect = nullptr,
        bool* outWasSmart = nullptr) const;
    void DrawBorderRectClippedLocal(
        int left,
        int top,
        int right,
        int bottom,
        DWORD color,
        int thickness,
        bool dashed,
        int clipLeft,
        int clipTop,
        int clipRight,
        int clipBottom);
    void PaintHoverRegionLocal(
        int dirtyLeft,
        int dirtyTop,
        int dirtyRight,
        int dirtyBottom,
        const HoverBoxLocal& box,
        bool screenshotHover,
        bool paintShadeBackground);
    void UpdateOverlay();
    void UpdateScreenshotOverlay();
    void UpdateOverlayPartial(const RECT& dirtyRect);
    HWND WindowFromPointExcludingSelf(POINT pt);
    void UpdateHoveredWindow(POINT pt);
    void ScheduleSmartDetection(POINT pt);
    void StartSmartDetectionForPoint(POINT pt);

    // Apply async detection result on the main thread.
    void ApplySmartDetectionResult(const SmartDetectorThread::Result& result);

    AdjustAction HitTestCropRect(POINT pt) const;
    void ClampCropRect();
    // S-B-30: SyncScreenshotAspectRatioFromCropRect deleted; pure helper.
    bool ResizeCropRectByWheel(int wheelDelta);
    void UpdateCursorForPoint(POINT pt);
    void UpdateHoverMagnifierForPoint(POINT pt, const RECT& activeRect, bool allow, bool force = true);
    void ResetHoverMagnifierRefreshCache();
    RECT ResolveMagnifierMonitorBounds(POINT pt) const;
    RECT ResolveActiveMagnifierRect() const;
    bool IsPointOverScreenshotToolbarUi(POINT pt) const;
    bool IsShiftColorFormatTapEligible() const;
    bool NudgePhysicalCursor(int dx, int dy);
    void CycleHoverMagnifierColorFormat();
    void ToggleHoverMagnifierCoordMode();
    void ToggleHoverMagnifierVisibility();
    void ResetSmartHoverAnimationState();
    void ClearSmartHoverSelection(POINT suppressPoint);
    void DrawCropLabel(int cropLeft, int cropTop, int cropRight, int cropBottom);
    void DrawHintText();
    void DrawScreenshotShortcutHintPanel();
    void CompositeScreenshotShortcutHintSprite(const RECT* clipLocal = nullptr);
    bool TryGetActiveScreenshotToastRectLocal(RECT& outRect, int* outTextW = nullptr, int* outTextH = nullptr);
    bool EvaluateScreenshotHintHoverState(POINT cursorScreen, HMONITOR& outMonitor, bool& outObscured) const;
    void DrawScreenshotToolbar();
    void DrawScreenshotAnnotations();
    bool HitTestScreenshotToolbar(POINT pt, ScreenshotToolbarCommand& command) const;
    void HandleScreenshotToolbarCommand(ScreenshotToolbarCommand command, POINT pt);
    bool OpenCropBoundsDialog();
    void ApplyRepeatLastSelectionShortcut();
    void StartOverlayInPlaceOcr();
    void ScheduleQrDetection();
    void CancelQrDetection();
    void StartQrDetectionNow();
    void StartAutoRedactScan();
    void CancelAutoRedactScanState();
    bool PrepareAutoMosaicOutput(ScreenshotToolbarCommand command);
    void PresentAutoRedactResultSummaryToast(size_t created, bool textScanCompleted);
    bool HandleQrBadgeLButtonDown(POINT pt);
    void DrawCropGuidesLocal(int cropLeft, int cropTop, int cropRight, int cropBottom);
    void DrawHoverCrosshairLocal(POINT cursorScreen);
    void UpdateHoverCrosshairIncremental(POINT cursorScreen);
    void DrawQrDetectionOverlayLocal(int cropLeft, int cropTop, int cropRight, int cropBottom);
    bool TryExtractCleanCropBgra(const RECT& cropScreen, std::vector<DWORD>& outPixels, int& outW, int& outH) const;
    HBITMAP CreateCleanCropBitmap(const RECT& cropScreen) const;
    InPlaceOcrDisplayTransform BuildOverlayInPlaceOcrTransform() const;
    void RunScreenshotCommand(ScreenshotToolbarCommand command);
    HBITMAP CreateScreenshotResultBitmap(const RECT& rect, bool* alphaPremultiplied = nullptr) const;
    POINT MosaicGridOriginForCrop(const RECT& rect) const;
    // S-C-1: IsScreenshotToolCommand deleted; pure ScreenshotIsDrawingToolCommand.
    bool IsEditingScreenshotText() const;
    void CommitScreenshotTextEdit(bool removeEmpty);
    void CommitScreenshotBrokenLinePath();
    int ScreenshotTextCaretIndexFromPoint(const ScreenshotAnnotation& ann, POINT pt) const;
    RECT ScreenshotTextCaretScreenRect() const;
    void UpdateScreenshotTextImePosition();
    bool HandleScreenshotTextKeyDown(WPARAM wParam);
    bool HandleScreenshotTextChar(WPARAM wParam);
    bool DeleteSelectedScreenshotAnnotation();
    // S-E-4: Is*ColorTargetActive methods deleted; pure ScreenshotEditorIs*ColorTargetActive sole.
    // S-E-4: MarkScreenshotToolSettingsDirty deleted; pure ScreenshotEditorSyncToolSettingsDirty sole.
    int EnsureWatermarkAnnotationSelected(bool pushCreateHistory);
    void ApplyActiveScreenshotStyleToSelection();
    void LoadScreenshotStyleFromSelection();
    void RestoreDefaultToolbarState();
    void LoadScreenshotToolSettings();
    void SaveScreenshotToolSettings();
    void FlushScreenshotToolSettingsIfDirty();
    // S-B-22: tool/selection sole on editorState.
    // S-B-31: SyncScreenshotEditorState deleted; Host vector size + history projected inline.
    // S-B-20: crop-drag session sole on m_editorState.
    // S-B-28: OWN-92 crop geometry fully sole on m_editorState.
    // S-B-21: OWN-93 screen-hover geometry sole on m_editorState (HWND Host remains).
    // S-B-29: SyncScreenshotHistoryFlags deleted; Host history projected inline.
    // S-E-3: SetActiveScreenshotTool deleted; pure
    // ScreenshotEditorSelectToolWithHistory sole.
    // S-E-2: SetSelectedScreenshotAnnotationIndex deleted; pure
    // ScreenshotEditorSetAnnotationCountAndSelect sole.
    bool HandleScreenshotLButtonDown(HWND hwnd, POINT pt);
    bool HandleScreenshotMouseMove(POINT pt);
    bool HandleScreenshotLButtonUp(HWND hwnd);
    bool HandleScreenshotMouseWheel(POINT pt, int delta);
    // S-E-15: HitTestScreenshotAnnotation deleted; pure ScreenshotAnnotationHitTestLocal sole.
    // S-E-11: GetScreenshotAnnotationBounds deleted; pure ScreenshotAnnotationBoundsLocal sole.
    // S-E-13: HitTestScreenshotAnnotationHandle deleted; pure ScreenshotAnnotationHitTestHandleLocal sole.
    // S-E-12: GetScreenshotAnnotationOutsideAdjustAction deleted; pure ScreenshotAnnotationOutsideAdjustActionLocal sole.
    // S-E-14: HitTestSelectedScreenshotAnnotationIntent deleted; pure ScreenshotAnnotationHitTestSelectedIntentLocal sole.
    bool UpdateCursorForSelectedScreenshotAnnotation(POINT pt);
    // S-E-6: GetCropBounds deleted; pure ScreenshotEditorCropBounds sole.
    void ShowToast(const std::wstring& text);
    void DrawToast();
    // Non-screenshot crop confirm (OCR / reparent / thumbnail / viewport).
    // copyOnly=true posts WM_APP with wParam=1 for silent OCR copy (Shift+C).
    void ConfirmNonScreenshotCrop(HWND hwnd, bool copyOnly);
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    static const wchar_t* ClassName;
    static const int HandleSize;
    static const int MinCropSize;
    static const int ClickThreshold;
    static void RegisterWindowClass();
};
