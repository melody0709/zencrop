#define WIN32_LEAN_AND_MEAN
#include "screenshot/AnnotationEditController.h"

#include "core/Language.h"
#include "core/WideColorUtils.h"
#include "screenshot/CropAdjustMath.h"
#include "screenshot/ScreenshotAnnotationGeometry.h"
#include "screenshot/ScreenshotAnnotationHelpers.h"
#include "screenshot/ScreenshotImageUtils.h"
#include "screenshot/ScreenshotPixelUtils.h"
#include "screenshot/ScreenshotUtils.h"
#include "screenshot/annotation/AnnotationLegacyDocument.h"
#include "screenshot/editor/ScreenshotActiveColor.h"
#include "screenshot/editor/ScreenshotCommandKind.h"
#include "screenshot/editor/ScreenshotCommandPayloadMap.h"
#include "screenshot/editor/ScreenshotEditorStyle.h"
#include "screenshot/editor/ScreenshotToolbarColorMutation.h"
#include "screenshot/editor/ScreenshotToolbarCommandGroups.h"
#include "screenshot/editor/ScreenshotToolbarSliderMutation.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// Provided by existing screenshot dialog translation units.
bool ShowScreenshotColorPickerDialog(HWND owner, COLORREF& color, int& alpha, int& mode);
bool ShowWatermarkContentDialog(HWND owner, POINT anchor, std::wstring& text);
bool ScreenshotRenderAnnotationCompositeSurface(
    DWORD* destPixels,
    int width,
    int height,
    const DWORD* cleanBasePixels,
    const ScreenshotEditorState& editorState,
    const AnnotationDocument& document,
    const AnnotationEditSession& editSession,
    const std::vector<POINT>& freehandPoints,
    const std::vector<POINT>& brokenLinePoints,
    bool includeSelectionOverlay,
    int renderDpi,
    POINT pointerCanvas,
    POINT mosaicGridOrigin,
    bool recordDrafts = false);

namespace {

int TextLineHeightLocal(int fontSize) {
    return (std::max)(14, fontSize * 5 / 4);
}

bool HandleActionButtonHitForTextLike(
    AnnotationEditController& ctrl,
    const ScreenshotAnnotation& ann,
    ScreenshotAnnotationHandle handle,
    bool& rotateOuter) {
    if (ann.type != ScreenshotToolbarCommand::ToolText &&
        ann.type != ScreenshotToolbarCommand::ToolSpeechBubble) {
        return false;
    }
    if (handle == ScreenshotAnnotationHandle::TopRight) {
        ctrl.DeleteSelectedAnnotation();
        return true;
    }
    if (handle == ScreenshotAnnotationHandle::TopLeft) {
        rotateOuter = true;
    }
    return false;
}

} // namespace

void AnnotationEditController::InitializeBlank(RECT canvasBounds, int dpi) {
    m_document.clear();
    m_history.clear();
    AnnotationEditSessionClear(m_editSession);
    m_freehandPoints.clear();
    m_brokenLinePoints.clear();
    m_autoMosaicCtrl.Clear();
    m_mosaicGridOrigin = {};
    m_editorState = ScreenshotEditorState{};
    ScreenshotEditorSelectToolWithHistory(m_editorState, ScreenshotToolbarCommand::Confirm, false, false);
    SetCanvasBounds(canvasBounds, dpi);
}

void AnnotationEditController::LoadFromPayload(
    PinnedAnnotationSessionPayload&& payload,
    RECT canvasBounds,
    int dpi) {
    m_document = std::move(payload.document);
    m_history = std::move(payload.history);
    AnnotationEditSessionClear(m_editSession);
    m_freehandPoints.clear();
    m_brokenLinePoints.clear();
    m_draggingTextSelection = false;
    m_editorState = std::move(payload.editorState);
    m_mosaicGridOrigin = payload.mosaicGridOrigin;
    ScreenshotEditorCloseAllToolbarPanels(m_editorState);
    ScreenshotEditorSetDrawingAnnotation(m_editorState, false);
    m_editorState.isCropDragging = false;
    m_editorState.isDraggingSlider = false;
    m_editorState.isDraggingColorPicker = false;
    m_editorState.effectStyle.serialCounter = EnsureSerialNumberCounter();
    ScreenshotEditorSelectToolWithHistory(
        m_editorState,
        ScreenshotToolbarCommand::Confirm,
        m_history.canUndo(),
        m_history.canRedo());
    ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
    SetCanvasBounds(canvasBounds, dpi);
    m_autoMosaicCtrl.ImportTransferredState(
        payload.autoMosaicCandidates,
        payload.autoMosaicScannedRect,
        payload.autoMosaicScanCompleted,
        m_document,
        POINT{ 0, 0 },
        payload.autoMosaicTextScanCompleted);
}

void AnnotationEditController::SetCanvasBounds(RECT canvasBounds, int dpi, POINT mosaicGridDelta) {
    m_canvasDpi = dpi > 0 ? dpi : 96;
    m_mosaicGridOrigin.x += mosaicGridDelta.x;
    m_mosaicGridOrigin.y += mosaicGridDelta.y;
    ScreenshotEditorSyncScreenHoverGeometry(
        m_editorState,
        canvasBounds.left, canvasBounds.top, canvasBounds.right, canvasBounds.bottom,
        canvasBounds.left, canvasBounds.top, canvasBounds.right, canvasBounds.bottom,
        canvasBounds.left, canvasBounds.top, canvasBounds.right, canvasBounds.bottom,
        0, 0, 0, 0,
        false);
    ScreenshotEditorSyncCropRect(
        m_editorState,
        canvasBounds.left, canvasBounds.top, canvasBounds.right, canvasBounds.bottom);
    ScreenshotEditorSetIsScreenshotMode(m_editorState, true);
}

int AnnotationEditController::EnsureSerialNumberCounter() const {
    int nextSerial = (std::max)(1, ScreenshotEditorSerialCounter(m_editorState));
    const auto ordered = ScreenshotAnnotationDocumentProjectOrdered(m_document);
    for (const auto& ann : ordered) {
        if (ann.type == ScreenshotToolbarCommand::ToolSerial && ann.serialNumber >= nextSerial) {
            nextSerial = ann.serialNumber + 1;
        }
    }
    return nextSerial;
}

void AnnotationEditController::NotifyCanvas() {
    if (m_callbacks.invalidateCanvas) m_callbacks.invalidateCanvas();
}

void AnnotationEditController::NotifyState() {
    if (m_callbacks.onStateChanged) m_callbacks.onStateChanged();
}

void AnnotationEditController::NotifyIme() {
    if (m_callbacks.updateImePosition) m_callbacks.updateImePosition();
}

void AnnotationEditController::SyncHistoryFlags() {
    ScreenshotEditorSetHistoryAvailability(m_editorState, m_history.canUndo(), m_history.canRedo());
}

bool AnnotationEditController::IsEditingText() const {
    if (!ScreenshotEditorIsEditingText(m_editorState)) return false;
    if (AnnotationEditSessionHasDraft(m_editSession) &&
        AnnotationEditSessionDraft(m_editSession).id == ScreenshotEditorTextEditingId(m_editorState)) {
        const auto t = AnnotationEditSessionDraft(m_editSession).type;
        return t == ScreenshotToolbarCommand::ToolText || t == ScreenshotToolbarCommand::ToolSpeechBubble;
    }
    ScreenshotAnnotation ann;
    if (!ScreenshotAnnotationDocumentTryLegacyById(
            m_document, ScreenshotEditorTextEditingId(m_editorState), ann)) {
        return false;
    }
    return ann.type == ScreenshotToolbarCommand::ToolText || ann.type == ScreenshotToolbarCommand::ToolSpeechBubble;
}

bool AnnotationEditController::IsBusy() const {
    return IsEditingText() ||
        IsDrawingBrokenLine() ||
        ScreenshotEditorIsDrawingAnnotation(m_editorState) ||
        ScreenshotEditorIsMovingAnnotation(m_editorState) ||
        ScreenshotEditorIsResizingAnnotation(m_editorState) ||
        ScreenshotEditorIsRotatingAnnotation(m_editorState);
}

void AnnotationEditController::CommitTextEdit(bool removeEmpty) {
    if (!IsEditingText()) {
        ScreenshotEditorSyncTextEditingById(m_editorState, -1, L"");
        ScreenshotEditorSyncTextEditCaret(m_editorState, 0, -1);
        return;
    }

    const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
    ScreenshotAnnotation ann;
    if (AnnotationEditSessionHasDraft(m_editSession) &&
        AnnotationEditSessionDraft(m_editSession).id == editingId) {
        ann = AnnotationEditSessionDraft(m_editSession);
    } else if (!ScreenshotAnnotationDocumentResolveLiveAnn(m_document, editingId, nullptr, ann)) {
        ScreenshotEditorSyncTextEditingById(m_editorState, -1, L"");
        ScreenshotEditorSyncTextEditCaret(m_editorState, 0, -1);
        return;
    }

    const bool pendingCreate = ScreenshotEditorHasPendingTextAnnotationCreate(m_editorState) &&
        ann.id == ScreenshotEditorPendingTextAnnotationCreateId(m_editorState);
    ScreenshotEditorSyncTextEditingById(m_editorState, -1, L"");
    ScreenshotEditorSyncTextEditCaret(m_editorState, 0, -1);

    if (removeEmpty && ann.text.empty() && ann.type == ScreenshotToolbarCommand::ToolText) {
        const std::wstring erasedId = ann.id;
        const std::wstring prevSel = ScreenshotEditorSelectedAnnotationId(m_editorState);
        if (ScreenshotAnnotationDocumentRemove(m_document, erasedId)) {
            ScreenshotEditorSetAnnotationCount(m_editorState, m_document.count());
            ScreenshotAnnotationSelectById(
                m_editorState, m_document, (prevSel == erasedId || prevSel.empty()) ? L"" : prevSel);
        }
        if (pendingCreate) {
            ScreenshotEditorSyncPendingTextAnnotationCreateId(m_editorState, L"");
        }
        AnnotationEditSessionClear(m_editSession);
    } else if (pendingCreate) {
        EnsureLegacyAnnotationId(ann);
        ScreenshotAnnotationSelectById(m_editorState, m_document, ann.id);
        ScreenshotAnnotationDocumentReplaceFromLegacy(
            m_document, ann, -1, ScreenshotEditorSelectedAnnotationId(m_editorState));
        AnnotationSnapshot snap;
        ScreenshotAnnotationDocumentCommitCreateSnapshot(m_document, ann, -1, snap);
        m_history.pushCreate(ann.id, snap);
        ScreenshotEditorSyncPendingTextAnnotationCreateId(m_editorState, L"");
        AnnotationEditSessionClear(m_editSession);
    } else if ((ann.type == ScreenshotToolbarCommand::ToolText ||
                ann.type == ScreenshotToolbarCommand::ToolSpeechBubble) &&
               AnnotationEditSessionHasBeforeFor(m_editSession, ann.id)) {
        AnnotationSnapshot after;
        ScreenshotAnnotationDocumentCommitModify(
            m_document, ann, -1, ScreenshotEditorSelectedAnnotationId(m_editorState), after);
        const AnnotationSnapshot& before = AnnotationEditSessionBefore(m_editSession);
        if (before.text != after.text) {
            m_history.pushModify(ann.id, before, after);
        }
        AnnotationEditSessionClear(m_editSession);
    }

    SyncHistoryFlags();
    NotifyState();
}

void AnnotationEditController::CommitBrokenLinePath() {
    if (!ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) return;

    if (m_brokenLinePoints.size() >= 2) {
        ScreenshotAnnotation ann;
        ann.type = ScreenshotToolbarCommand::ToolBrokenLine;
        ann.points = m_brokenLinePoints;
        ann.start = m_brokenLinePoints.front();
        ann.end = m_brokenLinePoints.back();
        ScreenshotAnnotationApplyActiveColor(ann, m_editorState);
        ann.lineStyle = ScreenshotEditorLineStyle(m_editorState);
        ann.penWidth = ScreenshotEditorPenWidthForTool(m_editorState, ScreenshotToolbarCommand::ToolBrokenLine);
        ScreenshotAnnotationApplyBrokenLineStyle(ann, m_editorState);
        EnsureLegacyAnnotationId(ann);
        ScreenshotAnnotationDocumentCreate(m_document, ann, m_editorState);
        AnnotationSnapshot snap;
        ScreenshotAnnotationDocumentCommitCreateSnapshot(m_document, ann, -1, snap);
        m_history.pushCreate(ann.id, snap);
    }
    ScreenshotEditorSetDrawingBrokenLinePath(m_editorState, false);
    m_brokenLinePoints.clear();
    ScreenshotEditorSyncPathPointCounts(
        m_editorState,
        static_cast<int>(m_freehandPoints.size()),
        static_cast<int>(m_brokenLinePoints.size()));
    SyncHistoryFlags();
    NotifyState();
}

void AnnotationEditController::CommitAllActiveEdits() {
    FlushPendingAutoMosaicResult();
    CommitBrokenLinePath();
    CommitTextEdit(true);
}

void AnnotationEditController::ExitToolbarEditSession() {
    CommitAllActiveEdits();
    if (m_autoMosaicCtrl.IsScanInProgress()) {
        CancelAutoMosaicScan();
    }
    ScreenshotEditorSelectToolWithHistory(
        m_editorState, ScreenshotToolbarCommand::Confirm, m_history.canUndo(), m_history.canRedo());
    ScreenshotEditorCloseAllToolbarPanels(m_editorState);
    ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
}

bool AnnotationEditController::EnsureWatermarkAnnotationSelected(bool pushCreateHistory) {
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    int foundIdx = -1;
    std::wstring foundId;
    const auto ordered = ScreenshotAnnotationDocumentProjectOrdered(m_document);
    for (int i = 0; i < static_cast<int>(ordered.size()); ++i) {
        if (ordered[i].type == ScreenshotToolbarCommand::ToolWatermark) {
            foundIdx = i;
            foundId = ordered[i].id;
            break;
        }
    }
    if (foundIdx >= 0 && !foundId.empty()) {
        ScreenshotAnnotationSelectById(m_editorState, m_document, foundId);
        LoadStyleFromSelection();
        return true;
    }

    ScreenshotAnnotation ann;
    ann.type = ScreenshotToolbarCommand::ToolWatermark;
    ann.start = { crop.left, crop.top };
    ann.end = { crop.right, crop.bottom };
    const auto& wm = ScreenshotEditorWatermarkStyleOf(m_editorState);
    ann.text = wm.text;
    ScreenshotAnnotationApplyWatermarkStyle(ann, wm);
    EnsureLegacyAnnotationId(ann);
    ScreenshotAnnotationDocumentCreate(m_document, ann, m_editorState);
    if (pushCreateHistory) {
        AnnotationSnapshot snap;
        ScreenshotAnnotationDocumentCommitCreateSnapshot(m_document, ann, -1, snap);
        m_history.pushCreate(ann.id, snap);
        SyncHistoryFlags();
    }
    return true;
}

void AnnotationEditController::ApplyActiveStyleToSelection() {
    std::wstring selectedId = ScreenshotEditorSelectedAnnotationId(m_editorState);
    if (selectedId.empty()) {
        if (const ScreenshotAnnotationItem* active = m_document.activeItem()) {
            selectedId = active->id();
        }
    }
    ScreenshotAnnotation selectedWm;
    const bool selectedIsWm = ScreenshotAnnotationDocumentTryLegacyById(m_document, selectedId, selectedWm) &&
        selectedWm.type == ScreenshotToolbarCommand::ToolWatermark;
    if (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolWatermark) && !selectedIsWm) {
        bool hadWatermark = false;
        const auto ordered = ScreenshotAnnotationDocumentProjectOrdered(m_document);
        for (const auto& existing : ordered) {
            if (existing.type == ScreenshotToolbarCommand::ToolWatermark) {
                hadWatermark = true;
                break;
            }
        }
        EnsureWatermarkAnnotationSelected(true);
        if (!hadWatermark) return;
        selectedId = ScreenshotEditorSelectedAnnotationId(m_editorState);
    }
    if (selectedId.empty()) {
        if (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
            m_autoMosaicCtrl.ApplyStyleToEnabledRegions(m_document, m_history, m_editorState)) {
            SyncHistoryFlags();
            NotifyCanvas();
            NotifyState();
        }
        return;
    }

    bool reusedMidEdit = false;
    ScreenshotAnnotation seedAnn;
    const ScreenshotAnnotation* draftPtr =
        AnnotationEditSessionHasDraft(m_editSession) ? &AnnotationEditSessionDraft(m_editSession) : nullptr;
    if (draftPtr && draftPtr->id == selectedId) {
        reusedMidEdit = true;
    } else if (ScreenshotAnnotationDocumentResolveLiveAnn(m_document, selectedId, draftPtr, seedAnn)) {
        AnnotationEditSessionBeginModify(
            m_editSession,
            ScreenshotAnnotationDocumentCaptureBeforeSnapshot(m_document, seedAnn, -1),
            &seedAnn);
    } else {
        return;
    }
    if (!AnnotationEditSessionHasDraft(m_editSession)) return;

    auto& ann = AnnotationEditSessionDraft(m_editSession);
    if (ann.type == ScreenshotToolbarCommand::ToolWatermark) {
        const COLORREF c = static_cast<COLORREF>(ScreenshotEditorWatermarkStyleOf(m_editorState).color);
        const int idx = ScreenshotPresetColorIndexFromColorLocal(c);
        ann.colorIndex = idx;
        ann.hasCustomColor = ScreenshotPresetColorLocal(idx) != c;
        ann.customColor = c;
        ann.colorAlpha = 100;
    } else if (!(ann.type == ScreenshotToolbarCommand::ToolText &&
                 ScreenshotEditorIsTextStyleColorTargetActive(m_editorState))) {
        ScreenshotAnnotationApplyActiveColor(ann, m_editorState);
    }

    const int solePen = ScreenshotEditorPenWidthForTool(m_editorState, ann.type);
    if (ann.type == ScreenshotToolbarCommand::ToolGeometry) {
        ann.ellipse = ScreenshotEditorIsGeometryEllipse(m_editorState);
        ann.filling = ScreenshotEditorIsFillingEnabled(m_editorState);
        ann.lineStyle = ScreenshotEditorLineStyle(m_editorState);
        ann.penWidth = solePen;
        ann.roundedRadius = ScreenshotEditorGeometryRoundedRadius(m_editorState);
    } else if (ann.type == ScreenshotToolbarCommand::ToolArrow) {
        ann.lineStyle = ScreenshotEditorLineStyle(m_editorState);
        ann.arrowShape = ScreenshotEditorArrowShape(m_editorState);
        ann.penWidth = solePen;
    } else if (ann.type == ScreenshotToolbarCommand::ToolMeasure) {
        ann.lineStyle = ScreenshotEditorLineStyle(m_editorState);
        ann.penWidth = solePen;
    } else if (ann.type == ScreenshotToolbarCommand::ToolBrokenLine) {
        ann.lineStyle = ScreenshotEditorLineStyle(m_editorState);
        ann.penWidth = solePen;
        ScreenshotAnnotationApplyBrokenLineStyle(ann, m_editorState);
    } else if (ann.type == ScreenshotToolbarCommand::ToolPencil) {
        ann.lineStyle = ScreenshotEditorLineStyle(m_editorState);
        ann.penWidth = solePen;
    } else if (ann.type == ScreenshotToolbarCommand::ToolMarker ||
               ann.type == ScreenshotToolbarCommand::ToolHighLight) {
        ann.penWidth = solePen;
        if (ann.type == ScreenshotToolbarCommand::ToolMarker) {
            ann.pathMode = ScreenshotEditorIsMarkerPencilMode(m_editorState) ? 1 : 2;
            ann.markerBlendMode = ScreenshotEditorMarkerBlendMode(m_editorState);
            if (ann.pathMode != 1) ann.points.clear();
        } else {
            ScreenshotAnnotationApplyHighLightStyle(ann, m_editorState);
        }
    } else if (ann.type == ScreenshotToolbarCommand::ToolMagnifier) {
        const int oldMag = ann.magnifierMagnification;
        ann.penWidth = solePen;
        ScreenshotAnnotationApplyMagnifierStyle(ann, m_editorState);
        if (oldMag != ann.magnifierMagnification) {
            ScreenshotMagnifierResizeResultFromSource(ann);
        }
    } else if (ann.type == ScreenshotToolbarCommand::ToolMosaic ||
               ann.type == ScreenshotToolbarCommand::ToolAutoMosaic) {
        ann.penWidth = solePen;
        ann.mosaicMode = (std::min)((std::max)(ScreenshotEditorMosaicMode(m_editorState), 0), 2);
        ann.mosaicBlurStrength = ScreenshotEditorBlurStrength(m_editorState);
        ann.mosaicSolidColor = static_cast<COLORREF>(ScreenshotEditorMosaicSolidColor(m_editorState));
        if (ann.type == ScreenshotToolbarCommand::ToolMosaic) {
            ann.pathMode = ScreenshotEditorIsMosaicPencilMode(m_editorState) ? 1 : 2;
            if (ann.pathMode != 1) ann.points.clear();
        }
    } else if (ann.type == ScreenshotToolbarCommand::ToolEraser) {
        ann.penWidth = solePen;
        ann.pathMode = ScreenshotEditorIsEraserPencilMode(m_editorState) ? 1 : 2;
        if (ann.pathMode != 1) ann.points.clear();
    } else if (ann.type == ScreenshotToolbarCommand::ToolSerial) {
        ann.penWidth = solePen;
    } else if (ann.type == ScreenshotToolbarCommand::ToolText ||
               ann.type == ScreenshotToolbarCommand::ToolSpeechBubble) {
        ScreenshotAnnotationApplyTextStyle(ann, m_editorState);
    } else if (ann.type == ScreenshotToolbarCommand::ToolWatermark) {
        const auto& wm = ScreenshotEditorWatermarkStyleOf(m_editorState);
        const RECT crop = ScreenshotEditorCropRect(m_editorState);
        ann.text = wm.text;
        ScreenshotAnnotationApplyWatermarkStyle(ann, wm);
        ann.start = { crop.left, crop.top };
        ann.end = { crop.right, crop.bottom };
    }

    if (reusedMidEdit) return;

    AnnotationSnapshot afterSnap;
    ScreenshotAnnotationDocumentCommitModify(
        m_document, ann, -1, ScreenshotEditorSelectedAnnotationId(m_editorState), afterSnap);
    m_history.pushModify(ann.id, AnnotationEditSessionBefore(m_editSession), afterSnap);
    AnnotationEditSessionClear(m_editSession);
    SyncHistoryFlags();
}

void AnnotationEditController::LoadStyleFromSelection() {
    std::wstring selectedId = ScreenshotEditorSelectedAnnotationId(m_editorState);
    if (selectedId.empty()) {
        if (const ScreenshotAnnotationItem* active = m_document.activeItem()) {
            selectedId = active->id();
        }
    }
    if (selectedId.empty()) return;

    if (const ScreenshotAnnotationItem* docItem = m_document.findById(selectedId)) {
        if (ScreenshotAnnotationDocumentApplyStyleFromItem(
                m_editorState, *docItem, m_history.canUndo(), m_history.canRedo())) {
            const ScreenshotToolbarCommand tool = ScreenshotAnnotationDocumentItemToolCommand(*docItem);
            if (tool == ScreenshotToolbarCommand::ToolWatermark) {
                ScreenshotRgbToHsvLocal(
                    static_cast<COLORREF>(m_editorState.watermarkStyle.color),
                    m_editorState.colorPicker.hue,
                    m_editorState.colorPicker.saturation,
                    m_editorState.colorPicker.value);
            } else if (m_editorState.toolStyle.usesCustomColor) {
                ScreenshotRgbToHsvLocal(
                    static_cast<COLORREF>(m_editorState.toolStyle.customColor),
                    m_editorState.colorPicker.hue,
                    m_editorState.colorPicker.saturation,
                    m_editorState.colorPicker.value);
            } else {
                int index = m_editorState.colorIndices.colorIndex;
                if (tool == ScreenshotToolbarCommand::ToolGeometry) {
                    index = m_editorState.colorIndices.geometryColorIndex;
                } else if (tool == ScreenshotToolbarCommand::ToolMarker ||
                           tool == ScreenshotToolbarCommand::ToolHighLight) {
                    index = m_editorState.colorIndices.markerColorIndex;
                }
                ScreenshotRgbToHsvLocal(
                    ScreenshotPresetColorLocal(index),
                    m_editorState.colorPicker.hue,
                    m_editorState.colorPicker.saturation,
                    m_editorState.colorPicker.value);
            }
        }
    }
}

bool AnnotationEditController::DeleteSelectedAnnotation() {
    if (!ScreenshotEditorHasSelection(m_editorState)) return false;
    CommitTextEdit(false);
    const std::wstring targetId = ScreenshotEditorSelectedAnnotationId(m_editorState);
    if (targetId.empty()) return false;

    AnnotationSnapshot beforeSnap;
    const bool hasSnap = ScreenshotAnnotationDocumentTakeSnapshotById(m_document, targetId, beforeSnap);
    if (!ScreenshotAnnotationDocumentRemove(m_document, targetId)) return false;

    ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
    AnnotationEditSessionClear(m_editSession);
    if (hasSnap) {
        m_history.pushDelete(targetId, beforeSnap);
    }
    m_editorState.effectStyle.serialCounter = EnsureSerialNumberCounter();
    SyncHistoryFlags();
    NotifyCanvas();
    NotifyState();
    return true;
}

bool AnnotationEditController::Undo() {
    CommitAllActiveEdits();
    ScreenshotEditorCloseTertiaryPanel(m_editorState);
    if (m_history.applyUndoRedo(false, m_document, m_editorState)) {
        m_autoMosaicCtrl.ReconcileWithDocument(m_document);
        NotifyCanvas();
        NotifyState();
        return true;
    }
    return false;
}

bool AnnotationEditController::Redo() {
    CommitAllActiveEdits();
    ScreenshotEditorCloseTertiaryPanel(m_editorState);
    if (m_history.applyUndoRedo(true, m_document, m_editorState)) {
        m_autoMosaicCtrl.ReconcileWithDocument(m_document);
        NotifyCanvas();
        NotifyState();
        return true;
    }
    return false;
}

int AnnotationEditController::TextCaretIndexFromPoint(
    const ScreenshotAnnotation& ann,
    POINT canvasPt) const {
    const RECT rc = GetRectLikeAnnotationRectLocal(ann);
    const int fontSize = TextAnnotationFontSizeLocal(ann);
    const int pad = ScaleScreenshotSelectionMetricLocal(8);
    POINT local = canvasPt;
    if (!IsZeroAngleLocal(ann.angle)) {
        local = UnrotatePointAroundCenterLocal(canvasPt, ScreenshotAnnotationRectCenter(rc), ann.angle);
    }

    const int lineHeight = TextLineHeightLocal(fontSize);
    std::vector<std::wstring> lines;
    std::vector<size_t> lineStarts;
    size_t start = 0;
    for (size_t i = 0; i <= ann.text.size(); ++i) {
        if (i == ann.text.size() || ann.text[i] == L'\n') {
            lines.push_back(ann.text.substr(start, i - start));
            lineStarts.push_back(start);
            start = i + 1;
        }
    }
    if (lines.empty()) {
        lines.push_back(L"");
        lineStarts.push_back(0);
    }
    int lineIdx = static_cast<int>(local.y - (rc.top + pad)) / lineHeight;
    lineIdx = (std::clamp)(lineIdx, 0, static_cast<int>(lines.size()) - 1);

    const std::wstring fontFamily = ann.textFontFamily.empty()
        ? ScreenshotEditorTextStyleOf(m_editorState).fontFamily
        : ann.textFontFamily;
    const int relX = static_cast<int>(local.x - (rc.left + pad));
    const int col = MeasureAnnotationTextCaretColLocal(
        fontFamily, fontSize, ann.textBold, ann.textItalics, lines[lineIdx], relX);
    return static_cast<int>(lineStarts[lineIdx]) + col;
}

void AnnotationEditController::BeginTextEditOnAnnotation(
    ScreenshotAnnotation& ann,
    int caretIndex,
    bool isPendingCreate) {
    ScreenshotEditorSyncPendingTextAnnotationCreateId(m_editorState, isPendingCreate ? ann.id : L"");
    ScreenshotEditorSyncTextEditingById(m_editorState, -1, ann.id);
    ScreenshotEditorSyncTextEditCaret(
        m_editorState, (std::clamp)(caretIndex, 0, static_cast<int>(ann.text.size())), -1);
    AnnotationEditSessionBeginModify(
        m_editSession,
        ScreenshotAnnotationDocumentCaptureBeforeSnapshot(m_document, ann, -1),
        &ann);
    NotifyIme();
    NotifyCanvas();
    NotifyState();
}

RECT AnnotationEditController::TextCaretCanvasRect() const {
    if (!IsEditingText()) return {};
    const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
    ScreenshotAnnotation ann;
    if (AnnotationEditSessionHasDraft(m_editSession) &&
        AnnotationEditSessionDraft(m_editSession).id == editingId) {
        ann = AnnotationEditSessionDraft(m_editSession);
    } else if (!ScreenshotAnnotationDocumentResolveLiveAnn(m_document, editingId, nullptr, ann)) {
        return {};
    }

    const RECT rc = GetRectLikeAnnotationRectLocal(ann);
    const int fontSize = TextAnnotationFontSizeLocal(ann);
    const int pad = ScaleScreenshotSelectionMetricLocal(8);
    const int lineHeight = TextLineHeightLocal(fontSize);
    const int caret = (std::clamp)(
        ScreenshotEditorTextCaretIndex(m_editorState), 0, static_cast<int>(ann.text.size()));

    size_t lineStart = 0;
    int lineIdx = 0;
    for (int i = 0; i < caret; ++i) {
        if (ann.text[static_cast<size_t>(i)] == L'\n') {
            ++lineIdx;
            lineStart = static_cast<size_t>(i) + 1;
        }
    }
    const std::wstring linePrefix = ann.text.substr(lineStart, static_cast<size_t>(caret) - lineStart);
    const std::wstring fontFamily = ann.textFontFamily.empty()
        ? ScreenshotEditorTextStyleOf(m_editorState).fontFamily
        : ann.textFontFamily;
    const int prefixWidth = MeasureAnnotationTextPrefixWidthLocal(
        fontFamily, fontSize, ann.textBold, ann.textItalics, linePrefix, lineHeight);

    POINT caretPt = { rc.left + pad + prefixWidth, rc.top + pad + lineIdx * lineHeight };
    if (!IsZeroAngleLocal(ann.angle)) {
        caretPt = RotatePointAroundCenterLocal(caretPt, ScreenshotAnnotationRectCenter(rc), ann.angle);
    }
    return { caretPt.x, caretPt.y, caretPt.x + 2, caretPt.y + lineHeight };
}

bool AnnotationEditController::HandleLButtonDown(POINT canvasPt, bool shiftDown, bool* outConsumed) {
    if (outConsumed) *outConsumed = false;
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (!PtInRect(&crop, canvasPt)) {
        return false;
    }

    if (IsEditingText()) {
        const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
        ScreenshotAnnotation editAnn;
        bool hasEdit = false;
        if (AnnotationEditSessionHasDraft(m_editSession) &&
            AnnotationEditSessionDraft(m_editSession).id == editingId) {
            editAnn = AnnotationEditSessionDraft(m_editSession);
            hasEdit = true;
        } else {
            hasEdit = ScreenshotAnnotationDocumentResolveLiveAnn(m_document, editingId, nullptr, editAnn);
        }
        if (hasEdit) {
            const auto intent = ScreenshotAnnotationHitTestSelectedIntentLocal(
                editAnn, canvasPt, ScreenshotEditorToolStyleOf(m_editorState).geometryPenWidth);
            if (intent.handle == ScreenshotAnnotationHandle::TopRight) {
                if (outConsumed) *outConsumed = true;
                DeleteSelectedAnnotation();
                return true;
            }
            if (IsPointInRotatedGeometryBodyLocal(editAnn, canvasPt, 0) &&
                intent.handle == ScreenshotAnnotationHandle::None && !intent.rotateOuter) {
                const int caret = TextCaretIndexFromPoint(editAnn, canvasPt);
                const int anchor = shiftDown
                    ? (ScreenshotEditorTextSelectionAnchor(m_editorState) >= 0
                        ? ScreenshotEditorTextSelectionAnchor(m_editorState)
                        : ScreenshotEditorTextCaretIndex(m_editorState))
                    : caret;
                ScreenshotEditorSyncTextEditCaret(m_editorState, caret, anchor);
                m_draggingTextSelection = true;
                if (outConsumed) *outConsumed = true;
                NotifyIme();
                NotifyCanvas();
                return true;
            }
        }
        CommitTextEdit(true);
    }

    if (ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
        POINT clamped = ClampPointToRectLocal(canvasPt, crop);
        if (m_brokenLinePoints.empty() ||
            m_brokenLinePoints.back().x != clamped.x ||
            m_brokenLinePoints.back().y != clamped.y) {
            m_brokenLinePoints.push_back(clamped);
            ScreenshotEditorSyncPathPointCounts(
                m_editorState,
                static_cast<int>(m_freehandPoints.size()),
                static_cast<int>(m_brokenLinePoints.size()));
        }
        ScreenshotEditorSetAnnotationCurrent(m_editorState, clamped.x, clamped.y);
        if (outConsumed) *outConsumed = true;
        NotifyCanvas();
        return true;
    }

    // Selected item handle / rotate ring hit-test.
    std::wstring selId = ScreenshotEditorSelectedAnnotationId(m_editorState);
    const ScreenshotAnnotation* draftPtr =
        AnnotationEditSessionHasDraft(m_editSession) ? &AnnotationEditSessionDraft(m_editSession) : nullptr;
    ScreenshotAnnotation selectedAnn;
    if (!selId.empty() && ScreenshotAnnotationDocumentResolveLiveAnn(m_document, selId, draftPtr, selectedAnn)) {
        ScreenshotAnnotationHitIntent intent = ScreenshotAnnotationHitTestSelectedIntentLocal(
            selectedAnn, canvasPt, ScreenshotEditorToolStyleOf(m_editorState).geometryPenWidth);
        ScreenshotAnnotationHandle handle = intent.handle;
        bool rotateOuter = intent.rotateOuter;
        if (selectedAnn.type == ScreenshotToolbarCommand::ToolText ||
            selectedAnn.type == ScreenshotToolbarCommand::ToolSpeechBubble) {
            if (handle == ScreenshotAnnotationHandle::TopRight) {
                if (outConsumed) *outConsumed = true;
                DeleteSelectedAnnotation();
                return true;
            }
            if (handle == ScreenshotAnnotationHandle::TopLeft) {
                rotateOuter = true;
                handle = ScreenshotAnnotationHandle::None;
            }
        }
        if (rotateOuter || handle != ScreenshotAnnotationHandle::None) {
            CommitTextEdit(true);
            ScreenshotAnnotation seed = selectedAnn;
            ScreenshotAnnotationDocumentResolveLiveAnn(m_document, selId, nullptr, seed);
            AnnotationEditSessionBeginModify(
                m_editSession,
                ScreenshotAnnotationDocumentCaptureBeforeSnapshot(m_document, seed, -1),
                &seed);
            ScreenshotEditorSetAnnotationOriginalRect(
                m_editorState, seed.start.x, seed.start.y, seed.end.x, seed.end.y);
            if (IsRectLikeScreenshotAnnotationLocal(seed) ||
                seed.type == ScreenshotToolbarCommand::ToolText ||
                seed.type == ScreenshotToolbarCommand::ToolSpeechBubble) {
                RECT originalRect = GetRectLikeAnnotationRectLocal(seed);
                ScreenshotEditorSetAnnotationOriginalRect(
                    m_editorState, originalRect.left, originalRect.top, originalRect.right, originalRect.bottom);
            }
            ScreenshotEditorSetAnnotationMoveAnchor(m_editorState, canvasPt.x, canvasPt.y);
            ScreenshotEditorSetAnnotationOriginalAux(m_editorState, seed.auxPoint.x, seed.auxPoint.y);
            ScreenshotEditorSetAnnotationOriginalRoundedRadius(m_editorState, seed.roundedRadius);
            ScreenshotEditorSetAnnotationOriginalAngle(m_editorState, seed.angle);
            ScreenshotEditorSetAnnotationOriginalTextFontSize(
                m_editorState,
                (seed.type == ScreenshotToolbarCommand::ToolText ||
                 seed.type == ScreenshotToolbarCommand::ToolSpeechBubble)
                    ? TextAnnotationFontSizeFLocal(seed)
                    : 0.0);
            const RECT origSrc = seed.type == ScreenshotToolbarCommand::ToolMagnifier
                ? ScreenshotMagnifierSourceRect(seed)
                : ScreenshotAnnotationNormalizeRect(seed.magnifierSourceStart, seed.magnifierSourceEnd);
            ScreenshotEditorSetAnnotationOriginalSource(
                m_editorState, origSrc.left, origSrc.top, origSrc.right, origSrc.bottom);

            if (rotateOuter) {
                const RECT rc = seed.type == ScreenshotToolbarCommand::ToolMagnifier
                    ? NormalizeRectLocal({ seed.start.x, seed.start.y, seed.end.x, seed.end.y })
                    : GetRectLikeAnnotationRectLocal(seed);
                ScreenshotEditorSetResizingAnnotation(m_editorState, false);
                ScreenshotEditorSetRotatingAnnotation(m_editorState, true);
                ScreenshotEditorSyncActiveAnnotationHandle(m_editorState, ScreenshotAnnotationHandle::RotateOuter, -1);
                ScreenshotEditorSetAnnotationRotateStartMouseAngle(
                    m_editorState, PointAngleDegreesLocal(ScreenshotAnnotationRectCenter(rc), canvasPt));
            } else {
                ScreenshotEditorSetRotatingAnnotation(m_editorState, false);
                ScreenshotEditorSetResizingAnnotation(m_editorState, true);
                int pointIdx = -1;
                if (handle == ScreenshotAnnotationHandle::BrokenLineVertexPoint) {
                    const int hitR = GetScreenshotAnnotationControlHitRadiusLocal();
                    for (size_t j = 0; j < seed.points.size(); ++j) {
                        const int dx = canvasPt.x - seed.points[j].x;
                        const int dy = canvasPt.y - seed.points[j].y;
                        if (dx * dx + dy * dy <= hitR * hitR) {
                            pointIdx = static_cast<int>(j);
                            break;
                        }
                    }
                }
                ScreenshotEditorSyncActiveAnnotationHandle(m_editorState, handle, pointIdx);
                RECT rc = (IsRectLikeScreenshotAnnotationLocal(seed) ||
                           seed.type == ScreenshotToolbarCommand::ToolText ||
                           seed.type == ScreenshotToolbarCommand::ToolSpeechBubble)
                    ? GetRectLikeAnnotationRectLocal(seed)
                    : NormalizeRectLocal({ seed.start.x, seed.start.y, seed.end.x, seed.end.y });
                if (seed.type == ScreenshotToolbarCommand::ToolMagnifier &&
                    (handle == ScreenshotAnnotationHandle::SourcePoint ||
                     IsMagnifierSourceResizeHandleLocal(handle))) {
                    rc = ScreenshotMagnifierSourceRect(seed);
                }
                POINT fixedPt = {};
                if (ScreenshotAnnotationResizeFixedPointLocal(handle, rc, fixedPt)) {
                    ScreenshotEditorSetAnnotationResizeFixed(m_editorState, fixedPt.x, fixedPt.y);
                }
            }
            if (outConsumed) *outConsumed = true;
            NotifyCanvas();
            return true;
        }
    }

    if (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic)) {
        CommitTextEdit(true);
        if (m_autoMosaicCtrl.NeedsScanForRect(crop)) {
            RequestAutoMosaicScan(false);
            if (outConsumed) *outConsumed = true;
            return true;
        }
        bool docChanged = false;
        if (m_autoMosaicCtrl.OnLeftButtonDown(
                canvasPt,
                ScreenshotEditorIsAutoMosaicSync(m_editorState),
                m_document,
                m_history,
                m_editorState,
                docChanged)) {
            if (docChanged) {
                SyncHistoryFlags();
            }
            if (outConsumed) *outConsumed = true;
            NotifyCanvas();
            NotifyState();
            return true;
        }
        if (outConsumed) *outConsumed = true;
        return true;
    }

    // Body hit-test across all annotations (top-most first).
    const auto ordered = ScreenshotAnnotationDocumentProjectOrdered(m_document);
    const int hitIndex = ScreenshotAnnotationHitTestLocal(ordered, canvasPt, crop);
    if (hitIndex >= 0 && hitIndex < static_cast<int>(ordered.size())) {
        CommitTextEdit(true);
        const ScreenshotAnnotation& hitAnn = ordered[static_cast<size_t>(hitIndex)];
        ScreenshotAnnotationSelectById(m_editorState, m_document, hitAnn.id);
        LoadStyleFromSelection();

        ScreenshotAnnotation seed = hitAnn;
        AnnotationEditSessionBeginModify(
            m_editSession,
            ScreenshotAnnotationDocumentCaptureBeforeSnapshot(m_document, seed, hitIndex),
            &seed);
        ScreenshotEditorSetMovingAnnotation(m_editorState, true);
        ScreenshotEditorSetAnnotationMoveAnchor(m_editorState, canvasPt.x, canvasPt.y);
        ScreenshotEditorSetAnnotationOriginalRect(m_editorState, seed.start.x, seed.start.y, seed.end.x, seed.end.y);
        ScreenshotEditorSetAnnotationOriginalAux(m_editorState, seed.auxPoint.x, seed.auxPoint.y);
        const RECT origSrc = seed.type == ScreenshotToolbarCommand::ToolMagnifier
            ? ScreenshotMagnifierSourceRect(seed)
            : ScreenshotAnnotationNormalizeRect(seed.magnifierSourceStart, seed.magnifierSourceEnd);
        ScreenshotEditorSetAnnotationOriginalSource(
            m_editorState, origSrc.left, origSrc.top, origSrc.right, origSrc.bottom);
        if (outConsumed) *outConsumed = true;
        NotifyCanvas();
        NotifyState();
        return true;
    }

    // Clicked empty canvas.
    ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
    if (!ScreenshotIsDrawingToolCommand(ScreenshotEditorActiveTool(m_editorState))) {
        NotifyCanvas();
        NotifyState();
        return false;
    }

    const ScreenshotToolbarCommand activeTool = ScreenshotEditorActiveTool(m_editorState);
    if (activeTool == ScreenshotToolbarCommand::ToolWatermark) {
        EnsureWatermarkAnnotationSelected(true);
        if (outConsumed) *outConsumed = true;
        NotifyCanvas();
        NotifyState();
        return true;
    }

    if (activeTool == ScreenshotToolbarCommand::ToolText) {
        CommitTextEdit(true);
        ScreenshotAnnotation textAnn;
        textAnn.type = ScreenshotToolbarCommand::ToolText;
        textAnn.start = canvasPt;
        textAnn.end = canvasPt;
        textAnn.text = L"";
        ScreenshotAnnotationApplyActiveColor(textAnn, m_editorState);
        ScreenshotAnnotationApplyTextStyle(textAnn, m_editorState);
        ScreenshotAnnotationDocumentCreatePendingText(m_document, textAnn, m_editorState);
        BeginTextEditOnAnnotation(textAnn, 0, true);
        if (outConsumed) *outConsumed = true;
        return true;
    }

    if (activeTool == ScreenshotToolbarCommand::ToolBrokenLine) {
        const POINT clamped = ClampPointToRectLocal(canvasPt, crop);
        m_brokenLinePoints = { clamped };
        ScreenshotEditorSetDrawingBrokenLinePath(m_editorState, true);
        ScreenshotEditorSyncPathPointCounts(
            m_editorState,
            static_cast<int>(m_freehandPoints.size()),
            static_cast<int>(m_brokenLinePoints.size()));
        ScreenshotEditorSetAnnotationStart(m_editorState, clamped.x, clamped.y);
        ScreenshotEditorSetAnnotationCurrent(m_editorState, clamped.x, clamped.y);
        if (outConsumed) *outConsumed = true;
        NotifyCanvas();
        return true;
    }

    const POINT clamped = ClampPointToRectLocal(canvasPt, crop);
    ScreenshotEditorSetDrawingAnnotation(m_editorState, true);
    ScreenshotEditorSetAnnotationStart(m_editorState, clamped.x, clamped.y);
    ScreenshotEditorSetAnnotationCurrent(m_editorState, clamped.x, clamped.y);
    m_freehandPoints.clear();
    if (ScreenshotEditorIsFreehandPathMode(m_editorState)) {
        m_freehandPoints.push_back(clamped);
    }
    ScreenshotEditorSyncPathPointCounts(
        m_editorState,
        static_cast<int>(m_freehandPoints.size()),
        static_cast<int>(m_brokenLinePoints.size()));
    if (outConsumed) *outConsumed = true;
    NotifyCanvas();
    return true;
}

bool AnnotationEditController::HandleLButtonDblClk(POINT canvasPt) {
    if (IsDrawingBrokenLine()) {
        CommitBrokenLinePath();
        NotifyCanvas();
        return true;
    }
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    const auto ordered = ScreenshotAnnotationDocumentProjectOrdered(m_document);
    const int hitIndex = ScreenshotAnnotationHitTestLocal(ordered, canvasPt, crop);
    if (hitIndex >= 0 && hitIndex < static_cast<int>(ordered.size())) {
        ScreenshotAnnotation hit = ordered[static_cast<size_t>(hitIndex)];
        if (hit.type == ScreenshotToolbarCommand::ToolText ||
            hit.type == ScreenshotToolbarCommand::ToolSpeechBubble) {
            CommitTextEdit(true);
            ScreenshotAnnotationSelectById(m_editorState, m_document, hit.id);
            LoadStyleFromSelection();
            const int caret = TextCaretIndexFromPoint(hit, canvasPt);
            BeginTextEditOnAnnotation(hit, caret, false);
            return true;
        }
    }
    return false;
}

bool AnnotationEditController::HandleMouseMove(POINT canvasPt, bool* outNeedsRedraw) {
    if (outNeedsRedraw) *outNeedsRedraw = false;
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    m_editorState.cropCurrentX = canvasPt.x;
    m_editorState.cropCurrentY = canvasPt.y;

    if (IsEditingText() && m_draggingTextSelection) {
        const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
        ScreenshotAnnotation editAnn;
        if (AnnotationEditSessionHasDraft(m_editSession) &&
            AnnotationEditSessionDraft(m_editSession).id == editingId) {
            editAnn = AnnotationEditSessionDraft(m_editSession);
            const int caret = TextCaretIndexFromPoint(editAnn, canvasPt);
            ScreenshotEditorSyncTextEditCaret(
                m_editorState, caret, ScreenshotEditorTextSelectionAnchor(m_editorState));
            if (outNeedsRedraw) *outNeedsRedraw = true;
            NotifyIme();
            NotifyCanvas();
            return true;
        }
    }

    if (ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
        const POINT clamped = ClampPointToRectLocal(canvasPt, crop);
        ScreenshotEditorSetAnnotationCurrent(m_editorState, clamped.x, clamped.y);
        if (outNeedsRedraw) *outNeedsRedraw = true;
        NotifyCanvas();
        return true;
    }

    if (m_autoMosaicCtrl.IsMarqueeDragging()) {
        if (m_autoMosaicCtrl.OnPointerMove(canvasPt, ScreenshotEditorIsAutoMosaicSync(m_editorState))) {
            if (outNeedsRedraw) *outNeedsRedraw = true;
            NotifyCanvas();
        }
        return true;
    }

    if (ScreenshotEditorIsMovingAnnotation(m_editorState) && AnnotationEditSessionHasDraft(m_editSession)) {
        auto& ann = AnnotationEditSessionDraft(m_editSession);
        const int dx = canvasPt.x - ScreenshotEditorAnnotationMoveAnchorX(m_editorState);
        const int dy = canvasPt.y - ScreenshotEditorAnnotationMoveAnchorY(m_editorState);
        AnnotationSnapshot snap = AnnotationEditSessionBefore(m_editSession);
        TranslateAnnotationSnapshot(snap, POINT{ dx, dy });
        ann = LegacyAnnotationFromSnapshot(snap, ann.id);
        if (outNeedsRedraw) *outNeedsRedraw = true;
        NotifyCanvas();
        return true;
    }

    if (ScreenshotEditorIsRotatingAnnotation(m_editorState) && AnnotationEditSessionHasDraft(m_editSession)) {
        auto& ann = AnnotationEditSessionDraft(m_editSession);
        const RECT rc = ann.type == ScreenshotToolbarCommand::ToolMagnifier
            ? NormalizeRectLocal({ ann.start.x, ann.start.y, ann.end.x, ann.end.y })
            : GetRectLikeAnnotationRectLocal(ann);
        const double currentMouseAngle = PointAngleDegreesLocal(ScreenshotAnnotationRectCenter(rc), canvasPt);
        ann.angle = NormalizeAngleDegreesLocal(
            ScreenshotEditorAnnotationOriginalAngle(m_editorState) +
            (currentMouseAngle - ScreenshotEditorAnnotationRotateStartMouseAngle(m_editorState)));
        if (outNeedsRedraw) *outNeedsRedraw = true;
        NotifyCanvas();
        return true;
    }

    if (ScreenshotEditorIsResizingAnnotation(m_editorState) && AnnotationEditSessionHasDraft(m_editSession)) {
        const POINT clamped = ClampPointToRectLocal(canvasPt, crop);
        auto& ann = AnnotationEditSessionDraft(m_editSession);
        const ScreenshotAnnotationHandle activeHandle = ScreenshotEditorActiveAnnotationHandle(m_editorState);

        if (ann.type == ScreenshotToolbarCommand::ToolArrow ||
            ann.type == ScreenshotToolbarCommand::ToolMeasure) {
            if (activeHandle == ScreenshotAnnotationHandle::StartPoint) {
                ann.start = clamped;
                ann.end = {
                    ScreenshotEditorAnnotationOriginalEndX(m_editorState),
                    ScreenshotEditorAnnotationOriginalEndY(m_editorState)
                };
            } else if (activeHandle == ScreenshotAnnotationHandle::EndPoint) {
                ann.start = {
                    ScreenshotEditorAnnotationOriginalStartX(m_editorState),
                    ScreenshotEditorAnnotationOriginalStartY(m_editorState)
                };
                ann.end = clamped;
            }
            if (!ann.points.empty()) {
                ann.points.front() = ann.start;
                if (ann.points.size() >= 2) ann.points.back() = ann.end;
            }
        } else if (ann.type == ScreenshotToolbarCommand::ToolBrokenLine) {
            const int ptIdx = ScreenshotEditorActiveAnnotationPointIndex(m_editorState);
            if (activeHandle == ScreenshotAnnotationHandle::BrokenLineVertexPoint &&
                ptIdx >= 0 && ptIdx < static_cast<int>(ann.points.size())) {
                ann.points[static_cast<size_t>(ptIdx)] = clamped;
                ann.start = ann.points.front();
                ann.end = ann.points.back();
            } else if (activeHandle == ScreenshotAnnotationHandle::StartPoint && !ann.points.empty()) {
                ann.points.front() = clamped;
            } else if (activeHandle == ScreenshotAnnotationHandle::EndPoint && ann.points.size() >= 2) {
                ann.points.back() = clamped;
            }
        } else if (ann.type == ScreenshotToolbarCommand::ToolSpeechBubble) {
            const RECT original = NormalizeRectLocal({
                ScreenshotEditorAnnotationOriginalStartX(m_editorState),
                ScreenshotEditorAnnotationOriginalStartY(m_editorState),
                ScreenshotEditorAnnotationOriginalEndX(m_editorState),
                ScreenshotEditorAnnotationOriginalEndY(m_editorState)
            });
            const AdjustAction action = AdjustActionFromScreenshotHandleLocal(activeHandle);
            POINT resizePt = clamped;
            if (!IsZeroAngleLocal(ScreenshotEditorAnnotationOriginalAngle(m_editorState))) {
                resizePt = UnrotatePointAroundCenterLocal(
                    clamped,
                    ScreenshotAnnotationRectCenter(original),
                    ScreenshotEditorAnnotationOriginalAngle(m_editorState));
            }
            const RECT resized = ApplyAdjustActionToRectLocal(
                original, action,
                GetResizeDragStartPointLocal(original, action, resizePt),
                resizePt, ScaleScreenshotSelectionMetricLocal(48));
            ann.start = { resized.left, resized.top };
            ann.end = { resized.right, resized.bottom };
        } else if (ann.type == ScreenshotToolbarCommand::ToolText) {
            const RECT original = NormalizeRectLocal({
                ScreenshotEditorAnnotationOriginalStartX(m_editorState),
                ScreenshotEditorAnnotationOriginalStartY(m_editorState),
                ScreenshotEditorAnnotationOriginalEndX(m_editorState),
                ScreenshotEditorAnnotationOriginalEndY(m_editorState)
            });
            const AdjustAction action = AdjustActionFromScreenshotHandleLocal(activeHandle);
            POINT resizePt = clamped;
            if (!IsZeroAngleLocal(ScreenshotEditorAnnotationOriginalAngle(m_editorState))) {
                resizePt = UnrotatePointAroundCenterLocal(
                    clamped,
                    ScreenshotAnnotationRectCenter(original),
                    ScreenshotEditorAnnotationOriginalAngle(m_editorState));
            }
            const RECT resized = ApplyAdjustActionToRectLocal(
                original, action,
                GetResizeDragStartPointLocal(original, action, resizePt),
                resizePt, ScaleScreenshotSelectionMetricLocal(24));
            const int origW = (std::max)(1, static_cast<int>(original.right - original.left));
            const int origH = (std::max)(1, static_cast<int>(original.bottom - original.top));
            const double scale = (std::max)(
                0.1,
                (std::min)(
                    static_cast<double>((std::max)(1, static_cast<int>(resized.right - resized.left))) / origW,
                    static_cast<double>((std::max)(1, static_cast<int>(resized.bottom - resized.top))) / origH));
            const double baseFont = ScreenshotEditorAnnotationOriginalTextFontSize(m_editorState) > 0.0
                ? ScreenshotEditorAnnotationOriginalTextFontSize(m_editorState)
                : TextAnnotationFontSizeFLocal(ann);
            const double newFont = (std::max)(baseFont * scale, 8.0);
            ann.textFontSizeF = newFont;
            ann.textFontSize = static_cast<int>(std::lround(newFont));
            if (activeHandle == ScreenshotAnnotationHandle::BottomLeft) {
                ann.start = { resized.right, original.top };
                ann.end = ann.start;
                const RECT nat = GetRectLikeAnnotationRectLocal(ann);
                ann.start = { resized.right - (nat.right - nat.left), original.top };
                ann.end = ann.start;
            } else {
                ann.start = { original.left, original.top };
                ann.end = ann.start;
            }
        } else if (ann.type == ScreenshotToolbarCommand::ToolMagnifier &&
                   activeHandle == ScreenshotAnnotationHandle::SourcePoint) {
            RECT origSrc = ScreenshotAnnotationNormalizeRect(
                { ScreenshotEditorAnnotationOriginalSourceStartX(m_editorState),
                  ScreenshotEditorAnnotationOriginalSourceStartY(m_editorState) },
                { ScreenshotEditorAnnotationOriginalSourceEndX(m_editorState),
                  ScreenshotEditorAnnotationOriginalSourceEndY(m_editorState) });
            if (origSrc.right <= origSrc.left || origSrc.bottom <= origSrc.top) {
                origSrc = ScreenshotMagnifierFallbackSourceRect(ann);
            }
            const int dx = clamped.x - ScreenshotEditorAnnotationMoveAnchorX(m_editorState);
            const int dy = clamped.y - ScreenshotEditorAnnotationMoveAnchorY(m_editorState);
            OffsetRect(&origSrc, dx, dy);
            ScreenshotMagnifierSetSourceRect(ann, origSrc);
            RECT movedRes = ScreenshotAnnotationNormalizeRect(
                { ScreenshotEditorAnnotationOriginalStartX(m_editorState),
                  ScreenshotEditorAnnotationOriginalStartY(m_editorState) },
                { ScreenshotEditorAnnotationOriginalEndX(m_editorState),
                  ScreenshotEditorAnnotationOriginalEndY(m_editorState) });
            OffsetRect(&movedRes, dx, dy);
            ScreenshotMagnifierSetResultRect(ann, movedRes);
        } else {
            const RECT original = NormalizeRectLocal({
                ScreenshotEditorAnnotationOriginalStartX(m_editorState),
                ScreenshotEditorAnnotationOriginalStartY(m_editorState),
                ScreenshotEditorAnnotationOriginalEndX(m_editorState),
                ScreenshotEditorAnnotationOriginalEndY(m_editorState)
            });
            const AdjustAction action = AdjustActionFromScreenshotHandleLocal(activeHandle);
            POINT adj = clamped;
            if (!IsZeroAngleLocal(ScreenshotEditorAnnotationOriginalAngle(m_editorState))) {
                adj = UnrotatePointAroundCenterLocal(
                    clamped,
                    ScreenshotAnnotationRectCenter(original),
                    ScreenshotEditorAnnotationOriginalAngle(m_editorState));
            }
            const RECT resized = ApplyAdjustActionToRectLocal(
                original, action,
                GetResizeDragStartPointLocal(original, action, adj),
                adj, kMinDragBox);
            ann.start = { resized.left, resized.top };
            ann.end = { resized.right, resized.bottom };
            if (ann.type == ScreenshotToolbarCommand::ToolMagnifier) {
                ScreenshotMagnifierSetResultRect(ann, resized);
            }
        }

        if (outNeedsRedraw) *outNeedsRedraw = true;
        NotifyCanvas();
        return true;
    }

    if (ScreenshotEditorIsDrawingAnnotation(m_editorState)) {
        const POINT clamped = ClampPointToRectLocal(canvasPt, crop);
        ScreenshotEditorSetAnnotationCurrent(m_editorState, clamped.x, clamped.y);
        if (ScreenshotEditorIsFreehandPathMode(m_editorState)) {
            if (m_freehandPoints.empty()) {
                m_freehandPoints.push_back(clamped);
            } else {
                const POINT last = m_freehandPoints.back();
                const int dx = clamped.x - last.x;
                const int dy = clamped.y - last.y;
                if (dx * dx + dy * dy >= 4) {
                    m_freehandPoints.push_back(clamped);
                }
            }
            ScreenshotEditorSyncPathPointCounts(
                m_editorState,
                static_cast<int>(m_freehandPoints.size()),
                static_cast<int>(m_brokenLinePoints.size()));
        }
        if (outNeedsRedraw) *outNeedsRedraw = true;
        NotifyCanvas();
        return true;
    }

    if (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
        m_autoMosaicCtrl.IsScanCompleted()) {
        if (m_autoMosaicCtrl.OnPointerMove(canvasPt, ScreenshotEditorIsAutoMosaicSync(m_editorState))) {
            if (outNeedsRedraw) *outNeedsRedraw = true;
            NotifyCanvas();
        }
        return true;
    }

    return false;
}

bool AnnotationEditController::HandleLButtonUp(POINT canvasPt) {
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (m_draggingTextSelection) {
        m_draggingTextSelection = false;
        return true;
    }
    if (ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
        return true;
    }

    if (m_autoMosaicCtrl.IsMarqueeDragging()) {
        bool docChanged = false;
        m_autoMosaicCtrl.OnLeftButtonUp(
            canvasPt,
            ScreenshotEditorIsAutoMosaicSync(m_editorState),
            m_document,
            m_history,
            m_editorState,
            docChanged);
        if (docChanged) {
            SyncHistoryFlags();
        }
        NotifyCanvas();
        NotifyState();
        return true;
    }

    if (ScreenshotEditorIsDrawingAnnotation(m_editorState)) {
        const POINT start = ClampPointToRectLocal(
            { ScreenshotEditorAnnotationStartX(m_editorState),
              ScreenshotEditorAnnotationStartY(m_editorState) },
            crop);
        const POINT end = ClampPointToRectLocal(canvasPt, crop);
        const int dx = end.x - start.x;
        const int dy = end.y - start.y;
        const ScreenshotToolbarCommand activeTool = ScreenshotEditorActiveTool(m_editorState);
        const bool isFreehand = ScreenshotEditorIsFreehandPathMode(m_editorState);
        if (isFreehand && m_freehandPoints.empty()) {
            m_freehandPoints.push_back(start);
        }

        bool created = false;
        std::wstring createdId;
        ScreenshotAnnotation createdAnn;
        if ((dx * dx + dy * dy) >= (kClickThreshold * kClickThreshold) ||
            (isFreehand && !m_freehandPoints.empty()) ||
            activeTool == ScreenshotToolbarCommand::ToolSpeechBubble ||
            activeTool == ScreenshotToolbarCommand::ToolSerial) {
            ScreenshotAnnotation ann;
            ann.type = activeTool;
            ann.start = start;
            ann.end = end;
            if (activeTool == ScreenshotToolbarCommand::ToolSpeechBubble &&
                (dx * dx + dy * dy) < (kClickThreshold * kClickThreshold)) {
                ann.end = {
                    (std::min)(crop.right, start.x + ScaleScreenshotSelectionMetricLocal(180)),
                    (std::min)(crop.bottom, start.y + ScaleScreenshotSelectionMetricLocal(64))
                };
            }
            if (activeTool == ScreenshotToolbarCommand::ToolSerial) {
                if ((dx * dx + dy * dy) < (kClickThreshold * kClickThreshold)) {
                    const int d = ScaleScreenshotSelectionMetricLocal(28);
                    ann.start = { start.x - d / 2, start.y - d / 2 };
                    ann.end = { ann.start.x + d, ann.start.y + d };
                }
                ann.serialNumber = m_editorState.effectStyle.serialCounter;
                m_editorState.effectStyle.serialCounter = ann.serialNumber + 1;
            }
            ann.text = (activeTool == ScreenshotToolbarCommand::ToolSpeechBubble) ? std::wstring() : L"Text";
            ann.filling = ScreenshotEditorIsFillingEnabled(m_editorState);
            ScreenshotAnnotationApplyActiveColor(ann, m_editorState);
            ScreenshotAnnotationApplyTextStyle(ann, m_editorState);
            ann.markerBlendMode = ScreenshotEditorMarkerBlendMode(m_editorState);
            const auto& modes = ScreenshotEditorToolModesOf(m_editorState);
            ann.lineStyle = modes.lineStyle;
            ann.arrowShape = activeTool == ScreenshotToolbarCommand::ToolArrow ? modes.arrowShape : 1;
            ann.penWidth = ScreenshotEditorPenWidthForTool(m_editorState, activeTool);
            if (activeTool == ScreenshotToolbarCommand::ToolGeometry) {
                ann.roundedRadius = ScreenshotEditorGeometryRoundedRadius(m_editorState);
                ann.ellipse = modes.geometryEllipse;
            } else if (activeTool == ScreenshotToolbarCommand::ToolHighLight) {
                ann.ellipse = modes.geometryEllipse;
                ScreenshotAnnotationApplyHighLightStyle(ann, m_editorState);
            } else if (activeTool == ScreenshotToolbarCommand::ToolArrow ||
                       activeTool == ScreenshotToolbarCommand::ToolMeasure) {
                ann.points = { ann.start, ann.end };
            } else if (activeTool == ScreenshotToolbarCommand::ToolPencil) {
                ann.points = m_freehandPoints;
            } else if (activeTool == ScreenshotToolbarCommand::ToolMarker) {
                ann.pathMode = modes.markerPencilMode ? 1 : 2;
                if (ann.pathMode == 1) ann.points = m_freehandPoints;
            } else if (activeTool == ScreenshotToolbarCommand::ToolMosaic ||
                       activeTool == ScreenshotToolbarCommand::ToolAutoMosaic) {
                ann.pathMode = (activeTool == ScreenshotToolbarCommand::ToolMosaic && modes.mosaicPencilMode) ? 1 : 2;
                ann.mosaicMode = (std::min)((std::max)(ScreenshotEditorMosaicMode(m_editorState), 0), 2);
                ann.mosaicBlurStrength = ScreenshotEditorBlurStrength(m_editorState);
                ann.mosaicSolidColor = static_cast<COLORREF>(ScreenshotEditorMosaicSolidColor(m_editorState));
                if (ann.pathMode == 1) ann.points = m_freehandPoints;
            } else if (activeTool == ScreenshotToolbarCommand::ToolEraser) {
                ann.pathMode = modes.eraserPencilMode ? 1 : 2;
                if (ann.pathMode == 1) ann.points = m_freehandPoints;
            } else if (activeTool == ScreenshotToolbarCommand::ToolMagnifier) {
                ScreenshotAnnotationApplyMagnifierStyle(ann, m_editorState);
                ScreenshotMagnifierSetResultRect(ann, NormalizeRectLocal({ ann.start.x, ann.start.y, ann.end.x, ann.end.y }));
                ScreenshotMagnifierSetSourceRect(ann, ScreenshotMagnifierFallbackSourceRect(ann));
            }

            EnsureLegacyAnnotationId(ann);
            ScreenshotAnnotationDocumentCreate(m_document, ann, m_editorState);
            AnnotationSnapshot snap;
            ScreenshotAnnotationDocumentCommitCreateSnapshot(m_document, ann, -1, snap);
            m_history.pushCreate(ann.id, snap);
            created = true;
            createdId = ann.id;
            createdAnn = ann;
        }

        ScreenshotEditorSetDrawingAnnotation(m_editorState, false);
        m_freehandPoints.clear();
        ScreenshotEditorSyncPathPointCounts(
            m_editorState, 0, static_cast<int>(m_brokenLinePoints.size()));
        SyncHistoryFlags();
        if (created && createdAnn.type == ScreenshotToolbarCommand::ToolSpeechBubble) {
            BeginTextEditOnAnnotation(createdAnn, 0, false);
        } else {
            NotifyCanvas();
            NotifyState();
        }
        return true;
    }

    auto commitLiveDrag = [&]() {
        if (!AnnotationEditSessionHasBeforeFor(m_editSession, ScreenshotEditorSelectedAnnotationId(m_editorState))) {
            AnnotationEditSessionClear(m_editSession);
            return;
        }
        ScreenshotAnnotation ann;
        if (AnnotationEditSessionHasDraft(m_editSession)) {
            ann = AnnotationEditSessionDraft(m_editSession);
        } else if (!ScreenshotAnnotationDocumentTryLegacyById(
                       m_document, m_editSession.activeId, ann)) {
            AnnotationEditSessionClear(m_editSession);
            return;
        }
        AnnotationSnapshot afterSnap;
        ScreenshotAnnotationDocumentCommitModify(
            m_document, ann, -1, ScreenshotEditorSelectedAnnotationId(m_editorState), afterSnap);
        m_history.pushModify(ann.id, AnnotationEditSessionBefore(m_editSession), afterSnap);
        AnnotationEditSessionClear(m_editSession);
        SyncHistoryFlags();
    };

    if (ScreenshotEditorIsMovingAnnotation(m_editorState)) {
        ScreenshotEditorSetMovingAnnotation(m_editorState, false);
        commitLiveDrag();
        ScreenshotEditorSyncActiveAnnotationHandle(m_editorState, ScreenshotAnnotationHandle::None, -1);
        NotifyCanvas();
        NotifyState();
        return true;
    }
    if (ScreenshotEditorIsRotatingAnnotation(m_editorState)) {
        ScreenshotEditorSetRotatingAnnotation(m_editorState, false);
        commitLiveDrag();
        ScreenshotEditorSyncActiveAnnotationHandle(m_editorState, ScreenshotAnnotationHandle::None, -1);
        NotifyCanvas();
        NotifyState();
        return true;
    }
    if (ScreenshotEditorIsResizingAnnotation(m_editorState)) {
        ScreenshotEditorSetResizingAnnotation(m_editorState, false);
        commitLiveDrag();
        ScreenshotEditorSyncActiveAnnotationHandle(m_editorState, ScreenshotAnnotationHandle::None, -1);
        NotifyCanvas();
        NotifyState();
        return true;
    }

    return false;
}

bool AnnotationEditController::HandleRButtonUp(POINT /*canvasPt*/) {
    if (ScreenshotEditorIsDrawingBrokenLinePath(m_editorState)) {
        CommitBrokenLinePath();
        NotifyCanvas();
        return true;
    }
    return false;
}

bool AnnotationEditController::HandleKeyDown(WPARAM vk, bool ctrl, bool shift, bool /*alt*/) {
    if (IsEditingText()) {
        const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
        if (!AnnotationEditSessionHasDraft(m_editSession) ||
            AnnotationEditSessionDraft(m_editSession).id != editingId) {
            return false;
        }
        auto& ann = AnnotationEditSessionDraft(m_editSession);
        std::wstring& text = ann.text;
        const int len = static_cast<int>(text.size());
        int caret = (std::clamp)(ScreenshotEditorTextCaretIndex(m_editorState), 0, len);
        int anchor = ScreenshotEditorTextSelectionAnchor(m_editorState);

        auto clearSel = [&]() {
            ScreenshotEditorSyncTextEditCaret(m_editorState, caret, -1);
        };
        auto eraseSelection = [&]() -> bool {
            int s0 = 0, s1 = 0;
            if (!ScreenshotTextSelectionRangeLocal(anchor, caret, static_cast<int>(text.size()), s0, s1)) {
                return false;
            }
            text.erase(static_cast<size_t>(s0), static_cast<size_t>(s1 - s0));
            caret = s0;
            anchor = -1;
            ScreenshotEditorSyncTextEditCaret(m_editorState, caret, anchor);
            return true;
        };

        if (ctrl && (vk == 'A' || vk == 'a')) {
            ScreenshotEditorSyncTextEditCaret(m_editorState, len, 0);
            NotifyIme();
            NotifyCanvas();
            return true;
        }
        if (ctrl && (vk == 'C' || vk == 'c' || vk == 'X' || vk == 'x')) {
            int s0 = 0, s1 = 0;
            if (ScreenshotTextSelectionRangeLocal(anchor, caret, len, s0, s1)) {
                HWND host = m_callbacks.getHostHwnd ? m_callbacks.getHostHwnd() : nullptr;
                Screenshot::CopyTextToClipboard(host, text.substr(static_cast<size_t>(s0), static_cast<size_t>(s1 - s0)));
                if (vk == 'X' || vk == 'x') {
                    eraseSelection();
                    NotifyIme();
                    NotifyCanvas();
                }
            }
            return true;
        }
        if (ctrl && (vk == 'V' || vk == 'v')) {
            HWND host = m_callbacks.getHostHwnd ? m_callbacks.getHostHwnd() : nullptr;
            const std::wstring clip = ReadUnicodeTextFromClipboardLocal(host);
            if (!clip.empty()) {
                eraseSelection();
                caret = (std::clamp)(ScreenshotEditorTextCaretIndex(m_editorState), 0, static_cast<int>(text.size()));
                text.insert(static_cast<size_t>(caret), clip);
                caret += static_cast<int>(clip.size());
                ScreenshotEditorSyncTextEditCaret(m_editorState, caret, -1);
                NotifyIme();
                NotifyCanvas();
            }
            return true;
        }

        switch (vk) {
        case VK_ESCAPE:
            CommitTextEdit(true);
            NotifyCanvas();
            return true;
        case VK_RETURN:
            if (shift) {
                HandleChar(L'\n');
            } else {
                CommitTextEdit(true);
                NotifyCanvas();
            }
            return true;
        case VK_LEFT:
            caret = (std::max)(0, caret - 1);
            anchor = shift ? (anchor >= 0 ? anchor : ScreenshotEditorTextCaretIndex(m_editorState)) : -1;
            ScreenshotEditorSyncTextEditCaret(m_editorState, caret, anchor);
            NotifyIme();
            NotifyCanvas();
            return true;
        case VK_RIGHT:
            caret = (std::min)(len, caret + 1);
            anchor = shift ? (anchor >= 0 ? anchor : ScreenshotEditorTextCaretIndex(m_editorState)) : -1;
            ScreenshotEditorSyncTextEditCaret(m_editorState, caret, anchor);
            NotifyIme();
            NotifyCanvas();
            return true;
        case VK_HOME:
            anchor = shift ? (anchor >= 0 ? anchor : ScreenshotEditorTextCaretIndex(m_editorState)) : -1;
            ScreenshotEditorSyncTextEditCaret(m_editorState, 0, anchor);
            NotifyIme();
            NotifyCanvas();
            return true;
        case VK_END:
            anchor = shift ? (anchor >= 0 ? anchor : ScreenshotEditorTextCaretIndex(m_editorState)) : -1;
            ScreenshotEditorSyncTextEditCaret(m_editorState, len, anchor);
            NotifyIme();
            NotifyCanvas();
            return true;
        case VK_BACK:
            if (!eraseSelection() && caret > 0) {
                text.erase(text.begin() + (caret - 1));
                --caret;
                clearSel();
            }
            NotifyIme();
            NotifyCanvas();
            return true;
        case VK_DELETE:
            if (!eraseSelection() && caret < static_cast<int>(text.size())) {
                text.erase(text.begin() + caret);
                clearSel();
            }
            NotifyIme();
            NotifyCanvas();
            return true;
        default:
            return false;
        }
    }

    if (ctrl && (vk == 'Z' || vk == 'z')) {
        if (shift) return Redo();
        return Undo();
    }
    if (ctrl && (vk == 'Y' || vk == 'y')) {
        return Redo();
    }
    if (vk == VK_DELETE || vk == VK_BACK) {
        return DeleteSelectedAnnotation();
    }
    if (vk == VK_TAB && !ctrl) {
        if (ScreenshotCycleActiveToolOption(m_editorState)) {
            ApplyActiveStyleToSelection();
            NotifyCanvas();
            NotifyState();
            return true;
        }
    }
    if (vk == VK_ESCAPE) {
        if (IsDrawingBrokenLine()) {
            CommitBrokenLinePath();
            NotifyCanvas();
            return true;
        }
        if (ScreenshotIsDrawingToolCommand(ScreenshotEditorActiveTool(m_editorState))) {
            ScreenshotEditorSelectToolWithHistory(
                m_editorState, ScreenshotToolbarCommand::Confirm, m_history.canUndo(), m_history.canRedo());
            ScreenshotEditorCloseAllToolbarPanels(m_editorState);
            ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
            NotifyCanvas();
            NotifyState();
            return true;
        }
        if (ScreenshotEditorHasSelection(m_editorState)) {
            ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
            NotifyCanvas();
            NotifyState();
            return true;
        }
    }
    return false;
}

bool AnnotationEditController::HandleChar(WPARAM ch) {
    if (!IsEditingText()) return false;
    const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
    if (!AnnotationEditSessionHasDraft(m_editSession) ||
        AnnotationEditSessionDraft(m_editSession).id != editingId) {
        return false;
    }
    auto& text = AnnotationEditSessionDraft(m_editSession).text;
    int caret = (std::clamp)(ScreenshotEditorTextCaretIndex(m_editorState), 0, static_cast<int>(text.size()));
    int anchor = ScreenshotEditorTextSelectionAnchor(m_editorState);

    auto removeSelection = [&]() -> bool {
        int s0 = 0, s1 = 0;
        if (!ScreenshotTextSelectionRangeLocal(anchor, caret, static_cast<int>(text.size()), s0, s1)) {
            return false;
        }
        text.erase(static_cast<size_t>(s0), static_cast<size_t>(s1 - s0));
        caret = s0;
        anchor = -1;
        ScreenshotEditorSyncTextEditCaret(m_editorState, caret, anchor);
        return true;
    };

    const wchar_t wc = static_cast<wchar_t>(ch);
    if (wc == L'\b') {
        if (!removeSelection() && caret > 0) {
            text.erase(text.begin() + (caret - 1));
            --caret;
        }
        ScreenshotEditorSyncTextEditCaret(m_editorState, caret, -1);
        NotifyIme();
        NotifyCanvas();
        return true;
    }
    if (wc == L'\r' || wc == L'\n') {
        if ((GetKeyState(VK_SHIFT) & 0x8000) == 0) {
            return true; // Enter without Shift handled by KeyDown commit
        }
        removeSelection();
        text.insert(text.begin() + caret, L'\n');
        ++caret;
        ScreenshotEditorSyncTextEditCaret(m_editorState, caret, -1);
        NotifyIme();
        NotifyCanvas();
        return true;
    }
    if (wc >= 0x20) {
        removeSelection();
        text.insert(text.begin() + caret, wc);
        ++caret;
        ScreenshotEditorSyncTextEditCaret(m_editorState, caret, -1);
        NotifyIme();
        NotifyCanvas();
        return true;
    }
    return false;
}

LPCWSTR AnnotationEditController::ResolveCursorForPoint(POINT canvasPt) const {
    if (IsEditingText()) {
        ScreenshotAnnotation editAnn;
        const std::wstring editingId = ScreenshotEditorTextEditingId(m_editorState);
        if (ScreenshotAnnotationDocumentResolveLiveAnn(
                m_document,
                editingId,
                AnnotationEditSessionHasDraft(m_editSession) ? &AnnotationEditSessionDraft(m_editSession) : nullptr,
                editAnn)) {
            if (IsPointInRotatedGeometryBodyLocal(editAnn, canvasPt, 0)) {
                return IDC_IBEAM;
            }
        }
    }

    const std::wstring selId = ScreenshotEditorSelectedAnnotationId(m_editorState);
    if (!selId.empty()) {
        ScreenshotAnnotation selAnn;
        if (ScreenshotAnnotationDocumentResolveLiveAnn(
                m_document,
                selId,
                AnnotationEditSessionHasDraft(m_editSession) ? &AnnotationEditSessionDraft(m_editSession) : nullptr,
                selAnn)) {
            const auto intent = ScreenshotAnnotationHitTestSelectedIntentLocal(
                selAnn, canvasPt, ScreenshotEditorToolStyleOf(m_editorState).geometryPenWidth);
            if (intent.rotateOuter ||
                ((selAnn.type == ScreenshotToolbarCommand::ToolText ||
                  selAnn.type == ScreenshotToolbarCommand::ToolSpeechBubble) &&
                 intent.handle == ScreenshotAnnotationHandle::TopLeft)) {
                return IDC_SIZEALL;
            }
            if ((selAnn.type == ScreenshotToolbarCommand::ToolText ||
                 selAnn.type == ScreenshotToolbarCommand::ToolSpeechBubble) &&
                intent.handle == ScreenshotAnnotationHandle::TopRight) {
                return IDC_HAND;
            }
            if (intent.handle != ScreenshotAnnotationHandle::None) {
                const AdjustAction action = AdjustActionFromScreenshotHandleLocal(intent.handle);
                return action != AdjustAction::None ? CursorFromAdjustActionLocal(action) : IDC_SIZEALL;
            }
        }
    }

    if (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
        !m_autoMosaicCtrl.HoveredIndices().empty()) {
        return IDC_HAND;
    }

    const auto ordered = ScreenshotAnnotationDocumentProjectOrdered(m_document);
    if (ScreenshotAnnotationHitTestLocal(ordered, canvasPt, ScreenshotEditorCropRect(m_editorState)) >= 0) {
        return IDC_SIZEALL;
    }
    if (ScreenshotIsDrawingToolCommand(ScreenshotEditorActiveTool(m_editorState))) {
        return IDC_CROSS;
    }
    return IDC_ARROW;
}

void AnnotationEditController::DeliverAutoMosaicResult(
    uint64_t generation,
    const AutoRedactOverlayResult& result) {
    if (result.cancelled) {
        if (m_autoMosaicCtrl.CancelInFlightIfGeneration(generation, result.sourceRect)) {
            const bool hadPending = m_pendingExportCommand.has_value() && m_pendingExportGen == generation;
            m_pendingExportCommand.reset();
            m_pendingExportGen = 0;
            NotifyCanvas();
            NotifyState();
            if (hadPending && m_callbacks.onShowToast) {
                m_callbacks.onShowToast(S::IsChinese()
                    ? L"\u81EA\u52A8\u8131\u654F\u5DF2\u53D6\u6D88"
                    : L"Auto redact cancelled");
            }
        }
        return;
    }

    const RECT scannedRect = m_autoMosaicCtrl.ScannedSourceRect();
    if (m_pendingExportCommand.has_value() &&
        m_pendingExportGen == generation &&
        m_autoMosaicCtrl.Generation() == generation &&
        m_autoMosaicCtrl.IsScanInProgress() &&
        EqualRect(&scannedRect, &result.sourceRect)) {
        const ScreenshotToolbarCommand pendingCmd = *m_pendingExportCommand;
        m_pendingExportCommand.reset();
        m_pendingExportGen = 0;
        m_autoMosaicCtrl.DeliverResult(generation, result, m_document, m_history, m_editorState);
        SyncHistoryFlags();
        NotifyCanvas();
        NotifyState();
        if (!result.textScanCompleted) {
            if (m_callbacks.onShowToast) {
                m_callbacks.onShowToast(AutoMosaicSessionController::IncompleteTextScanMessage());
            }
            return;
        }
        RunOutputCommand(pendingCmd);
        return;
    }

    size_t enabledCount = 0;
    if (m_autoMosaicCtrl.QueueOrDeliverResult(
            generation, result, m_document, m_history, m_editorState, enabledCount)) {
        SyncHistoryFlags();
        NotifyCanvas();
        NotifyState();
    }
    (void)enabledCount;
}

void AnnotationEditController::FlushPendingAutoMosaicResult() {
    size_t enabledCount = 0;
    if (m_autoMosaicCtrl.FlushPendingResult(m_document, m_history, m_editorState, enabledCount)) {
        SyncHistoryFlags();
        NotifyCanvas();
        NotifyState();
    }
    (void)enabledCount;
}

void AnnotationEditController::CancelAutoMosaicScan() {
    m_pendingExportCommand.reset();
    m_pendingExportGen = 0;
    const bool wasScanning = m_autoMosaicCtrl.IsScanInProgress();
    m_autoMosaicCtrl.CancelInFlight();
    if (wasScanning && m_callbacks.onCancelAutoMosaicScan) {
        m_callbacks.onCancelAutoMosaicScan();
    }
}

bool AnnotationEditController::PrepareAutoMosaicExport(ScreenshotToolbarCommand command, HWND owner) {
    FlushPendingAutoMosaicResult();
    if (!m_autoMosaicCtrl.IsScanInProgress()) {
        return m_autoMosaicCtrl.ConfirmOutput(owner);
    }
    m_pendingExportCommand = command;
    m_pendingExportGen = m_autoMosaicCtrl.Generation();
    if (m_callbacks.onShowToast) {
        m_callbacks.onShowToast(S::IsChinese()
            ? L"\u6B63\u5728\u7B49\u5F85\u81EA\u52A8\u8131\u654F\u626B\u63CF\u5B8C\u6210..."
            : L"Waiting for auto-redact scan to finish...");
    }
    return false;
}

void AnnotationEditController::RunOutputCommand(ScreenshotToolbarCommand command) {
    if (command == ScreenshotToolbarCommand::Copy && m_callbacks.onRequestCopy) {
        m_callbacks.onRequestCopy();
    } else if (command == ScreenshotToolbarCommand::Save && m_callbacks.onRequestSave) {
        m_callbacks.onRequestSave();
    } else if (command == ScreenshotToolbarCommand::InPlaceOcr && m_callbacks.onRequestInPlaceOcr) {
        m_callbacks.onRequestInPlaceOcr();
    }
}

bool AnnotationEditController::RequestAutoMosaicScan(bool forceRescan) {
    const RECT crop = ScreenshotEditorCropRect(m_editorState);
    if (crop.right - crop.left <= 0 || crop.bottom - crop.top <= 0) return false;
    if (!forceRescan && !m_autoMosaicCtrl.NeedsScanForRect(crop)) {
        return true;
    }
    if (!m_callbacks.onRequestAutoMosaicScan) {
        return false;
    }
    m_pendingExportCommand.reset();
    m_pendingExportGen = 0;
    const int scanDpi = m_callbacks.getHostHwnd && m_callbacks.getHostHwnd()
        ? static_cast<int>(GetDpiForWindow(m_callbacks.getHostHwnd()))
        : 96;
    const uint64_t gen = m_autoMosaicCtrl.BeginScan(crop, scanDpi);
    const int mosaicMode = (std::min)((std::max)(ScreenshotEditorMosaicMode(m_editorState), 0), 2);
    if (!m_callbacks.onRequestAutoMosaicScan(gen, crop, false, mosaicMode)) {
        m_autoMosaicCtrl.CancelInFlight();
        NotifyState();
        return false;
    }
    NotifyCanvas();
    NotifyState();
    return true;
}

bool AnnotationEditController::TickAutoMosaicScanAnimation() {
    bool committed = false;
    size_t created = 0;
    const bool stillScanning = m_autoMosaicCtrl.TickScanAnimationAndCommit(
        m_document, m_history, m_editorState, committed, created);
    if (committed) {
        m_pendingExportCommand.reset();
        m_pendingExportGen = 0;
        SyncHistoryFlags();
        NotifyCanvas();
        NotifyState();
        return false;
    }
    return stillScanning;
}

bool AnnotationEditController::IsAutoMosaicTracking() const {
    return m_autoMosaicCtrl.IsMarqueeDragging() ||
        (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
         m_autoMosaicCtrl.IsScanCompleted());
}

void AnnotationEditController::RenderAutoMosaicScanOverlay(
    DWORD* pixels,
    int bitmapWidth,
    int bitmapHeight,
    const RECT& targetRect,
    int dpi,
    bool zh) const {
    m_autoMosaicCtrl.RenderScanOverlayToSurface(
        pixels, bitmapWidth, bitmapHeight, targetRect, dpi, zh);
}

bool AnnotationEditController::ApplyToolbarCommand(
    ScreenshotToolbarCommand command,
    HWND dialogOwner,
    POINT screenAnchor) {
    if (command == ScreenshotToolbarCommand::Copy || command == ScreenshotToolbarCommand::Save ||
        command == ScreenshotToolbarCommand::InPlaceOcr) {
        CommitAllActiveEdits();
        if (PrepareAutoMosaicExport(command, dialogOwner)) RunOutputCommand(command);
        return true;
    }
    if (command == ScreenshotToolbarCommand::Cancel) {
        CommitAllActiveEdits();
        CancelAutoMosaicScan();
        if (m_callbacks.onRequestExitEdit) m_callbacks.onRequestExitEdit();
        return true;
    }
    if (command == ScreenshotToolbarCommand::Undo) return Undo();
    if (command == ScreenshotToolbarCommand::Redo) return Redo();

    if (command == ScreenshotToolbarCommand::ConfigClearAllMarks) {
        const auto clearRes = ScreenshotApplyToolbarClearAllMarksMutation(
            m_editorState, m_document, m_history, command);
        if (clearRes.handled) {
            m_autoMosaicCtrl.ReconcileWithDocument(m_document);
            SyncHistoryFlags();
            NotifyCanvas();
            NotifyState();
            return true;
        }
    }

    if (command == ScreenshotToolbarCommand::ConfigAutoMosaicRun) {
        CommitAllActiveEdits();
        if (!ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic)) {
            ScreenshotApplyToolbarToolSession(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic,
                m_history.canUndo(), m_history.canRedo());
        }
        RequestAutoMosaicScan(true);
        return true;
    }

    const auto wmPlan = ScreenshotPlanToolbarWatermarkContentMutation(m_editorState, m_document, command);
    if (wmPlan.handled) {
        if (wmPlan.requiresWatermarkEnsure) {
            EnsureWatermarkAnnotationSelected(true);
        }
        std::wstring text = wmPlan.initialText;
        const bool accepted = ShowWatermarkContentDialog(dialogOwner, screenAnchor, text);
        const auto wmRes = ScreenshotApplyToolbarWatermarkContentMutation(
            m_editorState, m_document, m_history, wmPlan, accepted, text);
        if (wmRes.handled) {
            if (wmRes.completeEnsuredWatermark) {
                ScreenshotCompleteEnsuredToolbarWatermarkContent(m_editorState, m_document, text);
            }
            SyncHistoryFlags();
            NotifyCanvas();
            NotifyState();
        }
        return true;
    }

    const auto colorDialogPlan = ScreenshotPrepareToolbarColorPaletteDialog(m_editorState, command);
    if (colorDialogPlan.handled) {
        COLORREF picked = colorDialogPlan.initialColor;
        int alpha = colorDialogPlan.initialAlpha;
        int mode = colorDialogPlan.initialMode;
        const bool accepted = ShowScreenshotColorPickerDialog(dialogOwner, picked, alpha, mode);
        const auto colorRes = ScreenshotApplyToolbarColorPaletteDialogResult(
            m_editorState, colorDialogPlan, accepted, picked, alpha, mode);
        if (colorRes.handled) {
            for (int i = 0; i < colorRes.activeStyleApplyCount; ++i) {
                ApplyActiveStyleToSelection();
            }
            NotifyCanvas();
            NotifyState();
        }
        return true;
    }

    const auto pickerClose = ScreenshotApplyToolbarColorPickerClose(m_editorState, command);
    if (pickerClose.handled) {
        for (int i = 0; i < pickerClose.activeStyleApplyCount; ++i) {
            ApplyActiveStyleToSelection();
        }
        NotifyCanvas();
        NotifyState();
        return true;
    }

    const int presetIdx = ScreenshotCommandColorIndex(command);
    if (presetIdx >= 0) {
        const auto presetRes = ScreenshotApplyToolbarPresetColor(m_editorState, presetIdx);
        for (int i = 0; i < presetRes.activeStyleApplyCount; ++i) {
            ApplyActiveStyleToSelection();
        }
        ScreenshotCompleteToolbarPresetTextDraftColor(
            m_editorState, m_document, m_editSession, presetRes.deferredTextDraftColorIndex);
        NotifyCanvas();
        NotifyState();
        return true;
    }

    const auto textStyleRes = ScreenshotApplyToolbarTextStyleMutation(
        m_editorState, m_document, m_editSession, command);
    if (textStyleRes.handled) {
        for (int i = 0; i < textStyleRes.activeStyleApplyCount; ++i) {
            ApplyActiveStyleToSelection();
        }
        NotifyCanvas();
        NotifyState();
        return true;
    }

    const auto nonTextRes = ScreenshotApplyToolbarNonTextConfigMutation(m_editorState, command);
    if (nonTextRes.handled) {
        for (int i = 0; i < nonTextRes.activeStyleApplyCount; ++i) {
            ApplyActiveStyleToSelection();
        }
        NotifyCanvas();
        NotifyState();
        return true;
    }

    if (ScreenshotCommandIsConfigControl(command)) {
        ScreenshotEditorCloseAllToolbarPanels(m_editorState);
        NotifyState();
        return true;
    }

    if (ScreenshotToolbarIsPrimaryToolGroupOpen(command) || ScreenshotIsDrawingToolCommand(command)) {
        CommitAllActiveEdits();
        const auto action = ScreenshotApplyToolbarToolSession(
            m_editorState, command, m_history.canUndo(), m_history.canRedo());
        if (action == ScreenshotToolbarToolSessionAction::ToolDeactivated) {
            ScreenshotAnnotationSelectById(m_editorState, m_document, L"");
        } else if (action == ScreenshotToolbarToolSessionAction::WatermarkActivated) {
            EnsureWatermarkAnnotationSelected(true);
        }
        if (ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
            m_autoMosaicCtrl.NeedsScanForRect(ScreenshotEditorCropRect(m_editorState))) {
            RequestAutoMosaicScan(false);
        } else if (m_autoMosaicCtrl.IsScanInProgress() &&
                   (!ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) ||
                    action == ScreenshotToolbarToolSessionAction::ToolDeactivated)) {
            CancelAutoMosaicScan();
        }
        NotifyCanvas();
        NotifyState();
        return true;
    }

    return false;
}

bool AnnotationEditController::ApplySliderDrag(
    ScreenshotToolbarCommand command,
    POINT point,
    const RECT& trackRect) {
    const auto res = ScreenshotApplyToolbarSliderMutation(m_editorState, command, point, trackRect);
    if (res == ScreenshotToolbarSliderMutationResult::NotHandled) return false;
    if (res == ScreenshotToolbarSliderMutationResult::HandledStyleApply) {
        ApplyActiveStyleToSelection();
        NotifyCanvas();
    }
    NotifyState();
    return true;
}

bool AnnotationEditController::ApplyColorPickerDrag(
    ScreenshotToolbarCommand command,
    POINT point,
    const RECT& pickerRect) {
    const auto res = ScreenshotApplyToolbarColorPickerDrag(m_editorState, command, point, pickerRect);
    if (!res.handled) return false;
    for (int i = 0; i < res.activeStyleApplyCount; ++i) {
        ApplyActiveStyleToSelection();
    }
    NotifyCanvas();
    NotifyState();
    return true;
}

void AnnotationEditController::EndSliderOrColorDrag() {
    ScreenshotEditorSyncSliderDrag(m_editorState, false, ScreenshotToolbarCommand::Confirm, 0, 0, 0, 0);
    ScreenshotEditorSyncColorPickerDrag(m_editorState, false, ScreenshotToolbarCommand::Confirm, 0, 0, 0, 0);
}

bool AnnotationEditController::RenderComposite(
    DWORD* destPixels,
    int width,
    int height,
    const DWORD* cleanBasePixels,
    bool includeSelectionOverlay,
    int renderDpi,
    POINT pointerCanvas,
    bool includeAutoMosaicScanOverlay) const {
    if (!ScreenshotRenderAnnotationCompositeSurface(
            destPixels,
            width,
            height,
            cleanBasePixels,
            m_editorState,
            m_document,
            m_editSession,
            m_freehandPoints,
            m_brokenLinePoints,
            includeSelectionOverlay,
            renderDpi,
            pointerCanvas,
            m_mosaicGridOrigin)) {
        return false;
    }

    if (includeSelectionOverlay &&
        destPixels && width > 0 && height > 0 &&
        ScreenshotEditorIsActiveTool(m_editorState, ScreenshotToolbarCommand::ToolAutoMosaic) &&
        (m_autoMosaicCtrl.IsScanCompleted() || (includeAutoMosaicScanOverlay && m_autoMosaicCtrl.IsScanInProgress()))) {
        m_autoMosaicCtrl.RenderOverlayToPixels(
            destPixels,
            width,
            height,
            POINT{ 0, 0 },
            renderDpi,
            S::IsChinese(),
            true,
            true);
    }
    return true;
}

AnnotationRenderSnapshot AnnotationEditController::CaptureRenderSnapshot() const {
    return {m_editorState, m_document.clone(), m_editSession, m_freehandPoints, m_brokenLinePoints, m_mosaicGridOrigin};
}

bool AnnotationRenderSnapshot::HasContent() const {
    return !document.empty() || AnnotationEditSessionHasDraft(edit) ||
        ScreenshotEditorIsDrawingAnnotation(state) || ScreenshotEditorIsDrawingBrokenLinePath(state);
}

bool AnnotationRenderSnapshot::NeedsDesktop() const {
    const auto samplesDesktop = [](ScreenshotToolbarCommand tool) {
        return tool == ScreenshotToolbarCommand::ToolMosaic || tool == ScreenshotToolbarCommand::ToolAutoMosaic ||
            tool == ScreenshotToolbarCommand::ToolMagnifier || tool == ScreenshotToolbarCommand::ToolHighLight;
    };
    bool needsDesktop = samplesDesktop(ScreenshotEditorActiveTool(state));
    if (!needsDesktop) {
        document.forEach([&](const ScreenshotAnnotationItem& item) {
            needsDesktop |= samplesDesktop(ScreenshotAnnotationDocumentItemToolCommand(item));
        });
    }
    return needsDesktop;
}

bool AnnotationRenderSnapshot::Render(DWORD* output, int width, int height, const DWORD* base) const {
    return ScreenshotRenderAnnotationCompositeSurface(output, width, height, base, state, document, edit,
        freehand, brokenLine, false, 96, {}, mosaicGridOrigin, true);
}
