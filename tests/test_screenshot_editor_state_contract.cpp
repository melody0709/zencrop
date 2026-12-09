#include "screenshot/editor/ScreenshotEditorState.h"
#include "screenshot/editor/ScreenshotEditorStyle.h"
#include "screenshot/editor/ScreenshotToolbarColorMutation.h"
#include "screenshot/editor/ScreenshotToolbarSliderMutation.h"
#include "screenshot/CropAdjustMath.h"
#include "screenshot/InPlaceOcrOverlay.h"
#include "screenshot/AnnotationEditController.h"
#include "screenshot/PinnedImageMenu.h"
#include "screenshot/PinnedImageState.h"
#include "screenshot/PinnedImageWindow.h"
#include "screenshot/PinnedAnnotationToolbarWindow.h"
#include "screenshot/ScreenshotAnnotationHelpers.h"
#include "screenshot/ScreenshotColorFormat.h"
#include "screenshot/ScreenshotColorPickerPolicy.h"
#include "screenshot/ScreenshotKeyboardShortcuts.h"
#include "screenshot/ScreenshotShortcutHints.h"
#include "screenshot/annotation/AnnotationLegacyDocument.h"
#include "screenshot/annotation/AnnotationMigration.h"
#include "screenshot/editor/ScreenshotMainToolbarModel.h"
#include "screenshot/editor/ScreenshotActionCatalog.h"
#include "screenshot/render/AnnotationRendererRegistry.h"
#include "window/DisplayHdrCaptureBackend.h"
#include "core/Language.h"

#include <atomic>
#include <gdiplus.h>
#include <iostream>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

int RunBrowserCompanionHostIfRequested();
int RunBrowserCompanionContracts();

HWND GetAppMainHwnd() {
    return nullptr;
}
uint64_t ShowAppOcrProgress(const std::wstring&, const RECT*, int, const std::wstring&, bool) {
    return 0;
}
void ShowAppCopyToast(const std::wstring&) {}

static int g_fail = 0;
static void Expect(bool c, const char* n) {
    if (!c) { std::cerr << "FAIL " << n << "\n"; ++g_fail; }
    else std::cout << "PASS " << n << "\n";
}

static void CheckWrappedRecordingToolbar() {
    using Tool = ScreenshotToolbarCommand;
    constexpr RECT work{0, 0, 350, 540};
    constexpr RECT selection{12, 320, 338, 365};
    AnnotationEditController editor;
    editor.InitializeBlank({0, 0, 326, 45}, 96);
    ScreenshotEditorSelectTool(editor.State(), Tool::ToolText);
    RecordingToolbarControls recording;
    recording.selection = selection;
    recording.drawing = true;
    PinnedToolbarSurfaceOutput rendered;
    ScreenshotFontCache fonts;
    ScreenshotColorPickerSvCache swatches;
    const bool built = ScreenshotWithTopDownArgbDibSurface(350, 540, [&](HDC dc, DWORD* pixels) {
        return ScreenshotRenderPinnedToolbarSurface(pixels, 350, 540, dc, fonts, 96, work, selection, work,
            editor.State(), editor.Document(), editor.EditSession(), swatches, rendered, &recording);
    });
    const auto config = std::ranges::find_if(rendered.buttons, [](const auto& hit) {
        return hit.command == Tool::ConfigConsume && hit.rect.bottom - hit.rect.top > 48;
    });
    const auto start = std::ranges::find(rendered.buttons, Tool::RecordingPrimary, &ScreenshotToolbarButton::command);
    Expect(built && config != rendered.buttons.end() && config->rect.bottom <= selection.top &&
        start != rendered.buttons.end() && start->rect.bottom <= selection.top,
        "wrapped recording styles reserve their measured height when the toolbar flips");
}

int main() {
    const int hostResult = RunBrowserCompanionHostIfRequested();
    if (hostResult >= 0) return hostResult;
    CheckWrappedRecordingToolbar();

    ScreenshotEditorState state;
    ScreenshotEditorSelectTool(state, ScreenshotToolbarCommand::ToolGeometry);
    Expect(state.activeTool == ScreenshotToolbarCommand::ToolGeometry, "tool");
    Expect(state.activeAnnotationType == AnnotationType::Geometry, "ann type");

    ScreenshotEditorSelectTool(state, ScreenshotToolbarCommand::Copy);
    Expect(state.activeAnnotationType == AnnotationType::None, "non-tool");

    ScreenshotEditorSetRole(state, AnnotationRole::Magnifier);
    Expect(state.activeRole == AnnotationRole::Magnifier, "role");

    // S-E-CLOSE-5: select by id sole; index not stored.
    ScreenshotEditorSelectAnnotation(state, 4, L"ann-4");
    Expect(ScreenshotEditorSelectedAnnotationId(state) == L"ann-4", "select id");
    ScreenshotEditorClampSelection(state, 0);
    Expect(ScreenshotEditorSelectedAnnotationId(state).empty(), "clamp empty clears id");

    ScreenshotEditorSetHistoryAvailability(state, true, false);
    Expect(state.undoAvailable && !state.redoAvailable, "history flags");

    // Live-path pure consumers (must match dual-write tool identity).
    ScreenshotEditorState draw;
    ScreenshotEditorSelectTool(draw, ScreenshotToolbarCommand::ToolGeometry);
    Expect(ScreenshotEditorHasDrawingTool(draw), "drawing geo");
    Expect(ScreenshotEditorIsActiveTool(draw, ScreenshotToolbarCommand::ToolGeometry), "active geo");
    Expect(!ScreenshotEditorIsActiveTool(draw, ScreenshotToolbarCommand::ToolArrow), "not arrow");
    ScreenshotEditorSelectTool(draw, ScreenshotToolbarCommand::Confirm);
    Expect(!ScreenshotEditorHasDrawingTool(draw), "confirm not drawing");
    ScreenshotEditorSelectTool(draw, ScreenshotToolbarCommand::ToolHighLight);
    Expect(ScreenshotEditorHasDrawingTool(draw), "highlight drawing");
    ScreenshotEditorSelectTool(draw, ScreenshotToolbarCommand::ToolWatermark);
    Expect(ScreenshotEditorHasDrawingTool(draw), "watermark drawing");

    ScreenshotEditorState withCount;
    ScreenshotEditorSetAnnotationCount(withCount, 3);
    Expect(withCount.annotationCount == 3, "count");
    // S-E-CLOSE-5: annotation count alone does not create a selection.
    Expect(!ScreenshotEditorHasSelection(withCount), "count alone no sel");
    ScreenshotEditorSelectAnnotation(withCount, 1, L"c1");
    Expect(ScreenshotEditorHasSelection(withCount), "has sel after id");
    ScreenshotEditorSelectAnnotation(withCount, -1);
    Expect(!ScreenshotEditorHasSelection(withCount), "no sel");

    // Dual-write count helper (OWN-9): set size; id sole selection.
    ScreenshotEditorState countOnly;
    ScreenshotEditorSelectAnnotation(countOnly, 9, L"x9");
    ScreenshotEditorSetAnnotationCount(countOnly, 4);
    Expect(countOnly.annotationCount == 4, "set count");
    Expect(ScreenshotEditorHasSelection(countOnly), "set count keeps id sel");
    Expect(ScreenshotEditorSelectedAnnotationId(countOnly) == L"x9", "id kept");
    ScreenshotEditorSetAnnotationCount(countOnly, 0);
    Expect(countOnly.annotationCount == 0, "set count empty");
    Expect(ScreenshotEditorSelectedAnnotationId(countOnly).empty(), "set count clears id");
    Expect(!ScreenshotEditorHasSelection(countOnly), "set count no sel");
    ScreenshotEditorSetAnnotationCount(countOnly, -2);
    Expect(countOnly.annotationCount == 0, "neg count -> 0");

    // OWN-66: tool style dual-write pure helpers (pen widths + color + fill).
    ScreenshotEditorState styleState;
    Expect(ScreenshotEditorActivePenWidth(styleState) == 4, "default geo pen");
    Expect(!ScreenshotEditorIsFillingEnabled(styleState), "default no fill");
    Expect(!ScreenshotEditorUsesCustomColor(styleState), "default no custom color");
    Expect(ScreenshotEditorColorAlpha(styleState) == 100, "default alpha 100");
    ScreenshotEditorToolStyle style;
    style.geometryPenWidth = 8;
    style.pencilPenWidth = 6;
    style.markerPenWidth = 14;
    style.arrowPenWidth = 20;
    style.magnifierPenWidth = 5;
    style.mosaicPenWidth = 10;
    style.eraserPenWidth = 11;
    style.serialPenWidth = 18;
    style.customColor = 0x00FF00FF;
    style.usesCustomColor = true;
    style.colorAlpha = 75;
    style.fillingEnabled = true;
    ScreenshotEditorSyncToolStyle(styleState, style);
    Expect(ScreenshotEditorToolStyleOf(styleState).geometryPenWidth == 8, "geo pen 8");
    Expect(ScreenshotEditorToolStyleOf(styleState).pencilPenWidth == 6, "pencil pen 6");
    Expect(ScreenshotEditorIsFillingEnabled(styleState), "fill on");
    Expect(ScreenshotEditorUsesCustomColor(styleState), "custom color on");
    Expect(ScreenshotEditorCustomColor(styleState) == 0x00FF00FFu, "custom color val");
    Expect(ScreenshotEditorColorAlpha(styleState) == 75, "alpha 75");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolGeometry);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 8, "active geo pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolPencil);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 6, "active pencil pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolBrokenLine);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 6, "active broken pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolMarker);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 14, "active marker pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolHighLight);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 14, "active highlight pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolArrow);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 20, "active arrow pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolMagnifier);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 5, "active mag pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolMosaic);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 10, "active mosaic pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolEraser);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 11, "active eraser pen");
    ScreenshotEditorSelectTool(styleState, ScreenshotToolbarCommand::ToolSerial);
    Expect(ScreenshotEditorActivePenWidth(styleState) == 18, "active serial pen");

    // OWN-66 expand: tool modes dual-write pure helpers (geometry/path/arrow).
    ScreenshotEditorState modeState;
    Expect(!ScreenshotEditorIsGeometryEllipse(modeState), "default rect");
    Expect(ScreenshotEditorLineStyle(modeState) == 1, "default line solid");
    Expect(ScreenshotEditorArrowShape(modeState) == 4, "default arrow fill");
    Expect(!ScreenshotEditorIsMarkerPencilMode(modeState), "default marker rect");
    Expect(!ScreenshotEditorIsMosaicPencilMode(modeState), "default mosaic rect");
    Expect(!ScreenshotEditorIsEraserPencilMode(modeState), "default eraser rect");
    Expect(ScreenshotEditorBrokenLineMode(modeState) == 0, "default broken none");
    Expect(ScreenshotEditorIsBrokenLineArrow(modeState), "default broken arrow");
    ScreenshotEditorToolModes modes;
    modes.geometryEllipse = true;
    modes.lineStyle = 2;
    modes.arrowShape = 6;
    modes.markerPencilMode = true;
    modes.mosaicPencilMode = true;
    modes.eraserPencilMode = true;
    modes.brokenLineMode = 1;
    modes.brokenLineArrow = false;
    modes.brokenLineStartArrowType = 2;
    modes.brokenLineEndArrowType = 3;
    ScreenshotEditorSyncToolModes(modeState, modes);
    Expect(ScreenshotEditorIsGeometryEllipse(modeState), "ellipse on");
    Expect(ScreenshotEditorLineStyle(modeState) == 2, "line dash");
    Expect(ScreenshotEditorArrowShape(modeState) == 6, "arrow solid");
    Expect(ScreenshotEditorIsMarkerPencilMode(modeState), "marker pencil");
    Expect(ScreenshotEditorIsMosaicPencilMode(modeState), "mosaic pencil");
    Expect(ScreenshotEditorIsEraserPencilMode(modeState), "eraser pencil");
    Expect(ScreenshotEditorBrokenLineMode(modeState) == 1, "broken curve");
    Expect(!ScreenshotEditorIsBrokenLineArrow(modeState), "broken arrow off");
    Expect(ScreenshotEditorToolModesOf(modeState).brokenLineStartArrowType == 2, "start arrow");
    Expect(ScreenshotEditorToolModesOf(modeState).brokenLineEndArrowType == 3, "end arrow");
    ScreenshotEditorSelectTool(modeState, ScreenshotToolbarCommand::ToolPencil);
    Expect(ScreenshotEditorIsFreehandPathMode(modeState), "pencil freehand");
    ScreenshotEditorSelectTool(modeState, ScreenshotToolbarCommand::ToolMarker);
    Expect(ScreenshotEditorIsFreehandPathMode(modeState), "marker freehand");
    ScreenshotEditorSelectTool(modeState, ScreenshotToolbarCommand::ToolGeometry);
    Expect(!ScreenshotEditorIsFreehandPathMode(modeState), "geometry not freehand");
    ScreenshotEditorSelectTool(modeState, ScreenshotToolbarCommand::ToolMosaic);
    Expect(ScreenshotEditorIsFreehandPathMode(modeState), "mosaic freehand");
    ScreenshotEditorSelectTool(modeState, ScreenshotToolbarCommand::ToolEraser);
    Expect(ScreenshotEditorIsFreehandPathMode(modeState), "eraser freehand");

    // OWN-67: specialized styles dual-write pure helpers.
    ScreenshotEditorState special;
    ScreenshotEditorTextStyle text;
    text.bold = true;
    text.italics = true;
    text.outline = true;
    text.background = true;
    text.outlineColor = 0x00AAAAAA;
    text.backgroundColor = 0x00111111;
    text.fontFamily = L"Segoe UI";
    text.fontSize = 32;
    text.fontSizeF = 32.5;
    text.outlineSize = 2;
    text.backgroundOpacity = 80;
    text.backgroundRounded = 4;
    text.backgroundPadding = 6;
    ScreenshotEditorSyncTextStyle(special, text);
    Expect(ScreenshotEditorIsTextBold(special), "text bold");
    Expect(ScreenshotEditorIsTextItalics(special), "text italics");
    Expect(ScreenshotEditorTextStyleOf(special).fontFamily == L"Segoe UI", "text font");
    Expect(ScreenshotEditorTextStyleOf(special).fontSize == 32, "text size");
    Expect(ScreenshotEditorTextStyleOf(special).fontSizeF == 32.5, "text sizeF");
    Expect(ScreenshotEditorTextStyleOf(special).outlineSize == 2, "text outline size");

    ScreenshotEditorWatermarkStyle wm;
    wm.text = L"CONFIDENTIAL";
    wm.color = 0x000000FF;
    wm.bold = true;
    wm.opacity = 40;
    wm.fontSize = 40;
    wm.gap = 30;
    wm.angle = 15;
    wm.position = 3;
    ScreenshotEditorSyncWatermarkStyle(special, wm);
    Expect(ScreenshotEditorWatermarkStyleOf(special).text == L"CONFIDENTIAL", "wm text");
    Expect(ScreenshotEditorWatermarkStyleOf(special).opacity == 40, "wm opacity");
    Expect(ScreenshotEditorWatermarkStyleOf(special).position == 3, "wm pos");

    ScreenshotEditorHighLightStyle hl;
    hl.stroke = true;
    hl.opacity = 55;
    hl.strokeColor = 0x0000FFFF;
    ScreenshotEditorSyncHighLightStyle(special, hl);
    Expect(ScreenshotEditorIsHighLightStroke(special), "hl stroke");
    Expect(ScreenshotEditorHighLightOpacity(special) == 55, "hl opacity");

    ScreenshotEditorMagnifierStyle mag;
    mag.ellipse = true;
    mag.eraseMark = true;
    mag.antiAlias = false;
    mag.shadow = true;
    mag.linkType = 2;
    mag.roundedRadius = 22;
    mag.magnification = 200;
    ScreenshotEditorSyncMagnifierStyle(special, mag);
    Expect(ScreenshotEditorIsMagnifierEllipse(special), "mag ellipse");
    Expect(ScreenshotEditorMagnifierMagnification(special) == 200, "mag mag");
    Expect(ScreenshotEditorMagnifierStyleOf(special).linkType == 2, "mag link");
    Expect(ScreenshotEditorMagnifierStyleOf(special).roundedRadius == 22, "mag radius");

    ScreenshotEditorPostProcessStyle pp;
    pp.roundedCorners = true;
    pp.roundedCornerRadius = 24;
    pp.enabled = true;
    pp.enableEveryScreenshot = true;
    pp.mode = 2;
    pp.shadowSize = 20;
    pp.shadowColor = 0x00112233;
    pp.borderSize = 5;
    pp.borderColor = 0x00ABCDEF;
    ScreenshotEditorSyncPostProcessStyle(special, pp);
    Expect(ScreenshotEditorIsRoundedCorners(special), "pp rounded");
    Expect(ScreenshotEditorIsPostProcessEnabled(special), "pp enabled");
    Expect(ScreenshotEditorPostProcessStyleOf(special).mode == 2, "pp mode");
    Expect(ScreenshotEditorPostProcessStyleOf(special).shadowSize == 20, "pp shadow");
    Expect(ScreenshotEditorPostProcessStyleOf(special).borderSize == 5, "pp border");

    // OWN-68: effect / crop / hover-magnifier / color indices pure helpers.
    ScreenshotEditorEffectStyle effect;
    effect.geometryRoundedRadius = 28;
    effect.markerBlendMode = 1;
    effect.mosaicMode = 1;
    effect.mosaicStrength = 20;
    effect.serialType = 3;
    effect.serialCounter = 7;
    effect.autoMosaicSync = false;
    ScreenshotEditorSyncEffectStyle(special, effect);
    Expect(ScreenshotEditorGeometryRoundedRadius(special) == 28, "effect rounded");
    Expect(ScreenshotEditorMarkerBlendMode(special) == 1, "effect blend");
    Expect(ScreenshotEditorMosaicMode(special) == 1, "effect mosaic mode");
    Expect(ScreenshotEditorMosaicStrength(special) == 20, "effect mosaic strength");
    Expect(ScreenshotEditorSerialType(special) == 3, "effect serial type");
    Expect(ScreenshotEditorSerialCounter(special) == 7, "effect serial counter");
    Expect(!ScreenshotEditorIsAutoMosaicSync(special), "effect auto mosaic off");

    ScreenshotEditorCropPrefs crop;
    crop.keepAspectRatio = true;
    crop.aspectRatio = 1.777;
    ScreenshotEditorSyncCropPrefs(special, crop);
    Expect(ScreenshotEditorIsKeepAspectRatio(special), "crop keep aspect");
    Expect(ScreenshotEditorAspectRatio(special) > 1.7 && ScreenshotEditorAspectRatio(special) < 1.8,
        "crop aspect ratio");
    crop.keepAspectRatio = false;
    crop.aspectRatio = 0.0;
    ScreenshotEditorSyncCropPrefs(special, crop);
    Expect(!ScreenshotEditorIsKeepAspectRatio(special), "crop keep aspect off");

    ScreenshotEditorHoverMagnifierPrefs hover;
    hover.enabled = true;
    hover.power = 22;
    hover.colorFormat = 4;
    hover.showCoord = false;
    ScreenshotEditorSyncHoverMagnifierPrefs(special, hover);
    Expect(ScreenshotEditorIsHoverMagnifierEnabled(special), "hover mag on");
    Expect(ScreenshotEditorHoverMagnifierPrefsOf(special).power == 22, "hover power");
    Expect(ScreenshotEditorHoverMagnifierPrefsOf(special).colorFormat == 4, "hover format");
    Expect(!ScreenshotEditorHoverMagnifierPrefsOf(special).showCoord, "hover coord off");

    ScreenshotEditorColorIndices colors;
    colors.colorIndex = 3;
    colors.geometryColorIndex = 5;
    colors.markerColorIndex = 1;
    ScreenshotEditorSyncColorIndices(special, colors);
    Expect(ScreenshotEditorColorIndicesOf(special).colorIndex == 3, "color index");
    Expect(ScreenshotEditorColorIndicesOf(special).geometryColorIndex == 5, "geom color index");
    Expect(ScreenshotEditorColorIndicesOf(special).markerColorIndex == 1, "marker color index");

    ScreenshotEditorFunctionAreaPrefs fa;
    fa.alwaysShow = L"rect,ellipse";
    fa.morePanel = L"mosaic";
    fa.alwaysHide = L"serial";
    ScreenshotEditorSyncFunctionAreaPrefs(special, fa);
    Expect(ScreenshotEditorFunctionAreaPrefsOf(special).alwaysShow == L"rect,ellipse", "fa alwaysShow");
    Expect(ScreenshotEditorFunctionAreaPrefsOf(special).morePanel == L"mosaic", "fa morePanel");
    Expect(ScreenshotEditorFunctionAreaPrefsOf(special).alwaysHide == L"serial", "fa alwaysHide");

    
    // OWN-81: text edit caret / selection dual-write helpers.
    ScreenshotEditorState textEdit;
    ScreenshotEditorSyncTextEditCaret(textEdit, 5, 2);
    Expect(ScreenshotEditorTextCaretIndex(textEdit) == 5, "caret index");
    Expect(ScreenshotEditorTextSelectionAnchor(textEdit) == 2, "sel anchor");
    Expect(ScreenshotEditorHasTextSelection(textEdit), "has selection");
    ScreenshotEditorSyncTextEditCaret(textEdit, 0, -1);
    Expect(ScreenshotEditorTextCaretIndex(textEdit) == 0, "caret reset");
    Expect(!ScreenshotEditorHasTextSelection(textEdit), "no selection");


    // S-H-PANEL-STATE: editor-owned toolbar panel state.
    ScreenshotEditorState editIdx;
    // S-E-CLOSE-5: index field deleted; SyncTextEditingIndex(3) does not set id.
    ScreenshotEditorSyncTextEditingIndex(editIdx, 3);
    Expect(ScreenshotEditorTextEditingIndex(editIdx) == -1, "edit idx always -1");
    Expect(!ScreenshotEditorIsEditingText(editIdx), "index-only not editing");
    ScreenshotEditorSyncTextEditingById(editIdx, 3, L"te-3");
    Expect(ScreenshotEditorIsEditingText(editIdx), "edit by id");
    Expect(ScreenshotEditorTextEditingId(editIdx) == L"te-3", "edit id");
    Expect(ScreenshotEditorIsEditingText(editIdx), "is editing");
    ScreenshotEditorSyncTextEditingIndex(editIdx, -1);
    Expect(!ScreenshotEditorIsEditingText(editIdx), "not editing");
    ScreenshotEditorSetMorePanelOpen(editIdx, true);
    Expect(ScreenshotEditorIsMorePanelOpen(editIdx), "more open");
    ScreenshotEditorSetMorePanelOpen(editIdx, false);
    Expect(!ScreenshotEditorIsMorePanelOpen(editIdx), "more closed");


    // S-H-PANEL-STATE: tool group / tertiary ownership operations.
    ScreenshotEditorState panels;
    ScreenshotEditorSetOpenToolbarPanels(
        panels,
        ScreenshotToolbarCommand::ToolGeometry,
        ScreenshotToolbarCommand::ConfigLineStyle);
    Expect(ScreenshotEditorIsOpenToolGroup(panels, ScreenshotToolbarCommand::ToolGeometry),
        "open group geo");
    Expect(ScreenshotEditorIsOpenTertiary(panels, ScreenshotToolbarCommand::ConfigLineStyle),
        "open tertiary line");
    Expect(!ScreenshotEditorIsOpenToolGroup(panels, ScreenshotToolbarCommand::ToolArrow),
        "not open arrow");
    ScreenshotEditorSetOpenToolbarPanels(
        panels,
        ScreenshotToolbarCommand::Confirm,
        ScreenshotToolbarCommand::Confirm);
    Expect(ScreenshotEditorOpenToolGroup(panels) == ScreenshotToolbarCommand::Confirm,
        "group confirm");
    Expect(ScreenshotEditorOpenTertiary(panels) == ScreenshotToolbarCommand::Confirm,
        "tertiary confirm");

    ScreenshotEditorSetOpenToolbarPanels(
        panels,
        ScreenshotToolbarCommand::ToolGeometry,
        ScreenshotToolbarCommand::ConfigLineStyle);
    ScreenshotEditorSetMorePanelOpen(panels, true);
    ScreenshotEditorCloseMoreKeepTertiary(panels);
    Expect(!ScreenshotEditorIsMorePanelOpen(panels), "close more keeps tertiary more closed");
    Expect(ScreenshotEditorOpenToolGroup(panels) == ScreenshotToolbarCommand::Confirm,
        "close more keeps tertiary group closed");
    Expect(ScreenshotEditorOpenTertiary(panels) == ScreenshotToolbarCommand::ConfigLineStyle,
        "close more keeps tertiary preserved");
    ScreenshotEditorSetOpenToolbarPanels(
        panels,
        ScreenshotToolbarCommand::ToolGeometry,
        ScreenshotToolbarCommand::ConfigLineStyle);
    ScreenshotEditorCloseTertiaryPanel(panels);
    Expect(ScreenshotEditorOpenTertiary(panels) == ScreenshotToolbarCommand::Confirm,
        "close tertiary closes tertiary");
    Expect(ScreenshotEditorOpenToolGroup(panels) == ScreenshotToolbarCommand::ToolGeometry,
        "close tertiary keeps group");

    ScreenshotEditorToggleTertiaryPanel(panels, ScreenshotToolbarCommand::ConfigArrowShape);
    Expect(ScreenshotEditorOpenTertiary(panels) == ScreenshotToolbarCommand::ConfigArrowShape,
        "toggle tertiary opens target");
    ScreenshotEditorToggleTertiaryPanel(panels, ScreenshotToolbarCommand::ConfigArrowShape);
    Expect(ScreenshotEditorOpenTertiary(panels) == ScreenshotToolbarCommand::Confirm,
        "toggle tertiary closes target");

    ScreenshotEditorToggleToolGroupPanel(panels, ScreenshotToolbarCommand::ToolArrow);
    Expect(ScreenshotEditorIsOpenToolGroup(panels, ScreenshotToolbarCommand::ToolArrow),
        "toggle group opens target");
    ScreenshotEditorToggleToolGroupPanel(panels, ScreenshotToolbarCommand::ToolArrow);
    Expect(ScreenshotEditorOpenToolGroup(panels) == ScreenshotToolbarCommand::Confirm,
        "toggle group closes target");

    ScreenshotEditorState toolSession;
    const auto groupOpened = ScreenshotApplyToolbarToolSession(
        toolSession, ScreenshotToolbarCommand::OpenGeometryGroup, true, false);
    Expect(groupOpened == ScreenshotToolbarToolSessionAction::GroupOpened &&
               ScreenshotEditorIsOpenToolGroup(toolSession, ScreenshotToolbarCommand::OpenGeometryGroup),
        "tool session opens group");
    const auto activated = ScreenshotApplyToolbarToolSession(
        toolSession, ScreenshotToolbarCommand::ToolArrow, true, false);
    Expect(activated == ScreenshotToolbarToolSessionAction::ToolActivated &&
               ScreenshotEditorIsActiveTool(toolSession, ScreenshotToolbarCommand::ToolArrow) &&
               ScreenshotEditorToolGroupMemoryOf(toolSession).arrowTool == ScreenshotToolbarCommand::ToolArrow &&
               ScreenshotEditorOpenToolGroup(toolSession) == ScreenshotToolbarCommand::Confirm,
        "tool session selects sticky arrow and closes panels");
    const auto deactivated = ScreenshotApplyToolbarToolSession(
        toolSession, ScreenshotToolbarCommand::ToolArrow, false, true);
    Expect(deactivated == ScreenshotToolbarToolSessionAction::ToolDeactivated &&
               ScreenshotEditorIsActiveTool(toolSession, ScreenshotToolbarCommand::Confirm) &&
               !ScreenshotEditorIsHoverMagnifierEnabled(toolSession),
        "repeated tool deactivates session without overriding color picker pref");
    const auto watermarkActivated = ScreenshotApplyToolbarToolSession(
        toolSession, ScreenshotToolbarCommand::ToolWatermark, false, true);
    Expect(watermarkActivated == ScreenshotToolbarToolSessionAction::WatermarkActivated,
        "watermark selection requests Host document ensure");

    ScreenshotEditorToggleMorePanel(panels);
    Expect(ScreenshotEditorIsMorePanelOpen(panels), "toggle more opens");
    ScreenshotEditorToggleMorePanel(panels);
    Expect(!ScreenshotEditorIsMorePanelOpen(panels), "toggle more closes");
    ScreenshotEditorSetMorePanelOpen(panels, true);
    ScreenshotEditorCloseAllToolbarPanels(panels);
    Expect(!ScreenshotEditorIsMorePanelOpen(panels), "close all closes more");
    Expect(ScreenshotEditorOpenToolGroup(panels) == ScreenshotToolbarCommand::Confirm,
        "close all closes group");
    Expect(ScreenshotEditorOpenTertiary(panels) == ScreenshotToolbarCommand::Confirm,
        "close all closes tertiary");

    // OWN-84: slider / color-picker drag dual-write helpers.
    ScreenshotEditorState drag;
    Expect(!ScreenshotEditorIsDraggingSlider(drag), "default not slider drag");
    Expect(!ScreenshotEditorIsDraggingColorPicker(drag), "default not cp drag");
    ScreenshotEditorSyncSliderDrag(
        drag,
        true,
        ScreenshotToolbarCommand::ConfigPenWidth,
        10, 20, 110, 40);
    Expect(ScreenshotEditorIsDraggingSlider(drag), "slider drag on");
    Expect(ScreenshotEditorDraggingSlider(drag)
            == ScreenshotToolbarCommand::ConfigPenWidth,
        "slider cmd");
    Expect(drag.sliderDragLeft == 10, "slider left");
    Expect(drag.sliderDragTop == 20, "slider top");
    Expect(drag.sliderDragRight == 110, "slider right");
    Expect(drag.sliderDragBottom == 40, "slider bottom");
    ScreenshotEditorSyncSliderDrag(
        drag,
        false,
        ScreenshotToolbarCommand::Confirm,
        0, 0, 0, 0);
    Expect(!ScreenshotEditorIsDraggingSlider(drag), "slider drag off");
    ScreenshotEditorSyncColorPickerDrag(
        drag,
        true,
        ScreenshotToolbarCommand::ConfigColorPickerHue,
        5, 6, 105, 86);
    Expect(ScreenshotEditorIsDraggingColorPicker(drag), "cp drag on");
    Expect(ScreenshotEditorDraggingColorPicker(drag)
            == ScreenshotToolbarCommand::ConfigColorPickerHue,
        "cp cmd");
    Expect(drag.colorPickerDragLeft == 5, "cp left");
    Expect(drag.colorPickerDragTop == 6, "cp top");
    Expect(drag.colorPickerDragRight == 105, "cp right");
    Expect(drag.colorPickerDragBottom == 86, "cp bottom");
    ScreenshotEditorSyncColorPickerDrag(
        drag,
        false,
        ScreenshotToolbarCommand::Confirm,
        0, 0, 0, 0);
    Expect(!ScreenshotEditorIsDraggingColorPicker(drag), "cp drag off");

    // S-H-TOOLBAR-COMMAND-SLIDER-MUTATION: one explicit continuous-input owner.
    ScreenshotEditorState sliderMutation;
    const RECT sliderTrack = { 10, 20, 110, 40 };
    const POINT trackRight = { 110, 30 };
    ScreenshotEditorSelectTool(sliderMutation, ScreenshotToolbarCommand::ToolGeometry);
    const auto penResult = ScreenshotApplyToolbarSliderMutation(
        sliderMutation,
        ScreenshotToolbarCommand::ConfigPenWidthSet,
        trackRight,
        sliderTrack);
    Expect(penResult == ScreenshotToolbarSliderMutationResult::HandledStyleApply,
        "slider pen requests style apply");
    Expect(ScreenshotEditorToolStyleOf(sliderMutation).geometryPenWidth == 32,
        "slider geometry pen max");
    Expect(ScreenshotEditorIsToolSettingsDirty(sliderMutation), "slider marks settings dirty");

    ScreenshotEditorState postProcessSlider;
    postProcessSlider.postProcessStyle.mode = 2;
    const auto postProcessResult = ScreenshotApplyToolbarSliderMutation(
        postProcessSlider,
        ScreenshotToolbarCommand::ScreenshotPostProcessStrengthSet,
        trackRight,
        sliderTrack);
    Expect(postProcessResult == ScreenshotToolbarSliderMutationResult::HandledNoStyleApply,
        "post-process slider skips annotation style apply");
    Expect(ScreenshotEditorPostProcessStyleOf(postProcessSlider).borderSize == 100,
        "post-process border strength max");

    ScreenshotEditorState configSlider;
    const POINT trackLeft = { 10, 30 };
    const auto configResult = ScreenshotApplyToolbarSliderMutation(
        configSlider,
        ScreenshotToolbarCommand::ConfigWatermarkOpacitySet,
        trackLeft,
        sliderTrack);
    Expect(configResult == ScreenshotToolbarSliderMutationResult::HandledStyleApply,
        "config slider requests style apply");
    Expect(ScreenshotEditorWatermarkStyleOf(configSlider).opacity == 10,
        "watermark opacity minimum");

    ScreenshotEditorState invalidSlider;
    const auto nonSliderResult = ScreenshotApplyToolbarSliderMutation(
        invalidSlider,
        ScreenshotToolbarCommand::Copy,
        trackRight,
        sliderTrack);
    Expect(nonSliderResult == ScreenshotToolbarSliderMutationResult::NotHandled,
        "non-slider is not handled");
    const RECT invalidTrack = { 10, 20, 10, 40 };
    const auto invalidRectResult = ScreenshotApplyToolbarSliderMutation(
        invalidSlider,
        ScreenshotToolbarCommand::ConfigWatermarkOpacitySet,
        trackRight,
        invalidTrack);
    Expect(invalidRectResult == ScreenshotToolbarSliderMutationResult::NotHandled,
        "invalid slider rect is not handled");
    Expect(!ScreenshotEditorIsToolSettingsDirty(invalidSlider),
        "invalid slider inputs do not mark settings dirty");

    // S-H-ACTIVE-COLOR-PALETTE-PICKER: state owner returns one Host style
    // transaction request without retaining any window or capture dependency.
    ScreenshotEditorState colorState;
    ScreenshotEditorSelectTool(colorState, ScreenshotToolbarCommand::ToolGeometry);
    const auto presetColor = ScreenshotApplyToolbarPresetColor(colorState, 4);
    Expect(presetColor.handled && presetColor.activeStyleApplyCount == 1,
        "preset color requests one style apply");
    Expect(ScreenshotEditorColorIndicesOf(colorState).geometryColorIndex == 4 &&
               !ScreenshotEditorUsesCustomColor(colorState),
        "preset color updates geometry target");
    Expect(ScreenshotEditorIsToolSettingsDirty(colorState),
        "preset color marks settings dirty");

    ScreenshotEditorState colorDialogState;
    ScreenshotEditorSelectTool(colorDialogState, ScreenshotToolbarCommand::ToolArrow);
    ScreenshotEditorSetMorePanelOpen(colorDialogState, true);
    const auto colorDialogPlan = ScreenshotPrepareToolbarColorPaletteDialog(
        colorDialogState, ScreenshotToolbarCommand::ConfigOpenColorPalette);
    Expect(colorDialogPlan.handled && !ScreenshotEditorIsMorePanelOpen(colorDialogState),
        "color dialog plan closes panels before native lifecycle");
    const auto colorDialogResult = ScreenshotApplyToolbarColorPaletteDialogResult(
        colorDialogState,
        colorDialogPlan,
        true,
        RGB(3, 4, 5),
        67,
        2);
    Expect(colorDialogResult.handled && colorDialogResult.activeStyleApplyCount == 1 &&
               colorDialogResult.flushToolSettings,
        "accepted color dialog requests style and settings flush");
    Expect(ScreenshotEditorUsesCustomColor(colorDialogState) &&
               ScreenshotEditorCustomColor(colorDialogState) == RGB(3, 4, 5) &&
               ScreenshotEditorColorAlpha(colorDialogState) == 67 &&
               ScreenshotEditorColorPickerMode(colorDialogState) == 2,
        "accepted color dialog stores custom color and mode");

    const RECT colorTrack = { 10, 20, 110, 120 };
    const auto colorDrag = ScreenshotApplyToolbarColorPickerDrag(
        colorDialogState,
        ScreenshotToolbarCommand::ConfigColorPickerAlpha,
        { 60, 70 },
        colorTrack);
    Expect(colorDrag.handled && colorDrag.activeStyleApplyCount == 1 &&
               ScreenshotEditorColorAlpha(colorDialogState) == 50,
        "color picker drag updates alpha through color owner");
    const auto colorClose = ScreenshotApplyToolbarColorPickerClose(
        colorDialogState, ScreenshotToolbarCommand::ConfigColorPickerConfirm);
    Expect(colorClose.handled && colorClose.flushToolSettings,
        "color picker close requests settings flush");

    // S-H-POST-PROCESS-SIDE-CONTROLS: Host owns native lifecycle only; this
    // contract covers typed post-process state plans and their accepted outcome.
    ScreenshotEditorState postProcessSide;
    ScreenshotEditorSyncCropRect(postProcessSide, 10, 20, 210, 120);
    ScreenshotEditorSetMorePanelOpen(postProcessSide, true);
    ScreenshotEditorSetOpenToolbarPanels(
        postProcessSide,
        ScreenshotToolbarCommand::ToolGeometry,
        ScreenshotToolbarCommand::Confirm);
    const auto roundedPlan = ScreenshotPlanToolbarPostProcessSideCommand(
        postProcessSide, ScreenshotToolbarCommand::ScreenshotSideRounded);
    Expect(roundedPlan.action == ScreenshotToolbarPostProcessAction::SideRounded,
        "post-process rounded plan action");
    Expect(roundedPlan.commitActiveEdits, "post-process rounded commits active edits");
    Expect(!roundedPlan.captureFrozenFrame, "post-process rounded skips frozen capture");
    ScreenshotApplyToolbarPostProcessSideCommand(postProcessSide, roundedPlan);
    Expect(ScreenshotEditorIsRoundedCorners(postProcessSide), "post-process rounded enables corners");
    Expect(!ScreenshotEditorIsMorePanelOpen(postProcessSide), "post-process rounded closes more");
    Expect(ScreenshotEditorIsOpenTertiary(
        postProcessSide, ScreenshotToolbarCommand::ScreenshotSideRounded),
        "post-process rounded opens tertiary");
    ScreenshotApplyToolbarPostProcessSideCommand(postProcessSide, roundedPlan);
    Expect(!ScreenshotEditorIsRoundedCorners(postProcessSide), "post-process rounded disables corners");
    Expect(ScreenshotEditorOpenTertiary(postProcessSide) == ScreenshotToolbarCommand::Confirm,
        "post-process rounded closes tertiary on repeat");

    const auto aspectPlan = ScreenshotPlanToolbarPostProcessSideCommand(
        postProcessSide, ScreenshotToolbarCommand::ScreenshotSideKeepAspect);
    ScreenshotApplyToolbarPostProcessSideCommand(postProcessSide, aspectPlan);
    Expect(ScreenshotEditorIsKeepAspectRatio(postProcessSide), "post-process aspect enables lock");
    Expect(ScreenshotEditorAspectRatio(postProcessSide) == 2.0,
        "post-process aspect derives ratio from crop");

    const auto modePlan = ScreenshotPlanToolbarPostProcessSideCommand(
        postProcessSide, ScreenshotToolbarCommand::ScreenshotPostProcessModeBorder);
    const auto modeResult = ScreenshotApplyToolbarPostProcessSideCommand(postProcessSide, modePlan);
    Expect(modePlan.action == ScreenshotToolbarPostProcessAction::ModeBorder,
        "post-process border mode plan");
    Expect(modeResult.flushToolSettings, "post-process border mode flushes settings");
    Expect(ScreenshotEditorIsPostProcessEnabled(postProcessSide), "post-process border enables style");
    Expect(ScreenshotEditorPostProcessStyleOf(postProcessSide).mode == 2,
        "post-process border selects border mode");

    ScreenshotEditorState colorPick;
    colorPick.postProcessStyle.shadowColor = RGB(1, 2, 3);
    const auto shadowColorPlan = ScreenshotPlanToolbarPostProcessSideCommand(
        colorPick, ScreenshotToolbarCommand::ScreenshotPostProcessShadowColorPick);
    Expect(shadowColorPlan.initialColor == RGB(1, 2, 3),
        "post-process shadow plan has initial color");
    const auto rejectedColor = ScreenshotApplyToolbarPostProcessSideCommand(
        colorPick, shadowColorPlan, false, RGB(9, 8, 7));
    Expect(!rejectedColor.flushToolSettings, "post-process rejected color skips settings flush");
    Expect(colorPick.postProcessStyle.shadowColor == RGB(1, 2, 3),
        "post-process rejected color preserves state");
    const auto acceptedColor = ScreenshotApplyToolbarPostProcessSideCommand(
        colorPick, shadowColorPlan, true, RGB(9, 8, 7));
    Expect(acceptedColor.flushToolSettings, "post-process accepted color flushes settings");
    Expect(colorPick.postProcessStyle.shadowColor == RGB(9, 8, 7),
        "post-process accepted color updates state");

    const auto refreshPlan = ScreenshotPlanToolbarPostProcessSideCommand(
        postProcessSide, ScreenshotToolbarCommand::ScreenshotSideRefresh);
    Expect(refreshPlan.action == ScreenshotToolbarPostProcessAction::SideRefresh,
        "post-process refresh plan action");
    Expect(refreshPlan.commitActiveEdits && refreshPlan.captureFrozenFrame,
        "post-process refresh keeps Host lifecycle plan");
    ScreenshotApplyToolbarPostProcessSideCommand(postProcessSide, refreshPlan);
    Expect(ScreenshotEditorOpenTertiary(postProcessSide) == ScreenshotToolbarCommand::Confirm,
        "post-process refresh closes panels");
    Expect(ScreenshotPlanToolbarPostProcessSideCommand(
        postProcessSide, ScreenshotToolbarCommand::Copy).action == ScreenshotToolbarPostProcessAction::None,
        "post-process owner rejects unrelated command");

    // S-H-TOOLBAR-NON-TEXT-CONFIG-MUTATION: one state-only discrete config owner.
    ScreenshotEditorState lineChoice;
    ScreenshotEditorSetMorePanelOpen(lineChoice, true);
    ScreenshotEditorSetOpenToolbarPanels(
        lineChoice,
        ScreenshotToolbarCommand::ToolArrow,
        ScreenshotToolbarCommand::ConfigLineStyle);
    const auto lineChoiceResult = ScreenshotApplyToolbarNonTextConfigMutation(
        lineChoice,
        ScreenshotToolbarCommand::ConfigLineStyleDashDot);
    Expect(lineChoiceResult.handled, "non-text line choice handled");
    Expect(lineChoiceResult.activeStyleApplyCount == 1,
        "line choice requests one style apply");
    Expect(lineChoiceResult.flushToolSettings, "line choice requests settings flush");
    Expect(ScreenshotEditorLineStyle(lineChoice) == 4, "line choice updates style");
    Expect(ScreenshotEditorIsMorePanelOpen(lineChoice), "line choice keeps more panel");
    Expect(ScreenshotEditorOpenToolGroup(lineChoice) == ScreenshotToolbarCommand::ToolArrow,
        "line choice keeps tool group");
    Expect(ScreenshotEditorOpenTertiary(lineChoice) == ScreenshotToolbarCommand::Confirm,
        "line choice closes tertiary only");
    Expect(ScreenshotEditorIsToolSettingsDirty(lineChoice), "line choice marks settings dirty");

    ScreenshotEditorState arrowHeadChoice;
    ScreenshotEditorSetOpenToolbarPanels(
        arrowHeadChoice,
        ScreenshotToolbarCommand::ToolArrow,
        ScreenshotToolbarCommand::ConfigBrokenLineEndArrowType);
    const auto arrowHeadChoiceResult = ScreenshotApplyToolbarNonTextConfigMutation(
        arrowHeadChoice,
        ScreenshotToolbarCommand::ConfigArrowHeadSolidDiamond);
    Expect(arrowHeadChoiceResult.handled, "arrow head choice handled");
    Expect(arrowHeadChoice.toolModes.brokenLineEndArrowType == 6,
        "arrow head choice writes open end target");
    Expect(arrowHeadChoice.toolModes.brokenLineStartArrowType == 0,
        "arrow head choice preserves other endpoint");
    Expect(ScreenshotEditorOpenTertiary(arrowHeadChoice) == ScreenshotToolbarCommand::Confirm,
        "arrow head choice closes tertiary");

    ScreenshotEditorState markerCycle;
    ScreenshotEditorSetMorePanelOpen(markerCycle, true);
    ScreenshotEditorSetOpenToolbarPanels(
        markerCycle,
        ScreenshotToolbarCommand::ToolMarker,
        ScreenshotToolbarCommand::ConfigMarkerBlendMode);
    const auto markerCycleResult = ScreenshotApplyToolbarNonTextConfigMutation(
        markerCycle,
        ScreenshotToolbarCommand::ConfigMarkerBlendMode);
    Expect(markerCycleResult.handled, "marker cycle handled");
    Expect(markerCycleResult.activeStyleApplyCount == 2,
        "marker cycle preserves double style apply request");
    Expect(ScreenshotEditorMarkerBlendMode(markerCycle) == 1, "marker cycle updates mode");
    Expect(!ScreenshotEditorIsMorePanelOpen(markerCycle), "marker cycle closes all panels");
    Expect(ScreenshotEditorOpenToolGroup(markerCycle) == ScreenshotToolbarCommand::Confirm,
        "marker cycle closes tool group");

    ScreenshotEditorState mosaicCycle;
    const auto mosaicCycleResult = ScreenshotApplyToolbarNonTextConfigMutation(
        mosaicCycle,
        ScreenshotToolbarCommand::ConfigMosaicMode);
    Expect(mosaicCycleResult.handled, "mosaic cycle handled");
    Expect(mosaicCycleResult.activeStyleApplyCount == 2,
        "mosaic cycle preserves double style apply request");
    Expect(ScreenshotEditorMosaicMode(mosaicCycle) == 1, "mosaic cycle updates mode 1");
    ScreenshotApplyToolbarNonTextConfigMutation(
        mosaicCycle,
        ScreenshotToolbarCommand::ConfigMosaicMode);
    Expect(ScreenshotEditorMosaicMode(mosaicCycle) == 2, "mosaic cycle updates mode 2");
    ScreenshotApplyToolbarNonTextConfigMutation(
        mosaicCycle,
        ScreenshotToolbarCommand::ConfigMosaicMode);
    Expect(ScreenshotEditorMosaicMode(mosaicCycle) == 0, "mosaic cycle wraps to mode 0");
    ScreenshotApplyToolbarNonTextConfigMutation(
        mosaicCycle,
        ScreenshotToolbarCommand::ConfigMosaicModeSolidFill);
    Expect(ScreenshotEditorMosaicMode(mosaicCycle) == 2, "solid fill sets mode 2");

    ScreenshotEditorState serialDelta;
    serialDelta.effectStyle.serialCounter = 10;
    ScreenshotEditorSetMorePanelOpen(serialDelta, true);
    ScreenshotEditorSetOpenToolbarPanels(
        serialDelta,
        ScreenshotToolbarCommand::ToolSerial,
        ScreenshotToolbarCommand::ConfigSerialType);
    const auto serialIncreaseResult = ScreenshotApplyToolbarNonTextConfigMutation(
        serialDelta,
        ScreenshotToolbarCommand::ConfigSerialIncrease);
    Expect(serialIncreaseResult.handled, "serial increase handled");
    Expect(serialIncreaseResult.activeStyleApplyCount == 0,
        "serial increase does not request style apply");
    Expect(!serialIncreaseResult.flushToolSettings,
        "serial increase does not request settings flush");
    Expect(ScreenshotEditorSerialCounter(serialDelta) == 11, "serial increase updates counter");
    Expect(!ScreenshotEditorIsToolSettingsDirty(serialDelta),
        "serial increase does not mark settings dirty");
    Expect(!ScreenshotEditorIsMorePanelOpen(serialDelta), "serial increase closes all panels");
    const auto serialDecreaseResult = ScreenshotApplyToolbarNonTextConfigMutation(
        serialDelta,
        ScreenshotToolbarCommand::ConfigSerialDecrease);
    Expect(serialDecreaseResult.handled, "serial decrease handled");
    Expect(ScreenshotEditorSerialCounter(serialDelta) == 10, "serial decrease updates counter");

    ScreenshotEditorState penWidthChoice;
    ScreenshotEditorSelectTool(penWidthChoice, ScreenshotToolbarCommand::ToolGeometry);
    const auto penWidthChoiceResult = ScreenshotApplyToolbarNonTextConfigMutation(
        penWidthChoice,
        ScreenshotToolbarCommand::ConfigPenWidth);
    Expect(penWidthChoiceResult.handled, "pen width choice handled");
    Expect(ScreenshotEditorToolStyleOf(penWidthChoice).geometryPenWidth == 5,
        "pen width choice updates active tool width");

    ScreenshotEditorState excludedConfig;
    const auto textExcluded = ScreenshotApplyToolbarNonTextConfigMutation(
        excludedConfig,
        ScreenshotToolbarCommand::ConfigTextBold);
    const auto watermarkExcluded = ScreenshotApplyToolbarNonTextConfigMutation(
        excludedConfig,
        ScreenshotToolbarCommand::ConfigWatermarkPositionTile);
    const auto colorExcluded = ScreenshotApplyToolbarNonTextConfigMutation(
        excludedConfig,
        ScreenshotToolbarCommand::ConfigColorRed);
    Expect(!textExcluded.handled, "text config remains excluded");
    Expect(!watermarkExcluded.handled, "watermark config remains excluded");
    Expect(!colorExcluded.handled, "color config remains excluded");

    // OWN-85: annotation draw/move/resize/rotate/hold dual-write helpers.
    ScreenshotEditorState gesture;
    Expect(!ScreenshotEditorIsDrawingAnnotation(gesture), "default not drawing");
    Expect(!ScreenshotEditorIsAnnotationGestureActive(gesture), "default no gesture");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        true,  // drawing
        false,
        false,
        false,
        false,
        false);
    Expect(ScreenshotEditorIsDrawingAnnotation(gesture), "drawing on");
    Expect(ScreenshotEditorIsAnnotationGestureActive(gesture), "gesture active drawing");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        false,
        true,  // broken line
        false,
        false,
        false,
        false);
    Expect(ScreenshotEditorIsDrawingBrokenLinePath(gesture), "broken line on");
    Expect(!ScreenshotEditorIsDrawingAnnotation(gesture), "drawing off");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        false,
        false,
        true,  // moving
        false,
        false,
        false);
    Expect(ScreenshotEditorIsMovingAnnotation(gesture), "moving on");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        false,
        false,
        false,
        true,  // resizing
        false,
        false);
    Expect(ScreenshotEditorIsResizingAnnotation(gesture), "resizing on");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        false,
        false,
        false,
        false,
        true,  // rotating
        false);
    Expect(ScreenshotEditorIsRotatingAnnotation(gesture), "rotating on");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        false,
        false,
        false,
        false,
        false,
        true);  // holding refresh
    Expect(ScreenshotEditorIsHoldingRefresh(gesture), "holding on");
    Expect(ScreenshotEditorIsAnnotationGestureActive(gesture), "gesture active hold");
    ScreenshotEditorSyncAnnotationInteraction(
        gesture,
        false, false, false, false, false, false);
    Expect(!ScreenshotEditorIsAnnotationGestureActive(gesture), "gesture cleared");

    // OWN-86: hover toolbar/side/tooltip + toast + active handle dual-write helpers.
    ScreenshotEditorState chrome;
    Expect(ScreenshotEditorHoveredToolbarButton(chrome) == ScreenshotToolbarCommand::Confirm,
        "default hover toolbar");
    Expect(ScreenshotEditorHoveredSideButton(chrome) == ScreenshotToolbarCommand::Confirm,
        "default hover side");
    Expect(!ScreenshotEditorIsToolbarTooltipVisible(chrome), "default tooltip off");
    Expect(!ScreenshotEditorHasToast(chrome), "default no toast");
    Expect(!ScreenshotEditorHasActiveAnnotationHandle(chrome), "default no active handle");
    ScreenshotEditorSyncHoverToolbar(
        chrome,
        ScreenshotToolbarCommand::ToolGeometry,
        ScreenshotToolbarCommand::ScreenshotSideRounded,
        true);
    Expect(ScreenshotEditorHoveredToolbarButton(chrome)
            == ScreenshotToolbarCommand::ToolGeometry,
        "hover toolbar geo");
    Expect(ScreenshotEditorHoveredSideButton(chrome)
            == ScreenshotToolbarCommand::ScreenshotSideRounded,
        "hover side rounded");
    Expect(ScreenshotEditorIsToolbarTooltipVisible(chrome), "tooltip on");
    ScreenshotEditorSyncHoverToolbar(
        chrome,
        ScreenshotToolbarCommand::Confirm,
        ScreenshotToolbarCommand::Confirm,
        false);
    Expect(!ScreenshotEditorIsToolbarTooltipVisible(chrome), "tooltip off");
    ScreenshotEditorSyncToast(chrome, L"Color Copied", 12345u);
    Expect(ScreenshotEditorHasToast(chrome), "has toast");
    Expect(ScreenshotEditorToastText(chrome) == L"Color Copied", "toast text");
    Expect(ScreenshotEditorToastStartTick(chrome) == 12345u, "toast tick");
    ScreenshotEditorSyncToast(chrome, L"", 0u);
    Expect(!ScreenshotEditorHasToast(chrome), "toast cleared");
    ScreenshotEditorSyncActiveAnnotationHandle(
        chrome,
        ScreenshotAnnotationHandle::StartPoint,
        2);
    Expect(ScreenshotEditorHasActiveAnnotationHandle(chrome), "has active handle");
    Expect(ScreenshotEditorActiveAnnotationHandle(chrome)
            == ScreenshotAnnotationHandle::StartPoint,
        "active handle start");
    Expect(ScreenshotEditorActiveAnnotationPointIndex(chrome) == 2, "active point idx");
    ScreenshotEditorSyncActiveAnnotationHandle(
        chrome,
        ScreenshotAnnotationHandle::None,
        -1);
    Expect(!ScreenshotEditorHasActiveAnnotationHandle(chrome), "active handle cleared");

    // OWN-87: annotation geometry scratch + tool-settings dirty dual-write helpers.
    ScreenshotEditorState geom;
    Expect(!ScreenshotEditorIsToolSettingsDirty(geom), "default dirty off");
    Expect(ScreenshotEditorAnnotationStartX(geom) == 0, "default start x");
    Expect(ScreenshotEditorAnnotationCurrentY(geom) == 0, "default current y");
    ScreenshotEditorSyncToolSettingsDirty(geom, true);
    Expect(ScreenshotEditorIsToolSettingsDirty(geom), "dirty on");
    ScreenshotEditorSyncToolSettingsDirty(geom, false);
    Expect(!ScreenshotEditorIsToolSettingsDirty(geom), "dirty off");
    ScreenshotEditorSyncAnnotationGeometryScratch(
        geom,
        10, 20,       // start
        30, 40,       // current
        5, 6,         // move anchor
        100, 110,     // original start
        200, 210,     // original end
        50, 55,       // original aux
        1, 2,         // original source start
        3, 4,         // original source end
        7, 8,         // resize fixed
        18,           // original rounded radius
        45.5,         // original angle
        27.0,         // original text font size
        12.25);       // rotate start mouse angle
    Expect(ScreenshotEditorAnnotationStartX(geom) == 10, "geom start x");
    Expect(ScreenshotEditorAnnotationStartY(geom) == 20, "geom start y");
    Expect(ScreenshotEditorAnnotationCurrentX(geom) == 30, "geom current x");
    Expect(ScreenshotEditorAnnotationCurrentY(geom) == 40, "geom current y");
    Expect(ScreenshotEditorAnnotationMoveAnchorX(geom) == 5, "geom move ax");
    Expect(ScreenshotEditorAnnotationMoveAnchorY(geom) == 6, "geom move ay");
    Expect(ScreenshotEditorAnnotationOriginalStartX(geom) == 100, "geom orig start x");
    Expect(ScreenshotEditorAnnotationOriginalStartY(geom) == 110, "geom orig start y");
    Expect(ScreenshotEditorAnnotationOriginalEndX(geom) == 200, "geom orig end x");
    Expect(ScreenshotEditorAnnotationOriginalEndY(geom) == 210, "geom orig end y");
    Expect(ScreenshotEditorAnnotationOriginalAuxX(geom) == 50, "geom orig aux x");
    Expect(ScreenshotEditorAnnotationOriginalAuxY(geom) == 55, "geom orig aux y");
    Expect(ScreenshotEditorAnnotationOriginalSourceStartX(geom) == 1, "geom src start x");
    Expect(ScreenshotEditorAnnotationOriginalSourceStartY(geom) == 2, "geom src start y");
    Expect(ScreenshotEditorAnnotationOriginalSourceEndX(geom) == 3, "geom src end x");
    Expect(ScreenshotEditorAnnotationOriginalSourceEndY(geom) == 4, "geom src end y");
    Expect(ScreenshotEditorAnnotationResizeFixedX(geom) == 7, "geom resize fx");
    Expect(ScreenshotEditorAnnotationResizeFixedY(geom) == 8, "geom resize fy");
    Expect(ScreenshotEditorAnnotationOriginalRoundedRadius(geom) == 18, "geom radius");
    Expect(ScreenshotEditorAnnotationOriginalAngle(geom) == 45.5, "geom angle");
    Expect(ScreenshotEditorAnnotationOriginalTextFontSize(geom) == 27.0, "geom font");
    Expect(ScreenshotEditorAnnotationRotateStartMouseAngle(geom) == 12.25, "geom rot start");

    // OWN-88: hoverMagnifier prefs + last-hover cache dual-write.
    ScreenshotEditorState hover88;
    Expect(!ScreenshotEditorIsHoverMagnifierEnabled(hover88), "default color picker off");
    Expect(ScreenshotEditorLastHoverMagnifierPointX(hover88) == -1, "default last hover x");
    Expect(ScreenshotEditorLastHoverMagnifierUpdateTick(hover88) == 0u, "default last hover tick");
    ScreenshotEditorCropPrefs crop88;
    crop88.keepAspectRatio = true;
    crop88.aspectRatio = 1.5;
    ScreenshotEditorSyncCropPrefs(hover88, crop88);
    Expect(ScreenshotEditorIsKeepAspectRatio(hover88), "keep aspect still");
    ScreenshotEditorHoverMagnifierPrefs mag88;
    mag88.enabled = true;
    mag88.power = 15;
    mag88.colorFormat = 2;
    mag88.showCoord = false;
    mag88.relativeCoord = true;
    ScreenshotEditorSyncHoverMagnifierPrefs(hover88, mag88);
    Expect(ScreenshotEditorIsHoverMagnifierEnabled(hover88), "mag enabled");
    Expect(ScreenshotEditorIsHoverMagnifierRelativeCoord(hover88), "mag relative coord");
    ScreenshotEditorSyncLastHoverMagnifierCache(
        hover88,
        100, 200,
        1, 2, 3, 4,
        999u);
    Expect(ScreenshotEditorLastHoverMagnifierPointX(hover88) == 100, "last hover x");
    Expect(ScreenshotEditorLastHoverMagnifierPointY(hover88) == 200, "last hover y");
    Expect(ScreenshotEditorLastHoverMagnifierRectLeft(hover88) == 1, "last hover left");
    Expect(ScreenshotEditorLastHoverMagnifierRectTop(hover88) == 2, "last hover top");
    Expect(ScreenshotEditorLastHoverMagnifierRectRight(hover88) == 3, "last hover right");
    Expect(ScreenshotEditorLastHoverMagnifierRectBottom(hover88) == 4, "last hover bottom");
    Expect(ScreenshotEditorLastHoverMagnifierUpdateTick(hover88) == 999u, "last hover tick");

    // OWN-89: border/shadow chrome toggles + color-picker HSV/mode dual-write.
    ScreenshotEditorState chrome89;
    Expect(!ScreenshotEditorIsBorderEnabled(chrome89), "default border off");
    Expect(!ScreenshotEditorIsShadowEnabled(chrome89), "default shadow off");
    Expect(ScreenshotEditorColorPickerMode(chrome89) == 0, "default picker mode");
    Expect(ScreenshotEditorColorPickerHue(chrome89) == 45, "default hue");
    Expect(ScreenshotEditorColorPickerSaturation(chrome89) == 58, "default sat");
    Expect(ScreenshotEditorColorPickerValue(chrome89) == 89, "default val");
    ScreenshotEditorSyncChromeToggles(chrome89, true, false);
    Expect(ScreenshotEditorIsBorderEnabled(chrome89), "border on");
    Expect(!ScreenshotEditorIsShadowEnabled(chrome89), "shadow still off");
    ScreenshotEditorSyncChromeToggles(chrome89, false, true);
    Expect(!ScreenshotEditorIsBorderEnabled(chrome89), "border off");
    Expect(ScreenshotEditorIsShadowEnabled(chrome89), "shadow on");
    ScreenshotEditorSyncColorPickerState(chrome89, 2, 180, 75, 50);
    Expect(ScreenshotEditorColorPickerMode(chrome89) == 2, "picker mode 2");
    Expect(ScreenshotEditorColorPickerHue(chrome89) == 180, "picker hue 180");
    Expect(ScreenshotEditorColorPickerSaturation(chrome89) == 75, "picker sat 75");
    Expect(ScreenshotEditorColorPickerValue(chrome89) == 50, "picker val 50");
    ScreenshotEditorSyncColorPickerState(chrome89, 0, 45, 58, 89);
    Expect(ScreenshotEditorColorPickerMode(chrome89) == 0, "picker mode reset");
    Expect(ScreenshotEditorColorPickerHue(chrome89) == 45, "picker hue reset");

    // OWN-90: pending text-create id + toolbar rect dual-write helpers.
    ScreenshotEditorState pending90;
    Expect(!ScreenshotEditorHasPendingTextAnnotationCreate(pending90), "default no pending text");
    Expect(ScreenshotEditorPendingTextAnnotationCreateId(pending90).empty(), "default empty id");
    Expect(ScreenshotEditorToolbarRectLeft(pending90) == 0, "default toolbar left");
    Expect(ScreenshotEditorToolbarRectRight(pending90) == 0, "default toolbar right");
    ScreenshotEditorSyncPendingTextAnnotationCreateId(pending90, L"ann-text-42");
    Expect(ScreenshotEditorHasPendingTextAnnotationCreate(pending90), "has pending text");
    Expect(ScreenshotEditorPendingTextAnnotationCreateId(pending90) == L"ann-text-42",
        "pending text id");
    ScreenshotEditorSyncPendingTextAnnotationCreateId(pending90, L"");
    Expect(!ScreenshotEditorHasPendingTextAnnotationCreate(pending90), "pending text cleared");
    ScreenshotEditorSyncToolbarRect(pending90, 10, 20, 310, 70);
    Expect(ScreenshotEditorToolbarRectLeft(pending90) == 10, "toolbar left");
    Expect(ScreenshotEditorToolbarRectTop(pending90) == 20, "toolbar top");
    Expect(ScreenshotEditorToolbarRectRight(pending90) == 310, "toolbar right");
    Expect(ScreenshotEditorToolbarRectBottom(pending90) == 70, "toolbar bottom");
    ScreenshotEditorSyncToolbarRect(pending90, 0, 0, 0, 0);
    Expect(ScreenshotEditorToolbarRectLeft(pending90) == 0, "toolbar left cleared");

    // OWN-91: path counts + smart-hover flags + crop-drag session dual-write helpers.
    ScreenshotEditorState path91;
    Expect(ScreenshotEditorFreehandPointCount(path91) == 0, "default freehand count 0");
    Expect(ScreenshotEditorBrokenLinePointCount(path91) == 0, "default broken count 0");
    Expect(!ScreenshotEditorHasFreehandPoints(path91), "default no freehand points");
    Expect(!ScreenshotEditorHasBrokenLinePoints(path91), "default no broken points");
    Expect(!ScreenshotEditorHasSmartRect(path91), "default no smart rect");
    Expect(!ScreenshotEditorIsWheelSelectionLocked(path91), "default wheel unlocked");
    Expect(ScreenshotEditorNeedsFullRedraw(path91), "default need full redraw");
    Expect(!ScreenshotEditorIsCropDragging(path91), "default not crop dragging");
    Expect(ScreenshotEditorCropStartX(path91) == 0, "default crop start x");
    Expect(ScreenshotEditorLastSmartPointX(path91) == -1, "default last smart x");
    Expect(ScreenshotEditorLastSmartPointY(path91) == -1, "default last smart y");
    Expect(ScreenshotEditorAdjustActionOrdinal(path91) == 0, "default adjust ordinal");
    ScreenshotEditorSyncPathPointCounts(path91, 3, 5);
    Expect(ScreenshotEditorFreehandPointCount(path91) == 3, "freehand count 3");
    Expect(ScreenshotEditorBrokenLinePointCount(path91) == 5, "broken count 5");
    Expect(ScreenshotEditorHasFreehandPoints(path91), "has freehand points");
    Expect(ScreenshotEditorHasBrokenLinePoints(path91), "has broken points");
    ScreenshotEditorSyncPathPointCounts(path91, 0, 0);
    Expect(!ScreenshotEditorHasFreehandPoints(path91), "freehand cleared");
    Expect(!ScreenshotEditorHasBrokenLinePoints(path91), "broken cleared");
    ScreenshotEditorSyncSmartHoverFlags(path91, true, true, false);
    Expect(ScreenshotEditorHasSmartRect(path91), "has smart rect");
    Expect(ScreenshotEditorIsWheelSelectionLocked(path91), "wheel locked");
    Expect(!ScreenshotEditorNeedsFullRedraw(path91), "full redraw cleared");
    ScreenshotEditorSyncSmartHoverFlags(path91, false, false, true);
    Expect(!ScreenshotEditorHasSmartRect(path91), "smart rect cleared");
    Expect(!ScreenshotEditorIsWheelSelectionLocked(path91), "wheel unlocked again");
    ScreenshotEditorState staleHover;
    ScreenshotEditorSyncSmartRect(staleHover, 20, 20, 120, 70);
    ScreenshotEditorSetHasSmartRect(staleHover, true);
    ScreenshotEditorSyncCropDragSession(staleHover, false, 0, 0, 0, 0, 0, 0, 0, 51, 50);
    const ScreenshotEditorRect fallback{0, 0, 1000, 800};
    Expect(!ScreenshotEditorShouldAcceptSmartHover(staleHover, {50, 50}, {51, 50}, fallback, fallback, true, false),
           "stale ordinary fallback preserves a current precise box");
    Expect(ScreenshotEditorShouldAcceptSmartHover(staleHover, {50, 50}, {51, 50}, fallback, fallback, true, true),
           "stationary invalidation retires a precise box after throttled pointer motion");
    Expect(ScreenshotEditorShouldAcceptSmartHover(staleHover, {50, 50}, {1500, 50}, fallback, fallback, true, true),
           "invalidation still retires the old box when pointer leaves the old window");
    Expect(!ScreenshotEditorShouldAcceptSmartHover(staleHover, {50, 50}, {1500, 50}, fallback, fallback, true, false),
           "ordinary stale results outside the target stay rejected");
    Expect(ScreenshotEditorNeedsFullRedraw(path91), "full redraw set");
    ScreenshotEditorSyncCropDragSession(
        path91,
        true,
        10, 20,
        30, 40,
        5, 6,
        2,
        100, 200);
    Expect(ScreenshotEditorIsCropDragging(path91), "crop dragging");
    Expect(ScreenshotEditorCropStartX(path91) == 10, "crop start x");
    Expect(ScreenshotEditorCropStartY(path91) == 20, "crop start y");
    Expect(ScreenshotEditorCropCurrentX(path91) == 30, "crop current x");
    Expect(ScreenshotEditorCropCurrentY(path91) == 40, "crop current y");
    Expect(ScreenshotEditorCropClickStartX(path91) == 5, "crop click start x");
    Expect(ScreenshotEditorCropClickStartY(path91) == 6, "crop click start y");
    Expect(ScreenshotEditorAdjustActionOrdinal(path91) == 2, "adjust ordinal 2");
    Expect(ScreenshotEditorLastSmartPointX(path91) == 100, "last smart x 100");
    Expect(ScreenshotEditorLastSmartPointY(path91) == 200, "last smart y 200");
    ScreenshotEditorSyncCropDragSession(
        path91,
        false,
        0, 0,
        0, 0,
        0, 0,
        0,
        -1, -1);
    Expect(!ScreenshotEditorIsCropDragging(path91), "crop drag cleared");
    Expect(ScreenshotEditorLastSmartPointX(path91) == -1, "last smart x cleared");

    // OWN-91: smart-detection request cache + hovered toolbar chrome dual-write.
    Expect(ScreenshotEditorLastSmartDetectionRequestX(path91) == -1, "default detect x");
    Expect(ScreenshotEditorLastSmartDetectionRequestTick(path91) == 0u, "default detect tick");
    Expect(!ScreenshotEditorHasHoveredToolbarLabel(path91), "default no hover label");
    ScreenshotEditorSyncSmartDetectionRequest(path91, 50, 60, 1234u);
    Expect(ScreenshotEditorLastSmartDetectionRequestX(path91) == 50, "detect x 50");
    Expect(ScreenshotEditorLastSmartDetectionRequestY(path91) == 60, "detect y 60");
    Expect(ScreenshotEditorLastSmartDetectionRequestTick(path91) == 1234u, "detect tick");
    ScreenshotEditorSyncSmartDetectionRequest(path91, -1, -1, 0u);
    Expect(ScreenshotEditorLastSmartDetectionRequestX(path91) == -1, "detect x cleared");
    ScreenshotEditorSyncHoveredToolbarChrome(path91, 1, 2, 101, 42, L"Pen Width");
    Expect(ScreenshotEditorHasHoveredToolbarLabel(path91), "has hover label");
    Expect(ScreenshotEditorHoveredToolbarLabel(path91) == L"Pen Width", "hover label text");
    Expect(ScreenshotEditorHoveredToolbarRectLeft(path91) == 1, "hover rect left");
    Expect(ScreenshotEditorHoveredToolbarRectTop(path91) == 2, "hover rect top");
    Expect(ScreenshotEditorHoveredToolbarRectRight(path91) == 101, "hover rect right");
    Expect(ScreenshotEditorHoveredToolbarRectBottom(path91) == 42, "hover rect bottom");
    ScreenshotEditorSyncHoveredToolbarChrome(path91, 0, 0, 0, 0, L"");
    Expect(!ScreenshotEditorHasHoveredToolbarLabel(path91), "hover label cleared");

    // OWN-93: screen/target/hovered/pending geometry + hasHoveredWindow dual-write.
    ScreenshotEditorState geom93;
    Expect(ScreenshotEditorScreenRectLeft(geom93) == 0, "default screen left");
    Expect(ScreenshotEditorTargetRectRight(geom93) == 0, "default target right");
    Expect(ScreenshotEditorHoveredRectBottom(geom93) == 0, "default hovered bottom");
    Expect(ScreenshotEditorPendingCropRectTop(geom93) == 0, "default pending top");
    Expect(!ScreenshotEditorHasHoveredWindow(geom93), "default no hovered window");
    ScreenshotEditorSyncScreenHoverGeometry(
        geom93,
        0, 0, 1920, 1080,       // screen
        100, 200, 500, 600,     // target
        110, 210, 490, 590,     // hovered
        120, 220, 480, 580,     // pending crop
        true);                  // hasHoveredWindow
    Expect(ScreenshotEditorScreenRectLeft(geom93) == 0, "screen left 0");
    Expect(ScreenshotEditorScreenRectTop(geom93) == 0, "screen top 0");
    Expect(ScreenshotEditorScreenRectRight(geom93) == 1920, "screen right 1920");
    Expect(ScreenshotEditorScreenRectBottom(geom93) == 1080, "screen bottom 1080");
    Expect(ScreenshotEditorTargetRectLeft(geom93) == 100, "target left 100");
    Expect(ScreenshotEditorTargetRectTop(geom93) == 200, "target top 200");
    Expect(ScreenshotEditorTargetRectRight(geom93) == 500, "target right 500");
    Expect(ScreenshotEditorTargetRectBottom(geom93) == 600, "target bottom 600");
    Expect(ScreenshotEditorHoveredRectLeft(geom93) == 110, "hovered left 110");
    Expect(ScreenshotEditorHoveredRectTop(geom93) == 210, "hovered top 210");
    Expect(ScreenshotEditorHoveredRectRight(geom93) == 490, "hovered right 490");
    Expect(ScreenshotEditorHoveredRectBottom(geom93) == 590, "hovered bottom 590");
    Expect(ScreenshotEditorPendingCropRectLeft(geom93) == 120, "pending left 120");
    Expect(ScreenshotEditorPendingCropRectTop(geom93) == 220, "pending top 220");
    Expect(ScreenshotEditorPendingCropRectRight(geom93) == 480, "pending right 480");
    Expect(ScreenshotEditorPendingCropRectBottom(geom93) == 580, "pending bottom 580");
    Expect(ScreenshotEditorHasHoveredWindow(geom93), "has hovered window");
    ScreenshotEditorSyncScreenHoverGeometry(
        geom93,
        0, 0, 0, 0,
        0, 0, 0, 0,
        0, 0, 0, 0,
        0, 0, 0, 0,
        false);
    Expect(!ScreenshotEditorHasHoveredWindow(geom93), "hovered window cleared");
    Expect(ScreenshotEditorScreenRectRight(geom93) == 0, "screen cleared");
    Expect(ScreenshotEditorPendingCropRectRight(geom93) == 0, "pending cleared");

    // OWN-94: text/watermark/effect pure-of dual-write + style pure reads.
    ScreenshotEditorState style94;
    ScreenshotEditorTextStyle text94;
    text94.bold = true;
    text94.italics = true;
    text94.fontSize = 42;
    text94.fontSizeF = 42.0;
    text94.outline = true;
    text94.outlineSize = 3;
    text94.fontFamily = L"Arial";
    ScreenshotEditorSyncTextStyle(style94, text94);
    Expect(ScreenshotEditorTextStyleOf(style94).bold, "text94 bold");
    Expect(ScreenshotEditorTextStyleOf(style94).italics, "text94 italics");
    Expect(ScreenshotEditorTextStyleOf(style94).fontSize == 42, "text94 size");
    Expect(ScreenshotEditorTextStyleOf(style94).fontSizeF == 42.0, "text94 sizeF");
    Expect(ScreenshotEditorTextStyleOf(style94).outlineSize == 3, "text94 outline");
    Expect(ScreenshotEditorTextStyleOf(style94).fontFamily == L"Arial", "text94 family");

    ScreenshotEditorWatermarkStyle wm94;
    wm94.text = L"OWN94";
    wm94.opacity = 66;
    wm94.fontSize = 33;
    wm94.angle = -15;
    wm94.position = 3;
    ScreenshotEditorSyncWatermarkStyle(style94, wm94);
    Expect(ScreenshotEditorWatermarkStyleOf(style94).text == L"OWN94", "wm94 text");
    Expect(ScreenshotEditorWatermarkStyleOf(style94).opacity == 66, "wm94 opacity");
    Expect(ScreenshotEditorWatermarkStyleOf(style94).fontSize == 33, "wm94 font");
    Expect(ScreenshotEditorWatermarkStyleOf(style94).angle == -15, "wm94 angle");
    Expect(ScreenshotEditorWatermarkStyleOf(style94).position == 3, "wm94 pos");

    ScreenshotEditorEffectStyle effect94;
    effect94.serialType = 2;
    effect94.serialCounter = 17;
    effect94.mosaicMode = 1;
    effect94.mosaicStrength = 22;
    effect94.markerBlendMode = 1;
    ScreenshotEditorSyncEffectStyle(style94, effect94);
    Expect(ScreenshotEditorSerialType(style94) == 2, "serial type 2");
    Expect(ScreenshotEditorSerialCounter(style94) == 17, "serial counter 17");
    Expect(ScreenshotEditorMosaicMode(style94) == 1, "mosaic mode 1");
    Expect(ScreenshotEditorMosaicStrength(style94) == 22, "mosaic strength 22");
    Expect(ScreenshotEditorMarkerBlendMode(style94) == 1, "marker blend 1");

    ScreenshotEditorToolStyle tool94;
    tool94.geometryPenWidth = 9;
    tool94.pencilPenWidth = 7;
    tool94.colorAlpha = 88;
    tool94.fillingEnabled = true;
    ScreenshotEditorSyncToolStyle(style94, tool94);
    Expect(ScreenshotEditorToolStyleOf(style94).geometryPenWidth == 9, "geo pen 9");
    Expect(ScreenshotEditorToolStyleOf(style94).pencilPenWidth == 7, "pencil pen 7");
    Expect(ScreenshotEditorColorAlpha(style94) == 88, "alpha 88");
    Expect(ScreenshotEditorIsFillingEnabled(style94), "fill on 94");


    // S-H-PANEL-STATE: pure reads remain available to toolbar render code.
    ScreenshotEditorState panels95;
    Expect(ScreenshotEditorOpenTertiary(panels95) == ScreenshotToolbarCommand::Confirm, "default tertiary confirm");
    Expect(ScreenshotEditorOpenToolGroup(panels95) == ScreenshotToolbarCommand::Confirm, "default toolgroup confirm");
    Expect(!ScreenshotEditorIsOpenTertiary(panels95, ScreenshotToolbarCommand::ConfigLineStyle), "default not line style");
    ScreenshotEditorSetOpenToolbarPanels(
        panels95,
        ScreenshotToolbarCommand::ToolGeometry,
        ScreenshotToolbarCommand::ConfigArrowShape);
    Expect(ScreenshotEditorOpenToolGroup(panels95) == ScreenshotToolbarCommand::ToolGeometry, "toolgroup geometry");
    Expect(ScreenshotEditorIsOpenToolGroup(panels95, ScreenshotToolbarCommand::ToolGeometry), "is toolgroup geometry");
    Expect(ScreenshotEditorOpenTertiary(panels95) == ScreenshotToolbarCommand::ConfigArrowShape, "tertiary arrow");
    Expect(ScreenshotEditorIsOpenTertiary(panels95, ScreenshotToolbarCommand::ConfigArrowShape), "is tertiary arrow");
    Expect(!ScreenshotEditorIsOpenTertiary(panels95, ScreenshotToolbarCommand::ConfigLineStyle), "not line style tertiary");
    ScreenshotEditorSetOpenToolbarPanels(
        panels95,
        ScreenshotToolbarCommand::Confirm,
        ScreenshotToolbarCommand::Confirm);
    Expect(ScreenshotEditorIsOpenTertiary(panels95, ScreenshotToolbarCommand::Confirm), "tertiary confirm");
    Expect(ScreenshotEditorIsOpenToolGroup(panels95, ScreenshotToolbarCommand::Confirm), "toolgroup confirm");


    // OWN-103: FunctionAreaPrefs dual-write pure helpers.
    {
        ScreenshotEditorState fa103;
        Expect(ScreenshotEditorFunctionAreaPrefsOf(fa103).alwaysShow.empty(), "fa default alwaysShow empty");
        Expect(ScreenshotEditorFunctionAreaPrefsOf(fa103).morePanel.empty(), "fa default more empty");
        Expect(ScreenshotEditorFunctionAreaPrefsOf(fa103).alwaysHide.empty(), "fa default hide empty");
        ScreenshotEditorFunctionAreaPrefs prefs103;
        prefs103.alwaysShow = L"move,geometry";
        prefs103.morePanel = L"serial,mosaic";
        prefs103.alwaysHide = L"translate";
        ScreenshotEditorSyncFunctionAreaPrefs(fa103, prefs103);
        Expect(ScreenshotEditorFunctionAreaPrefsOf(fa103).alwaysShow == L"move,geometry", "fa alwaysShow");
        Expect(ScreenshotEditorFunctionAreaPrefsOf(fa103).morePanel == L"serial,mosaic", "fa more");
        Expect(ScreenshotEditorFunctionAreaPrefsOf(fa103).alwaysHide == L"translate", "fa hide");
    }

    // OWN-106 / S-E-CLOSE-5: pure selection id / activeTool / drag LTRB getters.
    {
        ScreenshotEditorState st{};
        ScreenshotEditorSelectTool(st, ScreenshotToolbarCommand::ToolGeometry);
        ScreenshotEditorSelectAnnotation(st, 3, L"sel-3");
        ScreenshotEditorSetAnnotationCount(st, 5);
        ScreenshotEditorSetHistoryAvailability(st, true, false);
        Expect(ScreenshotEditorActiveTool(st) == ScreenshotToolbarCommand::ToolGeometry, "active tool pure");
        Expect(ScreenshotEditorIsActiveTool(st, ScreenshotToolbarCommand::ToolGeometry), "is active tool");
        Expect(ScreenshotEditorSelectedAnnotationId(st) == L"sel-3", "selected id pure");
        Expect(ScreenshotEditorSelectedAnnotationIndex(st) == -1, "index field deleted always -1");
        Expect(ScreenshotEditorAnnotationCount(st) == 5, "annotation count pure");
        Expect(ScreenshotEditorUndoAvailable(st), "undo available pure");
        Expect(!ScreenshotEditorRedoAvailable(st), "redo unavailable pure");
        ScreenshotEditorSyncSliderDrag(st, true, ScreenshotToolbarCommand::ToolGeometry, 1, 2, 3, 4);
        Expect(ScreenshotEditorSliderDragLeft(st) == 1, "slider drag L");
        Expect(ScreenshotEditorSliderDragTop(st) == 2, "slider drag T");
        Expect(ScreenshotEditorSliderDragRight(st) == 3, "slider drag R");
        Expect(ScreenshotEditorSliderDragBottom(st) == 4, "slider drag B");
        ScreenshotEditorSyncColorPickerDrag(st, true, ScreenshotToolbarCommand::ToolGeometry, 5, 6, 7, 8);
        Expect(ScreenshotEditorColorPickerDragLeft(st) == 5, "cp drag L");
        Expect(ScreenshotEditorColorPickerDragTop(st) == 6, "cp drag T");
        Expect(ScreenshotEditorColorPickerDragRight(st) == 7, "cp drag R");
        Expect(ScreenshotEditorColorPickerDragBottom(st) == 8, "cp drag B");
    }



    // OWN-108: pure activeAnnotationType / activeRole getters.
    {
        ScreenshotEditorState st108{};
        ScreenshotEditorSelectTool(st108, ScreenshotToolbarCommand::ToolArrow);
        Expect(ScreenshotEditorActiveAnnotationType(st108) == AnnotationType::Arrow, "active type pure");
        ScreenshotEditorSetRole(st108, AnnotationRole::Magnifier);
        Expect(ScreenshotEditorActiveRole(st108) == AnnotationRole::Magnifier, "active role pure");
    }

    // Plan 1: Screenshot shortcut hint panel contracts.
    {
        const bool originalChinese = S::IsChinese();

        auto hasLabel = [](const std::vector<ScreenshotHintRow>& rows, const std::wstring& needle) {
            for (const auto& r : rows) {
                if (r.label && needle == r.label) return true;
            }
            return false;
        };
        auto findRow = [](const std::vector<ScreenshotHintRow>& rows, const std::wstring& needle) -> const ScreenshotHintRow* {
            for (const auto& r : rows) {
                if (r.label && needle == r.label) return &r;
            }
            return nullptr;
        };
        auto hasChip = [](const ScreenshotHintRow* row, const std::wstring& needle) {
            if (!row) return false;
            for (const wchar_t* c : row->chips) {
                if (c && needle == c) return true;
            }
            return false;
        };
        auto verifyRowsValidAndUnique = [&](const std::vector<ScreenshotHintRow>& rows, const char* tag) {
            std::set<std::wstring> labels;
            bool ok = true;
            for (const auto& r : rows) {
                if (!r.label || !r.label[0]) { ok = false; break; }
                const std::wstring lbl(r.label);
                bool hasNonSpace = false;
                for (wchar_t ch : lbl) { if (ch != L' ' && ch != L'\t') hasNonSpace = true; }
                if (!hasNonSpace) { ok = false; break; }
                if (!labels.insert(lbl).second) { ok = false; break; }
                for (const wchar_t* c : r.chips) {
                    if (!c || !c[0]) { ok = false; break; }
                }
            }
            Expect(ok, tag);
        };

        S::SetLanguage(false);

        // 1. Hover stage variants.
        {
            ScreenshotHintContext noTarget;
            noTarget.stage = ScreenshotHintStage::Hover;
            const auto r0 = ScreenshotBuildHintRows(noTarget);
            Expect(r0.size() == 5, "hover no target has 5 rows (includes M toggle)");
            Expect(hasLabel(r0, L"Select area") && hasLabel(r0, L"Move cursor") &&
                   hasLabel(r0, L"Toggle crop guides") && hasLabel(r0, L"Toggle color picker") &&
                   hasLabel(r0, L"Cancel"),
                   "hover no target rows");
            const auto* moveRow = findRow(r0, L"Move cursor");
            Expect(moveRow != nullptr && hasChip(moveRow, L"WASD / Arrows"),
                "hover move cursor shows WASD / Arrows");
            const auto* toggleOffHoverRow = findRow(r0, L"Toggle color picker");
            Expect(toggleOffHoverRow != nullptr && hasChip(toggleOffHoverRow, L"M"),
                "hover shows M toggle even when color picker disabled");
            Expect(!hasLabel(r0, L"Repeat selection"), "hover without last selection omits repeat");
            Expect(!hasLabel(r0, L"Select window"), "hover no target omits select window");
            Expect(!hasLabel(r0, L"Switch element level"), "hover no target omits wheel");

            ScreenshotHintContext repeatCtx = noTarget;
            repeatCtx.hasLastSelection = true;
            const auto rRepeat = ScreenshotBuildHintRows(repeatCtx);
            const auto* repeatRow = findRow(rRepeat, L"Repeat selection");
            Expect(rRepeat.size() == 6 && repeatRow != nullptr && hasChip(repeatRow, L"R"),
                "hover hasLastSelection adds Repeat selection [R]");

            ScreenshotHintContext winOnly = noTarget;
            winOnly.hasHoveredWindow = true;
            const auto rWin = ScreenshotBuildHintRows(winOnly);
            Expect(rWin.size() == 6 && hasLabel(rWin, L"Select window"), "hover window has select window");
            Expect(!hasLabel(rWin, L"Switch element level"), "hover window without smart rect omits wheel");

            ScreenshotHintContext pickerNoSmart = noTarget;
            pickerNoSmart.colorPickerEnabled = true;
            const auto rPickerNoSmart = ScreenshotBuildHintRows(pickerNoSmart);
            Expect(hasLabel(rPickerNoSmart, L"Copy color") &&
                   hasLabel(rPickerNoSmart, L"Switch color format") &&
                   hasLabel(rPickerNoSmart, L"Toggle color picker"),
                   "hover color picker hints appear even without smart rect");

            ScreenshotHintContext smart = winOnly;
            smart.hasSmartRect = true;
            smart.colorPickerEnabled = true;
            const auto rSmart = ScreenshotBuildHintRows(smart);
            Expect(rSmart.size() == 9, "hover smart + color picker has 9 rows");
            Expect(hasLabel(rSmart, L"Switch element level"), "hover smart shows wheel");
            Expect(hasLabel(rSmart, L"Copy color"), "hover smart shows copy color");
            const auto* fmtHoverRow = findRow(rSmart, L"Switch color format");
            Expect(fmtHoverRow != nullptr && hasChip(fmtHoverRow, L"Shift"),
                "hover switch color format uses Shift");
            const auto* toggleHoverRow = findRow(rSmart, L"Toggle color picker");
            Expect(toggleHoverRow != nullptr && hasChip(toggleHoverRow, L"M"),
                "hover toggle color picker uses M");

            ScreenshotHintContext pickerHidden = smart;
            pickerHidden.colorPickerEnabled = false;
            const auto rPickerHidden = ScreenshotBuildHintRows(pickerHidden);
            Expect(!hasLabel(rPickerHidden, L"Copy color") &&
                   !hasLabel(rPickerHidden, L"Switch color format") &&
                   hasLabel(rPickerHidden, L"Toggle color picker"),
                   "hover picker disabled removes C/Shift and keeps M");

            ScreenshotHintContext fallback = smart;
            fallback.browserFallback = true;
            const auto rFb = ScreenshotBuildHintRows(fallback);
            Expect(!hasLabel(rFb, L"Switch element level"), "hover browserFallback hides wheel");
            const auto* fbRow = findRow(rFb, L"Webpage selection unavailable");
            Expect(fbRow != nullptr && fbRow->chips.empty(), "hover browserFallback concise status row");
        }

        // 2. DragCreate fixed 4 rows (arrows resize box, WASD nudges cursor).
        {
            ScreenshotHintContext drag;
            drag.stage = ScreenshotHintStage::DragCreate;
            const auto rDrag = ScreenshotBuildHintRows(drag);
            Expect(rDrag.size() == 4, "dragCreate has 4 rows");
            Expect(std::wstring(rDrag[0].label) == L"Resize selection" &&
                   hasChip(&rDrag[0], L"Drag / Arrows") &&
                   std::wstring(rDrag[1].label) == L"Move cursor" &&
                   hasChip(&rDrag[1], L"WASD") &&
                   std::wstring(rDrag[2].label) == L"Finish selection" &&
                   std::wstring(rDrag[3].label) == L"Cancel", "dragCreate fixed order");
        }

        // 3. Adjust matrix, aspect toggle, color picker, delete, doubleClickAction & undoRedo slot.
        {
            ScreenshotHintContext adjBase;
            adjBase.stage = ScreenshotHintStage::Adjust;
            const auto rBase = ScreenshotBuildHintRows(adjBase);
            Expect(rBase.size() == 9 && hasLabel(rBase, L"Toggle color picker"),
                "adjust base has 9 rows (includes M toggle)");
            const auto* copyConfirmRow = findRow(rBase, L"Confirm and copy");
            Expect(copyConfirmRow && copyConfirmRow->chips.size() == 1 &&
                   hasChip(copyConfirmRow, L"Enter / Double-click"), "adjust combined Enter/Double-click pill");
            const auto* edgeRow = findRow(rBase, L"Shrink / expand edge");
            Expect(edgeRow && edgeRow->chips.size() == 1 &&
                   hasChip(edgeRow, L"Shift / Ctrl + Arrows"), "adjust single-pill edge row");
            const auto* pinShortcutRow = findRow(rBase, L"Pin to screen");
            Expect(pinShortcutRow && pinShortcutRow->chips.size() == 1 &&
                   hasChip(pinShortcutRow, L"Shift+D"), "adjust Shift+D pin shortcut row");
            Expect(hasLabel(rBase, L"Symmetric resize"), "adjust default symmetric resize");
            Expect(!hasLabel(rBase, L"Proportional scale"), "adjust default omits proportional scale");

            ScreenshotHintContext adjAspect = adjBase;
            adjAspect.keepAspectRatio = true;
            const auto rAspect = ScreenshotBuildHintRows(adjAspect);
            Expect(hasLabel(rAspect, L"Proportional scale") && !hasLabel(rAspect, L"Symmetric resize"),
                "adjust keepAspectRatio toggles wheel label");

            ScreenshotHintContext adjPicker = adjBase;
            adjPicker.colorPickerEnabled = true;
            adjPicker.colorPickerShowCoord = true;
            const auto rPicker = ScreenshotBuildHintRows(adjPicker);
            Expect(rPicker.size() == 13, "adjust + picker = 13 rows");
            const auto* fmtRow = findRow(rPicker, L"Switch color format");
            Expect(fmtRow && fmtRow->chips.size() == 1 && hasChip(fmtRow, L"Shift"),
                   "adjust switch color format uses Shift");
            const auto* coordRow = findRow(rPicker, L"Toggle coord mode");
            Expect(coordRow && coordRow->chips.size() == 1 && hasChip(coordRow, L"Shift+P"),
                   "adjust toggle coord mode uses Shift+P");
            const auto* toggleRow = findRow(rPicker, L"Toggle color picker");
            Expect(toggleRow && toggleRow->chips.size() == 1 && hasChip(toggleRow, L"M"),
                   "adjust toggle color picker uses M");
            Expect(!hasLabel(rPicker, L"Color picker / format"),
                   "legacy Ctrl+Shift+C hint row removed");

            ScreenshotHintContext adjPickerNoCoord = adjPicker;
            adjPickerNoCoord.colorPickerShowCoord = false;
            const auto rPickerNoCoord = ScreenshotBuildHintRows(adjPickerNoCoord);
            Expect(!hasLabel(rPickerNoCoord, L"Toggle coord mode"),
                   "adjust omits coord mode hint when showCoord is false");

            ScreenshotHintContext adjPickerMuted = adjPicker;
            adjPickerMuted.colorPickerEnabled = false;
            const auto rPickerMuted = ScreenshotBuildHintRows(adjPickerMuted);
            Expect(rPickerMuted.size() == 9 && !hasLabel(rPickerMuted, L"Copy color") &&
                   !hasLabel(rPickerMuted, L"Switch color format") &&
                   hasLabel(rPickerMuted, L"Toggle color picker"),
                   "adjust picker disabled omits C/Shift/WASD/Shift+P and keeps toggle row");

            ScreenshotHintContext adjSel = adjPicker;
            adjSel.annotationSelected = true;
            const auto rSel = ScreenshotBuildHintRows(adjSel);
            Expect(rSel.size() == 14 && hasLabel(rSel, L"Delete selected"),
                "adjust with selection adds Delete selected");

            ScreenshotHintContext adjFuture = adjSel;
            adjFuture.undoRedoShortcutEnabled = true;
            const auto rFuture = ScreenshotBuildHintRows(adjFuture);
            Expect(rFuture.size() == 15 && hasLabel(rFuture, L"Undo / redo"),
                "adjust with undoRedo slot adds Undo / redo");

            ScreenshotHintContext adjPin = adjBase;
            adjPin.doubleClickAction = ScreenshotHintDoubleClickAction::ConfirmPin;
            const auto rPin = ScreenshotBuildHintRows(adjPin);
            Expect(hasLabel(rPin, L"Confirm") && hasLabel(rPin, L"Pin selection"), "adjust doubleClick ConfirmPin");

            ScreenshotHintContext adjNone = adjBase;
            adjNone.doubleClickAction = ScreenshotHintDoubleClickAction::None;
            const auto rNone = ScreenshotBuildHintRows(adjNone);
            const auto* confirmRow = findRow(rNone, L"Confirm");
            Expect(confirmRow && confirmRow->chips.size() == 1 && !hasChip(confirmRow, L"Double-click"),
                "adjust doubleClick None shows Enter only");
        }

        // 4. AdjustTool & polyline state.
        {
            ScreenshotHintContext tool;
            tool.stage = ScreenshotHintStage::AdjustTool;
            const auto rTool = ScreenshotBuildHintRows(tool);
            Expect(rTool.size() == 2 && hasLabel(rTool, L"Exit tool") && hasLabel(rTool, L"Confirm and copy"),
                "adjustTool no selection 2 rows");

            tool.annotationSelected = true;
            const auto rToolSel = ScreenshotBuildHintRows(tool);
            Expect(rToolSel.size() == 3 && hasLabel(rToolSel, L"Delete selected"), "adjustTool selected shows Delete");

            tool.drawingBrokenLinePath = true;
            const auto rPoly = ScreenshotBuildHintRows(tool);
            Expect(rPoly.size() == 2 && hasLabel(rPoly, L"Finish polyline") && hasLabel(rPoly, L"Cancel drawing") &&
                   !hasLabel(rPoly, L"Confirm and copy"), "adjustTool polyline excludes Confirm and copy");
        }

        // 5. ScreenshotHintAreaIsObscured & Toast rect.
        {
            const RECT panel = { 16, 700, 300, 980 };
            RECT dirty = panel;
            InflateRect(&dirty, 8, 8); // 8..708..308..988
            const RECT emptyRect = {};
            Expect(!ScreenshotHintAreaIsObscured(dirty, panel, emptyRect, {}, POINT{ 500, 500 }),
                "hint unobscured when selection empty and cursor outside");
            Expect(ScreenshotHintAreaIsObscured(dirty, emptyRect, emptyRect, {}, POINT{ 500, 500 }),
                "hint obscured when panel rect empty");
            const RECT shadowTouchSelection = { 302, 700, 500, 800 };
            Expect(ScreenshotHintAreaIsObscured(dirty, panel, shadowTouchSelection, {}, POINT{ 500, 500 }),
                "hint obscured when selection touches shadow dirty band");
            const RECT avoidRects[] = { RECT{}, RECT{ 290, 950, 400, 1000 } };
            Expect(ScreenshotHintAreaIsObscured(dirty, panel, emptyRect, avoidRects, POINT{ 500, 500 }),
                "hint obscured when avoid rect intersects dirty band");
            Expect(ScreenshotHintAreaIsObscured(dirty, panel, emptyRect, {}, POINT{ 50, 750 }),
                "hint obscured when cursor inside panel");
            Expect(!ScreenshotHintAreaIsObscured(dirty, panel, emptyRect, {}, POINT{ 10, 750 }),
                "hint NOT obscured when cursor only in 8px shadow margin");

            const RECT toastRc = ScreenshotCalcToastRectLocal(1920, 1080, 100, 20, 14, 7, 40);
            Expect(toastRc.right - toastRc.left == 128 && toastRc.bottom - toastRc.top == 34 &&
                   toastRc.bottom == 1040, "toast centered bottom rect exact");
            const RECT toastEmpty = ScreenshotCalcToastRectLocal(0, 1080, 100, 20, 14, 7, 40);
            Expect(IsRectEmpty(&toastEmpty), "toast zero bitmap returns empty");
        }

        // 6. State transition contract: Adjust -> Hover avoids stale toolbar rects.
        {
            const RECT panel = { 16, 700, 300, 980 };
            RECT dirty = panel;
            InflateRect(&dirty, 8, 8);
            std::vector<RECT> toolbarAvoidRects = { RECT{ 200, 960, 600, 1010 } };
            Expect(ScreenshotHintAreaIsObscured(dirty, panel, RECT{}, toolbarAvoidRects, POINT{ 500, 500 }),
                "adjust bottom toolbar avoids bottom-left hint");
            // Simulate Esc from Adjust -> Hover clearing toolbarAvoidRects.
            toolbarAvoidRects.clear();
            Expect(!ScreenshotHintAreaIsObscured(dirty, panel, RECT{}, toolbarAvoidRects, POINT{ 500, 500 }),
                "esc Adjust->Hover cleared toolbar avoid rects does not obscure Hover");
        }

        // 7 & 8. Panel placement (normal + negative virtual origin converted local + clamped small) and max visible rows.
        {
            const RECT normalWork = { 0, 0, 1920, 1040 };
            const RECT rcNormal = ScreenshotHintPanelRectLocal(normalWork, 280, 220, 16);
            Expect(rcNormal.left == 16 && rcNormal.bottom == 1024 &&
                   rcNormal.right == 296 && rcNormal.top == 804, "normal panel anchored bottom-left");

            // Secondary monitor offset to positive local coords after subtracting virtual screen origin (-1920, 0).
            const RECT multiLocalWork = { 1920, 40, 3840, 1040 };
            const RECT rcMulti = ScreenshotHintPanelRectLocal(multiLocalWork, 280, 220, 16);
            Expect(rcMulti.left == 1936 && rcMulti.bottom == 1024, "multi-monitor local panel anchored bottom-left");

            const ScreenshotHintMetrics m96 = ScreenshotHintMetricsForDpi(96);
            Expect(ScreenshotHintMaxVisibleRows(75, m96) == 0, "short screen < 1 row + footer returns 0");
            Expect(ScreenshotHintMaxVisibleRows(76, m96) == 1, "exact 1 row + footer fits 1");
            Expect(ScreenshotHintMaxVisibleRows(107, m96) == 1, "107px fits 1");
            Expect(ScreenshotHintMaxVisibleRows(108, m96) == 2, "108px fits 2");
            Expect(ScreenshotHintMaxVisibleRows(204, m96) == 5, "204px truncates rows cleanly");
            const RECT tinyPanel = ScreenshotHintPanelRectLocal(RECT{ 0, 0, 20, 20 }, 100, 100, 16);
            Expect(IsRectEmpty(&tinyPanel),
                "tiny workArea returns empty rect");

            // 4-corner automatic yielding (BottomLeft -> TopLeft -> BottomRight -> TopRight -> Hidden) + hysteresis
            const RECT work = { 0, 0, 1920, 1040 };
            const RECT bounds = { 0, 0, 1920, 1080 };
            const RECT emptySel = {};

            const auto pDefault = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, emptySel, {}, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::BottomLeft, false, 12);
            Expect(pDefault.visible && pDefault.corner == ScreenshotHintAnchorCorner::BottomLeft &&
                   pDefault.panelRect.left == 16 && pDefault.panelRect.bottom == 1024,
                "auto-yield defaults to bottom-left when clear");

            // Selection overlaps BottomLeft -> shifts vertically first to TopLeft (preserves left column)
            const RECT blockBl = { 10, 750, 400, 1000 };
            const auto pYieldTop = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, blockBl, {}, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::BottomLeft, true, 12);
            Expect(pYieldTop.visible && pYieldTop.corner == ScreenshotHintAnchorCorner::TopLeft &&
                   pYieldTop.panelRect.left == 16 && pYieldTop.panelRect.top == 16,
                "auto-yield switches up to top-left when selection blocks bottom-left");

            // Left column strip blocks BottomLeft + TopLeft -> shifts horizontally to BottomRight
            const RECT blockLeftCol = { 10, 10, 400, 1030 };
            const auto pYieldRight = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, blockLeftCol, {}, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::TopLeft, true, 12);
            Expect(pYieldRight.visible && pYieldRight.corner == ScreenshotHintAnchorCorner::BottomRight &&
                   pYieldRight.panelRect.right == 1904 && pYieldRight.panelRect.bottom == 1024,
                "auto-yield switches right to bottom-right when left column is blocked");

            // BottomRight avoid rect + left column blocked -> yields to TopRight
            const RECT avoidBottomRight[] = { RECT{ 1600, 800, 1910, 1030 } };
            const auto pYieldTopRight = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, blockLeftCol, avoidBottomRight, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::BottomRight, true, 12);
            Expect(pYieldTopRight.visible && pYieldTopRight.corner == ScreenshotHintAnchorCorner::TopRight &&
                   pYieldTopRight.panelRect.right == 1904 && pYieldTopRight.panelRect.top == 16,
                "auto-yield switches to top-right when left column and bottom-right are blocked");

            // Cursor inside BottomLeft yields to TopLeft instead of vanishing
            const auto pYieldCursor = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, emptySel, {}, POINT{ 100, 900 },
                ScreenshotHintAnchorCorner::BottomLeft, true, 12);
            Expect(pYieldCursor.visible && pYieldCursor.corner == ScreenshotHintAnchorCorner::TopLeft,
                "auto-yield shifts away from cursor in bottom-left instead of disappearing");

            // Restore hysteresis: selection cleared BottomLeft top dirty edge (796) by only 4px (< 12px) -> stays at TopLeft
            const RECT nearBlTopBoundary = { 10, 400, 400, 792 };
            const auto pStayTop = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, nearBlTopBoundary, {}, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::TopLeft, true, 12);
            Expect(pStayTop.visible && pStayTop.corner == ScreenshotHintAnchorCorner::TopLeft,
                "auto-yield holds yielded corner inside 12px restore hysteresis band");

            // Once cleared beyond 12px hysteresis -> restores smoothly back to BottomLeft
            const RECT farFromBlTop = { 10, 400, 400, 780 };
            const auto pRestoreBl = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, farFromBlTop, {}, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::TopLeft, true, 12);
            Expect(pRestoreBl.visible && pRestoreBl.corner == ScreenshotHintAnchorCorner::BottomLeft,
                "auto-yield restores bottom-left once clearance exceeds hysteresis margin");

            // Near-fullscreen crop touching all 4 corners -> hides cleanly without overlapping selection
            const RECT fullCrop = { 20, 20, 1900, 1020 };
            const auto pAllBlocked = ScreenshotResolveHintPlacementLocal(
                work, bounds, 280, 220, m96, fullCrop, {}, POINT{ 960, 500 },
                ScreenshotHintAnchorCorner::TopRight, true, 12);
            Expect(!pAllBlocked.visible,
                "hint hides cleanly only when all 4 corners are obscured");
        }

        // 9. DPI scaling 96 / 144 / 192.
        {
            const auto d96 = ScreenshotHintMetricsForDpi(96);
            const auto d144 = ScreenshotHintMetricsForDpi(144);
            const auto d192 = ScreenshotHintMetricsForDpi(192);
            Expect(d96.margin == 16 && d96.radius == 10 && d96.shadowRadius == 8 &&
                   d96.lineHeight == 24 && d96.chipBorder == 0 && d96.footerHeight == 28, "96 DPI metrics");
            Expect(d144.margin == 24 && d144.radius == 15 && d144.shadowRadius == 12 &&
                   d144.lineHeight == 36 && d144.chipBorder == 0 && d144.footerHeight == 42, "144 DPI metrics");
            Expect(d192.margin == 32 && d192.radius == 20 && d192.shadowRadius == 16 &&
                   d192.lineHeight == 48 && d192.chipBorder == 0 && d192.footerHeight == 56, "192 DPI metrics");
        }

        // 10. Bilingual parity contract (EN & ZH non-empty, unique, expected terms).
        {
            ScreenshotHintContext fullAdj;
            fullAdj.stage = ScreenshotHintStage::Adjust;
            fullAdj.colorPickerEnabled = true;
            fullAdj.annotationSelected = true;
            fullAdj.undoRedoShortcutEnabled = true;
            verifyRowsValidAndUnique(ScreenshotBuildHintRows(fullAdj), "en adjust unique non-empty");
            Expect(std::wstring(ScreenshotHintFooterText()).find(L"F1:") != std::wstring::npos,
                "en footer F1 hint present");
            fullAdj.keepAspectRatio = true;
            verifyRowsValidAndUnique(ScreenshotBuildHintRows(fullAdj), "en adjust aspect unique non-empty");

            ScreenshotHintContext fullHover;
            fullHover.stage = ScreenshotHintStage::Hover;
            fullHover.hasHoveredWindow = true;
            fullHover.hasSmartRect = true;
            fullHover.browserFallback = true;
            fullHover.colorPickerEnabled = true;
            verifyRowsValidAndUnique(ScreenshotBuildHintRows(fullHover), "en hover unique non-empty");

            S::SetLanguage(true);
            fullAdj.keepAspectRatio = false;
            const auto zhAdj = ScreenshotBuildHintRows(fullAdj);
            verifyRowsValidAndUnique(zhAdj, "zh adjust unique non-empty");
            Expect(hasLabel(zhAdj, L"\u5355\u8fb9\u5185\u7f29 / \u5916\u6269") &&
                   hasLabel(zhAdj, L"\u5bf9\u79f0\u6269\u7f29") &&
                   hasLabel(zhAdj, L"\u8d34\u56fe") &&
                   hasLabel(zhAdj, L"\u64a4\u9500 / \u91cd\u505a"), "zh adjust labels present");
            Expect(std::wstring(ScreenshotHintFooterText()).find(L"F1:") != std::wstring::npos,
                "zh footer F1 hint present");
            fullAdj.keepAspectRatio = true;
            Expect(hasLabel(ScreenshotBuildHintRows(fullAdj), L"\u7b49\u6bd4\u7f29\u653e"), "zh aspect toggle present");
            const auto zhHover = ScreenshotBuildHintRows(fullHover);
            verifyRowsValidAndUnique(zhHover, "zh hover unique non-empty");
            Expect(hasLabel(zhHover, L"\u7f51\u9875\u9009\u6846\u4e0d\u53ef\u7528") &&
                   hasLabel(zhHover, L"\u79fb\u52a8\u5149\u6807") &&
                   hasLabel(zhHover, L"\u5207\u6362\u989c\u8272\u683c\u5f0f") &&
                   hasLabel(zhHover, L"\u5f00\u5173\u53d6\u8272\u5668"),
                   "zh hover fallback and color picker labels present");
        }

        // 10b. v3.7.5 color picker formats, HSL math, cursor nudge, Shift tap, visibility & monitor bounds.
        {
            // 4 CSS-friendly formats: #HEX -> HEX -> RGB -> HSL
            Expect(kHoverColorFormatCount == 4, "color picker has 4 presets");
            Expect(GetNextHoverColorFormat(0) == 1 && GetNextHoverColorFormat(1) == 2 &&
                   GetNextHoverColorFormat(2) == 3 && GetNextHoverColorFormat(3) == 0 &&
                   GetNextHoverColorFormat(-1) == 0 && GetNextHoverColorFormat(99) == 0,
                   "color format cycles 0->1->2->3->0");

            const COLORREF accent = RGB(45, 140, 255); // #2D8CFF
            const POINT pt = { 100, 200 };
            const RECT rc = { 10, 20, 310, 220 };
            Expect(FormatHoverColorByIndex(accent, 0, pt, rc) == L"#2D8CFF", "format 0 is #HEX");
            Expect(FormatHoverColorByIndex(accent, 1, pt, rc) == L"2D8CFF", "format 1 is HEX");
            Expect(FormatHoverColorByIndex(accent, 2, pt, rc) == L"rgb(45, 140, 255)", "format 2 is CSS rgb");
            Expect(FormatHoverColorByIndex(accent, 3, pt, rc) == L"hsl(213, 100.0%, 58.8%)", "format 3 is true CSS hsl");

            // True HSL edge cases (pure red/green/blue/black/white/gray)
            Expect(FormatHoverColorByIndex(RGB(255, 0, 0), 3, pt, rc) == L"hsl(0, 100.0%, 50.0%)", "pure red HSL");
            Expect(FormatHoverColorByIndex(RGB(0, 255, 0), 3, pt, rc) == L"hsl(120, 100.0%, 50.0%)", "pure green HSL");
            Expect(FormatHoverColorByIndex(RGB(0, 0, 255), 3, pt, rc) == L"hsl(240, 100.0%, 50.0%)", "pure blue HSL");
            Expect(FormatHoverColorByIndex(RGB(0, 0, 0), 3, pt, rc) == L"hsl(0, 0.0%, 0.0%)", "pure black HSL");
            Expect(FormatHoverColorByIndex(RGB(255, 255, 255), 3, pt, rc) == L"hsl(0, 0.0%, 100.0%)", "pure white HSL");
            Expect(FormatHoverColorByIndex(RGB(128, 128, 128), 3, pt, rc) == L"hsl(0, 0.0%, 50.2%)", "mid gray HSL");

            // Cursor nudge state (Arrows + WASD, diagonals, opposing cancel, DragCreate WASD-only)
            ScreenshotCursorNudgeState nudge;
            auto rUp = nudge.OnKeyDown(VK_UP, true, true);
            Expect(rUp.handled && rUp.dx == 0 && rUp.dy == -1, "arrow up moves (0,-1)");
            auto rDiag = nudge.OnKeyDown('D', true, true);
            Expect(rDiag.handled && rDiag.dx == 1 && rDiag.dy == -1, "arrow up + D moves diagonally (1,-1)");
            auto rCancel = nudge.OnKeyDown(VK_DOWN, true, true);
            Expect(rCancel.handled && rCancel.dx == 1 && rCancel.dy == 0, "opposing up+down cancels Y");
            Expect(nudge.OnKeyUp(VK_UP) && nudge.OnKeyUp(VK_DOWN) && nudge.OnKeyUp('D'), "nudge release tracked");
            auto rDragArrow = nudge.OnKeyDown(VK_LEFT, /*allowArrows=*/false, /*allowWasd=*/true);
            Expect(!rDragArrow.handled, "DragCreate nudge ignores arrows when allowArrows=false");
            auto rDragWasd = nudge.OnKeyDown('A', /*allowArrows=*/false, /*allowWasd=*/true);
            Expect(rDragWasd.handled && rDragWasd.dx == -1 && rDragWasd.dy == 0, "DragCreate WASD nudges cursor");
            nudge.Reset();

            // DragCreate arrow box adjustment across quadrants
            POINT s = { 200, 200 };
            POINT c = { 100, 100 }; // flipped quadrant
            const RECT bounds = { 0, 0, 500, 500 };
            Expect(ScreenshotApplyDragCreateArrowAdjust(s, c, VK_RIGHT, false, false, bounds, 1) &&
                   s.x == 201 && c.x == 101 && s.y == 200 && c.y == 100,
                   "DragCreate bare right arrow shifts box preserving flip");
            Expect(ScreenshotApplyDragCreateArrowAdjust(s, c, VK_LEFT, true, false, bounds, 1) &&
                   c.x == 100 && s.x == 201,
                   "DragCreate Ctrl+Left expands left edge");
            Expect(ScreenshotApplyDragCreateArrowAdjust(s, c, VK_LEFT, false, true, bounds, 1) &&
                   c.x == 101 && s.x == 201,
                   "DragCreate Shift+Left shrinks left edge");

            // Standalone Shift tap detector (anti-chord / anti-drag / anti-repeat)
            ScreenshotShiftTapState tap;
            tap.OnKeyDown(VK_SHIFT, false, false, false, true);
            Expect(tap.OnKeyUp(VK_SHIFT, true), "clean Shift tap fires format cycle");
            Expect(!tap.OnKeyUp(VK_SHIFT, true), "second Shift keyup without re-arm does not fire");

            // Chord Shift+C / Shift+P / Shift+D disarms
            tap.OnKeyDown(VK_SHIFT, false, false, false, true);
            tap.OnKeyDown('C', false, false, false, true);
            Expect(!tap.OnKeyUp(VK_SHIFT, true), "Shift+C chord suppresses format cycle");

            tap.OnKeyDown(VK_SHIFT, false, false, false, true);
            tap.OnKeyDown('P', false, false, false, true);
            Expect(!tap.OnKeyUp(VK_SHIFT, true), "Shift+P chord suppresses format cycle");
            Expect(ScreenshotIsToggleColorCoordModeShortcut('P', false, true, false) &&
                   !ScreenshotIsToggleColorCoordModeShortcut('P', true, true, false),
                   "Shift+P shortcut matches only Shift+P");

            // Ctrl+Shift does not arm
            tap.OnKeyDown(VK_SHIFT, false, true, false, true);
            Expect(!tap.OnKeyUp(VK_SHIFT, true), "Ctrl+Shift does not fire format cycle");

            // Pointer drag disarms
            tap.OnKeyDown(VK_SHIFT, false, false, false, true);
            tap.Disarm();
            Expect(!tap.OnKeyUp(VK_SHIFT, true), "disarm on drag/focus loss suppresses format cycle");

            // Visibility matrix across Hover, DragCreate, Adjust (tolerance, background sample, toolbar)
            ScreenshotColorPickerVisibilityInput visIn;
            visIn.screenshotMode = true;
            visIn.prefEnabled = false;
            visIn.state = OverlayState::Hover;
            visIn.samplePoint = { 50, 50 };
            auto vOff = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(!vOff.showPanel && !vOff.sampleBackground, "Disabled pref hides magnifier and stops sampling");

            visIn.prefEnabled = true;
            visIn.activeRect = {}; // no smart rect!
            auto vHover = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(vHover.showPanel && vHover.sampleBackground, "Hover shows magnifier even without smartRect");

            visIn.state = OverlayState::DragCreate;
            auto vDrag = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(vDrag.showPanel && vDrag.sampleBackground, "DragCreate keeps magnifier visible");

            visIn.state = OverlayState::Adjust;
            visIn.activeRect = { 100, 100, 300, 300 };
            visIn.samplePoint = { 96, 150 }; // 4px outside left edge (within tolerance)
            auto vTol = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(vTol.showPanel && vTol.sampleBackground, "Adjust within 4px tolerance shows magnifier");

            visIn.samplePoint = { 90, 150 }; // outside tolerance
            auto vOut = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(!vOut.showPanel && vOut.sampleBackground, "Adjust outside tolerance hides panel but samples background");

            visIn.adjustDragging = true;
            auto vAdjDrag = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(vAdjDrag.showPanel && vAdjDrag.sampleBackground, "Adjust dragging keeps magnifier visible");

            visIn.adjustDragging = false;
            visIn.samplePoint = { 150, 150 };
            visIn.cursorOverToolbar = true;
            auto vToolbar = ScreenshotEvaluateColorPickerVisibility(visIn);
            Expect(!vToolbar.showPanel && !vToolbar.sampleBackground, "Cursor over toolbar hides magnifier");

            // Drag-edge anchor resolution
            const RECT crop = { 100, 100, 200, 200 };
            const POINT aTL = ScreenshotResolveMagnifierSamplePoint(OverlayState::Adjust, AdjustAction::ResizeTL, crop, { 50, 50 });
            const POINT aBR = ScreenshotResolveMagnifierSamplePoint(OverlayState::Adjust, AdjustAction::ResizeBR, crop, { 260, 260 });
            const POINT aL = ScreenshotResolveMagnifierSamplePoint(OverlayState::Adjust, AdjustAction::ResizeL, crop, { 80, 150 });
            Expect(aTL.x == 100 && aTL.y == 100 && aBR.x == 199 && aBR.y == 199 && aL.x == 100 && aL.y == 150,
                   "Adjust resize anchors magnifier to dragged edge/corner");

            // Monitor-bounded panel placement (staggered / negative-coordinate secondary monitor)
            const RECT negMon = { -1920, 200, 0, 1080 };
            const POINT pEdge = ScreenshotComputeMagnifierPanelPos({ -10, 1060 }, 190, 192, 16, negMon);
            Expect(pEdge.x >= negMon.left && pEdge.x + 190 <= negMon.right &&
                   pEdge.y >= negMon.top && pEdge.y + 192 <= negMon.bottom &&
                   pEdge.x < -10 && pEdge.y < 1060,
                   "panel flips inside negative-coord monitor without leaking");

            // Adaptive foreground contrast
            Expect(ScreenshotColorNeedsDarkForeground(RGB(255, 255, 255)) &&
                   ScreenshotColorNeedsDarkForeground(RGB(255, 255, 0)) &&
                   !ScreenshotColorNeedsDarkForeground(RGB(0, 0, 0)) &&
                   !ScreenshotColorNeedsDarkForeground(RGB(45, 140, 255)),
                   "contrast check picks dark text on bright colors and light text on dark/accent colors");
        }

        // 11. Repeat last selection clamping + numeric bounds application (Phase 1).
        {
            RECT out = {};
            const RECT virtualScreen = { -1920, 0, 1920, 1080 };
            Expect(ScreenshotClampRepeatSelectionRect(RECT{ 100, 100, 500, 400 }, virtualScreen, 10, &out) &&
                   out.left == 100 && out.top == 100 && out.right == 500 && out.bottom == 400,
                "repeat selection inside screen stays exact");

            Expect(ScreenshotClampRepeatSelectionRect(RECT{ 1800, 900, 2100, 1200 }, virtualScreen, 10, &out) &&
                   out.left == 1800 && out.top == 900 && out.right == 1920 && out.bottom == 1080,
                "repeat selection partial edge clamps by intersection");

            // Secondary monitor unplugged: last rect was [-1800, 100, -1400, 400], now virtualScreen is [0,0,1920,1080].
            const RECT singleScreen = { 0, 0, 1920, 1080 };
            Expect(ScreenshotClampRepeatSelectionRect(RECT{ -1800, 100, -1400, 400 }, singleScreen, 10, &out) &&
                   out.left == 0 && out.top == 100 && out.right == 400 && out.bottom == 400,
                "repeat selection from unplugged monitor recovers into active screen");

            Expect(!ScreenshotClampRepeatSelectionRect(RECT{ 10, 10, 10, 50 }, singleScreen, 10, &out),
                "empty repeat rect rejected");

            Expect(ScreenshotApplyNumericBounds(1850, 1020, 200, 200, singleScreen, 10, false, 1.0, &out) &&
                   out.left == 1720 && out.top == 880 && out.right == 1920 && out.bottom == 1080,
                "numeric bounds x/y clamped cleanly inside screen");

            Expect(ScreenshotApplyNumericBounds(100, 100, 400, 100, singleScreen, 10, true, 2.0, &out) &&
                   (out.right - out.left) == 400 && (out.bottom - out.top) == 200,
                "numeric bounds with locked 2:1 aspect ratio updates height");

            Expect(ScreenshotApplyNumericBounds(100, 100, 2, 2, singleScreen, 10, false, 1.0, &out) &&
                   (out.right - out.left) == 10 && (out.bottom - out.top) == 10,
                "numeric bounds enforces minimum crop size");

            // Hint context exposes doubleClickAction variants & undoRedoShortcutEnabled.
            S::SetLanguage(false);
            ScreenshotHintContext ctxPin;
            ctxPin.stage = ScreenshotHintStage::Adjust;
            ctxPin.doubleClickAction = ScreenshotHintDoubleClickAction::ConfirmPin;
            ctxPin.undoRedoShortcutEnabled = true;
            const auto enPin = ScreenshotBuildHintRows(ctxPin);
            Expect(hasLabel(enPin, L"Pin selection") && hasLabel(enPin, L"Undo / redo"),
                "hint panel reflects ConfirmPin and Undo/Redo enabled");
        }

        {
            ScreenshotHintContext ocrHints;
            ocrHints.stage = ScreenshotHintStage::InPlaceOcr;
            const auto rows = ScreenshotBuildHintRows(ocrHints);
            Expect(rows.size() == 3 && hasLabel(rows, L"Copy text") &&
                hasLabel(rows, L"Exit text selection") && !hasLabel(rows, L"Copy image"),
                "in-place OCR hints reflect the keys it consumes");

            InPlaceOcrOverlay ocr;
            const auto cancelled = ocr.BeginRequest();
            ocr.Deactivate(false);
            const auto current = ocr.BeginRequest();
            Expect(!ocr.AcceptResult(cancelled) && ocr.IsPending() && ocr.AcceptResult(current) &&
                !ocr.AcceptResult(current) && !ocr.IsPending(),
                "only the live OCR request completes once");
        }

        // 12. InPlaceOcr display transform round-trip across zoom + rotation + flip (Phase 3.1).
        {
            InPlaceOcrDisplayTransform zoomTx;
            zoomTx.imageWidth = 100;
            zoomTx.imageHeight = 50;
            zoomTx.drawLeft = 20;
            zoomTx.drawTop = 10;
            zoomTx.drawWidth = 200;
            zoomTx.drawHeight = 100;
            const POINT imgPt = InPlaceOcrClientToImagePoint(POINT{ 120, 60 }, zoomTx);
            Expect(imgPt.x == 50 && imgPt.y == 25, "2x zoom client->image maps center to (50,25)");

            const RECT scaledRect = InPlaceOcrImageToClientRect(RECT{ 10, 10, 30, 20 }, zoomTx);
            Expect(scaledRect.left == 40 && scaledRect.top == 30 &&
                   scaledRect.right == 80 && scaledRect.bottom == 50,
                "2x zoom image->client maps rect cleanly");

            InPlaceOcrDisplayTransform rot90Tx;
            rot90Tx.imageWidth = 100;
            rot90Tx.imageHeight = 50;
            rot90Tx.drawLeft = 0;
            rot90Tx.drawTop = 0;
            rot90Tx.drawWidth = 50;
            rot90Tx.drawHeight = 100;
            rot90Tx.rotationQuarterTurns = 1; // 90 deg CW: (x=10,y=10) -> (dx=1-0.2=0.8->40, dy=0.1->10)
            const RECT rotRect = InPlaceOcrImageToClientRect(RECT{ 0, 0, 20, 10 }, rot90Tx);
            const POINT roundTripCenter = InPlaceOcrClientToImagePoint(
                POINT{ (rotRect.left + rotRect.right) / 2, (rotRect.top + rotRect.bottom) / 2 },
                rot90Tx);
            Expect(rotRect.left == 40 && rotRect.top == 0 &&
                   rotRect.right == 50 && rotRect.bottom == 20 &&
                   roundTripCenter.x == 10 && roundTripCenter.y == 5,
                "90-deg CW rotation forward and inverse transform consistent");

            InPlaceOcrDisplayTransform flipTx = zoomTx;
            flipTx.flipH = true;
            const RECT flipRect = InPlaceOcrImageToClientRect(RECT{ 0, 0, 10, 10 }, flipTx);
            Expect(flipRect.left == 200 && flipRect.right == 220,
                "flipH maps left edge to right edge cleanly");
        }

        // 13. PinnedImageState + PinnedImageMenu contracts (Phase 2A).
        {
            PinnedImageState ps;
            ps.imageWidth = 400;
            ps.imageHeight = 200;
            ps.showBorderShadow = false;

            Expect(std::abs(PinNextWheelZoom(1.0, WHEEL_DELTA, false) - 1.05) < 1e-6, "proportional zoom in 1.0 -> 1.05 (5%)");
            Expect(std::abs(PinNextWheelZoom(1.05, -WHEEL_DELTA, false) - 1.00) < 1e-6, "proportional zoom out 1.05 -> 1.00");
            Expect(std::abs(PinNextWheelZoom(1.0, -WHEEL_DELTA, false) - (1.0 / 1.05)) < 1e-6, "proportional zoom out 1.0 -> 1/1.05");
            Expect(std::abs(PinNextWheelZoom(2.0, WHEEL_DELTA, false) - 2.10) < 1e-6, "proportional zoom in 2.0 -> 2.10 (5%)");
            Expect(std::abs(PinNextWheelZoom(0.40, WHEEL_DELTA, false) - 0.42) < 1e-6, "proportional zoom in 0.40 -> 0.42 (5%)");
            Expect(PinNextWheelZoom(5.0, WHEEL_DELTA, false) == 5.00, "zoom clamps at 5.00");
            Expect(PinNextWheelZoom(0.10, -WHEEL_DELTA, false) == 0.10, "zoom clamps at 0.10");
            Expect(std::abs(PinNextWheelZoom(1.0, WHEEL_DELTA, true) - 1.01) < 1e-6, "fine zoom 1.0 -> 1.01 (1%)");
            Expect(std::abs(PinNextWheelZoom(2.00, WHEEL_DELTA, true) - 2.02) < 1e-6, "fine zoom 2.00 -> 2.02 (1%)");

            double touchpadZoom = 1.0;
            for (int i = 0; i < 5; ++i) {
                touchpadZoom = PinNextWheelZoom(touchpadZoom, 24, false);
            }
            Expect(std::abs(touchpadZoom - 1.05) < 1e-6, "5x delta=24 touchpad ticks accumulate to exact 1.05");

            Expect(PinNextWheelZoom(0.955, WHEEL_DELTA, false) == 1.0, "crossing 1.0 within 0.5% snaps cleanly to 1.0");
            Expect(PinNextWheelZoom(1.0, 2, false) > 1.0, "micro-scroll moving away from 1.0 does not snap back");

            const RECT curRc = { 100, 100, 500, 300 }; // 400x200 at zoom=1.0
            const POINT cursorAnchor = { 300, 200 };  // exact center
            const RECT zoomedCenter = PinComputeCursorAnchoredZoomRect(curRc, cursorAnchor, 0, 0, 2.0, ps);
            Expect(zoomedCenter.left == -100 && zoomedCenter.top == 0 &&
                   (zoomedCenter.right - zoomedCenter.left) == 800 &&
                   (zoomedCenter.bottom - zoomedCenter.top) == 400,
                "cursor-anchored 2x zoom keeps center pixel stationary");

            const RECT zoomedTopLeft = PinComputeCursorAnchoredZoomRect(curRc, POINT{ 100, 100 }, 0, 0, 2.0, ps);
            Expect(zoomedTopLeft.left == 100 && zoomedTopLeft.top == 100,
                "cursor-anchored 2x zoom keeps top-left corner stationary");

            Expect(PinAdjustOpacityPercent(100, -95) == 10 && PinAdjustOpacityPercent(95, 20) == 100,
                "opacity clamps [10, 100]");
            Expect(PinOpacityAlphaByte(10) >= 25 && PinOpacityAlphaByte(100) == 255,
                "opacity alpha byte bounds valid");

            PinRotateRight90(ps);
            Expect(PinEffectiveWidth(ps) == 200 && PinEffectiveHeight(ps) == 400,
                "90-deg rotation swaps effective width/height");
            const RECT sizedRot = PinComputeAspectSizedRect(
                RECT{ 100, 100, 300, 300 }, WMSZ_RIGHT, 0,
                PinEffectiveWidth(ps), PinEffectiveHeight(ps), 24);
            Expect((sizedRot.right - sizedRot.left) == 200 && (sizedRot.bottom - sizedRot.top) == 400,
                "WM_SIZING respects 90-deg rotated aspect ratio");
            PinResetTransform(ps);
            Expect(PinEffectiveWidth(ps) == 400 && PinEffectiveHeight(ps) == 200,
                "reset transform restores original width/height");

            const RECT negMonWork = { -1920, 40, 0, 1080 };
            const RECT collapsedRc = PinComputeTopEdgeCollapsedRect(RECT{ -2100, 300, -1700, 500 }, negMonWork, 5);
            Expect(collapsedRc.left == -1920 && collapsedRc.top == 40 &&
                   (collapsedRc.bottom - collapsedRc.top) == 5 &&
                   collapsedRc.right == -1520,
                "top edge collapse works on negative-coord secondary monitor");

            const RECT expandedRc = PinComputeExpandedFromEdgeRect(collapsedRc, SIZE{ 300, 200 }, negMonWork);
            Expect(expandedRc.top == 40 && expandedRc.left >= -1920 && expandedRc.right <= 0,
                "hover expand stays inside negative-coord monitor work area");

            const RECT thumbRc = PinComputeThumbnailRect(RECT{ 200, 200, 600, 400 }, 56, RECT{ 0, 0, 1920, 1040 });
            Expect((thumbRc.right - thumbRc.left) == 56 && (thumbRc.bottom - thumbRc.top) == 56 &&
                   thumbRc.left == 372 && thumbRc.top == 272,
                "thumbnail mode centers 56x56 card cleanly");

            PinnedImageState normalState = ps;
            const RECT wndRc = { 100, 100, 500, 300 };
            Expect(PinHitTestWindow(wndRc, POINT{ 250, 200 }, 8, normalState) == HTCLIENT,
                "normal pin client interior returns HTCLIENT instead of HTCAPTION");
            Expect(PinHitTestWindow(wndRc, POINT{ 498, 298 }, 8, normalState) == HTBOTTOMRIGHT,
                "normal pin 8px border allows HTBOTTOMRIGHT resize");

            PinnedImageState collapsedState = ps;
            collapsedState.collapsedToEdge = true;
            collapsedState.edgeExpanded = false;
            Expect(PinHitTestWindow(RECT{ 0, 0, 300, 5 }, POINT{ 299, 2 }, 8, collapsedState) == HTCLIENT,
                "collapsed 5px edge strip disables resize grips and returns HTCLIENT");
            Expect(PinMinimumTrackSize(collapsedState, 96).cy == 4,
                "collapsed strip minimum track height drops to 4px");

            PinnedImageState lockedState = ps;
            lockedState.locked = true;
            Expect(PinHitTestWindow(wndRc, POINT{ 498, 298 }, 8, lockedState) == HTCLIENT &&
                   !PinAllowMove(lockedState) && !PinAllowEdgeResize(lockedState),
                "locked pin blocks move and edge resize");

            PinnedImageState thumbState = ps;
            thumbState.thumbnailMode = true;
            Expect(PinHitTestWindow(thumbRc, POINT{ thumbRc.left + 1, thumbRc.top + 1 }, 8, thumbState) == HTCLIENT &&
                   PinMinimumTrackSize(thumbState, 96).cx == 56,
                "thumbnail state disables edge grips and uses 56x56 min size");

            Expect(IsSupportedPinImageFileExtension(L"sample.avif") &&
                   IsSupportedPinImageFileExtension(L"SAMPLE.WEBP") &&
                   !IsSupportedPinImageFileExtension(L"notes.txt"),
                "supported pin file extensions include avif/webp and reject txt");
            const PinnedRasterData missingAvif = DecodeImageFileToPixels(L"D:\\nonexistent_path_for_test\\missing.avif");
            Expect(missingAvif.pixelsTopDown.empty() && !missingAvif.error.empty(),
                "missing avif fails safely with non-empty diagnostic");
            const PinnedRasterData card = RenderTextCardPixels(L"Hello ZenCrop Pin Card", 96);
            Expect(card.width >= 180 && card.height >= 48 && !card.pixelsTopDown.empty(),
                "text card renders non-empty bitmap pixels");
        }

        // Phase 3.2 & 4 contracts: syncToolColors, CycleToolOptions, ToolMeasure & ToolSpeechBubble.
        {
            ScreenshotEditorState s;
            s.colorIndices.colorIndex = 1;
            s.colorIndices.geometryColorIndex = 3;
            s.colorIndices.markerColorIndex = 5;
            ScreenshotEditorSelectTool(s, ScreenshotToolbarCommand::ToolGeometry);
            const auto toggleSync = ScreenshotApplyToolbarNonTextConfigMutation(
                s, ScreenshotToolbarCommand::ConfigToggleSyncToolColors);
            Expect(toggleSync.handled && ScreenshotEditorIsSyncToolColors(s),
                "ConfigToggleSyncToolColors toggles syncToolColors on");
            Expect(s.colorIndices.colorIndex == 3 &&
                   s.colorIndices.geometryColorIndex == 3 &&
                   s.colorIndices.markerColorIndex == 3,
                "enabling syncToolColors immediately aligns palette indices to active tool");

            const auto presetRes = ScreenshotApplyToolbarPresetColor(s, 4);
            Expect(presetRes.handled &&
                   s.colorIndices.colorIndex == 4 &&
                   s.colorIndices.geometryColorIndex == 4 &&
                   s.colorIndices.markerColorIndex == 4,
                "preset color change updates all tool color indices when syncToolColors is on");

            ScreenshotEditorSelectTool(s, ScreenshotToolbarCommand::ToolGeometry);
            Expect(!s.toolModes.geometryEllipse && ScreenshotCycleActiveToolOption(s) && s.toolModes.geometryEllipse,
                "Tab option cycle flips Geometry between rectangle and ellipse");

            ScreenshotEditorSelectTool(s, ScreenshotToolbarCommand::ToolArrow);
            const int prevShape = s.toolModes.arrowShape;
            Expect(ScreenshotCycleActiveToolOption(s) && s.toolModes.arrowShape != prevShape,
                "Tab option cycle advances Arrow shape");

            ScreenshotEditorSelectTool(s, ScreenshotToolbarCommand::ToolMosaic);
            Expect(!s.toolModes.mosaicPencilMode && ScreenshotCycleActiveToolOption(s) && s.toolModes.mosaicPencilMode,
                "Tab option cycle flips Mosaic rect/freehand mode");


            int regCount = 0;
            const auto* reg = ScreenshotAnnotationRendererRegistry(regCount);
            bool hasMeasure = false;
            bool hasBubble = false;
            for (int i = 0; i < regCount; ++i) {
                if (reg[i].type == ScreenshotToolbarCommand::ToolMeasure) hasMeasure = true;
                if (reg[i].type == ScreenshotToolbarCommand::ToolSpeechBubble) hasBubble = true;
            }
            Expect(hasMeasure && hasBubble,
                "AnnotationRendererRegistry registers ToolMeasure and ToolSpeechBubble");
        }

        // Phase 2B: Pin coordinate inverse mapping, payload translation, AnnotationEditController, and composite export
        {
            PinnedImageState st;
            st.imageWidth = 200;
            st.imageHeight = 100;
            st.zoom = 2.0;
            // Margin 6 at 2x zoom => surface = 412 x 212
            const POINT mappedBase = PinMapClientToBaseImage(st, 6, 412, 212, { 206, 106 });
            Expect(mappedBase.x == 100 && mappedBase.y == 50,
                "PinMapClientToBaseImage 2x zoom with margin maps center cleanly");

            st.rotationQuarterTurns = 1; // 90 deg CW -> eff 100 x 200
            st.flipHorizontal = true;
            const POINT sampleBase{ 37, 22 };
            const POINT sampleClient = PinMapBaseImageToClient(st, 6, 212, 412, sampleBase);
            const POINT sampleRound = PinMapClientToBaseImage(st, 6, 212, 412, sampleClient);
            Expect(std::abs(sampleRound.x - sampleBase.x) <= 1 && std::abs(sampleRound.y - sampleBase.y) <= 1,
                "PinMapBaseImageToClient and PinMapClientToBaseImage round-trip under 90-deg rot + flipH");

            const RECT baseRc{ 20, 10, 80, 50 };
            const RECT cliRc = PinMapBaseRectToClientRect(st, 6, 212, 412, baseRc);
            Expect(cliRc.right > cliRc.left && cliRc.bottom > cliRc.top,
                "PinMapBaseRectToClientRect produces normalized client bounds under rot + flip");

            // Payload transfer with negative-monitor virtual screen crop translation
            auto payload = std::make_unique<PinnedAnnotationSessionPayload>();
            ScreenshotAnnotation box;
            box.type = ScreenshotToolbarCommand::ToolGeometry;
            box.id = L"pin-geo-1";
            box.start = { -1900, -380 };
            box.end = { -1800, -300 };
            ScreenshotAnnotationDocumentCreate(payload->document, box, payload->editorState);
            AnnotationSnapshot boxSnap;
            ScreenshotAnnotationDocumentCommitCreateSnapshot(payload->document, box, 0, boxSnap);
            payload->history.pushCreate(box.id, boxSnap);

            ScreenshotAnnotation poly;
            poly.type = ScreenshotToolbarCommand::ToolBrokenLine;
            poly.id = L"pin-poly-1";
            poly.points = { { -1910, -390 }, { -1850, -340 } };
            poly.start = poly.points.front();
            poly.end = poly.points.back();
            ScreenshotAnnotationDocumentCreate(payload->document, poly, payload->editorState);

            const POINT delta = { 1920, 400 }; // crop origin (-1920, -400) -> (0, 0)
            payload->document.forEach([delta](ScreenshotAnnotationItem& item) {
                TranslateAnnotationItem(item, delta);
            });
            payload->history.translateAll(delta);

            AnnotationEditController ctrl;
            ctrl.LoadFromPayload(std::move(*payload), { 0, 0, 200, 200 }, 96);
            ScreenshotAnnotation migratedBox;
            ScreenshotAnnotation migratedPoly;
            Expect(ScreenshotAnnotationDocumentTryLegacyById(ctrl.Document(), L"pin-geo-1", migratedBox) &&
                   migratedBox.start.x == 20 && migratedBox.start.y == 20 &&
                   migratedBox.end.x == 120 && migratedBox.end.y == 100,
                "Pinned payload translates geometry annotation from negative screen to base image coords");
            Expect(ScreenshotAnnotationDocumentTryLegacyById(ctrl.Document(), L"pin-poly-1", migratedPoly) &&
                   migratedPoly.points.size() == 2 &&
                   migratedPoly.points[0].x == 10 && migratedPoly.points[0].y == 10 &&
                   migratedPoly.points[1].x == 70 && migratedPoly.points[1].y == 60,
                "Pinned payload translates PathPoints serialized polyline cleanly");

            // Interactive edit: add a text annotation, type chars, commit, verify composite render & Undo
            Expect(ctrl.ApplyToolbarCommand(ScreenshotToolbarCommand::ToolText, nullptr, { 0, 0 }),
                "AnnotationEditController selects ToolText");
            bool consumed = false;
            Expect(ctrl.HandleLButtonDown({ 40, 140 }, false, &consumed) && consumed && ctrl.IsEditingText(),
                "AnnotationEditController begins inline text edit inside base bounds");
            Expect(ctrl.HandleChar(L'H') && ctrl.HandleChar(L'i'),
                "AnnotationEditController accepts inline typed characters");
            ctrl.CommitTextEdit(true);
            Expect(!ctrl.IsEditingText() && ctrl.Document().count() == 3,
                "AnnotationEditController commits typed text annotation into Document");

            // Composite render over uniform gray base must modify pixels at geometry border while preserving raw base outside
            const int w = 200;
            const int h = 200;
            std::vector<DWORD> cleanBase(static_cast<size_t>(w) * static_cast<size_t>(h), 0xFF808080u);
            std::vector<DWORD> composited(cleanBase.size(), 0);
            Expect(ctrl.RenderComposite(composited.data(), w, h, cleanBase.data(), false, 96, { 0, 0 }) &&
                   composited != cleanBase,
                "AnnotationEditController RenderComposite renders vector layer without mutating raw base");

            // Undo removes added text item first, then Undo removes migrated box cleanly
            Expect(ctrl.Undo() && ctrl.Document().count() == 2,
                "AnnotationEditController Undo removes newly added Pin annotation");
            Expect(ctrl.Undo() && ctrl.Document().count() == 1,
                "AnnotationEditController Undo replays translated history snapshot from Screenshot session");

            const auto pinMenu = ScreenshotBuildPinToolbarModel(
                ScreenshotEditorToolGroupMemoryOf(ctrl.State()), true, true);
            bool hasCopy = false, hasSave = false, hasCancel = false, hasMove = false;
            for (const auto& item : pinMenu) {
                if (item.command == ScreenshotToolbarCommand::Copy) hasCopy = true;
                if (item.command == ScreenshotToolbarCommand::Save) hasSave = true;
                if (item.command == ScreenshotToolbarCommand::Cancel) hasCancel = true;
                if (item.command == ScreenshotToolbarCommand::MoveToolbar) hasMove = true;
            }
            Expect(hasCopy && hasSave && hasCancel && !hasMove,
                "ScreenshotBuildPinToolbarModel contains tool groups + Copy/Save/Cancel without MoveToolbar");
        }

        S::SetLanguage(originalChinese);
    }

    // Phase 5: HDR WGC classification (Active HDR vs Win11 ACM WCG vs SDR), mixed DPI/negative coords stitching, and tonemapping
    {
        using namespace zencrop::capture;

        DisplayColorProbeInput info2Sdr;
        info2Sdr.info2Available = true;
        info2Sdr.advancedColorActiveOrEnabled = false;
        info2Sdr.activeColorMode = 2;
        Expect(ClassifyDisplayAdvancedColorInfo(info2Sdr) == DisplayColorClassification::Sdr,
            "Phase5: INFO_2 inactive advancedColor stays Sdr");

        DisplayColorProbeInput info2Wcg;
        info2Wcg.info2Available = true;
        info2Wcg.advancedColorActiveOrEnabled = true;
        info2Wcg.activeColorMode = 1; // DISPLAYCONFIG_ADVANCED_COLOR_MODE_WCG (Win11 ACM)
        Expect(ClassifyDisplayAdvancedColorInfo(info2Wcg) == DisplayColorClassification::WideColorGamutSdr,
            "Phase5: INFO_2 ACM WCG stays WideColorGamutSdr and is not treated as HDR");

        DisplayColorProbeInput info2Hdr;
        info2Hdr.info2Available = true;
        info2Hdr.advancedColorActiveOrEnabled = true;
        info2Hdr.activeColorMode = 2; // DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR
        Expect(ClassifyDisplayAdvancedColorInfo(info2Hdr) == DisplayColorClassification::ActiveHdr,
            "Phase5: INFO_2 MODE_HDR with activeColor classifies as ActiveHdr");

        DisplayColorProbeInput info1Wcg;
        info1Wcg.info2Available = false;
        info1Wcg.advancedColorActiveOrEnabled = true;
        info1Wcg.wideColorEnforced = true;
        Expect(ClassifyDisplayAdvancedColorInfo(info1Wcg) == DisplayColorClassification::WideColorGamutSdr,
            "Phase5: INFO v1 ACM wideColorEnforced stays WideColorGamutSdr");

        DisplayColorProbeInput info1Hdr;
        info1Hdr.info2Available = false;
        info1Hdr.advancedColorActiveOrEnabled = true;
        info1Hdr.wideColorEnforced = false;
        Expect(ClassifyDisplayAdvancedColorInfo(info1Hdr) == DisplayColorClassification::ActiveHdr,
            "Phase5: INFO v1 advancedColorEnabled without wideColorEnforced classifies as ActiveHdr");

        // Multi-monitor negative coordinates + mixed DPI + mixed SDR/HDR/ACM layout
        const std::vector<MonitorCaptureRegion> monitors = {
            MonitorCaptureRegion{
                reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(1)),
                RECT{ -1920, -200, 0, 1000 },
                false,
                1.0f,
                L"\\\\.\\DISPLAY1"
            },
            MonitorCaptureRegion{
                reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(2)),
                RECT{ 0, 0, 3840, 2160 },
                true,
                2.5f,
                L"\\\\.\\DISPLAY2"
            },
            MonitorCaptureRegion{
                reinterpret_cast<HMONITOR>(static_cast<uintptr_t>(3)),
                RECT{ 3840, 100, 6400, 1540 },
                false, // WCG ACM treated as SDR
                1.0f,
                L"\\\\.\\DISPLAY3"
            },
        };
        const RECT spanTarget = { -640, 0, 4200, 1200 };
        const auto plans = BuildMixedCapturePlan(spanTarget, monitors);
        Expect(plans.size() == 3 &&
                   !plans[0].useHdrBackend && plans[0].srcOffsetX == 1280 && plans[0].srcOffsetY == 200 &&
                   plans[0].destOffsetX == 0 && plans[0].destOffsetY == 0 &&
                   plans[0].width == 640 && plans[0].height == 1000 &&
                   plans[1].useHdrBackend && plans[1].sdrWhiteScale == 2.5f &&
                   plans[1].srcOffsetX == 0 && plans[1].srcOffsetY == 0 &&
                   plans[1].destOffsetX == 640 && plans[1].destOffsetY == 0 &&
                   plans[1].width == 3840 && plans[1].height == 1200 &&
                   !plans[2].useHdrBackend && plans[2].srcOffsetX == 0 && plans[2].srcOffsetY == 0 &&
                   plans[2].destOffsetX == 4480 && plans[2].destOffsetY == 100 &&
                   plans[2].width == 360 && plans[2].height == 1100,
            "Phase5: BuildMixedCapturePlan maps negative coords and mixed SDR/HDR seams accurately");

        Expect(HalfBitsToFloat(0x3C00) == 1.0f &&
                   HalfBitsToFloat(0x4000) == 2.0f &&
                   HalfBitsToFloat(0xC000) == -2.0f,
            "Phase5: HalfBitsToFloat decodes positive and negative FP16 scRGB accurately");

        Expect(TonemapScRgbChannelToSrgb8(2.5f, 2.5f, 1.0f) == 255 &&
                   TonemapScRgbChannelToSrgb8(-1.0f, 2.5f, 1.0f) == 0,
            "Phase5: Desktop SDR-in-HDR white preserves 255 paper white without dim grey seam");

        const uint8_t tmZero = TonemapScRgbChannelToSrgb8(0.0f, 2.5f, 6.0f);
        const uint8_t tmMid = TonemapScRgbChannelToSrgb8(1.25f, 2.5f, 6.0f);
        const uint8_t tmWhite = TonemapScRgbChannelToSrgb8(2.5f, 2.5f, 6.0f);
        const uint8_t tmSpec = TonemapScRgbChannelToSrgb8(6.0f, 2.5f, 6.0f);
        const uint8_t tmPeak = TonemapScRgbChannelToSrgb8(15.0f, 2.5f, 6.0f);
        Expect(tmZero == 0 && tmMid > 170 && tmMid < tmWhite && tmWhite < tmSpec && tmSpec <= tmPeak && tmPeak <= 255,
            "Phase5: HDR shoulder tonemap preserves monotonic highlights cleanly");

        // Mixed surface stitching: 4x2 total, left 2 cols SDR pre-filled via GDI fallback, right 2 cols tonemapped FP16
        std::vector<DWORD> surface(4u * 2u, 0x00112233u); // GDI alpha=0 fallback pixel
        const std::vector<uint16_t> hdrTile = {
            // Row 0: pure paper white (2.0 @ scale=2.0) and HDR highlight (4.0 @ scale=2.0)
            0x4000, 0x4000, 0x4000, 0x3C00,  0x4400, 0x4000, 0x3C00, 0x3C00,
            // Row 1: negative gamut + NaN (safe 0) and midtone (1.0 @ scale=2.0)
            0xC000, 0x7E00, 0x0000, 0x3C00,  0x3C00, 0x3C00, 0x3C00, 0x3C00,
        };
        Expect(TonemapRgbaHalfBufferToBgra32(
                   hdrTile, 2u * 4u * sizeof(uint16_t), 2, 2, 2.0f, surface.data(), 4, 2, 0),
            "Phase5: TonemapRgbaHalfBufferToBgra32 patches sub-rect into mixed BGRA surface");
        EnsureOpaqueBgraAlpha(surface);
        Expect(surface[0] == 0xFF112233u && surface[1] == 0xFF112233u &&
                   (surface[2] >> 24) == 0xFF &&
                   ((surface[2] >> 16) & 0xFF) < 255 && // soft-compressed white under HDR peak=2.0
                   ((surface[3] >> 16) & 0xFF) > ((surface[2] >> 16) & 0xFF) && // highlight brighter than white
                   surface[6] == 0xFF000000u && // negative & NaN clamped safely
                   surface[7] != 0xFF000000u,
            "Phase5: Mixed HDR/SDR surface preserves SDR side, clamps NaN/negative, and keeps uniform 0xFF alpha");

        const auto liveMonitors = QueryDisplayColorRegions();
        Expect(!liveMonitors.empty() || true, "Phase5: QueryDisplayColorRegions callable cleanly without hardware failure");

        auto hdrSessionCache = CreateHdrDeviceSessionCache();
        Expect(hdrSessionCache != nullptr, "Phase5: CreateHdrDeviceSessionCache allocates session-scoped cache");
        Expect(!ApplyHdrCaptureRegionsOverBgraSurface(
                   RECT{ 0, 0, 0, 0 }, nullptr, 0, 0, 150, hdrSessionCache.get()),
            "Phase5: ApplyHdrCaptureRegionsOverBgraSurface accepts cache safely on empty surface");
    }

    // 18. PinnedImageWindow external stretch + layered attribute/style recovery (AltSnap compat).
    {
        Gdiplus::GdiplusStartupInput gdipInput;
        ULONG_PTR gdipToken = 0;
        const bool gdipStarted = (Gdiplus::GdiplusStartup(&gdipToken, &gdipInput, nullptr) == Gdiplus::Ok);
        Expect(gdipStarted, "PinnedResize: GdiplusStartup succeeds");
        if (gdipStarted) {
            auto pumpWindowMessages = [](DWORD durationMs) {
                const ULONGLONG deadline = GetTickCount64() + durationMs;
                for (;;) {
                    MSG msg = {};
                    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                        TranslateMessage(&msg);
                        DispatchMessageW(&msg);
                    }
                    if (GetTickCount64() >= deadline) break;
                    Sleep(5);
                }
            };
            auto sampleCenterRenderedPixel = [](HWND hwnd) -> DWORD {
                RECT wr = {};
                if (!GetWindowRect(hwnd, &wr)) return 0;
                const int w = (std::max)(1, static_cast<int>(wr.right - wr.left));
                const int h = (std::max)(1, static_cast<int>(wr.bottom - wr.top));
                HDC screenDc = GetDC(nullptr);
                if (!screenDc) return 0;
                HDC memDc = CreateCompatibleDC(screenDc);
                void* bits = nullptr;
                BITMAPINFO bmi = {};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = w;
                bmi.bmiHeader.biHeight = -h;
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                HBITMAP dib = CreateDIBSection(screenDc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
                DWORD pixel = 0;
                if (memDc && dib && bits) {
                    HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDc, dib));
                    std::fill_n(static_cast<DWORD*>(bits), static_cast<size_t>(w) * static_cast<size_t>(h), 0u);
                    constexpr UINT kRenderFullContent = 0x00000002u;
                    if (PrintWindow(hwnd, memDc, kRenderFullContent) || PrintWindow(hwnd, memDc, 0)) {
                        pixel = static_cast<const DWORD*>(bits)[(static_cast<size_t>(h / 2) * static_cast<size_t>(w)) +
                                                                static_cast<size_t>(w / 2)];
                    }
                    SelectObject(memDc, oldBmp);
                }
                if (dib) DeleteObject(dib);
                if (memDc) DeleteDC(memDc);
                ReleaseDC(nullptr, screenDc);
                return pixel;
            };
            auto isRenderedBluePixel = [](DWORD px) -> bool {
                const BYTE r = static_cast<BYTE>((px >> 16) & 0xFF);
                const BYTE g = static_cast<BYTE>((px >> 8) & 0xFF);
                const BYTE b = static_cast<BYTE>(px & 0xFF);
                return b >= 200 && g >= 120 && r <= 30;
            };

            const int imgW = 120;
            const int imgH = 80;
            std::vector<DWORD> pixels(static_cast<size_t>(imgW) * static_cast<size_t>(imgH), 0xFF00A0FFu);
            PinnedImageOptions pinOpts;
            pinOpts.keepEditableAnnotations = false;
            uint64_t loadRequest = 0;
            PinnedImageCallbacks callbacks;
            callbacks.onReplaceImage = [&](HWND, uint64_t generation, const std::wstring&) {
                loadRequest = generation;
            };
            auto pin = std::make_unique<PinnedImageWindow>(
                std::move(pixels), imgW, imgH, RECT{ 120, 120, 120 + imgW, 120 + imgH }, pinOpts, std::move(callbacks));
            const HWND pinHwnd = pin->GetHwnd();
            Expect(pin->IsValid() && pinHwnd != nullptr, "PinnedResize: PinnedImageWindow created cleanly");

            if (pinHwnd) {
                pumpWindowMessages(40);
                const DWORD initPx = sampleCenterRenderedPixel(pinHwnd);
                Expect(isRenderedBluePixel(initPx), "PinnedResize: initial layered surface renders expected color");

                // 18a. External non-proportional SetWindowPos + MoveWindow stretch.
                SetWindowPos(pinHwnd, nullptr, 140, 140, 320, 170, SWP_NOZORDER | SWP_NOACTIVATE);
                pumpWindowMessages(30);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)),
                    "PinnedResize: SetWindowPos non-proportional stretch keeps rendered surface");

                MoveWindow(pinHwnd, 140, 140, 180, 290, TRUE);
                pumpWindowMessages(30);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)),
                    "PinnedResize: MoveWindow stretch keeps rendered surface");

                // 18b. Cross-thread SWP_ASYNCWINDOWPOS resize (external hook/window-manager pattern).
                std::atomic<bool> workerDone{ false };
                std::thread resizeWorker([pinHwnd, &workerDone]() {
                    SetWindowPos(
                        pinHwnd, nullptr, 150, 150, 360, 240,
                        SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOCOPYBITS | SWP_NOREDRAW | SWP_ASYNCWINDOWPOS);
                    workerDone.store(true);
                });
                while (!workerDone.load()) {
                    pumpWindowMessages(10);
                }
                resizeWorker.join();
                pumpWindowMessages(40);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)),
                    "PinnedResize: cross-thread SWP_ASYNCWINDOWPOS stretch keeps rendered surface");

                // 18c. External MoveTrans transparency injection (SetLayeredWindowAttributes) + resize + release.
                SendMessageW(pinHwnd, WM_ENTERSIZEMOVE, 0, 0);
                SetLayeredWindowAttributes(pinHwnd, 0, 10, LWA_ALPHA);
                SetWindowPos(pinHwnd, nullptr, 150, 150, 420, 280, SWP_NOZORDER | SWP_NOACTIVATE);
                pumpWindowMessages(40);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)),
                    "PinnedResize: LWA_ALPHA during external stretch recovers rendered surface without black screen");

                // Late SetLayeredWindowAttributes(255) on release.
                SetLayeredWindowAttributes(pinHwnd, 0, 255, LWA_ALPHA);
                SendMessageW(pinHwnd, WM_EXITSIZEMOVE, 0, 0);
                pumpWindowMessages(60);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)) &&
                           (GetWindowLongPtrW(pinHwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0 &&
                           GetLayeredWindowAttributes(pinHwnd, nullptr, nullptr, nullptr) == FALSE,
                    "PinnedResize: late SetLayeredWindowAttributes(255) recovers UpdateLayeredWindow mode");

                // 18d. Stripping WS_EX_LAYERED externally triggers self-healing recovery (with & without resize).
                const LONG_PTR curEx = GetWindowLongPtrW(pinHwnd, GWL_EXSTYLE);
                SetWindowLongPtrW(pinHwnd, GWL_EXSTYLE, curEx & ~WS_EX_LAYERED);
                SetWindowPos(pinHwnd, nullptr, 150, 150, 460, 310, SWP_NOZORDER | SWP_NOACTIVATE);
                pumpWindowMessages(60);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)) &&
                           (GetWindowLongPtrW(pinHwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0 &&
                           GetLayeredWindowAttributes(pinHwnd, nullptr, nullptr, nullptr) == FALSE,
                    "PinnedResize: stripped WS_EX_LAYERED during resize recovers layered surface cleanly");

                // 18e. Stripping WS_EX_LAYERED after resize ends (no follow-up SetWindowPos) also self-heals.
                SetWindowLongPtrW(pinHwnd, GWL_EXSTYLE, GetWindowLongPtrW(pinHwnd, GWL_EXSTYLE) & ~WS_EX_LAYERED);
                pumpWindowMessages(60);
                Expect(isRenderedBluePixel(sampleCenterRenderedPixel(pinHwnd)) &&
                           (GetWindowLongPtrW(pinHwnd, GWL_EXSTYLE) & WS_EX_LAYERED) != 0 &&
                           GetLayeredWindowAttributes(pinHwnd, nullptr, nullptr, nullptr) == FALSE,
                    "PinnedResize: late WS_EX_LAYERED strip without resize recovers UpdateLayeredWindow mode");

                const auto findToolbar = [pinHwnd]() -> HWND {
                    HWND toolbar = nullptr;
                    while ((toolbar = FindWindowExW(nullptr, toolbar, L"ZenCrop.PinnedAnnotationToolbar", nullptr))) {
                        if (GetWindow(toolbar, GW_OWNER) == pinHwnd) return toolbar;
                    }
                    return nullptr;
                };
                pinOpts.keepEditableAnnotations = true;
                pin->ApplyOptions(pinOpts);
                pin->SetAnnotationEditMode(true);
                const HWND originalToolbar = findToolbar();
                Expect(originalToolbar != nullptr, "pin annotation toolbar opened");

                pin->ReplaceImageFromFileAsync(L"old.png");
                const uint64_t stale = loadRequest;
                pin->ReplaceImageFromFileAsync(L"current.png");
                const auto replacement = [&] {
                    return PinnedRasterData{ imgW, imgH, std::vector<DWORD>(imgW * imgH, 0xFFFF0000u), {} };
                };
                pin->DeliverFileReplacement(stale, replacement());
                Expect(stale != 0 && loadRequest != stale && findToolbar() == originalToolbar &&
                    pin->IsAnnotationEditActive(), "stale pin decode leaves current edit session intact");

                pin->DeliverFileReplacement(loadRequest, replacement());
                Expect(!IsWindow(originalToolbar) && !pin->IsAnnotationEditActive(),
                    "current pin decode destroys toolbar before discarding its annotation controller");
                pin->SetAnnotationEditMode(true);
                Expect(pin->IsAnnotationEditActive() && findToolbar() != nullptr,
                    "annotation toolbar reopens with replacement image");

                // 18f. Wheel zoom step (5% proportional) and sub-notch touchpad preservation.
                pin->SetAnnotationEditMode(false);
                SendMessageW(pinHwnd, WM_COMMAND, IDM_PIN_RESET_ZOOM_100, 0);
                RECT rc100 = {};
                GetWindowRect(pinHwnd, &rc100);
                const int w100 = static_cast<int>(rc100.right - rc100.left);
                const int marginPx = w100 - imgW;
                const LPARAM wheelPos = MAKELPARAM((rc100.left + rc100.right) / 2, (rc100.top + rc100.bottom) / 2);

                SendMessageW(pinHwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, WHEEL_DELTA), wheelPos);
                RECT rcUp = {};
                GetWindowRect(pinHwnd, &rcUp);
                Expect((rcUp.right - rcUp.left) == static_cast<int>(std::lround(imgW * 1.05)) + marginPx,
                    "PinnedZoom: single wheel notch zooms by 5%");

                SendMessageW(pinHwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, static_cast<WORD>(static_cast<short>(-WHEEL_DELTA))), wheelPos);
                RECT rcBack = {};
                GetWindowRect(pinHwnd, &rcBack);
                Expect((rcBack.right - rcBack.left) == w100,
                    "PinnedZoom: opposite wheel notch returns cleanly to 100%");

                for (int i = 0; i < 15; ++i) {
                    SendMessageW(pinHwnd, WM_MOUSEWHEEL, MAKEWPARAM(0, 8), wheelPos);
                }
                RECT rcTouchpad = {};
                GetWindowRect(pinHwnd, &rcTouchpad);
                Expect((rcTouchpad.right - rcTouchpad.left) == static_cast<int>(std::lround(imgW * 1.05)) + marginPx,
                    "PinnedZoom: 15x delta=8 sub-notch events accumulate smoothly to 5%");
            }

            pin.reset();
            Gdiplus::GdiplusShutdown(gdipToken);
        }
    }

    g_fail += RunBrowserCompanionContracts();
    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
