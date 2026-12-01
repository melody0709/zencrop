#include "ScreenshotSession.h"
#include "core/AppMessages.h"
#include "core/GdiHandles.h"
#include "core/Language.h"
#include "screenshot/PinnedAnnotationToolbarWindow.h"
#include "screenshot/RecordingCanvas.h"
#include "screenshot/RecordingMouseEffects.h"
#include "screenshot/editor/ScreenshotCommandKind.h"
#include "screenshot/editor/ScreenshotToolbarCommandGroups.h"
#include "window/ScreenRecording.h"
#include "window/WindowCapturePrivacy.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <shlobj.h>
#include <utility>
#include <windowsx.h>

namespace {

constexpr wchar_t kOutlineClass[] = L"ZenCrop.RecordingOutline";
constexpr UINT_PTR kRefreshTimer = 1;
constexpr UINT_PTR kEffectsPreviewTimer = 2;
constexpr UINT_PTR kOutlineDragTimer = 3;
constexpr UINT kRecordingStarted = WM_USER + 1;
using Tool = ScreenshotToolbarCommand;
using Format = zencrop::capture::ScreenRecordingFormat;
using Codec = zencrop::capture::ScreenRecordingCodec;

const wchar_t* RecordingTitle() {
    return S::IsChinese() ? L"\u5f55\u5236\u5c4f\u5e55" : L"Screen recording";
}

const wchar_t* OutputTooSmallMessage() {
    return S::IsChinese() ? L"\u5f53\u524d\u5206\u8fa8\u7387\u4e0b\u8f93\u51fa\u5c0f\u4e8e 16 \u00d7 16 \u50cf\u7d20\u3002\u8bf7\u6269\u5927\u9009\u533a\u6216\u63d0\u9ad8\u5206\u8fa8\u7387\u3002"
        : L"The output would be smaller than 16 x 16 pixels. Enlarge the region or raise the resolution limit.";
}

std::filesystem::path RecordingDirectory(const ScreenshotSettings& settings) {
    if (!settings.recordingDirectory.empty()) return settings.recordingDirectory;
    PWSTR videos = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Videos, KF_FLAG_DONT_VERIFY, nullptr, &videos))) return {};
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(videos, CoTaskMemFree);
    return std::filesystem::path(owned.get()) / L"ZenCrop";
}

constexpr LPARAM ResizeHit(RECT rect, POINT pt, LONG edge) {
    const bool left = pt.x < rect.left + edge, right = pt.x >= rect.right - edge;
    const bool top = pt.y < rect.top + edge, bottom = pt.y >= rect.bottom - edge;
    if (top) return left ? HTTOPLEFT : right ? HTTOPRIGHT : HTTOP;
    if (bottom) return left ? HTBOTTOMLEFT : right ? HTBOTTOMRIGHT : HTBOTTOM;
    return left ? HTLEFT : right ? HTRIGHT : HTTRANSPARENT;
}

static_assert(ResizeHit({-500, 0, -100, 300}, {-102, 1}, 6) == HTTOPRIGHT);
static_assert(ResizeHit({0, 0, 300, 300}, {150, 295}, 6) == HTBOTTOM);

struct OutlineRects {
    RECT outside;
    RECT opening;
};

constexpr OutlineRects RecordingOutlineRects(RECT selection, RECT monitor, LONG edge) {
    const LONG margin = edge + 1;
    const auto left = selection.left - monitor.left >= margin;
    const auto top = selection.top - monitor.top >= margin;
    const auto right = monitor.right - selection.right >= margin;
    const auto bottom = monitor.bottom - selection.bottom >= margin;
    return {
        {selection.left - (left ? margin : 0), selection.top - (top ? margin : 0),
            selection.right + (right ? margin : 0), selection.bottom + (bottom ? margin : 0)},
        {selection.left + (left ? -1 : edge), selection.top + (top ? -1 : edge),
            selection.right + (right ? 1 : -edge), selection.bottom + (bottom ? 1 : -edge)}
    };
}

static_assert(RecordingOutlineRects({-500, 20, -100, 300}, {-600, 0, 0, 400}, 6).opening.left == -501);
static_assert(RecordingOutlineRects({0, 0, 640, 480}, {0, 0, 640, 480}, 3).opening.right == 637);

} // namespace

struct ScreenshotSession::RecordingJob {
    enum class Preparation { Ready, ControlsUnavailable, PlacementFailed };
    RecordingJob(ScreenshotSession& host, RECT selection) : host(host), selection(selection) {}
    ~RecordingJob() {
        worker.request_stop();
        if (worker.joinable()) worker.join();
        UpdateMouseRegistration(false);
        if (outline) DestroyWindow(outline);
    }

    static LRESULT CALLBACK WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    Preparation Create();
    bool Place();
    void Refresh(bool force = false);
    void OnToolbarCommand(Tool command, POINT anchor);
    void UpdateMouseRegistration(bool enable);
    void ReadMouseInput(HRAWINPUT input, POINT cursorScreen, DWORD messageTime);
    void UpdateMousePreview(RecordingState state);
    void PreviewMouse();
    void ResizeOutline(UINT msg);
    void ShowStartError(const wchar_t* message);

    ScreenshotSession& host;
    RECT selection;
    HWND outline = nullptr;
    RecordingCanvas canvas;
    RecordingToolbarControls toolbarControls;
    std::unique_ptr<PinnedAnnotationToolbarWindow> toolbar;
    RecordingMouseEffects mouse;
    RecordingMouseEffectLayer previewLayer;
    DWORD trailPreset = kRecordingEffectColors[0];
    DWORD ripplePreset = kRecordingEffectColors[1];
    bool rawInputRegistered = false;
    bool notifyOnSave = true;
    bool resizing = false;
    bool moving = false;
    bool previewTimer = false;
    LONG edge = 0;
    POINT resizeStart{};
    RECT resizeBase{};
    bool resizeLeft = false;
    bool resizeTop = false;
    bool resizeHorizontal = false;
    bool resizeVertical = false;
    RecordingState shown = RecordingState::Idle;
    Tool shownTool = Tool::Confirm;
    Tool shownGroup = Tool::Confirm;
    Tool shownTertiary = Tool::Confirm;
    bool shownUndo = false;
    bool shownRedo = false;
    std::vector<DWORD> annotationPixels;
    zencrop::capture::ScreenRecordingControl control;
    zencrop::capture::ScreenRecordingResult result;
    std::atomic_bool done{false};
    std::jthread worker;
};

void ScreenshotSession::RecordingJob::ShowStartError(const wchar_t* message) {
    host.SetRecordingTrayMenuOpen(true);
    MessageBoxW(toolbar->GetHwnd(), message, RecordingTitle(), MB_OK | MB_ICONWARNING);
    if (host.m_recording.get() == this) host.SetRecordingTrayMenuOpen(false);
}

LRESULT CALLBACK ScreenshotSession::RecordingJob::WindowProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_NCCREATE) {
        const auto* create = reinterpret_cast<const CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(create->lpCreateParams));
    }
    auto* job = reinterpret_cast<RecordingJob*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!job) return DefWindowProcW(hwnd, msg, wParam, lParam);
    switch (msg) {
    case WM_MOUSEACTIVATE:
        return MA_NOACTIVATE;
    case WM_PAINT: {
        PAINTSTRUCT paint{};
        if (const HDC dc = BeginPaint(hwnd, &paint)) {
            HBRUSH brush = GetSysColorBrush(COLOR_HIGHLIGHT);
            HIGHCONTRASTW contrast{sizeof(contrast)};
            if (SystemParametersInfoW(SPI_GETHIGHCONTRAST, sizeof(contrast), &contrast, 0) &&
                !(contrast.dwFlags & HCF_HIGHCONTRASTON)) {
                const auto state = job->host.GetRecordingState();
                const auto color = state == RecordingState::Recording ? RGB(245, 34, 45)
                    : state == RecordingState::Ready ? RGB(64, 150, 255) : RGB(250, 173, 20);
                SetDCBrushColor(dc, color);
                brush = static_cast<HBRUSH>(GetStockObject(DC_BRUSH));
            }
            FillRect(dc, &paint.rcPaint, brush);
        }
        EndPaint(hwnd, &paint);
        return 0;
    }
    case WM_NCHITTEST:
        return job->host.GetRecordingState() == RecordingState::Ready ?
            ResizeHit(job->selection, {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)}, job->edge) : HTTRANSPARENT;
    case WM_SETCURSOR: {
        const wchar_t* cursor = IDC_ARROW;
        switch (LOWORD(lParam)) {
        case HTLEFT: case HTRIGHT: cursor = IDC_SIZEWE; break;
        case HTTOP: case HTBOTTOM: cursor = IDC_SIZENS; break;
        case HTTOPLEFT: case HTBOTTOMRIGHT: cursor = IDC_SIZENWSE; break;
        case HTTOPRIGHT: case HTBOTTOMLEFT: cursor = IDC_SIZENESW; break;
        }
        if (job->moving || (cursor != IDC_ARROW && GetAsyncKeyState(VK_SHIFT) < 0)) cursor = IDC_SIZEALL;
        SetCursor(LoadCursorW(nullptr, cursor));
        return TRUE;
    }
    case WM_NCLBUTTONDOWN:
    case WM_LBUTTONDOWN:
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP:
    case WM_CANCELMODE:
        job->ResizeOutline(msg);
        return 0;
    case WM_TIMER:
        if (wParam == kEffectsPreviewTimer) job->PreviewMouse();
        else if (wParam == kOutlineDragTimer) {
            const int primaryButton = GetSystemMetrics(SM_SWAPBUTTON) ? VK_RBUTTON : VK_LBUTTON;
            job->ResizeOutline(GetAsyncKeyState(primaryButton) < 0 ? WM_MOUSEMOVE : WM_LBUTTONUP);
        }
        else job->Refresh();
        return 0;
    case kRecordingStarted:
        job->Refresh();
        return 0;
    case WM_DPICHANGED:
    case WM_DISPLAYCHANGE:
        if (job->outline && !job->Place()) job->host.RequestStopRecording();
        return 0;
    case WM_APP_LANGUAGE_CHANGED:
        job->Refresh(true);
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void ScreenshotSession::RecordingJob::OnToolbarCommand(Tool command, POINT anchor) {
    const auto keepAlive = host.m_recording;
    auto& editor = canvas.Editor();
    auto& state = editor.State();
    using enum ScreenshotToolbarCommand;
    const auto select = static_cast<unsigned>(command);
    const auto inRange = [select](Tool first, size_t count) {
        return select - static_cast<unsigned>(first) < count;
    };
    if ((host.GetRecordingState() == RecordingState::Saving &&
        !(command == RecordingStop && control.exportingAv1.load())) || command == ConfigConsume) return;
    switch (command) {
    case RecordingFormat:
    case RecordingTools:
    case RecordingTrailOptions:
    case RecordingRippleOptions:
    case RecordingOptions:
        ScreenshotEditorToggleToolGroupPanel(state, command);
        break;
    case RecordingMp4:
    case RecordingGif:
    case RecordingApng:
    case RecordingWebP:
        if (host.GetRecordingState() == RecordingState::Ready) {
            const auto choice = std::ranges::find(kRecordingFormats, command, &RecordingFormatChoice::command);
            if (choice != std::end(kRecordingFormats)) toolbarControls.format = choice->format;
        }
        ScreenshotEditorCloseAllToolbarPanels(state);
        break;
    case RecordingPrimary:
        ScreenshotEditorCloseAllToolbarPanels(state);
        host.BeginRecording();
        break;
    case RecordingPause:
        ScreenshotEditorCloseAllToolbarPanels(state);
        host.ToggleRecordingPause();
        break;
    case RecordingFolder:
    case RecordingSettings:
        if (host.GetRecordingState() == RecordingState::Ready && !control.SurfaceSuspended()) {
            ScreenshotEditorCloseAllToolbarPanels(state);
            Refresh(true);
            host.SetRecordingTrayMenuOpen(true);
            const HWND owner = toolbar->GetHwnd();
            if (command == RecordingSettings) {
                SendMessageW(GetAppMainHwnd(), WM_APP_RECORDING_SETTINGS,
                    reinterpret_cast<WPARAM>(owner), reinterpret_cast<LPARAM>(outline));
            } else {
                const auto directory = RecordingDirectory(LoadScreenshotSettings());
                SendMessageW(GetAppMainHwnd(), WM_APP_RECORDING_FOLDER,
                    reinterpret_cast<WPARAM>(owner), reinterpret_cast<LPARAM>(directory.c_str()));
            }
            if (host.m_recording == keepAlive) host.SetRecordingTrayMenuOpen(false);
        }
        break;
    case RecordingStop:
        host.RequestStopRecording();
        break;
    case RecordingDrawing:
        canvas.SetDrawing(!canvas.IsDrawing());
        ScreenshotEditorCloseAllToolbarPanels(state);
        break;
    case RecordingSystemAudio:
    case RecordingMicrophone:
        if (host.GetRecordingState() == RecordingState::Ready && toolbarControls.format == Format::Mp4) {
            auto& source = command == RecordingSystemAudio ? toolbarControls.systemAudio : toolbarControls.microphone;
            source = !source;
        }
        ScreenshotEditorCloseAllToolbarPanels(state);
        break;
    case RecordingCursor:
        control.includeCursor.store(!control.includeCursor.load());
        break;
    case RecordingTrail:
        mouse.trailColor.store(mouse.trailColor.load() ? 0 : trailPreset);
        mouse.Clear();
        break;
    case RecordingRipple:
        mouse.clickColor.store(mouse.clickColor.load() ? 0 : ripplePreset);
        mouse.Clear();
        break;
    case RecordingHighlight:
        mouse.highlight.store(!mouse.highlight.load());
        break;
    default:
        if (ScreenshotToolbarOpensConfigDropdown(command)) {
            ScreenshotEditorToggleTertiaryPanel(state, command);
            break;
        }
        if (inRange(RecordingTrailGreen, std::size(kRecordingEffectColors))) {
            trailPreset = kRecordingEffectColors[select - static_cast<unsigned>(RecordingTrailGreen)];
            mouse.trailColor.store(trailPreset);
        } else if (inRange(RecordingRippleGreen, std::size(kRecordingEffectColors))) {
            ripplePreset = kRecordingEffectColors[select - static_cast<unsigned>(RecordingRippleGreen)];
            mouse.clickColor.store(ripplePreset);
            mouse.Clear();
        } else if (inRange(RecordingTrailShort, std::size(kRecordingEffectDurations))) {
            mouse.trailDurationMs.store(kRecordingEffectDurations[select - static_cast<unsigned>(RecordingTrailShort)]);
        } else if (inRange(RecordingRippleShort, std::size(kRecordingEffectDurations))) {
            mouse.rippleDurationMs.store(kRecordingEffectDurations[select - static_cast<unsigned>(RecordingRippleShort)]);
        } else {
            const bool nativeDialog = command == ConfigWatermarkContent || command == ConfigOpenColorPalette;
            if (nativeDialog) host.SetRecordingTrayMenuOpen(true);
            if (ScreenshotIsDrawingToolCommand(command)) {
                        if (!canvas.IsDrawing() && ScreenshotEditorIsActiveTool(state, command)) editor.ExitToolbarEditSession();
                canvas.SetDrawing(true);
            }
            canvas.SelectTool(command, anchor);
            if (nativeDialog && host.m_recording == keepAlive) host.SetRecordingTrayMenuOpen(false);
            break;
        }
        ScreenshotEditorCloseAllToolbarPanels(state);
        break;
    }
    if (host.m_recording == keepAlive) Refresh(true);
}

void ScreenshotSession::RecordingJob::UpdateMouseRegistration(bool enable) {
    if (enable == rawInputRegistered) return;
    RAWINPUTDEVICE device{0x01, 0x02, static_cast<DWORD>(enable ? RIDEV_INPUTSINK : RIDEV_REMOVE), enable ? toolbar->GetHwnd() : nullptr};
    if (RegisterRawInputDevices(&device, 1, sizeof(device))) rawInputRegistered = enable;
}

void ScreenshotSession::RecordingJob::ReadMouseInput(HRAWINPUT input, POINT cursorScreen, DWORD messageTime) {
    if (!rawInputRegistered || !mouse.clickColor.load() || canvas.IsDrawing() ||
        !PtInRect(&selection, cursorScreen) || toolbar->Contains(cursorScreen)) return;
    const auto state = host.GetRecordingState();
    if (state != RecordingState::Ready && state != RecordingState::Recording) return;
    RAWINPUT event{};
    UINT size = sizeof(event);
    const UINT bytes = GetRawInputData(input, RID_INPUT, &event, &size, sizeof(event.header));
    if (bytes == UINT_MAX || bytes < offsetof(RAWINPUT, data) + sizeof(RAWMOUSE) ||
        event.header.dwType != RIM_TYPEMOUSE) return;
    constexpr USHORT down = RI_MOUSE_LEFT_BUTTON_DOWN | RI_MOUSE_RIGHT_BUTTON_DOWN | RI_MOUSE_MIDDLE_BUTTON_DOWN;
    if (event.data.mouse.usButtonFlags & down) {
        mouse.AddClick(cursorScreen, messageTime, state == RecordingState::Recording);
    }
}

void ScreenshotSession::RecordingJob::ResizeOutline(UINT msg) {
    if (msg == WM_CANCELMODE) {
        if (!resizing) return;
        if (moving) {
            canvas.Reposition(resizeBase, true);
            canvas.RefreshPreparedDesktop();
        }
        selection = resizeBase;
        resizing = moving = false;
        KillTimer(outline, kOutlineDragTimer);
        if (GetCapture() == outline) ReleaseCapture();
        Place();
        UpdateMousePreview(host.GetRecordingState());
        return;
    }
    POINT cursorScreen{};
    if (!GetCursorPos(&cursorScreen)) return;
    if ((msg == WM_NCLBUTTONDOWN || msg == WM_LBUTTONDOWN) && !resizing &&
        host.GetRecordingState() == RecordingState::Ready) {
        const auto side = ResizeHit(selection, cursorScreen, edge);
        if (side == HTTRANSPARENT) return;
        // A background window may stop receiving mouse messages when the pointer leaves the outline.
        if (!SetTimer(outline, kOutlineDragTimer, 16, nullptr)) return;
        resizeStart = cursorScreen;
        resizeBase = selection;
        resizeLeft = side == HTLEFT || side == HTTOPLEFT || side == HTBOTTOMLEFT;
        resizeTop = side == HTTOP || side == HTTOPLEFT || side == HTTOPRIGHT;
        resizeHorizontal = side != HTTOP && side != HTBOTTOM;
        resizeVertical = side != HTLEFT && side != HTRIGHT;
        // The non-activating outline may receive this press while another app owns keyboard focus.
        moving = GetAsyncKeyState(VK_SHIFT) < 0;
        resizing = true;
        if (moving) canvas.FinishEdit();
        SetCapture(outline);
        UpdateMousePreview(RecordingState::Ready);
    } else if (resizing && (msg == WM_MOUSEMOVE || msg == WM_LBUTTONUP)) {
        MONITORINFO info{sizeof(info)};
        const auto monitor = zencrop::capture::GetScreenRecordingMonitor(resizeBase);
        if (!monitor || !GetMonitorInfoW(monitor, &info)) return;
        RECT candidate = resizeBase;
        const LONG dx = cursorScreen.x - resizeStart.x;
        const LONG dy = cursorScreen.y - resizeStart.y;
        if (moving) {
            OffsetRect(&candidate,
                std::clamp(dx, info.rcMonitor.left - resizeBase.left, info.rcMonitor.right - resizeBase.right),
                std::clamp(dy, info.rcMonitor.top - resizeBase.top, info.rcMonitor.bottom - resizeBase.bottom));
        } else {
            if (resizeHorizontal) {
                if (resizeLeft) candidate.left = std::clamp(resizeBase.left + dx, info.rcMonitor.left, resizeBase.right - 16);
                else candidate.right = std::clamp(resizeBase.right + dx, resizeBase.left + 16, info.rcMonitor.right);
            }
            if (resizeVertical) {
                if (resizeTop) candidate.top = std::clamp(resizeBase.top + dy, info.rcMonitor.top, resizeBase.bottom - 16);
                else candidate.bottom = std::clamp(resizeBase.bottom + dy, resizeBase.top + 16, info.rcMonitor.bottom);
            }
        }
        if (!EqualRect(&candidate, &selection) && zencrop::capture::GetScreenRecordingMonitor(candidate)) {
            const RECT previous = selection;
            selection = candidate;
            if (!Place() || (moving && !canvas.Reposition(selection, true))) {
                selection = previous;
                Place();
            }
        }
        if (msg == WM_LBUTTONUP) {
            const bool moved = moving;
            resizing = moving = false;
            if (!Place() || !canvas.Reposition(selection, moved)) {
                selection = resizeBase;
                if (moved) canvas.Reposition(selection, true);
                Place();
            }
            if (moved) canvas.RefreshPreparedDesktop();
            KillTimer(outline, kOutlineDragTimer);
            if (GetCapture() == outline) ReleaseCapture();
            UpdateMousePreview(host.GetRecordingState());
        }
    }
}

void ScreenshotSession::RecordingJob::UpdateMousePreview(RecordingState state) {
    const bool enabled = (state == RecordingState::Ready || state == RecordingState::Recording) &&
        !resizing && !control.SurfaceSuspended();
    UpdateMouseRegistration(enabled && !canvas.IsDrawing() && mouse.clickColor.load() != 0);
    const bool show = enabled && (mouse.highlight.load() || mouse.trailColor.load() || mouse.clickColor.load());
    canvas.SetMousePreviewEnabled(show);
    if (!show && state != RecordingState::Saving) mouse.Clear();
    if (show == previewTimer) return;
    if (show) previewTimer = SetTimer(outline, kEffectsPreviewTimer, 16, nullptr) != 0;
    else {
        KillTimer(outline, kEffectsPreviewTimer);
        previewTimer = false;
        previewLayer = {};
    }
}

void ScreenshotSession::RecordingJob::PreviewMouse() {
    if (!previewTimer) return;
    const auto state = host.GetRecordingState();
    if (state != RecordingState::Ready && state != RecordingState::Recording) return;
    const auto now = static_cast<int64_t>(GetTickCount64()) * 10'000;
    POINT cursor{};
    mouse.Sample(selection, now, GetCursorPos(&cursor) ? std::optional{cursor} : std::nullopt);
    const float dpiScale = (std::max)(96u, GetDpiForWindow(outline)) / 96.0f;
    mouse.RenderPreview(previewLayer, selection.right - selection.left, selection.bottom - selection.top, dpiScale);
    canvas.ShowMousePreview(previewLayer);
}

ScreenshotSession::RecordingJob::Preparation ScreenshotSession::RecordingJob::Create() {
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = WindowProc;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.lpszClassName = kOutlineClass;
    if (!RegisterClassW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return Preparation::ControlsUnavailable;
    }

    outline = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_TOPMOST | WS_EX_NOACTIVATE,
        kOutlineClass, nullptr, WS_POPUP,
        selection.left, selection.top, 1, 1, nullptr, nullptr, instance, this);
    if (!RequireWindowCaptureExclusion(outline)) return Preparation::ControlsUnavailable;

    auto& editor = canvas.Editor();
    PinnedAnnotationToolbarWindow::Callbacks callbacks;
    callbacks.onCommand = [this](Tool command, POINT anchor) { OnToolbarCommand(command, anchor); };
    callbacks.onSliderDrag = [&editor](Tool command, POINT pt, const RECT& track) {
        return editor.ApplySliderDrag(command, pt, track);
    };
    callbacks.onColorPickerDrag = [&editor](Tool command, POINT pt, const RECT& picker) {
        return editor.ApplyColorPickerDrag(command, pt, picker);
    };
    callbacks.onEndDrag = [&editor] { editor.EndSliderOrColorDrag(); };
    callbacks.onClose = [this] { host.RequestStopRecording(); };
    toolbarControls.selection = selection;
    toolbar = std::make_unique<PinnedAnnotationToolbarWindow>(
        nullptr, editor.State(), editor.Document(), editor.EditSession(), std::move(callbacks), &toolbarControls);
    if (!toolbar->IsValid()) return Preparation::ControlsUnavailable;
    SetWindowTextW(toolbar->GetHwnd(), RecordingTitle());
    if (!Place()) return Preparation::PlacementFailed;
    if (!canvas.Open(selection, toolbar->GetHwnd(), outline, [this](bool active) {
        host.SetRecordingTrayMenuOpen(active);
    }, [this] { Refresh(); }) || !SetTimer(outline, kRefreshTimer, 100, nullptr)) {
        return Preparation::ControlsUnavailable;
    }
    return toolbar->Show() ? Preparation::Ready : Preparation::PlacementFailed;
}

bool ScreenshotSession::RecordingJob::Place() {
    MONITORINFO info{sizeof(info)};
    const auto monitor = zencrop::capture::GetScreenRecordingMonitor(selection);
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return false;
    const UINT dpi = (std::max)(96u, GetDpiForWindow(outline));
    edge = (std::min)({static_cast<LONG>(MulDiv(3, dpi, 96)),
        (selection.right - selection.left - 1) / 2, (selection.bottom - selection.top - 1) / 2});
    const auto [outside, opening] = RecordingOutlineRects(selection, info.rcMonitor, edge);
    const int width = outside.right - outside.left;
    const int height = outside.bottom - outside.top;
    zencrop::ScopedHRGN ring(CreateRectRgn(0, 0, width, height));
    zencrop::ScopedHRGN inside(CreateRectRgn(opening.left - outside.left, opening.top - outside.top,
        opening.right - outside.left, opening.bottom - outside.top));
    if (!ring || !inside || CombineRgn(ring.get(), ring.get(), inside.get(), RGN_DIFF) == ERROR ||
        !SetWindowRgn(outline, ring.get(), TRUE)) return false;
    (void)ring.release();
    if (!SetWindowPos(outline, HWND_TOPMOST, outside.left, outside.top, width, height,
            SWP_NOACTIVATE)) return false;
    if (!resizing) {
        toolbarControls.selection = selection;
        toolbar->Refresh();
        SetWindowPos(toolbar->GetHwnd(), HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        mouse.SetToolbarRects(toolbar->Panels());
    }
    return true;
}

void ScreenshotSession::RecordingJob::Refresh(bool force) {
    const auto state = host.GetRecordingState();
    const auto elapsed = control.elapsedSeconds.load();
    const bool exportingAv1 = control.exportingAv1.load();
    const int exportPercent = exportingAv1 ? control.exportPercent.load() : -1;
    const auto& editor = canvas.Editor();
    const auto& style = editor.State();
    const auto tool = ScreenshotEditorActiveTool(style);
    const auto group = ScreenshotEditorOpenToolGroup(style);
    const auto tertiary = ScreenshotEditorOpenTertiary(style);
    const bool undo = editor.History().canUndo();
    const bool redo = editor.History().canRedo();
    if (!force && state == shown && elapsed == toolbarControls.elapsedSeconds &&
        exportingAv1 == toolbarControls.exportingAv1 && exportPercent == toolbarControls.exportPercent && shownTool == tool &&
        shownGroup == group && shownTertiary == tertiary && shownUndo == undo && shownRedo == redo &&
        toolbarControls.drawing == canvas.IsDrawing()) return;

    if (state != shown) InvalidateRect(outline, nullptr, FALSE);
    shown = state;
    shownTool = tool;
    shownGroup = group;
    shownTertiary = tertiary;
    shownUndo = undo;
    shownRedo = redo;
    toolbarControls.ready = state == RecordingState::Ready;
    toolbarControls.saving = state == RecordingState::Saving;
    toolbarControls.exportingAv1 = exportingAv1;
    toolbarControls.exportPercent = exportPercent;
    toolbarControls.starting = state == RecordingState::Starting;
    toolbarControls.paused = state == RecordingState::Paused;
    toolbarControls.drawing = canvas.IsDrawing();
    toolbarControls.cursor = control.includeCursor.load();
    toolbarControls.highlight = mouse.highlight.load();
    toolbarControls.trailColor = mouse.trailColor.load();
    toolbarControls.rippleColor = mouse.clickColor.load();
    toolbarControls.trailDurationMs = mouse.trailDurationMs.load();
    toolbarControls.rippleDurationMs = mouse.rippleDurationMs.load();
    toolbarControls.elapsedSeconds = elapsed;
    canvas.SetPreparing(state == RecordingState::Ready);
    UpdateMousePreview(state);
    toolbar->Refresh();
    mouse.SetToolbarRects(toolbar->Panels());
}

const wchar_t* ScreenshotSession::PrepareRecording(RECT captureRect, PinnedAnnotationSessionPayload& payload) {
    const bool zh = S::IsChinese();
    if (m_recording || m_longShot) {
        return zh ? L"\u5df2\u6709\u5c4f\u5e55\u6355\u83b7\u4f1a\u8bdd\u6b63\u5728\u8fd0\u884c\u3002" : L"A screen capture session is already running.";
    }
    if (!zencrop::capture::GetScreenRecordingMonitor(captureRect)) {
        return zh ? L"\u8bf7\u5728\u540c\u4e00\u5c4f\u5e55\u5185\u9009\u62e9\u81f3\u5c11 16 \u00d7 16 \u50cf\u7d20\u7684\u533a\u57df\u3002"
                  : L"Select a region of at least 16 x 16 pixels within one display.";
    }

    auto job = std::make_shared<RecordingJob>(*this, captureRect);
    const auto prepared = job->Create();
    if (prepared == RecordingJob::Preparation::ControlsUnavailable) {
        return zh ? L"\u65e0\u6cd5\u521b\u5efa\u5f55\u5236\u63a7\u4ef6\u6216\u9a8c\u8bc1\u6355\u83b7\u6392\u9664\u3002"
                  : L"Could not create the recording controls or verify capture exclusion.";
    }
    if (prepared == RecordingJob::Preparation::PlacementFailed) {
        return zh ? L"\u65e0\u6cd5\u653e\u7f6e\u5f55\u5236\u63a7\u4ef6\uff0c\u8bf7\u8c03\u6574\u5f55\u5236\u9009\u533a\u3002"
                  : L"Could not place the recording controls. Try a different recording region.";
    }
    job->canvas.Load(std::move(payload));
    job->control.composite = [job = job.get()](std::span<const DWORD> clean, std::span<const DWORD>& output,
                                   UINT width, UINT height, int64_t, bool fresh) {
        const auto result = job->canvas.CompositeFrame(clean, job->annotationPixels, width, height, fresh);
        if (result == RecordingCanvas::Composite::Changed) output = job->annotationPixels;
        return result;
    };
    job->control.needsComposite = [job = job.get()] { return job->canvas.HasAnnotations(); };
    job->control.outputEffects = [job = job.get()](RecordingMouseEffectLayer& layer, UINT width, UINT height) {
        job->mouse.RenderRecording(layer, width, height, job->selection, GetTickCount64());
    };
    job->control.onStarted = [outline = job->outline] { PostMessageW(outline, kRecordingStarted, 0, 0); };
    m_recording = std::move(job);
    m_recording->Refresh(true);
    if (m_recording->outline) ShowWindow(m_recording->outline, SW_SHOWNOACTIVATE);
    m_recording->mouse.SetToolbarRects(m_recording->toolbar->Panels());
    return nullptr;
}

void ScreenshotSession::BeginRecording() {
    if (GetRecordingState() != RecordingState::Ready) return;
    const auto recording = m_recording;
    if (recording->control.SurfaceSuspended()) return;
    const HWND main = GetAppMainHwnd();
    if (!main) return;
    if (recording->resizing) recording->ResizeOutline(WM_CANCELMODE);
    recording->canvas.FinishEdit();
    const auto format = recording->toolbarControls.format;
    const bool animation = format != Format::Mp4;

    try {
        const auto settings = LoadScreenshotSettings();
        const auto directory = RecordingDirectory(settings);
        const zencrop::capture::ScreenRecordingOutput output{
            format,
            static_cast<unsigned>(animation ? settings.recordingGifHeight : settings.recordingVideoHeight),
            static_cast<unsigned>(animation ? settings.recordingGifFps : settings.recordingVideoFps),
            static_cast<unsigned>(settings.recordingVideoQuality), settings.recordingGifLoop,
            static_cast<Codec>(settings.recordingVideoCodec)};
        if (!zencrop::capture::ScreenRecordingOutputFits(recording->selection, output.height)) {
            recording->ShowStartError(OutputTooSmallMessage());
            return;
        }
        SYSTEMTIME now{};
        GetLocalTime(&now);
        const auto filename = std::format(L"ZenCrop-{:04}{:02}{:02}-{:02}{:02}{:02}-{:03}.{}",
            now.wYear, now.wMonth, now.wDay, now.wHour, now.wMinute, now.wSecond, now.wMilliseconds,
            zencrop::capture::ScreenRecordingExtension(format));
        recording->control.audio = {!animation && recording->toolbarControls.systemAudio,
                                    !animation && recording->toolbarControls.microphone};
        recording->notifyOnSave = settings.recordingNotifyOnSave;
        recording->control.ResetClock();
        recording->mouse.Clear();
        recording->worker = std::jthread(
            [job = recording.get(), directory, filename, output, main](std::stop_token stop) {
                using Status = zencrop::capture::ScreenRecordingResult::Status;
                try {
                    std::error_code error;
                    if (directory.is_absolute()) std::filesystem::create_directories(directory, error);
                    if (!directory.is_absolute() || error) {
                        job->result = {Status::SaveFailed, error ? HRESULT_FROM_WIN32(error.value()) : E_INVALIDARG};
                    } else {
                        const auto destination = directory / filename;
                        job->result = zencrop::capture::RecordScreen(job->selection, destination.native(), output, job->control, stop);
                    }
                } catch (...) {
                    job->result = {Status::CaptureFailed, E_FAIL};
                }
                job->done.store(true);
                PostMessageW(main, WM_APP_RECORDING_CHANGED, 0, 0);
            });
    } catch (...) {
        recording->ShowStartError(S::IsChinese() ? L"\u65e0\u6cd5\u542f\u52a8\u5f55\u50cf\u3002" : L"Could not start recording.");
        return;
    }
    recording->Refresh(true);
    PostMessageW(main, WM_APP_RECORDING_CHANGED, 0, 0);
}

ScreenshotSession::RecordingState ScreenshotSession::GetRecordingState() const {
    if (!m_recording) return RecordingState::Idle;
    if (m_recording->done.load() || m_recording->worker.get_stop_token().stop_requested() ||
        m_recording->control.finalizing.load()) return RecordingState::Saving;
    if (!m_recording->worker.joinable()) return RecordingState::Ready;
    if (!m_recording->control.started.load()) return RecordingState::Starting;
    return m_recording->control.IsPaused() ? RecordingState::Paused : RecordingState::Recording;
}

void ScreenshotSession::ToggleRecordingPause() {
    const auto state = GetRecordingState();
    if (state == RecordingState::Recording || state == RecordingState::Paused) {
        m_recording->mouse.Clear();
        m_recording->control.SetPaused(state == RecordingState::Recording);
        m_recording->Refresh(true);
    }
}

void ScreenshotSession::SetRecordingTrayMenuOpen(bool open) {
    if (m_recording) {
        m_recording->mouse.Clear();
        m_recording->control.SetTrayMenuOpen(open);
        m_recording->UpdateMousePreview(GetRecordingState());
    }
}

bool ScreenshotSession::RequestStopRecording() {
    if (!m_recording) return false;
    if (m_recording->control.exportingAv1.load()) {
        m_recording->control.cancelExport.store(true);
        return true;
    }
    m_recording->canvas.SetDrawing(false);
    m_recording->canvas.FinishEdit();
    m_recording->UpdateMouseRegistration(false);
    if (m_recording->worker.joinable()) {
        m_recording->worker.request_stop();
    } else if (!m_recording->done.exchange(true)) {
        m_recording->result.status = zencrop::capture::ScreenRecordingResult::Status::Cancelled;
        PostMessageW(GetAppMainHwnd(), WM_APP_RECORDING_CHANGED, 0, 0);
    }
    m_recording->Refresh(true);
    return true;
}

bool ScreenshotSession::RouteRecordingMessage(const MSG& msg) {
    if (!m_recording) return false;
    const bool toolbar = msg.hwnd == m_recording->toolbar->GetHwnd();
    if (msg.message == WM_INPUT && toolbar) {
        // DispatchMessage still sends foreground raw input through DefWindowProc for cleanup.
        m_recording->ReadMouseInput(reinterpret_cast<HRAWINPUT>(msg.lParam), msg.pt, msg.time);
    }
    if (msg.message == WM_KEYDOWN && msg.wParam == 'S' && GetKeyState(VK_CONTROL) < 0 &&
        GetKeyState(VK_SHIFT) >= 0 && GetKeyState(VK_MENU) >= 0 &&
        (toolbar || (msg.hwnd == m_recording->canvas.Window() && !m_recording->canvas.Editor().IsEditingText()))) {
        if (!(msg.lParam & (1LL << 30))) {
            const auto state = GetRecordingState();
            if (state == RecordingState::Ready || state == RecordingState::Recording || state == RecordingState::Paused) {
                m_recording->OnToolbarCommand(state == RecordingState::Ready ? Tool::RecordingPrimary : Tool::RecordingPause, msg.pt);
            }
        }
        return true;
    }
    return false;
}

bool ScreenshotSession::FinishRecording(bool exiting) {
    if (!m_recording || !m_recording->done.load()) return false;
    using Status = zencrop::capture::ScreenRecordingResult::Status;
    auto recording = m_recording;
    const auto result = std::move(recording->result);
    const bool notifyOnSave = recording->notifyOnSave;
    const bool retry = !exiting && recording->worker.joinable() && !recording->worker.get_stop_token().stop_requested() &&
        !recording->control.started.load() && result.status != Status::Cancelled && result.path.empty();
    if (retry) {
        recording->worker.join();
        recording->control.finalizing.store(false);
        recording->control.ResetClock();
        recording->done.store(false);
        recording->Refresh(true);
    } else {
        m_recording.reset();
        recording.reset();
        RestoreHiddenPinsAfterCapture();
    }

    const bool zh = S::IsChinese();
    if (result.status == Status::Saved) {
        if (!exiting) {
            if (result.audioInterrupted) {
                ShowAppCopyToast(zh ? L"\u5f55\u50cf\u5df2\u4fdd\u5b58\uff0c\u97f3\u9891\u66fe\u4e2d\u65ad" : L"Recording saved. Audio was interrupted.");
            } else if (notifyOnSave) {
                ShowAppCopyToast(zh ? L"\u5f55\u50cf\u5df2\u4fdd\u5b58" : L"Recording saved");
            }
        }
    } else if (result.status != Status::Cancelled) {
        const wchar_t* message = zh ? L"\u65e0\u6cd5\u5f55\u50cf\u3002" : L"Could not record the screen.";
        if (result.status == Status::Partial) {
            message = zh ? L"\u5f55\u50cf\u4e2d\u65ad\uff0c\u5df2\u4fdd\u5b58\u53ef\u7528\u7247\u6bb5\uff1a"
                         : L"Recording was interrupted. The available portion was saved to:";
        } else if (result.status == Status::MediaUnavailable) {
            message = zh ? L"\u7cfb\u7edf\u5a92\u4f53\u529f\u80fd\u4e0d\u53ef\u7528\u3002" : L"Windows Media Foundation is unavailable.";
        } else if (result.status == Status::AudioUnavailable) {
            message = zh ? L"\u65e0\u6cd5\u6253\u5f00\u97f3\u9891\u8bbe\u5907\u3002\u8bf7\u68c0\u67e5\u7cfb\u7edf\u9ed8\u8ba4\u8bbe\u5907\u548c\u9ea6\u514b\u98ce\u6743\u9650\u3002"
                         : L"Could not open the audio device. Check the default Windows devices and microphone permissions.";
        } else if (result.status == Status::CodecUnavailable) {
            message = zh ? L"\u5f53\u524d\u5206\u8fa8\u7387\u548c\u5e27\u7387\u4e0b H.265 \u4e0d\u53ef\u7528\u3002\u8bf7\u8c03\u6574\u5f55\u5236\u53c2\u6570\u6216\u5207\u6362\u5230 H.264\u3002"
                         : L"H.265 is unavailable at this resolution and frame rate. Adjust the settings or choose H.264.";
        } else if (result.status == Status::Av1Unavailable) {
            message = zh ? L"\u5f53\u524d\u8bbe\u7f6e\u4e0b AV1 \u4e0d\u53ef\u7528\u3002\u8bf7\u5c06\u5e26 SVT-AV1 \u6216 libaom \u7684 FFmpeg \u52a0\u5165 PATH\uff0c\u6216\u5207\u6362\u7f16\u7801\u3002"
                         : L"AV1 is unavailable with these settings. Add FFmpeg with SVT-AV1 or libaom to PATH, or choose another codec.";
        } else if (result.status == Status::Av1ExportFailed) {
            if (result.error == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
                message = zh ? L"AV1 \u8f6c\u7801\u5df2\u53d6\u6d88\u3002\u539f\u59cb MP4 \u5df2\u4fdd\u7559\uff1a"
                             : L"AV1 export was cancelled. The source MP4 was kept at:";
            } else {
                message = zh ? L"AV1 \u8f6c\u7801\u5931\u8d25\u3002\u539f\u59cb MP4 \u5df2\u4fdd\u7559\uff1a"
                             : L"AV1 export failed. The source MP4 was kept at:";
            }
        } else if (result.status == Status::UnsupportedDisplay) {
            message = zh ? L"\u5f53\u524d\u4ec5\u652f\u6301\u5355\u5c4f SDR \u5f55\u50cf\u3002" : L"Recording currently supports one SDR display.";
        } else if (result.status == Status::OutputTooSmall) {
            message = OutputTooSmallMessage();
        } else if (result.status == Status::UnsupportedWindows) {
            message = zh ? L"\u5f55\u50cf\u9700\u8981 Windows 10 2004 \u6216\u66f4\u65b0\u7248\u672c\u3002"
                         : L"Screen recording requires Windows 10 version 2004 or later.";
        } else if (result.status == Status::Incomplete) {
            message = zh ? L"\u5f55\u50cf\u5c01\u88c5\u5931\u8d25\u3002\u672a\u5b8c\u6210\u7684\u6587\u4ef6\u4fdd\u7559\u5728\uff1a"
                         : L"Could not finalize the recording. The incomplete file was kept at:";
        } else if (result.status == Status::SaveFailed) {
            message = result.path.empty()
                ? (zh ? L"\u65e0\u6cd5\u4fdd\u5b58\u5f55\u50cf\u3002" : L"Could not save the recording.")
                : (zh ? L"\u65e0\u6cd5\u79fb\u5230\u76ee\u6807\u8def\u5f84\uff0c\u5f55\u50cf\u4fdd\u7559\u5728\uff1a"
                      : L"Could not move the recording to the destination. It was kept at:");
        }
        std::wstring detail = message;
        if (!result.path.empty()) detail += L"\n" + result.path;
        if (!result.sourcePath.empty()) {
            detail += zh ? L"\n\n\u539f\u59cb MP4 \u4e5f\u5df2\u4fdd\u7559\uff1a\n" : L"\n\nThe source MP4 was also kept at:\n";
            detail += result.sourcePath;
        }
        if (FAILED(result.error) && !(result.status == Status::Av1ExportFailed &&
            result.error == HRESULT_FROM_WIN32(ERROR_CANCELLED))) {
            detail += std::format(L"\n(0x{:08X})", static_cast<unsigned>(result.error));
        }
        if (!result.diagnostic.empty()) detail += L"\n\n" + result.diagnostic;
        if (retry) recording->ShowStartError(detail.c_str());
        else MessageBoxW(nullptr, detail.c_str(), RecordingTitle(), MB_OK | MB_ICONWARNING | MB_SETFOREGROUND);
    }
    return !retry;
}
