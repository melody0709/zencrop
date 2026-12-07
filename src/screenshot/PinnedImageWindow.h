#pragma once

#include "ocr/AutoRedactDetector.h"
#include "screenshot/InPlaceOcrOverlay.h"
#include "screenshot/PinnedImageState.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

class AnnotationEditController;
class PinnedAnnotationToolbarWindow;
struct PinnedAnnotationSessionPayload;
struct PinPersistentSurface;
struct PinnedRasterData;

struct PinnedImageCallbacks {
    std::function<void()> onCloseAllPins;
    std::function<void(HWND, uint64_t, const std::wstring&)> onReplaceImage;
    std::function<void(const std::wstring& toastText)> onShowToast;
    std::function<bool(HWND targetWindow, UINT completionMsg, RECT anchorRect, HBITMAP bitmap, uint64_t requestId)> onRequestInPlaceOcr;
    std::function<bool(HWND owner, RECT anchorRect, const std::wstring& text)> onRequestTranslateText;
    std::function<bool(HWND owner, HBITMAP bitmap, bool alphaPremultiplied)> onSaveImageAs;
    std::function<bool(HWND targetWindow, UINT completionMsg, uint64_t generation, RECT sourceRect, HBITMAP bitmap, bool wholeLine, int mosaicMode)> onRequestAutoMosaicScan;
    std::function<void(HWND targetWindow)> onCancelAutoMosaicScan;
};

class PinnedImageWindow {
public:
    PinnedImageWindow(
        HBITMAP hBitmap,
        const RECT& sourceRect,
        PinnedImageOptions options = {},
        PinnedImageCallbacks callbacks = {});
    PinnedImageWindow(
        HBITMAP hBitmap,
        const RECT& sourceRect,
        PinnedImageOptions options,
        PinnedImageCallbacks callbacks,
        std::unique_ptr<PinnedAnnotationSessionPayload> annotationPayload);
    PinnedImageWindow(
        std::vector<DWORD> pixelsTopDown,
        int width,
        int height,
        const RECT& anchorRect,
        PinnedImageOptions options = {},
        PinnedImageCallbacks callbacks = {});
    ~PinnedImageWindow();

    bool IsValid() const { return m_window && IsWindow(m_window); }
    HWND GetHwnd() const { return m_window; }
    bool IsVisibleForCapture() const;
    void SetHiddenForCapture(bool hidden);

    bool IsClickThrough() const { return m_state.clickThrough; }
    void SetClickThrough(bool enabled);
    void ToggleClickThrough();
    bool CanAnnotate() const;
    bool IsAnnotationEditActive() const { return m_annotationEditActive; }
    void SetAnnotationEditMode(bool enabled);
    void ToggleAnnotationEditMode();
    void ApplyOptions(const PinnedImageOptions& options);
    void ReplaceImageFromFileAsync(const std::wstring& path);
    void DeliverFileReplacement(uint64_t generation, PinnedRasterData raster);
    void DeliverInPlaceOcrResult(uint64_t requestId, OcrOutput output);
    void DeliverAutoMosaicResult(uint64_t generation, AutoRedactOverlayResult result);
    void RequestClose();

private:
    HWND m_window = nullptr;
    PinnedImageOptions m_options;
    PinnedImageCallbacks m_callbacks;
    PinnedImageState m_state;

    std::vector<DWORD> m_rawBasePixels;
    int m_rawBaseWidth = 0;
    int m_rawBaseHeight = 0;

    std::vector<DWORD> m_sourcePixels;
    int m_imageWidth = 0;
    int m_imageHeight = 0;

    std::vector<DWORD> m_transformedPixels;
    int m_transformedWidth = 0;
    int m_transformedHeight = 0;

    InPlaceOcrOverlay m_inPlaceOcr;

    std::unique_ptr<AnnotationEditController> m_annotationCtrl;
    std::unique_ptr<PinnedAnnotationToolbarWindow> m_annotationToolbar;
    bool m_annotationEditActive = false;
    bool m_annotationConsumingDrag = false;
    POINT m_lastPointerCanvas = {};

    bool m_leftButtonDown = false;
    bool m_dragging = false;
    bool m_trackingMouseLeave = false;
    bool m_menuOpen = false;
    POINT m_leftDownScreen = {};
    POINT m_dragStartWndTopLeft = {};
    POINT m_lastEdgeHoverCursor = {};

    uint64_t m_loadGeneration = 0;
    std::unique_ptr<PinPersistentSurface> m_surfaceCache;
    uint64_t m_surfaceContentRevision = 1;
    int m_lastSurfaceWidth = 0;
    int m_lastSurfaceHeight = 0;
    bool m_restoringLayeredStyle = false;
    bool m_layeredRecoveryPosted = false;
    int m_wheelOpacityAccum = 0;
    bool m_applyingProgrammaticZoom = false;
    bool m_programmaticZoomHandledSize = false;
    int m_expectedZoomWndWidth = 0;
    int m_expectedZoomWndHeight = 0;

    static const wchar_t* ClassName;
    static void RegisterWindowClass();
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    void InitWindowAtRect(const RECT& sourceRect);
    bool LoadSourcePixelsFromBitmap(HBITMAP hBitmap);
    void SetPixelsInternal(std::vector<DWORD> pixelsTopDown, int width, int height, bool resetRawBase);
    void RebuildTransformedPixels();
    void RebuildCompositeFromAnnotations(bool includeSelectionOverlay);
    HBITMAP BuildCleanExportHBitmap() const;
    void InitAnnotationController(std::unique_ptr<PinnedAnnotationSessionPayload> payload);
    POINT ClientPointToCanvas(POINT clientPt) const;
    void UpdateAnnotationImePosition();
    HBITMAP BuildHBitmapFromPixels(const std::vector<DWORD>& pixels, int width, int height) const;
    InPlaceOcrDisplayTransform CurrentOcrDisplayTransform() const;

    bool UpdateLayeredSurface();
    void ResetLayeredExStyle();
    void EnsureUlwLayeredMode();
    void ScheduleLayeredRecovery();
    void PaintGdiFallback(HDC paintDc) const;
    LRESULT HitTest(POINT ptScreen) const;

    void HandleContextMenu(POINT screenPt);
    void ExecuteMenuCommand(UINT cmdId);
    void CopyTransformedImage();
    void CopyRawBaseImage();
    void SaveImageAs();
    void StartInPlaceOcr();
    void ResetZoomTo100();
    void ApplyZoomAtCursor(double newZoom, POINT cursorScreen);
    void AdjustOpacity(int deltaPercent);
    void SetOpacity(int percent);
    void ToggleThumbnailMode();
    void ToggleCollapseToEdge();
    void ExpandFromEdgeForHover();
    void ScheduleEdgeCollapse();
    void CancelEdgeCollapseTimer();
    void ToggleLockWindow();
    void PerformDoubleClickAction();
    void PerformMiddleClickAction();
    void CloseSelfOrNotifyLocked();
    void ClearInPlaceOcr();
    RECT MonitorWorkRectForWindow() const;
};
