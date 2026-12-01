#include "screenshot/RecordingCanvas.h"
#include "screenshot/ScreenshotAnnotationHelpers.h"
#include "screenshot/ScreenshotUtils.h"
#include "screenshot/annotation/AnnotationMigration.h"
#include "window/WindowCapturePrivacy.h"

#include <algorithm>
#include <gdiplus.h>
#include <imm.h>
#include <windowsx.h>

namespace {
constexpr wchar_t kCanvasClass[] = L"ZenCrop.RecordingCanvas";
constexpr UINT kPreviewChanged = WM_USER + 3;
constexpr UINT kSnapshotChanged = WM_USER + 5;
constexpr DWORD kTransparentMatte = 0x00010203u;
}

RecordingCanvas::RecordingCanvas() = default;

RecordingCanvas::~RecordingCanvas() {
    if (mousePreviewWindow_) DestroyWindow(mousePreviewWindow_);
    if (window_) {
        SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
        DestroyWindow(window_);
    }
}

bool RecordingCanvas::Open(RECT region, HWND toolbar, HWND outline, std::function<void(bool)> onComposition,
    std::function<void()> onExitDrawing) {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW cls{};
    cls.style = CS_DBLCLKS;
    cls.hInstance = instance;
    cls.lpfnWndProc = WindowProc;
    cls.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    cls.lpszClassName = kCanvasClass;
    if (!RegisterClassW(&cls) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;
    toolbar_ = toolbar;
    outline_ = outline;
    onComposition_ = std::move(onComposition);
    onExitDrawing_ = std::move(onExitDrawing);
    bounds_ = region;
    const int width = region.right - region.left;
    const int height = region.bottom - region.top;
    window_ = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kCanvasClass, nullptr, WS_POPUP, region.left, region.top, width, height, nullptr, nullptr, instance, this);
    if (!RequireWindowCaptureExclusion(window_)) return false;
    mousePreviewWindow_ = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE,
        kCanvasClass, nullptr, WS_POPUP, region.left, region.top, 1, 1, nullptr, nullptr, instance, nullptr);
    if (!RequireWindowCaptureExclusion(mousePreviewWindow_)) return false;
    editor_.InitializeBlank({0, 0, width, height}, GetDpiForWindow(window_));
    AnnotationEditHostCallbacks callbacks;
    callbacks.getHostHwnd = [this] { return window_; };
    callbacks.invalidateCanvas = [this] { QueuePublish(); };
    callbacks.onStateChanged = [this] { QueuePublish(); };
    callbacks.updateImePosition = [this] { UpdateIme(); };
    callbacks.onRequestExitEdit = [this] { ExitDrawing(); };
    editor_.SetCallbacks(std::move(callbacks));
    return true;
}

void RecordingCanvas::Load(PinnedAnnotationSessionPayload&& payload) {
    editor_.LoadFromPayload(std::move(payload), {0, 0, bounds_.right - bounds_.left, bounds_.bottom - bounds_.top},
        GetDpiForWindow(window_));
    Publish();
}

bool RecordingCanvas::Reposition(RECT region, bool moveWithRegion) {
    if (EqualRect(&bounds_, &region)) return true;
    if (!SetWindowPos(window_, nullptr, region.left, region.top, region.right - region.left, region.bottom - region.top,
            SWP_NOACTIVATE | SWP_NOZORDER)) return false;
    if (moveWithRegion) {
        bounds_ = region;
        return true;
    }
    EndPointer();
    editor_.CommitAllActiveEdits();
    const POINT offset{bounds_.left - region.left, bounds_.top - region.top};
    editor_.Document().forEach([offset](ScreenshotAnnotationItem& item) { TranslateAnnotationItem(item, offset); });
    editor_.History().translateAll(offset);
    bounds_ = region;
    previewFrame_.store(nullptr);
    editor_.SetCanvasBounds({0, 0, region.right - region.left, region.bottom - region.top},
        GetDpiForWindow(window_), {-offset.x, -offset.y});
    Publish();
    return true;
}

void RecordingCanvas::RefreshPreparedDesktop() {
    previewFrame_.store(nullptr);
    InvalidateRect(window_, nullptr, FALSE);
}

void RecordingCanvas::SetPreparing(bool preparing) {
    if (preparing_ == preparing) return;
    preparing_ = preparing;
    if (preparing_) RefreshPreparedDesktop();
}

void RecordingCanvas::SetDrawing(bool drawing) {
    if (drawing == drawing_) return;
    if (!drawing) FinishEdit();
    drawing_ = drawing;
    const auto flags = GetWindowLongPtrW(window_, GWL_EXSTYLE);
    constexpr LONG_PTR passThrough = WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
    SetWindowLongPtrW(window_, GWL_EXSTYLE, drawing ? flags & ~passThrough : flags | passThrough);
    if (drawing) {
        constexpr UINT place = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        SetWindowPos(window_, HWND_TOPMOST, 0, 0, 0, 0, place);
        if (IsWindowVisible(mousePreviewWindow_)) SetWindowPos(mousePreviewWindow_, HWND_TOPMOST, 0, 0, 0, 0, place);
        SetWindowPos(outline_, HWND_TOPMOST, 0, 0, 0, 0, place);
        SetWindowPos(toolbar_, HWND_TOPMOST, 0, 0, 0, 0, place);
    } else if (GetFocus() == window_) {
        SetFocus(nullptr);
    }
    Refresh();
}

void RecordingCanvas::ExitDrawing() {
    if (!drawing_) return;
    SetDrawing(false);
    if (onExitDrawing_) onExitDrawing_();
}

void RecordingCanvas::EndPointer() {
    if (!captured_) return;
    captured_ = false;
    editor_.HandleLButtonUp(pointer_);
    if (GetCapture() == window_) ReleaseCapture();
}

void RecordingCanvas::FinishEdit() {
    EndPointer();
    if (imeActive_) {
        if (const HIMC context = ImmGetContext(window_)) {
            ImmNotifyIME(context, NI_COMPOSITIONSTR, CPS_COMPLETE, 0);
            ImmReleaseContext(window_, context);
        }
        SetImeActive(false);
    }
    editor_.CommitAllActiveEdits();
    if (snapshotDirty_) Publish();
}

void RecordingCanvas::SelectTool(ScreenshotToolbarCommand command, POINT anchor) {
    EndPointer();
    if (command == ScreenshotToolbarCommand::Confirm) editor_.ExitToolbarEditSession();
    else editor_.ApplyToolbarCommand(command, toolbar_, anchor);
    QueuePublish();
}

void RecordingCanvas::SetMousePreviewEnabled(bool enabled) {
    if (enabled == mousePreviewEnabled_) return;
    mousePreviewEnabled_ = enabled;
    if (!enabled) {
        ShowWindow(mousePreviewWindow_, SW_HIDE);
        if (mousePreviewSurface_) mousePreviewSurface_->Reset();
    }
}

void RecordingCanvas::ShowMousePreview(const zencrop::capture::ScreenRecordingEffectLayer& layer) {
    if (!mousePreviewEnabled_) return;
    if (layer.pixels.empty()) {
        if (IsWindowVisible(mousePreviewWindow_)) ShowWindow(mousePreviewWindow_, SW_HIDE);
        return;
    }
    const POINT position{bounds_.left + layer.bounds.left, bounds_.top + layer.bounds.top};
    const SIZE size{layer.bounds.right - layer.bounds.left, layer.bounds.bottom - layer.bounds.top};
    if (!mousePreviewSurface_) mousePreviewSurface_ = std::make_unique<ScreenshotLayeredPreviewSurface>();
    if (!mousePreviewSurface_->Present(mousePreviewWindow_, position, size, layer.pixels)) {
        ShowWindow(mousePreviewWindow_, SW_HIDE);
        return;
    }
    if (!IsWindowVisible(mousePreviewWindow_)) {
        ShowWindow(mousePreviewWindow_, SW_SHOWNOACTIVATE);
        constexpr UINT place = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
        SetWindowPos(mousePreviewWindow_, HWND_TOPMOST, 0, 0, 0, 0, place);
        SetWindowPos(toolbar_, HWND_TOPMOST, 0, 0, 0, 0, place);
    }
}

void RecordingCanvas::QueuePublish() {
    if (snapshotDirty_) return;
    snapshotDirty_ = true;
    if (!PostMessageW(window_, kSnapshotChanged, 0, 0)) Publish();
}

void RecordingCanvas::Publish() {
    snapshotDirty_ = false;
    const auto snapshot = std::make_shared<const AnnotationRenderSnapshot>(editor_.CaptureRenderSnapshot());
    snapshot_.store(snapshot->HasContent() ? snapshot : nullptr);
    if (IsWindowVisible(window_)) InvalidateRect(window_, nullptr, FALSE);
    else if (snapshot->HasContent()) Refresh();
}

RecordingCanvas::Composite RecordingCanvas::CompositeFrame(std::span<const DWORD> clean, std::vector<DWORD>& output,
    UINT width, UINT height, bool fresh) {
    const auto snapshot = snapshot_.load();
    if (!snapshot) {
        lastComposited_.reset();
        return Composite::Clean;
    }
    if (!fresh && snapshot == lastComposited_) return Composite::Unchanged;
    if (snapshot->NeedsDesktop()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - lastPreview_ >= std::chrono::milliseconds(100)) {
            auto preview = std::make_shared<PreviewFrame>();
            preview->width = width;
            preview->height = height;
            preview->pixels.assign(clean.begin(), clean.end());
            previewFrame_.store(std::move(preview));
            lastPreview_ = now;
            PostMessageW(window_, kPreviewChanged, 0, 0);
        }
    }
    output.resize(clean.size());
    if (!snapshot->Render(output.data(), width, height, clean.data())) return Composite::Failed;
    lastComposited_ = snapshot;
    return Composite::Changed;
}

void RecordingCanvas::Refresh() {
    const int width = bounds_.right - bounds_.left;
    const int height = bounds_.bottom - bounds_.top;
    if (!drawing_ && !snapshot_.load()) {
        ShowWindow(window_, SW_HIDE);
        return;
    }
    transparent_.resize(static_cast<size_t>(width) * height, kTransparentMatte);
    ScreenshotWithTopDownArgbDibSurface(width, height, [&](HDC dc, DWORD* pixels) {
        const auto snapshot = snapshot_.load();
        const bool needsDesktop = snapshot && snapshot->NeedsDesktop();
        auto preview = needsDesktop ? previewFrame_.load() : nullptr;
        if (needsDesktop && !preview && preparing_) {
            // Omit the layered annotation and mouse windows from the preparation snapshot.
            if (Screenshot::CopyUnlayeredDesktop(dc, bounds_)) {
                auto captured = std::make_shared<PreviewFrame>();
                captured->width = width;
                captured->height = height;
                captured->pixels.assign(pixels, pixels + transparent_.size());
                preview = std::move(captured);
                previewFrame_.store(preview);
            }
        }
        const bool ready = preview && preview->width == static_cast<UINT>(width) && preview->height == static_cast<UINT>(height);
        const auto* base = ready ? preview->pixels.data() : transparent_.data();
        if (!editor_.RenderComposite(pixels, width, height, base, drawing_, GetDpiForWindow(window_), pointer_)) {
            return false;
        }
        if (ready) {
            for (size_t index = 0; index < transparent_.size(); ++index) {
                pixels[index] = ((pixels[index] ^ base[index]) & 0xffffffu) ? pixels[index] | 0xff000000u : 0;
            }
        } else {
            for (size_t index = 0; index < transparent_.size(); ++index) {
                if ((pixels[index] & 0xffffffu) == kTransparentMatte) pixels[index] = 0;
            }
        }
        if (drawing_) {
            // Empty pixels must participate in layered-window hit testing during annotation.
            std::replace(pixels, pixels + transparent_.size(), DWORD{0}, DWORD{0x01000000});
        }
        POINT position{bounds_.left, bounds_.top};
        POINT origin{};
        SIZE size{width, height};
        BLENDFUNCTION blend{AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
        if (!UpdateLayeredWindow(window_, nullptr, &position, &size, dc, &origin, 0, &blend, ULW_ALPHA)) return false;
        if (!IsWindowVisible(window_)) {
            ShowWindow(window_, SW_SHOWNOACTIVATE);
            constexpr UINT place = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
            if (IsWindowVisible(mousePreviewWindow_)) SetWindowPos(mousePreviewWindow_, HWND_TOPMOST, 0, 0, 0, 0, place);
            SetWindowPos(outline_, HWND_TOPMOST, 0, 0, 0, 0, place);
            SetWindowPos(toolbar_, HWND_TOPMOST, 0, 0, 0, 0, place);
        }
        return true;
    });
}

void RecordingCanvas::UpdateIme() {
    if (!editor_.IsEditingText()) return;
    const HIMC context = ImmGetContext(window_);
    if (!context) return;
    const RECT caret = editor_.TextCaretCanvasRect();
    COMPOSITIONFORM composition{CFS_POINT, {caret.left, caret.top}, {}};
    ImmSetCompositionWindow(context, &composition);
    CANDIDATEFORM candidate{0, CFS_EXCLUDE, {caret.left, caret.bottom}, caret};
    ImmSetCandidateWindow(context, &candidate);
    ImmReleaseContext(window_, context);
}

void RecordingCanvas::SetImeActive(bool active) {
    if (imeActive_ == active) return;
    imeActive_ = active;
    if (onComposition_) onComposition_(active);
}

LRESULT CALLBACK RecordingCanvas::WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* self = reinterpret_cast<RecordingCanvas*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->Dispatch(hwnd, msg, wParam, lParam) : DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT RecordingCanvas::Dispatch(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    switch (msg) {
    case kSnapshotChanged:
        if (snapshotDirty_) Publish();
        return 0;
    case kPreviewChanged:
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        BeginPaint(hwnd, &paint);
        EndPaint(hwnd, &paint);
        Refresh();
        return 0;
    }
    case WM_MOUSEACTIVATE:
        return drawing_ ? MA_ACTIVATE : MA_NOACTIVATE;
    case WM_NCHITTEST:
        return drawing_ ? HTCLIENT : HTTRANSPARENT;
    case WM_LBUTTONDOWN: {
        if (!drawing_) return 0;
        SetFocus(hwnd);
        pointer_ = point;
        bool consumed = false;
        if (editor_.HandleLButtonDown(point, GetKeyState(VK_SHIFT) < 0, &consumed) && consumed) {
            captured_ = true;
            SetCapture(hwnd);
        }
        return 0;
    }
    case WM_MOUSEMOVE:
        if (!drawing_) return 0;
        pointer_ = point;
        editor_.HandleMouseMove(point);
        return 0;
    case WM_LBUTTONUP:
        pointer_ = point;
        EndPointer();
        return 0;
    case WM_LBUTTONDBLCLK:
        if (drawing_) editor_.HandleLButtonDblClk(point);
        return 0;
    case WM_RBUTTONUP:
        if (drawing_) editor_.HandleRButtonUp(point);
        return 0;
    case WM_CANCELMODE:
    case WM_CAPTURECHANGED:
        EndPointer();
        return 0;
    case WM_KILLFOCUS:
        FinishEdit();
        break;
    case WM_KEYDOWN:
        if (!drawing_) break;
        if (editor_.HandleKeyDown(wParam, GetKeyState(VK_CONTROL) < 0, GetKeyState(VK_SHIFT) < 0,
                GetKeyState(VK_MENU) < 0)) return 0;
        if (wParam == VK_ESCAPE) {
            ExitDrawing();
            return 0;
        }
        break;
    case WM_UNICHAR:
        if (wParam == UNICODE_NOCHAR) return TRUE;
        [[fallthrough]];
    case WM_CHAR:
        if (drawing_ && editor_.HandleChar(wParam)) return 0;
        break;
    case WM_IME_STARTCOMPOSITION:
        if (editor_.IsEditingText()) SetImeActive(true);
        [[fallthrough]];
    case WM_IME_COMPOSITION:
        UpdateIme();
        break;
    case WM_IME_ENDCOMPOSITION:
        SetImeActive(false);
        break;
    case WM_SETCURSOR:
        SetCursor(LoadCursorW(nullptr, editor_.ResolveCursorForPoint(pointer_)));
        return TRUE;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
