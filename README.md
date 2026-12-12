# ZenCrop v3.7.11

Browser webpage selection uses the optional [Chrome/Edge companion](extensions/browser-companion/README.md) (accessible via Settings ➔ General ➔ "Open Extension Folder..."); without it, standard full-window and manual box selection remain available with zero standby overhead.

[中文文档](doc/README_zh.md)

An independent, **enhanced** reimplementation of [PowerToys Crop And Lock](https://github.com/microsoft/PowerToys/tree/main/src/modules/CropAndLock/), with rich screenshot annotation, long screenshot, multi-engine OCR, and OCR Dashboard.

## Release Notes

Per-version changes are recorded in [CHANGELOG.md](doc/CHANGELOG.md). This README documents the current feature set and is not a changelog.

---

## 🚀 Why ZenCrop over PowerToys?

While the official PowerToys module suffers from an ["all-white/black screen" known issue](https://learn.microsoft.com/en-us/windows/powertoys/crop-and-lock#known-issues) when trying to reparent modern Windows applications (UWP/WinUI/XAML apps like Calculator or Settings), **ZenCrop has completely solved this.**

ZenCrop successfully supports interactive cropping of applications that the original PowerToys Crop And Lock explicitly cannot handle, utilizing two distinct cutting-edge rendering engines:

**1. Native Viewport Cropping Technology:**
- **Windows Calculator, Settings, Microsoft To Do** (Modern UWP apps)
- Completely bypasses the "all-white screen" rendering bug by manipulating the window region instead of forcing a cross-process DWM visual tree attachment.
📖 *Deep dive: [ZenCrop Viewport Technology Implementation Report](doc/viewport_technology_report_en.md)*

**2. Deep Visual Tree Radar & Advanced Reparenting:**
- **Windows 11 Paint** (Modern `DesktopChildSiteBridge` WinUI 3 apps)
- **Magpie** and other traditional Win32 apps nesting modern XAML components (`DesktopWindowContentBridge`)
- Intelligently circumvents fragile DWM composition rules, applies smart dark-mode background camouflage to prevent washed-out colors, and utilizes inverse coordinate compensation to perfectly align the crop without triggering fallback titlebars or crashes.
📖 *Deep dive: [WinUI 3 Reparenting Technical Report](doc/WinUI3_Reparenting_Fix.md)*

## Background

PowerToys Crop And Lock is a module in the Microsoft PowerToys toolkit that allows users to crop any window into a sub-window and pin it on screen. However, the original project is deeply tied to the PowerToys framework, making it difficult to use independently or customize.

ZenCrop is rebuilt from scratch, runs completely standalone without PowerToys, and provides a lighter solution while preserving and exceeding the core functionality.

## Features

- **Smart Reparent Mode**: Crops a target window into an independent child window. ZenCrop automatically detects modern UWP/WinUI applications (like Calculator or Settings) and seamlessly falls back to a special **Viewport** mode. This prevents the "all-white" rendering bug associated with standard reparenting, ensuring all apps remain interactive.
- **Thumbnail Mode**: Displays a live DWM thumbnail of the target window with a cornflower blue border. *New in V2.2.0 & V2.2.1:* the target window is stealthily hidden from the taskbar and screen while keeping Chromium/Electron engines rendering at 60 FPS, and the thumbnail itself displays its own taskbar icon for easy window management. Supports strict proportional scaling via native window edge dragging or third-party tools like AltSnap.
📖 *Deep dive: [ZenCrop Thumbnail Scaling & Hiding Technology](doc/thumbnail_scaling_hiding_technology_en.md)*
- **Always On Top**: Press `Alt+T` to pin any window on top of all others, with a customizable border (color, opacity, thickness, rounded corners, inset)
- **Customizable Hotkeys**: All hotkeys can be customized in Settings — click the input field and press your desired key combo
- **Crop On Top**: Optionally auto-pin cropped windows on top (configurable in Settings)
- **Smart Window Detection**: The crop overlay automatically follows the mouse, dynamically highlighting the window under the cursor — crop any window on screen
- **Browser Webpage Smart Element Selection (Companion Extension)**: Supports sub-pixel DOM element snapping and mouse wheel hierarchical navigation for buttons, paragraphs, images, cards, and cross-origin iframes in Chrome / Edge.
  - **Setup**: MSI registers the bridge automatically. For portable/development builds, click **"Register Bridge"** under ZenCrop **Settings ➔ General**. Then navigate to `chrome://extensions` or `edge://extensions` ➔ Enable "Developer mode" ➔ Click "Load unpacked" and select `extensions/browser-companion/`. **"Open Extension Folder..."** locates that folder. Reload the extension after registering an already loaded extension or moving the program directory.
  - **Graceful Fallback & Zero Overhead**: If the extension is not installed, the overlay cleanly snaps to the entire browser window, and you can still freely drag to select any region. Because Chromium accessibility tree traversal is completely avoided, there is **0% standby CPU load and zero browser slowdown**.
- **Smart Content Detection**: High-performance MSAA smart hover detection — the overlay identifies the UI element under the cursor through the verified `IAccessible::accHitTest` hot path and cached window snapshots, using a single-rect asynchronous worker to maintain smooth animation even during fast mouse movement. Scroll the mouse wheel to move through parent/child regions; manually selected region persists while the cursor stays within it
- **Screenshot & Annotation**: Full screenshot editor with configurable toolbar (Always Show / More Tools / Always Hide, drag-to-sort), rich annotation tools (rectangle, ellipse, line, arrow, pencil, highlighter, grid-aligned area mosaic & padded Gaussian blur, smart **Auto Redact** with scanning sweep animation, paragraph-grouped OCR/QR text blocks, PII regex & avatar/bubble detection, **measurement ruler**, **speech bubble**, text with outline/background, numbering, magnifier, eraser, watermark, optional synced tool colors & crop guides), color palette with custom picker, post-processing (rounded corners, shadow, border), and quick actions (copy, save, pin, **in-place OCR text selection**). Includes a bilingual 4-corner auto-yielding **shortcut hint panel** (`BottomLeft → TopLeft → BottomRight → TopRight`), `Ctrl+Z/Y` undo/redo, `R` repeat last selection, double-click size badge to edit `X/Y/W/H`, background **QR code detection**, double-click/delayed/focused/fullscreen capture options, optional pin hiding during capture (`excludePinsDuringCapture`), and automatic **Active HDR (WGC + Tonemap)** capture support on HDR monitors. Supports PNG/JPEG/BMP output, auto-copy, quick-save directory, and filename templates.
- **Pinned Image Workbench**: Full Win32 workbench windows (`HTCLIENT` drag, mouse-anchored `10%–500%` wheel / `Ctrl+Wheel` zoom, `Shift+Wheel` `10%–100%` opacity, 90° rotation & flip, `56×56 DIP` thumbnail mode, 5px auto-hide to top monitor work area across multi-monitor/negative-coordinate layouts, window lock, click-through with tray/hotkey recovery, clipboard image/text & drag-and-drop pinning including async WebP/AVIF decoding, plus self-healing `UpdateLayeredWindow` / GDI fallback recovery against external window managers such as AltSnap), plus **in-place OCR text selection** and editable vector annotations continued from screenshots via an external floating toolbar.
- **Long Screenshot**: Auto-scroll scrolling capture for web pages, documents, and chat history. Supports vertical and horizontal stitching, manual scroll mode, real-time cumulative preview, and export/copy.
- **Screen Recording**: Record a region of one SDR display to MP4, GIF, APNG, or animated WebP. Reuse screenshot annotations, switch between drawing and desktop interaction, and preview mouse effects before recording. [Recording controls and limits](#screen-recording)
- **OCR & Document Parsing**: Four OCR engines — Windows OCR (built-in WinRT), **PP-OCRv6 Local** (ONNX Runtime CPU, small/medium models), **PaddleOCR-VL 1.8 / 1.6 Local** (plugin-versioned llama.cpp VLM with shared runtime for complex layouts, formulas, tables, charts, allowing side-by-side coexistence without re-downloading legacy models), and PaddleOCR Cloud (official API). Dual OCR hotkeys let you assign two engines to separate shortcuts. Includes plugin-based **PP-DocLayoutV4** (quadrilateral geometry, D²RO reading order, optional skewed/photographed page rectification) and **PP-DocLayoutV3** layout detection, table/formula/chart/seal recognition, header/footer/footnote control, built-in model download manager (HuggingFace/ModelScope, resume, SHA-256 verification, zero-download legacy llama runtime reuse), idle auto-exit and tuned 3-slot context memory for local VLM, optional Recursive XY-Cut physical sorting for multi-column documents, and result-on-top floating window.
- **OCR Dashboard**: Full-featured OCR workbench opened from the tray menu — persistent history recording the actual executed model & layout family (e.g. `PaddleOCR-VL 1.8 (V4)` vs `PaddleOCR-VL 1.6 (V3)` with legacy history preserved) with search/filter, dynamic active-version model selector, image preview with zoom/pan and block highlighting, drag-and-drop image/folder import, PDF batch OCR with page range selection, batch queue monitoring with retry/recovery, Markdown/TXT/JSON output artifacts, WebView2 Markdown preview with KaTeX math, Mermaid diagrams, Chart.js, and HTML tables, Source/Preview toggle, and detected text/layout block overlay on source images.
- **Quick OCR Results**: Open multiple editable result windows, change the OCR engine, and recognize the same capture again. Use **Translate** to open the translation card when needed. Plain text opens in the native editor. Rich results can use the WebView2 preview, with copy buttons for block formulas, code, and tables.
- **Selection Translation**: Translate text selected in other applications with the customizable `Shift+A` hotkey, with real-time **streaming output** across OpenAI Chat/Responses, Gemini, Ollama, and keyless Index-Translate. Choose either the full non-modal result window (with WYSIWYG fallback editor, **SAPI text-to-speech**, **Replace Original** clipboard-safe paste-back, and **coding naming chips** for `camelCase` / `snake_case` / `PascalCase` / `UPPER_SNAKE` / `kebab-case`) or the zero-button, zero-focus-stealing **Minimal Pure-Text Floating Overlay** supporting side-by-side multi-selection comparison, single-click copy, `Ctrl+click` to replace the original selection in the focused editor after releasing Ctrl, double-click expand, drag-to-pin, and `Ctrl+Wheel` / `Ctrl++/-/0` font zoom. Includes a bundled **offline MIT ECDICT English-Chinese dictionary** for instant single-word lookup, **Youdao Web** direct provider, configurable **source text preprocessors** (PDF/OCR line-break merge, camelCase/snake_case split, comment/Markdown stripping), and one-click **local LLM gateway discovery** (Ollama / LM Studio / vLLM). Accessible-text and browser-companion DOM acquisition are preferred; optional simulated-copy fallback restores the previous clipboard contents.
- **Click to Accept**: Single-click accepts the smart suggestion; drag to manually draw a rectangle
- **Crop Area Adjustment**: After drawing the crop rectangle, you can resize it by dragging edges/corners, move it by dragging inside, and double-click to confirm — no more accidental crops
  - **Arrow Key Control**: Fine-tune the crop box with keyboard in adjust mode — Arrow keys move 1px, Ctrl+Arrow expands, Shift+Arrow shrinks, Enter confirms
  - **Coordinate Display**: Shows real-time coordinates and dimensions at the top-left corner (e.g., `1077, 864 — 320 x 240 px`)
- **Borderless / Titlebar Toggle**: Windows are borderless by default; toggle titlebar visibility via the tray menu
- **Stale Window Cleanup**: Automatically removes Reparent/Thumbnail windows whose target has been closed externally
- **System Tray**: Runs in the background; right-click the tray icon for the menu

## Hotkeys

| Hotkey | Action |
|--------|--------|
| `Ctrl+Alt+X` | Start Smart Reparent crop mode |
| `Ctrl+Alt+C` | Start Thumbnail crop mode |
| `Ctrl+Alt+V` | Force Viewport crop mode (Manual fallback) |
| `Ctrl+Alt+Z` | Close all active crop windows |
| `Alt+T` | Toggle Always On Top for the foreground window |
| `Alt+Shift+S` | Start screenshot |
| `Shift+X` | OCR with primary engine (Enter confirms → result window / history) |
| `Alt+Shift+X` | OCR with alternate engine (configurable) |
| `Shift+A` | Translate selected text, or open the result window for manual WYSIWYG input when no readable selection is found (configurable) |
| `Shift+C` | In screenshot or OCR adjust mode: OCR selection and copy text only (toast, no result window / history). Same engine route as the session (`Shift+X` → primary, `Alt+Shift+X` → alternate). |
| `Shift+D` | In screenshot adjust mode: pin the selected region directly to the screen (`Pin to screen`) |
| `F1` | In screenshot mode: show or hide the shortcut hint panel |
| `ESC` | Cancel current crop rectangle / cancel entire crop mode / close focused Thumbnail window |
| Right-click tray icon | Open menu (toggle titlebar / OCR Dashboard / pin clipboard / restore click-through pins / close all pins / settings / exit) |

> All global hotkeys are customizable in Settings (right-click tray → Settings), including optional hotkeys for Focused Window Capture, Current Fullscreen Capture, Delayed Capture, Pin Clipboard, Toggle All Pins Click-Through, and Toggle Minimal Translation Overlay.
> Inside screenshot **adjust mode**: `Ctrl+Z` / `Ctrl+Y` (`Ctrl+Shift+Z`) undo/redo, `Shift+D` pins the selection, `R` repeats the last selection, `F1` toggles shortcut hints, and double-clicking the dimension readout edits exact `X / Y / W / H`.

## Usage

1. Press `Ctrl+Alt+X` or `Ctrl+Alt+C` to enter crop mode
2. Move the mouse — a red dashed border highlights the detected UI element under the cursor (high-performance MSAA smart detection)
3. **Scroll the mouse wheel** to cycle through candidate regions (smaller → larger); the selected region persists while the cursor stays within it
4. **Click** to accept the smart suggestion and enter adjust mode, or **drag** to manually draw a crop rectangle
5. In **adjust mode**:
   - Drag edges/corners to resize
   - Drag inside the rectangle to move
   - Double-click inside the rectangle to confirm the crop
   - **Arrow keys** (↑↓←→) to move the crop box by 1px
   - **Ctrl+Arrow keys** to expand the corresponding edge by 1px
   - **Shift+Arrow keys** to shrink the corresponding edge by 1px
   - **Mouse wheel** to resize the crop box evenly
   - **Enter** to confirm (same as double-click)
   - **Shift+C** (OCR mode or screenshot): recognize text and copy to clipboard only — no OCR result dialog, no dashboard history
   - Press `ESC` to cancel the rectangle and redraw, press `ESC` again to exit
   - Click outside the rectangle to cancel and redraw
6. Press `Ctrl+Alt+Z` to close all Reparent windows
7. Press `Alt+T` to toggle Always On Top for any window
8. Press `Alt+Shift+S` to take a screenshot with annotation tools
9. Press `Shift+X` or `Alt+Shift+X` to select a screen region for OCR. Press **Enter** to copy the result, save it to history, and show it in the open dashboard or a quick OCR window. Press **Shift+C** for silent copy.

> **Note**: The desktop background cannot be selected as a crop target. Clicking on the desktop will automatically exit crop mode.

### Automatic redaction

In the screenshot toolbar or a pin's annotation toolbar, choose **Auto Mosaic** from the **Mosaic** group, or click **Auto Redact** in the mosaic controls. The scan uses local OCR and image analysis. It can find sensitive text such as phone numbers and email addresses, plus QR codes and likely avatars. Review the result, then click a detected region to toggle its cover. **Sync** applies the same toggle to matching regions. Choose **Mosaic**, **Blur**, or **Solid fill**. Use **Solid fill** for text or identifiers you need to cover completely.

Output actions such as copying, saving, and in-place OCR wait while the scan runs. If the local text scan is incomplete, ZenCrop keeps the covers it found and cancels the queued action. Review the image before retrying or explicitly continuing. Refreshing a screenshot cancels the scan for the previous image. **Copy Raw Base Image** on a pin copies the underlying image with no annotation covers.

### Screen recording

1. Press `Alt+Shift+S`, select a region on one SDR display, and choose **Recording Screen** in the screenshot toolbar. Drag the recording outline to resize. Hold **Shift** while dragging it to move the region.
2. Choose **MP4**, **GIF**, **APNG**, or **WebP**. The folder button sets and remembers the output directory. The gear opens the MP4 and animation settings, including resolution, frame rate, playback looping, and the save notification. The MP4 section also has a quality slider and codec selector.
3. Click **Start** to record immediately. **Stop** saves a timestamped file in the chosen directory, which defaults to `ZenCrop` inside the Windows **Videos** folder. With the recording toolbar focused, `Ctrl+S` starts, pauses, or resumes and `Esc` closes an open menu, cancels preparation, or stops and saves.

MP4 defaults to 1080p, 30 fps, and 80% quality. System audio captures the Windows default playback device and is on by default. The microphone is off by default. Enable either source before starting. When both are enabled, they share one stereo AAC track. Recording continues while an enabled source reconnects to the Windows default device. All three animation formats default to 540p, 10 fps, and looping, with a 60-second limit and no audio. Identical frames share their combined duration. APNG and WebP retain full RGB color losslessly and are encoded locally. Resolution limits follow the orientation of the selection. For example, 1080p allows up to 1080 × 1920 in portrait. Output preserves aspect ratio and does not upscale the selection.

The MP4 video codec defaults to H.264 and uses hardware encoding when the startup check passes. H.265 and AV1 are checked at the selected resolution and frame rate before recording. When Windows cannot encode AV1, ZenCrop can export it after recording using an installed FFmpeg with SVT-AV1 or libaom on PATH. The toolbar shows export progress when available. Cancelling or failing that export keeps the playable source MP4 and shows its location.

Requires Windows 10 version 2004 or newer. If startup fails before any frames are captured, the selection and annotations stay open. Correct the folder or audio choice, or enlarge the selection, then start again. [Recording validation status](.plan/feat/screen-recording-integration-plan.md#39-v365-验证与待验)

## Settings

Right-click the tray icon → **Settings** to open the tabbed settings dialog:

- **General tab**: Startup registration, language
- **ZenCrop tab**: Overlay color & thickness, Crop On Top toggle, Reparent/Thumbnail/Close Reparent hotkey customization
- **Screenshot tab**: Output format (PNG/JPEG/BMP), JPEG quality, cursor inclusion, double-click confirm action, capture delay (`0/3/5s`), hide pinned images during capture, pin double-click/middle-click actions, keep editable vector annotations on pins, sync tool colors, crop guides, quick-save directory, filename template, annotation defaults (active tool, colors, pen widths, arrow style, text/font/watermark settings), toolbar layout (Always Show / More Tools / Always Hide), post-processing (rounded corners, shadow, border), and optional capture/pin hotkeys
- **Always On Top tab**: Border visibility, color (system accent or custom), opacity, thickness, rounded corners, inset, AOT hotkey customization
- **OCR tab**: OCR font size, result-on-top, OCR mode (Windows OCR / PP-OCRv6 Local / PaddleOCR-VL 1.6 Local / PaddleOCR Cloud), model directory with "Manage Models..." download button (HuggingFace/ModelScope, resume, SHA-256 verify), PP-OCRv6 variant (small/medium) & threads, PaddleOCR Cloud settings (PaddleOCR-VL-1.6, API URL/token, timeout), document parsing options (layout threshold profile, chart/image/seal recognition, header/footer/footnote control), dual OCR hotkey customization
- **Translate tab**: Enable selection translation, configure the `Shift+A` hotkey, optional minimal-overlay toggle hotkey, and clipboard fallback, choose direct machine-translation (including **Youdao Web**) or LLM providers (with one-click **local gateway discovery**), manage provider endpoints/models/credentials, toggle streaming display, minimal pure-text floating overlay, auto-hide on blur, offline ECDICT instant lookup, coding naming chips, and source preprocessing options
  - Select **Index-Translate (Bilibili)** in **Settings → Translate → Provider** to translate selected text and OCR results without an API key. This experimental preset uses `Index-Translate-35B-A3B` with streaming support and sends the text to Bilibili's public service.

Local OCR engines require model files. Use the **Manage Models...** button in Settings → OCR to download them in-app. See [docs/03_ocr_system/00_OCR_MODEL_DOWNLOAD.md](docs/03_ocr_system/00_OCR_MODEL_DOWNLOAD.md) for manual download instructions.

## Tech Stack

- **Language**: C++23 (`/std:c++latest`)
- **Framework**: Native Windows Win32 API
- **Key Dependencies**: ONNX Runtime (PP-OCRv6 & PP-DocLayout), llama.cpp (PaddleOCR-VL via HTTP), OpenCV (`imgproc` / `objdetect` for layout, QR detection, and visual auto-redact), Direct3D 11 / DXGI / WinRT WGC (Active HDR capture & tonemap), WinHTTP (cloud API & model download), miniz (ZIP extraction), WebView2 (Markdown preview), GDI+ (image rendering)
- **System Libraries**: user32, gdi32, gdiplus, dwmapi, shcore, shell32, ole32, oleaut32, oleacc, shlwapi, comctl32, comdlg32, advapi32, d3d11, dxgi, windowsapp, winhttp, ws2_32, uxtheme, windowscodecs

## Build

### Prerequisites

- Visual Studio 2022 (with vcvars64)
- Windows SDK

### Compile

```bash
# Using build.bat (recommended)
build.bat

# Build and create MSI + portable 7z packages
build.bat --package
```

The sole runnable development output is `build/run/x64-release/ZenCrop.exe`.
`runtime-manifest.json` in the same directory records both the executable and
external-asset hashes, including asset-only incremental builds.
`build.bat` stops only that repository runtime when necessary and rejects
unknown build/runtime files before installation or packaging.

## Project Structure

```
zencrop/
├── src/
│   ├── main.cpp              # Entry point, system tray, message loop, hotkey dispatch
│   ├── app.ico               # Application icon
│   ├── resources.rc          # Dialog templates & icon resource
│   ├── app.manifest          # DPI awareness & compatibility
│   ├── core/                 # Core utilities & settings
│   │   ├── AppDataPaths.h/cpp      # %LOCALAPPDATA% path resolution
│   │   ├── ClipboardUtils.h/cpp    # Clipboard (image/text) helpers
│   │   ├── HotkeyEdit.h/cpp        # Custom hotkey input control
│   │   ├── Settings.h/cpp          # Settings persistence (JSON)
│   │   ├── Sha256.h/cpp            # SHA-256 hashing
│   │   ├── StartupRegistration.h/cpp # Windows startup registration
│   │   └── Strings.h/cpp           # Localized strings
│   ├── detect/               # Smart detection module
│   │   ├── SmartDetector.h/cpp       # MSAA-based smart content detection
│   │   └── SmartDetectorThread.h/cpp # Background STA detector worker
│   ├── window/               # Window modes & HDR capture backend
│   │   ├── ReparentWindow.h/cpp  # Reparent mode window
│   │   ├── ThumbnailWindow.h/cpp # Thumbnail mode window
│   │   ├── ViewportWindow.h/cpp  # Viewport mode window (for modern apps)
│   │   ├── AlwaysOnTop.h/cpp     # Always On Top manager & border window
│   │   ├── WindowCapturePrivacy.h/cpp     # Capture exclusion helpers (WDA_EXCLUDEFROMCAPTURE)
│   │   └── DisplayHdrCaptureBackend.h/cpp # Active HDR WGC capture & tonemap stitching
│   ├── screenshot/           # Screenshot overlay, pin workbench & annotation
│   │   ├── OverlayWindow.h/cpp            # Capture & screenshot selection overlay
│   │   ├── ScreenshotSession.h/cpp        # Screenshot session & delayed/direct capture lifecycle
│   │   ├── ScreenshotSession.Recording.cpp # Screen-recording session, controls & output handoff
│   │   ├── RecordingCanvas.h/cpp          # Live annotations and mouse-effect preview
│   │   ├── ScreenshotShortcutHints.h/cpp  # 4-corner auto-yielding shortcut hint panel model
│   │   ├── PinnedImageWindow.h/cpp        # Pinned image workbench window
│   │   ├── PinnedImageState.h/cpp         # Pin zoom/opacity/transform/edge-collapse state math
│   │   ├── PinnedImageMenu.h/cpp          # Pin context menu & clipboard/async image loader
│   │   ├── PinnedAnnotationToolbarWindow.h/cpp # Floating Owned toolbar for editing pins
│   │   ├── AnnotationEditController.h/cpp # Reusable vector annotation edit controller
│   │   ├── InPlaceOcrOverlay.h/cpp        # In-place OCR word/line selection & quick translation
│   │   ├── annotation/                    # Annotation data model, undo/redo history
│   │   ├── editor/                        # Toolbar model, color palette, command system
│   │   ├── longshot/                      # Long screenshot: auto-scroll, stitching, export
│   │   ├── overlay/                       # Screenshot overlay rendering, guides & interaction
│   │   └── render/                        # Annotation geometry/content renderers
│   ├── ocr/                  # OCR module
│   │   ├── OcrUtils.h/cpp            # OCR utility functions
│   │   ├── OcrTextGeometry.h/cpp     # Word/line text geometry & hit-testing
│   │   ├── AutoRedactDetector.h/cpp  # PII regex & visual avatar/bubble auto-redaction
│   │   ├── QrCodeDetector.h/cpp      # Background OpenCV QR code detection
│   │   ├── engine/                   # OCR engine implementations
│   │   │   ├── OcrEngine.h/cpp           # OCR engine factory & interface
│   │   │   ├── OcrEngine_Local.h/cpp     # Windows OCR engine (WinRT)
│   │   │   ├── OcrEngine_PPOCRv6_ONNX.h/cpp # PP-OCRv6 Local (ONNX Runtime)
│   │   │   ├── OcrEngine_PaddleOCR_Cloud.h/cpp # PaddleOCR Cloud API
│   │   │   ├── OcrEngine_PaddleOCR_Local.h/cpp # PaddleOCR-VL 1.6 Local (llama.cpp)
│   │   │   └── OcrEngine_PaddleOCR_Doc.h/cpp   # PaddleOCR Doc (layout + VLM)
│   │   ├── layout/                   # PP-DocLayout ONNX layout detection
│   │   ├── batch/                    # Batch OCR: PDF rendering, manifests, output writers
│   │   ├── document/                 # PaddleOCR Cloud document protocol & workflow
│   │   ├── model_download/           # Built-in model downloader (WinHTTP, resume, SHA-256)
│   │   ├── ui/                       # Settings, OCR & dashboard windows
│   │   │   ├── SettingsDialog.h/cpp      # Tabbed settings dialog
│   │   │   ├── OcrResultWindow.h/cpp     # Quick OCR review session
│   │   │   ├── OcrProgressWindow.h/cpp   # OCR progress window
│   │   │   ├── OcrCopyToastWindow.h/cpp  # Copy confirmation toast
│   │   │   ├── OcrModelDownloadDialog.h/cpp # Model download dialog
│   │   │   ├── OcrDashboardWindow.h/cpp   # OCR workbench & batch dashboard
│   │   │   ├── OcrMarkdownPreviewHost.h/cpp # WebView2 Markdown preview host
│   │   │   ├── dashboard/                # Dashboard: history, batch, PDF, preview logic
│   │   │   └── webview_assets/           # WebView2 static assets (KaTeX, Mermaid, Chart.js)
│   │   └── templates/                    # PP-OCRv6 recognition dictionary (built-in)
│   ├── selection/            # Selection acquisition & in-place replacement
│   │   ├── SelectionTextAcquirer.h/cpp       # Browser DOM / UIA / clipboard acquisition
│   │   ├── SelectionTranslationController.h/cpp # Selection-to-translation orchestration
│   │   └── SelectionReplacementController.h/cpp # Clipboard-safe original text replacement
│   ├── translation/          # Selection translation, streaming & LLM/MT adapters
│   │   ├── TranslationCoordinator.h/cpp      # Translation pipeline & coordinator
│   │   ├── TranslationEngineFactory.h/cpp    # Provider/engine factory
│   │   ├── TranslationSseParser.h/cpp        # SSE / NDJSON / Gemini streaming parser
│   │   ├── MinimalTranslationOverlayWindow.h/cpp # Zero-focus minimal pure-text floating overlay
│   │   ├── OfflineDictionaryStore.h/cpp      # Bundled MIT ECDICT instant lookup store
│   │   ├── TranslationSourcePreprocessor.h/cpp # Line-break, identifier & markup cleaner
│   │   ├── TranslationNamingFormatter.h/cpp  # Coding identifier naming-style chips
│   │   ├── TranslationSpeechPlayer.h/cpp     # Local Windows SAPI TTS playback
│   │   ├── LocalGatewayDiscovery.h/cpp       # Local Ollama / LM Studio / vLLM discovery
│   │   └── TranslationSettingsPage.h/cpp     # Translate & provider/prompt settings UI
│   ├── net/                  # Network module
│   │   ├── Network.h/cpp             # WinHTTP wrapper
│   │   ├── TcpHelper.h/cpp           # TCP helper (port allocation)
│   │   ├── LlamaServerManager.h/cpp  # llama.cpp server lifecycle manager
│   │   ├── WinHttpFileDownloader.h/cpp # Resumable file downloader
│   │   └── MiniHttpServer.h/cpp      # HTTP image server (preview cache)
│   └── image/                # Bitmap codec
│       └── BitmapCodec.h/cpp         # PNG/JPEG/BMP encoding/decoding
├── assets/
│   └── dict/                 # Offline MIT ECDICT dictionary subset (`ecdict.csv.gz` + `LICENSE.txt`)
├── third_party/
│   └── miniz/                # miniz single-file ZIP library (model extraction)
├── build.bat             # MSVC build script
├── CMakeLists.txt        # CMake configuration
├── AGENTS.md             # AI development guide
├── README.md
└── doc/
    ├── CHANGELOG.md                   # Detailed changelog
    ├── README_zh.md                   # Chinese documentation
    ├── thumbnail_scaling_hiding_technology_en.md # Thumbnail tech deep dive (EN)
    ├── thumbnail_scaling_hiding_technology_zh.md # Thumbnail tech deep dive (CN)
    ├── viewport_technology_report.md  # Viewport mode tech report (CN)
    ├── viewport_technology_report_en.md # Viewport mode tech report (EN)
    ├── WinUI3_Reparenting_Fix.md     # WinUI 3 reparenting report (EN)
    └── WinUI3_Reparenting_Fix_zh.md  # WinUI 3 reparenting report (CN)
```

## ☕ Buy Me a Coffee

If this project is helpful to you, please consider supporting it. Your support is the driving force for my continuous updates ❤️

<table>
<tr>
<td align="center" width="33%">
<img src="assets/wechat.png" width="250" alt="WeChat Pay"><br>
<b>WeChat Pay</b>
</td>
<td align="center" width="33%">
<img src="assets/alipay.jpg" width="250" alt="Alipay"><br>
<b>Alipay</b>
</td>
<td align="center" width="33%">
<a href="https://buymeacoffee.com/relakkes" target="_blank">
<img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" width="250" alt="Buy Me a Coffee">
</a><br>
<b>Buy Me a Coffee</b>
</td>
</tr>
</table>

---

## License

MIT License
