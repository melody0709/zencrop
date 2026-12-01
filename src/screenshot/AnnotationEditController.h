#pragma once

#include "screenshot/annotation/AnnotationEditSession.h"
#include "screenshot/annotation/AnnotationHistory.h"
#include "screenshot/annotation/AnnotationModel.h"
#include "screenshot/editor/ScreenshotEditorState.h"
#include "screenshot/ScreenshotTypes.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>
#include <windows.h>

struct PinnedAnnotationSessionPayload {
    AnnotationDocument document;
    AnnotationHistory history;
    ScreenshotEditorState editorState;
};

struct AnnotationEditHostCallbacks {
    std::function<HWND()> getHostHwnd;
    std::function<void()> invalidateCanvas;
    std::function<void()> updateImePosition;
    std::function<void()> onStateChanged;
    std::function<void()> onRequestCopy;
    std::function<void()> onRequestSave;
    std::function<void()> onRequestExitEdit;
};

struct AnnotationRenderSnapshot {
    ScreenshotEditorState state;
    AnnotationDocument document;
    AnnotationEditSession edit;
    std::vector<POINT> freehand;
    std::vector<POINT> brokenLine;

    bool HasContent() const;
    bool NeedsDesktop() const;
    bool Render(DWORD* output, int width, int height, const DWORD* base) const;
};

class AnnotationEditController {
public:
    AnnotationEditController() = default;

    void SetCallbacks(AnnotationEditHostCallbacks callbacks) {
        m_callbacks = std::move(callbacks);
    }

    void InitializeBlank(RECT canvasBounds, int dpi = 96);
    void LoadFromPayload(PinnedAnnotationSessionPayload&& payload, RECT canvasBounds, int dpi = 96);
    void SetCanvasBounds(RECT canvasBounds, int dpi = 96);

    ScreenshotEditorState& State() { return m_editorState; }
    const ScreenshotEditorState& State() const { return m_editorState; }
    AnnotationDocument& Document() { return m_document; }
    const AnnotationDocument& Document() const { return m_document; }
    AnnotationHistory& History() { return m_history; }
    const AnnotationHistory& History() const { return m_history; }
    AnnotationEditSession& EditSession() { return m_editSession; }
    const AnnotationEditSession& EditSession() const { return m_editSession; }

    bool HasAnnotations() const { return !m_document.empty(); }
    bool IsEditingText() const;
    bool IsDrawingBrokenLine() const { return ScreenshotEditorIsDrawingBrokenLinePath(m_editorState); }
    bool IsBusy() const;

    void SyncHistoryFlags();
    void ApplyActiveStyleToSelection();
    void LoadStyleFromSelection();
    bool EnsureWatermarkAnnotationSelected(bool pushCreateHistory);

    void CommitTextEdit(bool removeEmpty);
    void CommitBrokenLinePath();
    void CommitAllActiveEdits();
    void ExitToolbarEditSession();
    AnnotationRenderSnapshot CaptureRenderSnapshot() const;

    bool DeleteSelectedAnnotation();
    bool Undo();
    bool Redo();

    bool HandleLButtonDown(POINT canvasPt, bool shiftDown, bool* outConsumed = nullptr);
    bool HandleLButtonDblClk(POINT canvasPt);
    bool HandleMouseMove(POINT canvasPt, bool* outNeedsRedraw = nullptr);
    bool HandleLButtonUp(POINT canvasPt);
    bool HandleRButtonUp(POINT canvasPt);

    bool HandleKeyDown(WPARAM vk, bool ctrl, bool shift, bool alt);
    bool HandleChar(WPARAM ch);

    RECT TextCaretCanvasRect() const;
    LPCWSTR ResolveCursorForPoint(POINT canvasPt) const;

    bool ApplyToolbarCommand(ScreenshotToolbarCommand command, HWND dialogOwner, POINT screenAnchor);
    bool ApplySliderDrag(ScreenshotToolbarCommand command, POINT point, const RECT& trackRect);
    bool ApplyColorPickerDrag(ScreenshotToolbarCommand command, POINT point, const RECT& pickerRect);
    void EndSliderOrColorDrag();

    bool RenderComposite(
        DWORD* destPixels,
        int width,
        int height,
        const DWORD* cleanBasePixels,
        bool includeSelectionOverlay,
        int renderDpi,
        POINT pointerCanvas) const;

private:
    ScreenshotEditorState m_editorState;
    AnnotationDocument m_document;
    AnnotationHistory m_history;
    AnnotationEditSession m_editSession;
    std::vector<POINT> m_freehandPoints;
    std::vector<POINT> m_brokenLinePoints;
    AnnotationEditHostCallbacks m_callbacks;
    int m_canvasDpi = 96;
    bool m_draggingTextSelection = false;

    static constexpr int kClickThreshold = 3;
    static constexpr int kMinDragBox = 12;

    void NotifyCanvas();
    void NotifyState();
    void NotifyIme();
    void BeginTextEditOnAnnotation(ScreenshotAnnotation& ann, int caretIndex, bool isPendingCreate);
    int TextCaretIndexFromPoint(const ScreenshotAnnotation& ann, POINT canvasPt) const;
    int EnsureSerialNumberCounter() const;
};
