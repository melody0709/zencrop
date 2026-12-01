#pragma once

#include "PinnedImageWindow.h"
#include "ScreenshotEditorWindow.h"
#include "OverlayWindow.h"
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include <cstdint>

struct OcrOutput;
struct PinnedAnnotationSessionPayload;
namespace translation {
struct TranslationResult;
class TranslationCoordinator;
}

namespace longshot {
class LongShotSession;
}

class ScreenshotSession {
public:
    static ScreenshotSession& Instance();
    ~ScreenshotSession();

    void StartInteractive();
    void StartDelayed(int delayMsOverride = -1);
    bool CaptureFocusedWindowDirect();
    bool CaptureFullscreenDirect();
    // LongShot is an independent sub-session but remains owned by this
    // composition root together with screenshot editors and pins.
    bool StartLongShot(RECT captureRect);
    enum class RecordingState { Idle, Ready, Starting, Recording, Paused, Saving };
    const wchar_t* PrepareRecording(RECT captureRect, PinnedAnnotationSessionPayload& payload);
    RecordingState GetRecordingState() const;
    void ToggleRecordingPause();
    void SetRecordingTrayMenuOpen(bool open);
    bool RequestStopRecording();
    bool FinishRecording(bool exiting);
    bool RouteRecordingMessage(const MSG& msg);
    void CleanupInvalid();
    void Shutdown();
    bool PinFromClipboard();
    void HandlePinFileLoaded(LPARAM lParam);
    int RestoreAllClickThroughPins();
    int ToggleAllPinsClickThrough();
    void CloseAllPins();
    bool HasAnyClickThroughPins() const;
    bool HasAnyPins() const;

    // Silent OCR → clipboard + toast. Used by screenshot toolbar/Shift+C and by
    // OCR-mode overlay Shift+C. route selects the engine (current / alt route).
    // Caller retains ownership of hBitmap (this path duplicates it). No result
    // window / history.
    void StartCopyOcrText(
        HWND owner,
        RECT sourceRect,
        HBITMAP hBitmap,
        const std::wstring& route = L"current");
    bool StartInPlaceOcr(
        HWND targetWindow,
        UINT completionMessage,
        RECT sourceRect,
        HBITMAP hBitmap,
        uint64_t requestId,
        const std::wstring& route = L"current");
    void HandleInPlaceOcrReady(UINT completionMessage, LPARAM lParam);

    bool StartAutoRedactScan(
        HWND targetWindow,
        UINT completionMessage,
        uint64_t generation,
        RECT sourceRect,
        HBITMAP croppedBitmap,
        bool wholeLine,
        int mosaicMode);
    void CancelAutoRedactScan(HWND targetWindow);
    void HandleOverlayAutoRedactReady(uint64_t generation, LPARAM lParam);

    bool StartTranslation(HWND owner, RECT sourceRect, HBITMAP hBitmap);
    bool StartTextTranslation(HWND owner, RECT sourceRect, const std::wstring& selectedText);
    void HandleTranslationOcrDone(uint64_t generation, OcrOutput* result);
    void HandleTranslationDone(uint64_t generation, translation::TranslationResult* result);

private:
    struct PinFileWorkerState;
    struct AutoRedactWorkerState;
    struct RecordingJob;

    ScreenshotSession() = default;

    std::shared_ptr<OverlayWindow> m_overlay;
    std::unique_ptr<longshot::LongShotSession> m_longShot;
    std::shared_ptr<RecordingJob> m_recording;
    std::vector<std::shared_ptr<ScreenshotEditorWindow>> m_editors;
    std::vector<std::shared_ptr<PinnedImageWindow>> m_pins;
    std::shared_ptr<PinFileWorkerState> m_pinFileState;
    std::shared_ptr<AutoRedactWorkerState> m_autoRedactState;
    std::unique_ptr<translation::TranslationCoordinator> m_translation;
    std::vector<std::weak_ptr<PinnedImageWindow>> m_hiddenPinsForCapture;
    RECT m_lastSelectionRect = {};
    bool m_hasLastSelectionRect = false;

    void HideVisiblePinsForCapture();
    void RestoreHiddenPinsAfterCapture();
    void BeginRecording();
    void CancelDelayedCapture();
    bool ExportDirectCaptureRect(const RECT& captureRect, bool includeCursor, const std::wstring& toastText);

    bool OnOverlayCommand(
        ScreenshotToolbarCommand command,
        HWND owner,
        RECT sourceRect,
        HBITMAP hBitmap,
        bool alphaPremultiplied);
    bool SaveImageAs(HWND owner, HBITMAP hBitmap, bool alphaPremultiplied);
    bool QuickSaveImage(HWND owner, HBITMAP hBitmap, bool alphaPremultiplied);
    void OnPinRequested(HBITMAP hBitmap, RECT sourceRect);
    void OnPinRequestedWithPayload(
        HBITMAP hBitmap,
        RECT sourceRect,
        std::unique_ptr<PinnedAnnotationSessionPayload> payload);
    void OnLongShotEditRequested(HBITMAP hBitmap, RECT sourceRect);
    void QueuePinFiles(
        std::vector<std::wstring> paths,
        RECT anchor,
        std::optional<std::weak_ptr<PinnedImageWindow>> replacement,
        uint64_t generation);
    PinnedImageCallbacks MakePinCallbacks();
    PinnedImageOptions MakePinOptions() const;
};
