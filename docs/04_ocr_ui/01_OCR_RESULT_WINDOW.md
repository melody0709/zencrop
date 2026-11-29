# Quick OCR Result Window

`Shift+X` and `Alt+Shift+X` start OCR with the primary and alternate engines. After a successful capture, ZenCrop attempts to copy the complete result and saves it to OCR history. The result goes to the dashboard when it is open. Otherwise, a quick OCR window opens. `Shift+C` in the capture overlay copies OCR text and shows a toast.

## Window behavior

- Quick OCR opens with an editable source card. **Translate** checks the selected provider, model and languages, then opens the translation card. An invalid configuration leaves the OCR result available. The source card's automatic-copy status is hidden as soon as the translation card opens.
- The engine menu selects a route for **Recognize again**, which reuses the original capture. A failed or cancelled recognition leaves the previous result available. Each successful round is added to history with its own embedded images.
- Plain text opens in a native editor. A document route or rich Markdown can open the WebView2 preview. The native editor remains available while the preview loads or when WebView2 is unavailable. Double-click opens rich-text editing when the document can be serialized safely, or source editing otherwise. Edits apply to the open result.
- Standalone previews let users copy block formulas, fenced code and tables. A copy badge reports the clipboard result.
- `Ctrl+wheel` and `Ctrl+plus/minus` change the native source font size or preview zoom, depending on the current view. `Ctrl+0` restores the shared OCR font size or resets preview zoom to 100%. The two preferences are saved independently.
- `Esc` cancels active work, exits an active editor, or closes the window, in that order. `Ctrl+W` closes the current result window. The pin control saves the OCR result window's always-on-top preference.

## Implementation

- `OcrResultWindow` holds a `TranslationCoordinator` per result. The app routes asynchronous completions by session ID and request generation. A cancelled request or closed session cannot update the current OCR result.
- `TranslationResultWindow` owns layout, controls and preview hosts in `OcrReview` mode. Single-card and dual-card layouts share a 144 DPI design baseline. The translation preview host is created when the first translation passes preflight.
- `OcrResultDisplayPolicy` selects the initial source view and strips this round's local image references from the text sent for translation. The source editor, preview, clipboard and OCR history use the complete result.
- The app publishes initial and repeat OCR results through the same image materialization, clipboard and history path. A recognition round owns its embedded image files. Multiple history records can reference the same original capture.

The implementation plan records the [verification and real-device matrix](../../.plan/feat/ocr-result-window-webview-modernization-plan.md#4-风险清单与实机验收矩阵).
