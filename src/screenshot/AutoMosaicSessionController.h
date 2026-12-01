#pragma once

#include "ocr/AutoRedactDetector.h"
#include "screenshot/annotation/AnnotationHistory.h"
#include "screenshot/annotation/AnnotationModel.h"
#include "screenshot/editor/ScreenshotEditorState.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

struct AutoMosaicScanStar {
    double xNorm = 0.0;
    double yNorm = 0.5;
    double radiusDip = 4.0;
    double alphaScale = 1.0;
};

struct AutoMosaicRegionItem {
    int groupId = 0;
    AutoRedactKind kind = AutoRedactKind::Text;
    RECT bounds = {};
    bool enabled = false;
    bool userDisabled = false;
    std::wstring syncedAnnotationId;
    std::wstring matchedText;
};

// Shared controller for interactive one-shot auto-mosaic candidate management:
// owns scanned candidate state, hover/sync hit-testing, rubber-band marquee
// selection, overlay chrome rendering, and batched AnnotationDocument sync.
class AutoMosaicSessionController {
public:
    AutoMosaicSessionController() = default;

    void Clear();
    void CancelInFlight();
    bool CancelInFlightIfGeneration(uint64_t generation, const RECT& sourceRect);
    void InvalidateIfSelectionChanged(const RECT& currentCrop);

    bool HasCandidates() const { return m_scanCompleted && !m_regions.empty(); }
    bool IsScanCompleted() const { return m_scanCompleted; }
    bool IsScanInProgress() const { return m_scanInProgress; }
    bool IsMarqueeDragging() const { return m_isMarqueeDragging; }
    RECT ScannedSourceRect() const { return m_scannedSourceRect; }
    uint64_t Generation() const { return m_generation; }
    const std::vector<AutoMosaicRegionItem>& Regions() const { return m_regions; }
    const std::vector<int>& HoveredIndices() const { return m_hoveredIndices; }
    const std::vector<int>& MarqueeIndices() const { return m_marqueeIndices; }
    double ScanProgress() const { return m_scanProgress; }
    double SpinnerDegrees() const { return m_spinnerDeg; }
    const std::vector<AutoMosaicScanStar>& ScanStars() const { return m_scanStars; }
    bool HasPendingResult() const { return m_hasPendingResult; }
    bool LastTextScanCompleted() const { return m_lastTextScanCompleted; }
    bool HasIncompleteTextScan() const { return m_scanCompleted && !m_lastTextScanCompleted; }
    bool ConfirmOutput(HWND owner) const;
    static const wchar_t* IncompleteTextScanMessage();

    bool NeedsScanForRect(const RECT& sourceRect) const;
    uint64_t BeginScan(const RECT& sourceRect, int dpi = 96);
    bool TickScanAnimation(ULONGLONG nowMs = 0);

    size_t DeliverResult(
        uint64_t generation,
        const AutoRedactOverlayResult& result,
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState);

    // UI async delivery helper: commits immediately once the minimum sweep duration has
    // elapsed, or holds briefly while accelerating the scan beam smoothly to completion.
    bool QueueOrDeliverResult(
        uint64_t generation,
        AutoRedactOverlayResult result,
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState,
        size_t& outCreated,
        ULONGLONG nowMs = 0);

    bool TickScanAnimationAndCommit(
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState,
        bool& outCommitted,
        size_t& outCreated,
        ULONGLONG nowMs = 0);

    bool FlushPendingResult(
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState,
        size_t& outCreated);

    // Export/import support for Overlay -> Pin handoff.
    void ExportState(
        std::vector<AutoRedactCandidate>& outCandidates,
        RECT& outScannedRect,
        bool& outScanCompleted) const;
    void ImportTransferredState(
        const std::vector<AutoRedactCandidate>& candidates,
        const RECT& scannedRect,
        bool scanCompleted,
        const ScreenshotAnnotationModel& document,
        POINT translateDelta,
        bool textScanCompleted);

    void ReconcileWithDocument(const ScreenshotAnnotationModel& document);
    bool ApplyStyleToEnabledRegions(
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        const ScreenshotEditorState& editorState);

    static int HoverPriority(AutoRedactKind kind);
    static COLORREF AccentColorForKind(AutoRedactKind kind);
    static std::wstring FormatRegionBadgeText(AutoRedactKind kind, int groupId, bool zh);

    std::vector<int> SelectMatchingIndices(POINT canvasPt, bool syncEnabled) const;

    bool OnPointerMove(POINT canvasPt, bool syncEnabled);
    bool OnLeftButtonDown(
        POINT canvasPt,
        bool syncEnabled,
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState,
        bool& outDocumentChanged);
    bool OnLeftButtonUp(
        POINT canvasPt,
        bool syncEnabled,
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState,
        bool& outDocumentChanged);

    void RenderOverlay(
        DWORD* pixels,
        int bitmapWidth,
        int bitmapHeight,
        HDC hdc,
        POINT screenOrigin,
        int dpi,
        bool zh,
        bool isActiveTool,
        bool showOverlay) const;
    void RenderOverlayToPixels(
        DWORD* pixels,
        int bitmapWidth,
        int bitmapHeight,
        POINT screenOrigin,
        int dpi,
        bool zh,
        bool isActiveTool,
        bool showOverlay) const;
    void RenderScanOverlayToSurface(
        DWORD* pixels,
        int bitmapWidth,
        int bitmapHeight,
        const RECT& targetRect,
        int dpi,
        bool zh) const;

private:
    bool m_scanCompleted = false;
    bool m_scanInProgress = false;
    bool m_hasPendingResult = false;
    bool m_lastTextScanCompleted = false;
    RECT m_scannedSourceRect = {};
    uint64_t m_generation = 0;
    int m_scanDpi = 96;
    double m_scanProgress = 0.0;
    double m_spinnerDeg = 0.0;
    double m_finishSweepStartProgress = 0.0;
    ULONGLONG m_scanStartTickMs = 0;
    ULONGLONG m_finishSweepStartMs = 0;
    ULONGLONG m_finishSweepEndMs = 0;
    ULONGLONG m_lastAnimTickMs = 0;
    AutoRedactOverlayResult m_pendingResult;
    std::vector<AutoMosaicScanStar> m_scanStars;

    RECT m_previousSourceRect = {};
    std::vector<AutoMosaicRegionItem> m_previousRegions;

    std::vector<AutoMosaicRegionItem> m_regions;
    std::vector<int> m_hoveredIndices;
    bool m_isMarqueeDragging = false;
    POINT m_marqueeStart = {};
    POINT m_marqueeCurrent = {};
    std::vector<int> m_marqueeIndices;

    void ClearInteractionOnly();
    void ApplyToggleIndices(
        const std::vector<int>& indices,
        bool targetEnabled,
        const wchar_t* undoGroupName,
        ScreenshotAnnotationModel& document,
        AnnotationHistory& history,
        ScreenshotEditorState& editorState);
};
