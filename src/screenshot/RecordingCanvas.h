#pragma once

#include "screenshot/AnnotationEditController.h"
#include "window/ScreenRecording.h"

#include <atomic>
#include <chrono>

class ScreenshotLayeredPreviewSurface;

class RecordingCanvas {
public:
    RecordingCanvas();
    ~RecordingCanvas();
    bool Open(RECT region, HWND toolbar, HWND outline, std::function<void(bool)> onComposition,
        std::function<void()> onExitDrawing);
    void Load(PinnedAnnotationSessionPayload&& payload);
    void SetDrawing(bool drawing);
    bool IsDrawing() const { return drawing_; }
    bool HasAnnotations() const { return snapshot_.load() != nullptr; }
    bool Reposition(RECT region, bool moveWithRegion = false);
    void RefreshPreparedDesktop();
    void SetPreparing(bool preparing);
    void FinishEdit();
    void SelectTool(ScreenshotToolbarCommand command, POINT anchor);
    void ShowMousePreview(const zencrop::capture::ScreenRecordingEffectLayer& layer);
    void SetMousePreviewEnabled(bool enabled);
    AnnotationEditController& Editor() { return editor_; }
    const AnnotationEditController& Editor() const { return editor_; }
    HWND Window() const { return window_; }

    using Composite = zencrop::capture::ScreenRecordingControl::Composite;
    Composite CompositeFrame(std::span<const DWORD> clean, std::vector<DWORD>& output, UINT width, UINT height, bool fresh);

private:
    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT Dispatch(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void Refresh();
    void QueuePublish();
    void Publish();
    void UpdateIme();
    void SetImeActive(bool active);
    void EndPointer();
    void ExitDrawing();

    struct PreviewFrame {
        UINT width;
        UINT height;
        std::vector<DWORD> pixels;
    };

    AnnotationEditController editor_;
    std::atomic<std::shared_ptr<const AnnotationRenderSnapshot>> snapshot_;
    std::shared_ptr<const AnnotationRenderSnapshot> lastComposited_;
    std::atomic<std::shared_ptr<const PreviewFrame>> previewFrame_;
    std::chrono::steady_clock::time_point lastPreview_{};
    HWND window_ = nullptr;
    HWND toolbar_ = nullptr;
    HWND outline_ = nullptr;
    HWND mousePreviewWindow_ = nullptr;
    std::unique_ptr<ScreenshotLayeredPreviewSurface> mousePreviewSurface_;
    bool mousePreviewEnabled_ = false;
    bool preparing_ = true;
    bool snapshotDirty_ = false;
    RECT bounds_{};
    bool drawing_ = false;
    bool captured_ = false;
    bool imeActive_ = false;
    std::function<void(bool)> onComposition_;
    std::function<void()> onExitDrawing_;
    POINT pointer_{};
    std::vector<DWORD> transparent_;
};
