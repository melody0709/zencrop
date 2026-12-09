# ZenCrop System Architecture

This document describes the high-level architecture, module decomposition, and data/control flows of the ZenCrop application. It serves as an engineering overview for the entire codebase.

---

## 1. Modular Decomposition & Layering

ZenCrop is implemented as a native Windows C++23 application structured into 7 static libraries across strict architectural layers (L0 to L5) with zero cyclic dependencies:

```
┌─────────────────────────────────────────────────────────────────────────┐
│                           L5: App Target (ZenCrop)                      │
│                              (src/main.cpp)                             │
├─────────────────────────────────────────────────────────────────────────┤
│                           L4: Feature UI Layer                          │
│                     zencrop_ui (src/ocr/ui/)                            │
├─────────────────────────────────────────────────────────────────────────┤
│                        L3: Feature Domain Layer                         │
│   zencrop_shot (src/screenshot/) │ zencrop_translate (src/translation/)│
├─────────────────────────────────────────────────────────────────────────┤
│                           L2: OCR Domain Layer                          │
│                     zencrop_ocr (src/ocr/)                              │
├─────────────────────────────────────────────────────────────────────────┤
│                          L1: Platform Layer                             │
│       zencrop_platform (src/window/, src/detect/, src/net/)             │
├─────────────────────────────────────────────────────────────────────────┤
│                         L0: Core & Media Layer                          │
│    zencrop_core (src/core/)      │     zencrop_image (src/image/)       │
└─────────────────────────────────────────────────────────────────────────┘
```

1. **L0: Core & Media Layer**
   - **`zencrop_core` (`src/core/`)**: Base utilities, configuration (`Settings`), GDI RAII primitives (`GdiHandles.h`), resource IDs (`ResourceIds.h`), decoupled string formatters (`WideFormatPaths.h`, `WideFormatNumbers.h`, `WideFormatConfig.h`, `WideFormatOcr.h`, `WideFormatWin32.h`, `WideFormatLabels.h`, `WideFormatPrimitives.h`), and narrow string utils (`NarrowStringUtils.h`). Has strictly zero internal project dependencies.
   - **`zencrop_image` (`src/image/`)**: Windows Imaging Component (WIC) encoding/decoding, bitmap manipulation, pixel format transformations.
   - Smoke Targets: `smoke_zencrop_core`, `smoke_zencrop_image`.

2. **L1: Platform Layer (`zencrop_platform`)**
   - `src/window/`: Window modes (`ReparentWindow`, `ThumbnailWindow`, `ViewportWindow`, `AlwaysOnTop`), window capture privacy (`WindowCapturePrivacy`), cross-monitor Active HDR WGC + Tonemap still capture (`DisplayHdrCaptureBackend`), and single-display SDR recording (`ScreenRecording`, `ScreenRecordingAudio`, `ScreenAnimationWriter`).
   - `src/detect/`: MSAA/UIA high-performance UI element boundary search (`SmartDetector`, `SmartDetectorThread`) and WebSocket/Native companion client (`BrowserDomDetector`).
   - `src/net/`: WinHTTP HTTP client (`Network`), local loopback WebSocket server (`BrowserCompanionWebSocket`), local mini HTTP server (`MiniHttpServer`), and local VLM lifecycle management (`LlamaServerManager`).
   - Smoke Target: `smoke_zencrop_platform`.

3. **L2: OCR Domain Layer (`zencrop_ocr`)**
   - Engine abstractions (`OcrEngine`), layout analysis (`LayoutEngine` via ONNX Runtime), PaddleOCR local/cloud document materializers, text/word geometry (`OcrTextGeometry`), OpenCV QR detection (`QrCodeDetector`), smart PII/visual redaction (`AutoRedactDetector`), and batch pipeline processing (`src/ocr/batch/`, `src/ocr/document/`).
   - Smoke Target: `smoke_zencrop_ocr`.

4. **L3: Feature Domain Layer**
   - **`zencrop_shot` (`src/screenshot/`)**: Interactive screenshot overlay (`OverlayWindow`), 4-corner auto-yielding shortcut hint panel (`ScreenshotShortcutHints`), annotation documents & extracted `AnnotationEditController`, zoom magnifier, pin-to-screen workbench & floating annotation toolbar (`PinnedImageWindow`, `PinnedImageState`, `PinnedImageMenu`, `PinnedAnnotationToolbarWindow`), in-place OCR text selection (`InPlaceOcrOverlay`), long-shot stitching (`longshot/`), and screen recording (`ScreenshotSession.Recording.cpp`, `RecordingCanvas`).
   - **`zencrop_translate` (`src/translation/`)**: Multi-engine translation coordinator, streaming SSE/NDJSON parsers, offline MIT ECDICT dictionary, source preprocessor, coding naming formatter, SAPI speech player, local LLM gateway discovery, prompt composer, zero-focus minimal floating overlay, and result popups.
   - `src/selection/`: Text acquisition transactions, selection helpers, and clipboard-safe in-place replacement.
   - Smoke Targets: `smoke_zencrop_shot`, `smoke_zencrop_translate`.

5. **L4: Feature UI Layer (`zencrop_ui`)**
   - Full OCR Dashboard workspace, history repository, batch image/PDF viewers, settings dialogs, and progress dialogs.
   - Smoke Target: `smoke_zencrop_ui`.

6. **L5: Application Shell (`ZenCrop`)**
   - `src/main.cpp` entrypoint containing WinMain, tray lifecycle, global hotkey routing, and application initialization. Does not contain business logic.

---

## 2. Dynamic Control & Data Flow

### 2.1 Bootstrapping and Hotkey Dispatching
When ZenCrop starts, it initializes winsock/gdiplus, loads configurations, sets up the tray icon, and binds the global keyboard hooks:

```text
[Main Thread]
  │── 1. Init Gdiplus & Winsock
  │── 2. Load Settings (settings.json)
  │── 3. Register Hotkeys (Ctrl+Alt+X, Ctrl+Alt+C, etc.)
  │── 4. Main Event Loop (GetMessageW / DispatchMessageW)
```

### 2.2 Selection and Smart Box-selection Flow
When a hotkey is pressed, the overlay window is spawned, triggering high-frequency cursor tracking:

```text
[Mouse Move] ──────> [Main Thread: WM_MOUSEMOVE]
                            │
                            ▼ EnqueueRequest(POINT)
                     [SmartDetectorThread (STA Worker)]
                            │
                            ▼ accHitTest (up to 31 depth recursion)
                     [MSAA Tree Parsing]
                            │
                            ▼ Return display RECT
                     [Main Thread: WM_TIMER / Paint]
                            │
                            ▼ Double-Buffered Render Overlay frame
```

### 2.3 OCR Processing & Markdown Assembly
When a region is selected in OCR mode:

```text
[Selected Region] ─> BitBlt ─> Original HBITMAP
                                   │
                                   ▼ If "paddle_local" & enableDocParsing
                             [LayoutEngine (ONNX Runtime)]
                                   │
                                   ├── 1. GDI+ Resize to 800x800 & normalization
                                   ├── 2. Detect 25 categories of layout bboxes
                                   └── 3. Tile inference / adjacent text merges
                                   │
                                   ▼ Extract regions: image / table / equations
                             [OcrEnginePaddleDoc]
                                   │
                                   ├── 1. Crop sub-bitmaps & encode to JPG/PNG
                                   ├── 2. Save to "ocr_images/" directory
                                   ├── 3. Send concurrent requests to llama-server
                                   ├── 4. Convert table OTSL to HTML, formulas to LaTeX
                                   └── 5. Assemble Markdown
                                   │
                                   ▼ Publish OCR result (images, clipboard, history)
                             [Dashboard or quick OCR session]
                                   │
                                   └── OcrReview source card with on-demand preview and translation
```

Quick OCR sessions share `TranslationResultWindow` for presentation. The app routes asynchronous OCR and translation results to the active session and generation. See the [quick OCR result window](../04_ocr_ui/01_OCR_RESULT_WINDOW.md).

### 2.4 Screenshot and pin redaction

`ScreenshotSession` queues redaction jobs by window. A new request supersedes any earlier request for the same window. The result carries its scan generation and source rectangle. The worker uses in-process OCR for text and masks OCR and QR regions before visual analysis. `AutoMosaicSessionController` presents the candidates and commits enabled covers to the annotation document. A matched cover keeps its ID when rescanning moves it. That geometry change is undoable.

The screenshot overlay and the pin's annotation controller defer output until the active scan is committed. An incomplete text scan cancels deferred output and retains detected covers. A new output request requires explicit confirmation. Preview and output composite in document order. Cropped export, pin transfer, rotated rendering and recording snapshots use the same mosaic grid offset.

### 2.5 Screen recording

The screenshot overlay hands the selected rectangle, annotations and undo history to the L3 recording session. L3 owns the outline, toolbar and canvas, and passes immutable annotation snapshots to the L1 worker through its composite callback. L5 routes the folder and parameter dialogs to L4, which persists the changed fields through L0.

The worker crops WGC frames to the selection and composites annotations and mouse effects. Producer-side timestamps preserve pause and exclusion boundaries when the worker is busy. WASAPI packets are split at those boundaries before mixing into AAC. Unavailable audio endpoints are reopened against the Windows defaults while video continues. MP4 writers support H.264, H.265 and AV1. H.264 uses a verified hardware encoder where available. GIF, APNG, and WebP share scaling, duplicate frame coalescing, and change detection. The optional FFmpeg AV1 export uses a finalized H.264 source and preserves it on failure or cancellation. A startup failure before the first frame returns to the same recording session. L5 receives completion before normal app shutdown. [Review and validation status](../../.plan/feat/screen-recording-integration-plan.md#36-2026-11-30-代码审查)

When an MP4 downscale needs only the desktop, a supported D3D11 video processor filters the crop and returns output-size NV12. The CPU path handles unsupported conversions, processor failures and frames that need compositing. It draws annotations before area downscaling and blends mouse effects at output size. The worker ages the recorded trail using a monotonic clock, so a delayed preview tick cannot freeze an old trail in the recording. [Performance and fallback validation](../../.plan/feat/screen-recording-optimization-plan.md#6-后续优化与验收)

---

## 3. Design Principles & Hard Rules

- **Strict Layered Dependency (L0–L5)**: Dependencies are strictly unidirectional downward. L0 and L1 must never depend on higher layers. Forbidden includes and cross-layer inversions are hard-enforced at build time via `scripts/check_architecture.ps1`.
- **Zero Global State**: Global variables are confined to explicit singleton-like access in `Settings` or single application class instances.
- **Resource Cleanup & RAII**: GDI Handles (`HBITMAP`, `HDC`, `HFONT`, `HBRUSH`, `HPEN`) are managed via `src/core/GdiHandles.h` RAII wrappers (`ScopedDC`, `ScopedHBITMAP`, `ScopedHFONT`, `ScopedHBRUSH`, `ScopedHPEN`, `ScopedSelectObject`) with manual GDI releases heavily minimized. COM Pointers use `Microsoft::WRL::ComPtr`.
- **Header Hygiene**: Fat utility hubs are forbidden; domain functionality is partitioned into focused headers with direct includer counts capped at <= 40.
- **Thread Safety**: Network operations and MSAA COM querying must occur outside the main GUI thread to avoid application freeze. Background execution uses `std::jthread` with cooperative `std::stop_token` cancellation.
- **C++23 Modernization**: Uses C++23 standard features (`std::span`, `std::expected`, `std::format(L"...")`). Never use `/std:c++23` compiler flag directly (CMake manages it as `/std:c++latest`).
