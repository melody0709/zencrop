#include "screenshot/ScreenshotAnnotationGeometry.h"
#include "screenshot/ScreenshotAnnotationHelpers.h"
#include "screenshot/ScreenshotImageUtils.h"
#include "screenshot/ScreenshotPixelUtils.h"
#include "screenshot/annotation/AnnotationEditSession.h"
#include "screenshot/annotation/AnnotationLegacyDocument.h"
#include "screenshot/editor/ScreenshotActiveColor.h"
#include "screenshot/editor/ScreenshotEditorState.h"
#include "screenshot/editor/ScreenshotEditorStyle.h"
#include "screenshot/render/AnnotationRenderContext.h"
#include "screenshot/render/AnnotationContentRenderer.h"
#include "screenshot/render/AnnotationSelectionRenderer.h"

#include <algorithm>
#include <cstring>
#include <gdiplus.h>
#include <vector>
#include <windows.h>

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
    POINT pointerCanvas) {
    if (!destPixels || !cleanBasePixels || width <= 0 || height <= 0) return false;
    const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);

    if (document.empty() &&
        !ScreenshotEditorIsDrawingAnnotation(editorState) &&
        !ScreenshotEditorIsDrawingBrokenLinePath(editorState) &&
        !(includeSelectionOverlay && ScreenshotEditorHasSelection(editorState))) {
        std::memcpy(destPixels, cleanBasePixels, pixelCount * sizeof(DWORD));
        return true;
    }

    return ScreenshotWithTopDownArgbDibSurface(width, height, [&](HDC hdc, DWORD* surface) -> bool {
        std::vector<BYTE> baseAlpha(pixelCount, 255);
        for (size_t i = 0; i < pixelCount; ++i) {
            baseAlpha[i] = static_cast<BYTE>((cleanBasePixels[i] >> 24) & 0xFF);
        }
        std::memcpy(surface, cleanBasePixels, pixelCount * sizeof(DWORD));

        const auto isLiveGeometryEdit = [&]() {
            return ScreenshotEditorIsMovingAnnotation(editorState) ||
                ScreenshotEditorIsResizingAnnotation(editorState) ||
                ScreenshotEditorIsRotatingAnnotation(editorState);
        };
        const bool isTextEditing = includeSelectionOverlay && ScreenshotEditorIsEditingText(editorState);
        std::wstring liveDragId;
        const ScreenshotAnnotation* liveDraft = nullptr;
        if ((includeSelectionOverlay && isLiveGeometryEdit()) || isTextEditing) {
            if (isLiveGeometryEdit()) liveDragId = ScreenshotEditorSelectedAnnotationId(editorState);
            if (liveDragId.empty() && isTextEditing) liveDragId = ScreenshotEditorTextEditingId(editorState);
            if (liveDragId.empty() && AnnotationEditSessionHasDraft(editSession)) {
                liveDragId = AnnotationEditSessionDraft(editSession).id;
            }
            if (AnnotationEditSessionHasDraft(editSession)) {
                liveDraft = &AnnotationEditSessionDraft(editSession);
            }
        }

        const std::vector<ScreenshotAnnotation> ordered =
            ScreenshotAnnotationDocumentProjectOrdered(document, liveDragId, liveDraft);
        std::vector<ScreenshotAnnotation> projected;
        projected.reserve(ordered.size());
        for (const ScreenshotAnnotation& raw : ordered) {
            const bool isSel = includeSelectionOverlay && !liveDragId.empty() && raw.id == liveDragId;
            const bool preferDraft = isSel && isLiveGeometryEdit() && liveDraft &&
                !liveDraft->id.empty() && raw.id == liveDraft->id;
            const auto layout = ScreenshotAnnotationResolveGeometryLayout(document, raw, preferDraft);
            projected.push_back(ScreenshotAnnotationWithResolvedGeometry(raw, layout));
        }

        ScreenshotAnnotationContentRenderContext content = {};
        content.hdc = hdc;
        content.pixels = surface;
        content.width = width;
        content.height = height;
        content.screenOrigin = { 0, 0 };
        content.cropBounds = { 0, 0, width, height };
        content.frozenPixels = cleanBasePixels;
        content.frozenWidth = width;
        content.frozenHeight = height;
        content.document = &document;
        content.annotations = &projected;
        content.mosaicPenWidth = ScreenshotEditorToolStyleOf(editorState).mosaicPenWidth;
        content.mosaicPathPenWidth = ScreenshotEditorToolStyleOf(editorState).mosaicPenWidth;
        content.eraserPenWidth = ScreenshotEditorToolStyleOf(editorState).eraserPenWidth;
        content.magnifierPenWidth = ScreenshotEditorToolStyleOf(editorState).magnifierPenWidth;
        content.mosaicStrength = ScreenshotEditorMosaicStrength(editorState);
        content.magnifierRoundedRadius = ScreenshotEditorMagnifierStyleOf(editorState).roundedRadius;
        content.magnifierMagnification = ScreenshotEditorMagnifierMagnification(editorState);
        content.watermarkFontSize = ScreenshotEditorWatermarkStyleOf(editorState).fontSize;
        content.textFontFamily = ScreenshotEditorTextStyleOf(editorState).fontFamily;
        content.watermarkFontFamily = ScreenshotEditorWatermarkStyleOf(editorState).fontFamily;
        content.textEditingId = isTextEditing ? ScreenshotEditorTextEditingId(editorState) : std::wstring();
        content.textSelectionAnchor = isTextEditing ? ScreenshotEditorTextSelectionAnchor(editorState) : -1;
        content.textCaretIndex = isTextEditing ? ScreenshotEditorTextCaretIndex(editorState) : 0;
        content.clampArrowPoints = false;
        content.clampRectsToCrop = true;
        content.phase = ScreenshotAnnotationContentPhase::All;

        ScreenshotAnnotationRenderContentLocal(content);

        if (includeSelectionOverlay) {
            std::wstring selectedId = ScreenshotEditorSelectedAnnotationId(editorState);
            if (selectedId.empty()) {
                if (const ScreenshotAnnotationItem* active = document.activeItem()) selectedId = active->id();
            }
            const std::wstring textEditId = ScreenshotEditorTextEditingId(editorState);

            if (ScreenshotEditorIsDrawingBrokenLinePath(editorState) && !brokenLinePoints.empty()) {
                std::vector<POINT> previewPts = brokenLinePoints;
                const POINT cur = {
                    ScreenshotEditorAnnotationCurrentX(editorState),
                    ScreenshotEditorAnnotationCurrentY(editorState)
                };
                if (previewPts.back().x != cur.x || previewPts.back().y != cur.y) {
                    previewPts.push_back(cur);
                }
                if (previewPts.size() >= 2) {
                    ScreenshotAnnotation preview;
                    preview.type = ScreenshotToolbarCommand::ToolBrokenLine;
                    preview.points = previewPts;
                    preview.start = previewPts.front();
                    preview.end = previewPts.back();
                    ScreenshotAnnotationApplyActiveColor(preview, editorState);
                    preview.lineStyle = ScreenshotEditorLineStyle(editorState);
                    preview.penWidth = ScreenshotEditorPenWidthForTool(
                        editorState, ScreenshotToolbarCommand::ToolBrokenLine);
                    ScreenshotAnnotationApplyBrokenLineStyle(preview, editorState);
                    const std::vector<ScreenshotAnnotation> one = { preview };
                    content.annotations = &one;
                    content.textEditingId.clear();
                    ScreenshotAnnotationRenderContentLocal(content);
                    content.annotations = &projected;
                    content.textEditingId = textEditId;
                }
            }

            if (ScreenshotEditorIsDrawingAnnotation(editorState)) {
                const ScreenshotToolbarCommand activeTool = ScreenshotEditorActiveTool(editorState);
                ScreenshotAnnotation preview;
                preview.type = activeTool;
                preview.start = {
                    ScreenshotEditorAnnotationStartX(editorState),
                    ScreenshotEditorAnnotationStartY(editorState)
                };
                preview.end = {
                    ScreenshotEditorAnnotationCurrentX(editorState),
                    ScreenshotEditorAnnotationCurrentY(editorState)
                };
                preview.text = (activeTool == ScreenshotToolbarCommand::ToolSpeechBubble) ? std::wstring() : L"Text";
                preview.serialNumber = ScreenshotEditorSerialCounter(editorState);
                preview.filling = ScreenshotEditorIsFillingEnabled(editorState);
                ScreenshotAnnotationApplyActiveColor(preview, editorState);
                preview.markerBlendMode = ScreenshotEditorMarkerBlendMode(editorState);
                ScreenshotAnnotationApplyTextStyle(preview, editorState);
                preview.lineStyle = ScreenshotEditorLineStyle(editorState);
                preview.arrowShape = activeTool == ScreenshotToolbarCommand::ToolArrow
                    ? ScreenshotEditorArrowShape(editorState) : 1;
                preview.penWidth = ScreenshotEditorPenWidthForTool(editorState, activeTool);
                if (activeTool == ScreenshotToolbarCommand::ToolGeometry) {
                    preview.roundedRadius = ScreenshotEditorGeometryRoundedRadius(editorState);
                    preview.ellipse = ScreenshotEditorIsGeometryEllipse(editorState);
                } else if (activeTool == ScreenshotToolbarCommand::ToolHighLight) {
                    preview.ellipse = ScreenshotEditorIsGeometryEllipse(editorState);
                    ScreenshotAnnotationApplyHighLightStyle(preview, editorState);
                } else if (activeTool == ScreenshotToolbarCommand::ToolPencil) {
                    preview.points = freehandPoints;
                } else if (activeTool == ScreenshotToolbarCommand::ToolMarker) {
                    preview.pathMode = ScreenshotEditorIsMarkerPencilMode(editorState) ? 1 : 2;
                    if (preview.pathMode == 1) preview.points = freehandPoints;
                } else if (activeTool == ScreenshotToolbarCommand::ToolMosaic ||
                           activeTool == ScreenshotToolbarCommand::ToolAutoMosaic) {
                    preview.pathMode = (activeTool == ScreenshotToolbarCommand::ToolMosaic &&
                                        ScreenshotEditorIsMosaicPencilMode(editorState)) ? 1 : 2;
                    preview.mosaicMode = (std::min)((std::max)(ScreenshotEditorMosaicMode(editorState), 0), 1);
                    if (preview.pathMode == 1) preview.points = freehandPoints;
                } else if (activeTool == ScreenshotToolbarCommand::ToolEraser) {
                    preview.pathMode = ScreenshotEditorIsEraserPencilMode(editorState) ? 1 : 2;
                    if (preview.pathMode == 1) preview.points = freehandPoints;
                } else if (activeTool == ScreenshotToolbarCommand::ToolMagnifier) {
                    ScreenshotAnnotationApplyMagnifierStyle(preview, editorState);
                    const RECT r = NormalizeRectLocal({ preview.start.x, preview.start.y, preview.end.x, preview.end.y });
                    ScreenshotMagnifierSetResultRect(preview, r);
                    ScreenshotMagnifierSetSourceRect(preview, ScreenshotMagnifierFallbackSourceRect(preview));
                }
                const std::vector<ScreenshotAnnotation> one = { preview };
                content.annotations = &one;
                content.textEditingId.clear();
                ScreenshotAnnotationRenderContentLocal(content);
                content.annotations = &projected;
                content.textEditingId = textEditId;
            }

            GdiFlush();

            ScreenshotAnnotationSelectionVisualState vis = {};
            vis.screenOrigin = { 0, 0 };
            vis.pointerScreen = pointerCanvas;
            vis.cropBounds = { 0, 0, width, height };
            vis.geometryPenWidth = ScreenshotEditorToolStyleOf(editorState).geometryPenWidth;
            vis.isResizing = ScreenshotEditorIsResizingAnnotation(editorState);
            vis.isRotating = ScreenshotEditorIsRotatingAnnotation(editorState);
            vis.activeHandle = ScreenshotEditorActiveAnnotationHandle(editorState);
            for (size_t i = 0; i < projected.size(); ++i) {
                const bool isSel = !selectedId.empty() && ordered[i].id == selectedId;
                const bool editing = isTextEditing && ordered[i].id == textEditId;
                vis.isSelected = isSel;
                vis.isEditingText = editing;
                ScreenshotAnnotationRenderSelectionOverlayLocal(
                    surface, width, height, document, projected[i], vis);
            }
        } else {
            GdiFlush();
        }

        ScreenshotAnnotationRenderContentHighLightsLocal(content);
        GdiFlush();

        for (size_t i = 0; i < pixelCount; ++i) {
            const DWORD px = surface[i];
            const DWORD orig = cleanBasePixels[i];
            if ((px & 0x00FFFFFFu) != (orig & 0x00FFFFFFu) && (px >> 24) == 0) {
                surface[i] = 0xFF000000u | (px & 0x00FFFFFFu);
            } else if ((px >> 24) == 0 && baseAlpha[i] != 0) {
                surface[i] = (static_cast<DWORD>(baseAlpha[i]) << 24) | (px & 0x00FFFFFFu);
            }
        }

        (void)renderDpi;
        std::memcpy(destPixels, surface, pixelCount * sizeof(DWORD));
        return true;
    });
}
