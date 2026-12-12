#include "MinimalTranslationOverlayWindow.h"

#include "OfflineDictionaryStore.h"
#include "TranslationEngineFactory.h"
#include "TranslationProviderCatalog.h"
#include "TranslationSourcePreprocessor.h"
#include "TranslationTextUtils.h"
#include "TranslationUntranslatable.h"
#include "core/ClipboardUtils.h"
#include "selection/SelectionReplacementController.h"
#include "selection/SelectionTranslationToastWindow.h"

#include <dwmapi.h>
#include <gdiplus.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <utility>
#include <vector>

namespace translation {
namespace {

constexpr wchar_t kMinimalOverlayClassName[] = L"ZenCropMinimalTranslationOverlay";
constexpr UINT kMsgStreamPartial = WM_APP + 0x51;
constexpr UINT kMsgStreamDone = WM_APP + 0x52;
constexpr UINT kMsgWheelZoom = WM_APP + 0x53;
constexpr UINT kMsgFontZoomKey = WM_APP + 0x54;
constexpr UINT kMsgDismissByEsc = WM_APP + 0x55;
constexpr UINT kMsgAutoHideBlur = WM_APP + 0x56;
constexpr UINT kMsgDictMissFallback = WM_APP + 0x57;
constexpr UINT kMsgPinShortcut = WM_APP + 0x58;
constexpr UINT kMsgReplaceDone = WM_APP + 0x59;
constexpr UINT_PTR kTimerSingleClickCopy = 1;
constexpr UINT_PTR kTimerCopyFlash = 2;
constexpr UINT_PTR kTimerPersistFont = 3;
constexpr UINT_PTR kTimerCtrlRelease = 4;
constexpr UINT kCtrlReleaseTimeoutMs = 1500;
constexpr UINT kCopyFlashDurationMs = 420;
constexpr UINT kPersistFontDebounceMs = 300;
constexpr int kMinFontDip = kMinimalOverlayFontDipMin;
constexpr int kMaxFontDip = kMinimalOverlayFontDipMax;
constexpr int kDefaultFontDip = 14;
constexpr BYTE kOverlayAlpha = 236;
constexpr DWORD kStreamThrottleMs = 40;
// Limit both the size of multi-segment responses and the cost of one selection.
constexpr size_t kMaxOverlayBatchSegments = 50;
constexpr size_t kMaxOverlayBatches = 8;

UINT GetWindowDpiSafe(HWND hwnd) noexcept {
    if (hwnd) {
        const UINT dpi = GetDpiForWindow(hwnd);
        if (dpi > 0) return dpi;
    }
    return 96;
}

int ScaleDip(int dip, UINT dpi) noexcept {
    return MulDiv(dip, static_cast<int>(dpi), 96);
}

RECT MonitorWorkAreaForRect(const RECT& anchor) noexcept {
    HMONITOR mon = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {sizeof(mi)};
    if (mon && GetMonitorInfoW(mon, &mi)) {
        return mi.rcWork;
    }
    RECT fallback = {0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)};
    return fallback;
}

bool IsSystemDarkMode() noexcept {
    DWORD value = 1;
    DWORD size = sizeof(value);
    if (RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &size) == ERROR_SUCCESS) {
        return value == 0;
    }
    return true;
}

// Initializes GDI+ once when running inside standalone tests where WinMain
// didn't call GdiplusStartup. Intentionally omits GdiplusShutdown during CRT
// atexit to avoid loader-lock deadlocks when main.cpp owns the GDI+ lifetime.
void EnsureGdiplusStarted() {
    static ULONG_PTR token = []() {
        ULONG_PTR t = 0;
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&t, &input, nullptr);
        return t;
    }();
    (void)token;
}

// Lightweight global registry + hooks active ONLY while >= 1 minimal overlay
// window is open. This lets users press Esc, Ctrl+Wheel over a hovered overlay,
// Ctrl+ +/-/0 over a hovered overlay, or click outside to auto-hide even when
// the overlay opened via SW_SHOWNOACTIVATE without stealing foreground focus.
struct OverlayHookEntry {
    HWND hwnd = nullptr;
    bool autoHideOnBlur = false;
    bool pinned = false;
};

struct OverlayHookHub {
    std::mutex mutex;
    std::vector<OverlayHookEntry> entries;
    HHOOK mouseHook = nullptr;
    HHOOK keyHook = nullptr;

    static OverlayHookHub& Instance() {
        static OverlayHookHub hub;
        return hub;
    }

    static bool RootOverlayEntryAtPoint(
        POINT pt, const std::vector<OverlayHookEntry>& list, OverlayHookEntry* out) noexcept {
        HWND hit = WindowFromPoint(pt);
        if (!hit) return false;
        HWND root = GetAncestor(hit, GA_ROOT);
        if (!root) root = hit;
        if (!IsWindowVisible(root)) return false;
        for (const auto& e : list) {
            if (e.hwnd == root) {
                if (out) *out = e;
                return true;
            }
        }
        return false;
    }

    static HWND RootOverlayAtPoint(POINT pt, const std::vector<OverlayHookEntry>& list) noexcept {
        OverlayHookEntry entry;
        return RootOverlayEntryAtPoint(pt, list, &entry) ? entry.hwnd : nullptr;
    }

    static bool IsAnyOverlay(HWND hwnd, const std::vector<OverlayHookEntry>& list) noexcept {
        if (!hwnd) return false;
        HWND root = GetAncestor(hwnd, GA_ROOT);
        if (!root) root = hwnd;
        for (const auto& e : list) {
            if (e.hwnd == root) return true;
        }
        return false;
    }

    bool Contains(HWND hwnd) {
        if (!hwnd) return false;
        std::lock_guard<std::mutex> lock(mutex);
        return IsAnyOverlay(hwnd, entries);
    }

    static LRESULT CALLBACK MouseHookProc(int code, WPARAM wParam, LPARAM lParam) {
        if (code == HC_ACTION && lParam != 0) {
            const auto* ms = reinterpret_cast<const MSLLHOOKSTRUCT*>(lParam);
            if ((ms->flags & LLMHF_INJECTED) != 0) {
                return CallNextHookEx(nullptr, code, wParam, lParam);
            }
            if (wParam == WM_MOUSEWHEEL &&
                (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0 &&
                (GetAsyncKeyState(VK_MENU) & 0x8000) == 0) {
                const HWND fg = GetForegroundWindow();
                DWORD fgPid = 0;
                if (fg) GetWindowThreadProcessId(fg, &fgPid);
                auto& hub = Instance();
                HWND target = nullptr;
                {
                    std::lock_guard<std::mutex> lock(hub.mutex);
                    // Never hijack Ctrl+Wheel while another ZenCrop window
                    // (e.g. screenshot OverlayWindow, editor, settings) owns foreground.
                    if (fgPid != GetCurrentProcessId() || IsAnyOverlay(fg, hub.entries)) {
                        target = RootOverlayAtPoint(ms->pt, hub.entries);
                    }
                }
                if (target && IsWindow(target)) {
                    const short delta = static_cast<short>(HIWORD(ms->mouseData));
                    PostMessageW(target, kMsgWheelZoom, static_cast<WPARAM>(delta), 0);
                    return 1; // Consume so background app (e.g. browser) does not zoom.
                }
            } else if (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN) {
                auto& hub = Instance();
                std::vector<HWND> toHide;
                {
                    std::lock_guard<std::mutex> lock(hub.mutex);
                    if (!RootOverlayAtPoint(ms->pt, hub.entries)) {
                        for (const auto& e : hub.entries) {
                            if (e.autoHideOnBlur && !e.pinned && e.hwnd && IsWindowVisible(e.hwnd)) {
                                toHide.push_back(e.hwnd);
                            }
                        }
                    }
                }
                for (HWND h : toHide) {
                    if (IsWindow(h)) PostMessageW(h, kMsgAutoHideBlur, 0, 0);
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    static LRESULT CALLBACK KeyHookProc(int code, WPARAM wParam, LPARAM lParam) {
        if (code == HC_ACTION && lParam != 0 && (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN)) {
            const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
            if ((kb->flags & LLKHF_INJECTED) != 0) {
                return CallNextHookEx(nullptr, code, wParam, lParam);
            }
            auto& hub = Instance();
            const HWND fg = GetForegroundWindow();

            // When an overlay owns focus (let its WM_KEYDOWN handle keys natively),
            // OR when ANY other ZenCrop window (screenshot OverlayWindow, editor,
            // LongShot, pinned image, SettingsDialog, OCR Dashboard, ResultWindow)
            // owns foreground focus, never intercept keyboard input here.
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            if (fgPid == GetCurrentProcessId()) {
                return CallNextHookEx(nullptr, code, wParam, lParam);
            }

            const bool ctrlDown = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool altDown = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
            const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool winDown =
                ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
            if (winDown) {
                return CallNextHookEx(nullptr, code, wParam, lParam);
            }

            POINT cur = {};
            GetCursorPos(&cur);
            OverlayHookEntry hoverEntry;
            bool hasHover = false;
            {
                std::lock_guard<std::mutex> lock(hub.mutex);
                hasHover = RootOverlayEntryAtPoint(cur, hub.entries, &hoverEntry);
            }

            if (kb->vkCode == VK_ESCAPE && !ctrlDown && !altDown && !shiftDown) {
                // Never hijack global Esc for persistent (autoHideOnBlur == false) overlays
                // while the user is typing in another app: require either cursor hover over
                // an unpinned overlay, or autoHideOnBlur enabled.
                HWND dismissTarget = nullptr;
                if (hasHover && !hoverEntry.pinned && hoverEntry.hwnd) {
                    dismissTarget = hoverEntry.hwnd;
                } else {
                    std::lock_guard<std::mutex> lock(hub.mutex);
                    for (auto it = hub.entries.rbegin(); it != hub.entries.rend(); ++it) {
                        if (it->autoHideOnBlur && !it->pinned && it->hwnd && IsWindowVisible(it->hwnd)) {
                            dismissTarget = it->hwnd;
                            break;
                        }
                    }
                }
                if (dismissTarget && IsWindow(dismissTarget)) {
                    PostMessageW(dismissTarget, kMsgDismissByEsc, 0, 0);
                    return 1;
                }
            } else if (hasHover && hoverEntry.hwnd && IsWindow(hoverEntry.hwnd) && ctrlDown && !altDown) {
                // Never hijack global Ctrl+C here: single left-click already copies
                // the overlay, whereas Ctrl+C always belongs to the foreground app
                // or screenshot tool (ZenCrop OverlayWindow, Snipaste/PixPin, browser).
                if (!shiftDown && kb->vkCode == 'P') {
                    PostMessageW(hoverEntry.hwnd, kMsgPinShortcut, 0, 0);
                    return 1;
                }
                if (kb->vkCode == VK_OEM_PLUS || kb->vkCode == VK_ADD ||
                    kb->vkCode == VK_OEM_MINUS || kb->vkCode == VK_SUBTRACT ||
                    kb->vkCode == '0' || kb->vkCode == VK_NUMPAD0) {
                    PostMessageW(hoverEntry.hwnd, kMsgFontZoomKey, static_cast<WPARAM>(kb->vkCode), 0);
                    return 1;
                }
            }
        }
        return CallNextHookEx(nullptr, code, wParam, lParam);
    }

    void Register(HWND hwnd, bool autoHideOnBlur, bool pinned) {
        if (!hwnd) return;
        std::lock_guard<std::mutex> lock(mutex);
        entries.push_back(OverlayHookEntry{hwnd, autoHideOnBlur, pinned});
        if (!mouseHook) {
            mouseHook = SetWindowsHookExW(WH_MOUSE_LL, &OverlayHookHub::MouseHookProc, nullptr, 0);
        }
        if (!keyHook) {
            keyHook = SetWindowsHookExW(WH_KEYBOARD_LL, &OverlayHookHub::KeyHookProc, nullptr, 0);
        }
    }

    void UpdateFlags(HWND hwnd, bool autoHideOnBlur, bool pinned) {
        if (!hwnd) return;
        std::lock_guard<std::mutex> lock(mutex);
        for (auto& e : entries) {
            if (e.hwnd == hwnd) {
                e.autoHideOnBlur = autoHideOnBlur;
                e.pinned = pinned;
                break;
            }
        }
    }

    void Unregister(HWND hwnd) {
        if (!hwnd) return;
        HHOOK oldMouse = nullptr;
        HHOOK oldKey = nullptr;
        {
            std::lock_guard<std::mutex> lock(mutex);
            entries.erase(
                std::remove_if(entries.begin(), entries.end(),
                    [hwnd](const OverlayHookEntry& e) { return e.hwnd == hwnd; }),
                entries.end());
            if (entries.empty()) {
                oldMouse = std::exchange(mouseHook, nullptr);
                oldKey = std::exchange(keyHook, nullptr);
            }
        }
        if (oldMouse) UnhookWindowsHookEx(oldMouse);
        if (oldKey) UnhookWindowsHookEx(oldKey);
    }
};

std::wstring FormatOfflineDictionaryPlain(const OfflineDictionaryEntry& entry) {
    std::wstring plain;
    if (!entry.phonetic.empty()) {
        plain += L"/" + entry.phonetic + L"/\n";
    }
    for (const auto& def : entry.definitions) {
        if (!plain.empty() && plain.back() != L'\n') plain += L"\n";
        if (!def.label.empty()) plain += def.label + L" ";
        plain += def.text;
    }
    return plain.empty() ? entry.FormatAsMarkdown() : plain;
}

} // namespace

RECT ComputeMinimalOverlayRect(
    const RECT& workArea,
    const RECT& anchorRect,
    int width,
    int height,
    int gap) noexcept {
    const int workW = (std::max)(1, static_cast<int>(workArea.right - workArea.left));
    const int workH = (std::max)(1, static_cast<int>(workArea.bottom - workArea.top));
    const int clampedW = (std::min)(width, workW);
    const int clampedH = (std::min)(height, workH);

    int x = anchorRect.left;
    int y = anchorRect.bottom + gap;

    // Flip above anchor when below overflows the monitor work area and above has more room.
    if (y + clampedH > workArea.bottom) {
        const int aboveY = anchorRect.top - gap - clampedH;
        const int spaceBelow = workArea.bottom - anchorRect.bottom - gap;
        const int spaceAbove = anchorRect.top - workArea.top - gap;
        if (aboveY >= workArea.top || spaceAbove > spaceBelow) {
            y = aboveY;
        }
    }

    x = (std::clamp)(x, static_cast<int>(workArea.left), static_cast<int>(workArea.right) - clampedW);
    y = (std::clamp)(y, static_cast<int>(workArea.top), static_cast<int>(workArea.bottom) - clampedH);
    return RECT{x, y, x + clampedW, y + clampedH};
}

struct MinimalTranslationOverlayManager::OverlayInstance
    : public std::enable_shared_from_this<OverlayInstance> {
    explicit OverlayInstance(MinimalTranslationOverlayManager& owner) : manager(owner) {}

    MinimalTranslationOverlayManager& manager;
    HWND hwnd = nullptr;
    std::wstring sourceText;
    std::wstring preparedText;
    // Consecutive prose lines share a request. Gaps between runs stay local.
    struct TextRun { size_t begin, end; };
    std::vector<TextRun> runs;
    size_t currentRun = 0;
    size_t batchSize = 1;
    size_t batchEnd = 1; // A cold dictionary hit also completes one segment.
    WPARAM batchGeneration = 0;
    std::wstring translatedPrefix;
    std::wstring displayText;
    std::wstring errorBanner;
    std::wstring detectedSourceLanguage;
    std::wstring resolvedTargetLanguage;
    TranslationSettings launchSettings;
    TranslationRequest pendingRequest;
    TranslationLaunchContext context;
    RECT workArea = {};
    bool pending = true;
    bool completedSuccess = false;
    bool autoHideOnBlur = false;
    bool pinned = false;
    bool closing = false;
    bool darkMode = true;
    bool userMoved = false;
    bool pointerDown = false;
    bool ctrlClick = false;
    ULONGLONG ctrlReleaseDeadline = 0;
    WPARAM replacementId = 0;
    selection::SelectionTranslationToastWindow replacementToast;
    bool rightButtonDown = false;
    bool middleButtonDown = false;
    bool dragMoved = false;
    bool singleClickCopyPending = false;
    bool copyFlashActive = false;
    bool fontPersistPending = false;
    bool scrolledBack = false;
    POINT dragOriginCursor = {};
    POINT dragOriginWindow = {};
    int fontDip = kDefaultFontDip;
    int scrollY = 0;
    int maxScrollY = 0;
    int contentHeightPx = 0;
    int wheelZoomAccum = 0;
    int wheelScrollAccum = 0;
    ULONGLONG lastPartialPostTick = 0;
    std::mutex throttleMutex;
    std::atomic<bool> closed{false};
    std::shared_ptr<ITranslationEngine> engine;
    std::shared_ptr<ITranslationEngine> engineOverride;
    std::shared_ptr<AsyncHttpRequest> operation;
    ExpandCallback onExpand;

    void FlushPendingFontPersist() {
        if (fontPersistPending) {
            fontPersistPending = false;
            if (hwnd && IsWindow(hwnd)) KillTimer(hwnd, kTimerPersistFont);
            UpdateMinimalOverlayFontDip(fontDip);
        }
    }

    void ScheduleFontPersist() {
        fontPersistPending = true;
        if (hwnd && IsWindow(hwnd)) {
            SetTimer(hwnd, kTimerPersistFont, kPersistFontDebounceMs, nullptr);
        }
    }

    void CancelWork() {
        closed.store(true, std::memory_order_release);
        if (operation) {
            operation->Cancel();
            operation->Join();
            operation.reset();
        }
        engine.reset();
        engineOverride.reset();
    }

    void CloseWindow(bool flushPendingCopy = true) {
        if (closing) return;
        closing = true;
        if (flushPendingCopy && singleClickCopyPending && !pending && !displayText.empty()) {
            singleClickCopyPending = false;
            CopyTextToClipboard(hwnd, displayText);
        } else {
            singleClickCopyPending = false;
        }
        // Unhook global low-level hooks and hide immediately BEFORE running
        // blocking settings disk I/O or operation->Join() on the UI thread.
        if (hwnd && IsWindow(hwnd)) {
            OverlayHookHub::Instance().Unregister(hwnd);
            KillTimer(hwnd, kTimerSingleClickCopy);
            KillTimer(hwnd, kTimerCopyFlash);
            KillTimer(hwnd, kTimerPersistFont);
            KillTimer(hwnd, kTimerCtrlRelease);
            replacementToast.Hide();
            ShowWindow(hwnd, SW_HIDE);
        }
        FlushPendingFontPersist();
        CancelWork();
        if (hwnd && IsWindow(hwnd)) {
            DestroyWindow(hwnd);
        }
    }

    void ApplyWheelZoomDelta(short delta) {
        if (delta == 0) return;
        if ((wheelZoomAccum > 0 && delta < 0) || (wheelZoomAccum < 0 && delta > 0)) {
            wheelZoomAccum = 0;
        }
        wheelZoomAccum += delta;
        const int steps = wheelZoomAccum / WHEEL_DELTA;
        if (steps != 0) {
            wheelZoomAccum %= WHEEL_DELTA;
            ApplyFontStep(fontDip + steps);
        }
    }

    void ApplyWheelScrollDelta(short delta) {
        if (delta == 0 || maxScrollY <= 0) return;
        if ((wheelScrollAccum > 0 && delta < 0) || (wheelScrollAccum < 0 && delta > 0)) {
            wheelScrollAccum = 0;
        }
        wheelScrollAccum += delta;
        const int stepPx = ScaleDip(36, GetWindowDpiSafe(hwnd));
        const int pxDelta = MulDiv(wheelScrollAccum, stepPx, WHEEL_DELTA);
        if (pxDelta == 0) return;
        wheelScrollAccum -= MulDiv(pxDelta, WHEEL_DELTA, stepPx);
        const int nextScroll = (std::clamp)(scrollY - pxDelta, 0, maxScrollY);
        if (pxDelta > 0) scrolledBack = true;
        else if (nextScroll >= maxScrollY) scrolledBack = false;
        if (nextScroll != scrollY) {
            scrollY = nextScroll;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void CopyTranslationWithFlash() {
        if (!hwnd || pending || displayText.empty() || replacementId || ctrlReleaseDeadline) return;
        if (CopyTextToClipboard(hwnd, displayText)) {
            copyFlashActive = true;
            SetTimer(hwnd, kTimerCopyFlash, kCopyFlashDurationMs, nullptr);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    }

    void ShowReplaceWarning(std::wstring message) {
        RECT bounds = {};
        GetWindowRect(hwnd, &bounds);
        replacementToast.Show(std::move(message), {bounds.left, bounds.bottom},
                              selection::SelectionToastKind::Warning, false, 2500, &bounds);
    }

    void RequestReplacement() {
        if (closing || replacementId || ctrlReleaseDeadline || pending || !completedSuccess || displayText.empty()) return;
        if (pinned) {
            ShowReplaceWarning(IsChineseUi() ? L"请先取消浮窗固定，再替换原文。"
                                             : L"Unpin the overlay before replacing the selection.");
            return;
        }
        if (!context.replacementDocument && !context.replacementNativeRange) {
            ShowReplaceWarning(IsChineseUi() ? L"无法核实可编辑选区，请在输入框中重新划词。"
                                             : L"Select text in an editable field and translate it again.");
            return;
        }
        if (GetAncestor(GetForegroundWindow(), GA_ROOT) != context.replacementTopLevel) {
            ShowReplaceWarning(selection::ReplacementOutcomeMessage(selection::ReplacementOutcome::SourceModified));
            return;
        }
        // Wait outside the clipboard transaction so we never release the user's Ctrl
        // with a synthetic key-up. Closing the overlay cancels the timer.
        manager.CancelPendingSingleClickCopies();
        if (SetTimer(hwnd, kTimerCtrlRelease, 20, nullptr)) {
            ctrlReleaseDeadline = GetTickCount64() + kCtrlReleaseTimeoutMs;
        }
    }

    void ReplaceOriginal() {
        if (closing || pinned || replacementId) return;
        selection::SelectionReplacementTarget target{
            context.replacementTopLevel, context.replacementFocus, context.replacementProcessId,
            sourceText, sourceText, context.replacementDocument, context.replacementNativeRange};
        replacementToast.Hide();
        // A late completion must not close a newer overlay reusing this HWND.
        static std::atomic<WPARAM> nextId{0};
        replacementId = ++nextId;
        selection::ApplySelectionReplacementAsync(std::move(target), displayText,
            [window = hwnd, id = replacementId](selection::ReplacementOutcome outcome) {
                PostMessageW(window, kMsgReplaceDone, id, static_cast<LPARAM>(outcome));
            }, selection::ReplacementFocus::RequireCurrent);
    }

    void ApplyFontStep(int nextFont) {
        nextFont = (std::clamp)(nextFont, kMinFontDip, kMaxFontDip);
        if (nextFont == fontDip) return;
        fontDip = nextFont;
        ScheduleFontPersist();
        MeasureAndResize();
    }

    void HandleFontZoomKey(WPARAM vk) {
        int nextFont = fontDip;
        if (vk == VK_OEM_PLUS || vk == VK_ADD) nextFont = fontDip + 1;
        else if (vk == VK_OEM_MINUS || vk == VK_SUBTRACT) nextFont = fontDip - 1;
        else if (vk == '0' || vk == VK_NUMPAD0) nextFont = kDefaultFontDip;
        ApplyFontStep(nextFont);
    }

    void ExpandToFullWindow() {
        if (!hwnd || closing) return;
        singleClickCopyPending = false;
        KillTimer(hwnd, kTimerSingleClickCopy);
        auto expand = onExpand;
        MinimalOverlayHandover handover;
        handover.sourceText = sourceText;
        handover.translatedText = displayText;
        handover.detectedSourceLanguage = detectedSourceLanguage;
        handover.resolvedTargetLanguage = resolvedTargetLanguage;
        handover.hasCompletedTranslation = completedSuccess && !displayText.empty();
        handover.error = errorBanner;
        GetWindowRect(hwnd, &handover.anchorRect);
        CloseWindow(/*flushPendingCopy=*/false);
        if (expand) expand(handover);
    }

    std::wstring PrepareRuns() {
        bool inProse = false;
        for (size_t begin = 0; begin < preparedText.size();) {
            const size_t next = preparedText.find_first_of(L"\r\n\u0085\u2028\u2029", begin);
            const size_t end = next == std::wstring::npos ? preparedText.size() : next;
            if (end > begin) {
                if (IsUntranslatableSegment(preparedText.substr(begin, end - begin))) {
                    inProse = false;
                } else if (inProse) {
                    runs.back().end = end;
                } else {
                    runs.push_back({begin, end});
                    inProse = true;
                }
            }
            if (next == std::wstring::npos) break;
            begin = next + 1;
        }
        std::wstring sample;
        for (const auto& run : runs) {
            if (!sample.empty()) sample += L'\n';
            sample.append(preparedText, run.begin, run.end - run.begin);
        }
        if (!runs.empty()) translatedPrefix = preparedText.substr(0, runs.front().begin);
        return sample;
    }

    void StartEngineTranslation() {
        if (closed.load() || !hwnd || !IsWindow(hwnd)) return;
        batchSize = kMaxOverlayBatchSegments;
        if (const auto* profile = FindActiveTranslationProvider(launchSettings)) {
            const auto caps = GetCapabilities(*profile);
            if (!caps.supportsBatch) batchSize = 1;
            else if (caps.maxSegmentsPerRequest) batchSize = (std::min)(batchSize, caps.maxSegmentsPerRequest);
        }
        if (runs.size() > batchSize * kMaxOverlayBatches) {
            pending = false;
            errorBanner = IsChineseUi() ? L"分段过多，请缩短选区或切换支持批量翻译的服务商。"
                                        : L"Too many segments. Select less text or use a batch provider.";
            MeasureAndResize();
            return;
        }
        std::wstring factoryErr;
        engine = engineOverride
            ? std::move(engineOverride)
            : CreateTranslationEngine(launchSettings, factoryErr);
        if (!engine) {
            pending = false;
            errorBanner = factoryErr.empty()
                ? (IsChineseUi() ? L"无法创建翻译引擎。" : L"Unable to create translation engine.")
                : factoryErr;
            MeasureAndResize();
            return;
        }

        TranslateNextBatch();
    }

    void TranslateNextBatch() {
        TranslationRequest req = pendingRequest;
        const WPARAM generation = ++batchGeneration;
        batchEnd = (std::min)(currentRun + batchSize, runs.size());
        req.preferStreaming = batchEnd == currentRun + 1 &&
            launchSettings.streamingEnabled && engine->SupportsStreaming();
        req.plainTextStreamAllowed = req.preferStreaming;
        for (size_t i = currentRun; i < batchEnd; ++i) {
            const auto [begin, end] = runs[i];
            req.segments.push_back({L"s" + std::to_wstring(i + 1), preparedText.substr(begin, end - begin)});
        }

        std::weak_ptr<OverlayInstance> weakInst = shared_from_this();
        HWND targetHwnd = hwnd;
        auto onProgress = [weakInst, targetHwnd, generation](const std::wstring&, const std::wstring& cumulative) {
            auto self = weakInst.lock();
            if (!self || self->closed.load() || cumulative.empty()) return;
            {
                std::lock_guard<std::mutex> lock(self->throttleMutex);
                const ULONGLONG now = GetTickCount64();
                if (self->lastPartialPostTick != 0 && now >= self->lastPartialPostTick &&
                    now - self->lastPartialPostTick < kStreamThrottleMs) {
                    return;
                }
                self->lastPartialPostTick = now;
            }
            auto* heap = new std::wstring(cumulative);
            if (!PostMessageW(targetHwnd, kMsgStreamPartial, generation, reinterpret_cast<LPARAM>(heap))) {
                delete heap;
            }
        };
        auto onDone = [weakInst, targetHwnd, generation](TranslationResult result) {
            auto self = weakInst.lock();
            if (!self || self->closed.load()) return;
            auto* heap = new TranslationResult(std::move(result));
            if (!PostMessageW(targetHwnd, kMsgStreamDone, generation, reinterpret_cast<LPARAM>(heap))) {
                delete heap;
            }
        };

        if (req.preferStreaming) {
            operation = engine->TranslateStreaming(req, std::move(onProgress), std::move(onDone));
        } else {
            operation = engine->Translate(req, std::move(onDone));
        }
    }

    std::wstring RenderedBodyText() const {
        if (pending && displayText.empty()) {
            return IsChineseUi() ? L"正在翻译…" : L"Translating...";
        }
        if (!errorBanner.empty()) {
            if (displayText.empty()) return errorBanner;
            return errorBanner + L"\n\n" + displayText;
        }
        return displayText;
    }

    void MeasureAndResize() {
        if (!hwnd || !IsWindow(hwnd) || closing) return;
        EnsureGdiplusStarted();
        if (userMoved) {
            RECT curRect = {};
            if (GetWindowRect(hwnd, &curRect)) {
                workArea = MonitorWorkAreaForRect(curRect);
            }
        }
        const UINT dpi = GetWindowDpiSafe(hwnd);
        const int padX = ScaleDip(14, dpi);
        const int padY = ScaleDip(11, dpi);
        const int workW = (std::max)(1, static_cast<int>(workArea.right - workArea.left));
        const int workH = (std::max)(1, static_cast<int>(workArea.bottom - workArea.top));
        const int maxWidth = (std::min)(workW, (std::max)(ScaleDip(240, dpi), static_cast<int>(workW * 0.42)));
        const int maxHeight = (std::min)(workH, (std::max)(ScaleDip(120, dpi), static_cast<int>(workH * 0.50)));
        const int minWidth = (std::min)(ScaleDip(140, dpi), maxWidth);
        const int minHeight = (std::min)(ScaleDip(40, dpi), maxHeight);

        const std::wstring body = RenderedBodyText();
        Gdiplus::Bitmap scratch(1, 1, PixelFormat32bppARGB);
        Gdiplus::Graphics g(&scratch);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
        const float fontPx = static_cast<float>(ScaleDip(fontDip, dpi));
        Gdiplus::Font font(L"Segoe UI", fontPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsMeasureTrailingSpaces);

        // Measure unconstrained width first to shrink-wrap short translations.
        Gdiplus::RectF singleLineBox;
        g.MeasureString(body.c_str(), static_cast<INT>(body.size()), &font,
                        Gdiplus::RectF(0, 0, static_cast<float>((std::max)(1, maxWidth - 2 * padX)), 100000.0f),
                        &fmt, &singleLineBox);

        const int desiredW = (std::clamp)(
            static_cast<int>(std::ceil(singleLineBox.Width)) + 2 * padX + ScaleDip(8, dpi),
            minWidth, maxWidth);

        // Measure wrapped height at final text width.
        Gdiplus::RectF wrappedBox;
        const int textW = (std::max)(1, desiredW - 2 * padX);
        g.MeasureString(body.c_str(), static_cast<INT>(body.size()), &font,
                        Gdiplus::RectF(0, 0, static_cast<float>(textW), 100000.0f),
                        &fmt, &wrappedBox);

        contentHeightPx = static_cast<int>(std::ceil(wrappedBox.Height));
        int desiredH = (std::clamp)(contentHeightPx + 2 * padY + ScaleDip(4, dpi), minHeight, maxHeight);
        int viewportH = (std::max)(1, desiredH - 2 * padY);

        // If scrollable, Paint() narrows the text rect by scrollGutter; re-measure
        // at that narrowed width so bottom wrapped lines are never clipped.
        if (contentHeightPx > viewportH) {
            const int scrollGutter = ScaleDip(6, dpi);
            const int narrowedTextW = (std::max)(1, desiredW - 2 * padX - scrollGutter);
            Gdiplus::RectF narrowedBox;
            g.MeasureString(body.c_str(), static_cast<INT>(body.size()), &font,
                            Gdiplus::RectF(0, 0, static_cast<float>(narrowedTextW), 100000.0f),
                            &fmt, &narrowedBox);
            contentHeightPx = static_cast<int>(std::ceil(narrowedBox.Height));
            desiredH = (std::clamp)(contentHeightPx + 2 * padY + ScaleDip(4, dpi), minHeight, maxHeight);
            viewportH = (std::max)(1, desiredH - 2 * padY);
        }

        maxScrollY = (std::max)(0, contentHeightPx - viewportH);
        if (pending && !scrolledBack) {
            scrollY = maxScrollY;
        } else {
            scrollY = (std::clamp)(scrollY, 0, maxScrollY);
        }

        RECT target = {};
        if (userMoved) {
            RECT current = {};
            GetWindowRect(hwnd, &current);
            const int clampedW = (std::min)(desiredW, workW);
            const int clampedH = (std::min)(desiredH, workH);
            const int maxX = static_cast<int>(workArea.right) - clampedW;
            const int maxY = static_cast<int>(workArea.bottom) - clampedH;
            const int x = (std::clamp)(static_cast<int>(current.left),
                                       static_cast<int>(workArea.left),
                                       (std::max)(static_cast<int>(workArea.left), maxX));
            const int y = (std::clamp)(static_cast<int>(current.top),
                                       static_cast<int>(workArea.top),
                                       (std::max)(static_cast<int>(workArea.top), maxY));
            target = RECT{x, y, x + clampedW, y + clampedH};
        } else {
            target = ComputeMinimalOverlayRect(workArea, context.anchorRect, desiredW, desiredH, ScaleDip(8, dpi));
        }
        // Preserve Z-order (SWP_NOZORDER) so streaming updates or font zoom
        // never jump above an active ZenCrop screenshot OverlayWindow.
        // The window is already created with WS_EX_TOPMOST.
        SetWindowPos(hwnd, nullptr,
                     target.left, target.top,
                     target.right - target.left, target.bottom - target.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        InvalidateRect(hwnd, nullptr, FALSE);
    }

    void Paint(HDC hdc) {
        EnsureGdiplusStarted();
        RECT client = {};
        GetClientRect(hwnd, &client);
        const int w = client.right - client.left;
        const int h = client.bottom - client.top;
        if (w <= 0 || h <= 0) return;

        const UINT dpi = GetWindowDpiSafe(hwnd);
        const int padX = ScaleDip(14, dpi);
        const int padY = ScaleDip(11, dpi);
        const bool dark = darkMode;

        Gdiplus::Bitmap backBuffer(w, h, PixelFormat32bppPARGB);
        Gdiplus::Graphics g(&backBuffer);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        const Gdiplus::Color bgColor = dark ? Gdiplus::Color(255, 36, 37, 40) : Gdiplus::Color(255, 245, 244, 240);
        const Gdiplus::Color defaultBorder = dark ? Gdiplus::Color(255, 72, 74, 80) : Gdiplus::Color(255, 206, 204, 198);
        const Gdiplus::Color copyBorder = dark ? Gdiplus::Color(255, 76, 194, 138) : Gdiplus::Color(255, 34, 152, 98);
        const Gdiplus::Color borderColor = copyFlashActive ? copyBorder : defaultBorder;
        const Gdiplus::Color inkColor = dark ? Gdiplus::Color(255, 240, 239, 233) : Gdiplus::Color(255, 34, 34, 32);
        const Gdiplus::Color mutedColor = dark ? Gdiplus::Color(255, 168, 170, 176) : Gdiplus::Color(255, 108, 108, 104);

        g.Clear(bgColor);
        Gdiplus::Pen borderPen(borderColor, copyFlashActive ? 1.5f : 1.0f);
        g.DrawRectangle(&borderPen, 0, 0, w - 1, h - 1);

        // Non-overlapping 2px top accent bar when pinned (never touches text).
        if (pinned) {
            const int barH = (std::max)(2, ScaleDip(2, dpi));
            Gdiplus::SolidBrush pinBrush(dark ? Gdiplus::Color(225, 76, 128, 224) : Gdiplus::Color(225, 42, 108, 212));
            g.FillRectangle(&pinBrush, 1, 0, (std::max)(0, w - 2), barH);
        }

        const std::wstring body = RenderedBodyText();
        const float fontPx = static_cast<float>(ScaleDip(fontDip, dpi));
        Gdiplus::Font font(L"Segoe UI", fontPx, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat fmt(Gdiplus::StringFormat::GenericTypographic());
        fmt.SetFormatFlags(Gdiplus::StringFormatFlagsMeasureTrailingSpaces);
        Gdiplus::SolidBrush textBrush(pending && displayText.empty() ? mutedColor : inkColor);

        const int scrollGutter = maxScrollY > 0 ? ScaleDip(6, dpi) : 0;
        Gdiplus::RectF clipRect(
            static_cast<float>(padX),
            static_cast<float>(padY),
            static_cast<float>((std::max)(1, w - 2 * padX - scrollGutter)),
            static_cast<float>((std::max)(1, h - 2 * padY)));
        g.SetClip(clipRect);
        Gdiplus::RectF textRect(
            clipRect.X,
            clipRect.Y - static_cast<float>(scrollY),
            clipRect.Width,
            static_cast<float>((std::max)(contentHeightPx + ScaleDip(24, dpi), h)));
        g.DrawString(body.c_str(), static_cast<INT>(body.size()), &font, textRect, &fmt, &textBrush);
        g.ResetClip();

        // Subtle scrollbar indicator when scrollable.
        if (maxScrollY > 0) {
            const float trackTop = static_cast<float>(padY);
            const float trackH = static_cast<float>((std::max)(1, h - 2 * padY));
            const float ratio = trackH / static_cast<float>((std::max)(1, contentHeightPx));
            const float thumbH = (std::max)(static_cast<float>(ScaleDip(18, dpi)), trackH * ratio);
            const float thumbY = trackTop + (trackH - thumbH) *
                (static_cast<float>(scrollY) / static_cast<float>(maxScrollY));
            Gdiplus::SolidBrush thumbBrush(dark ? Gdiplus::Color(120, 200, 200, 200) : Gdiplus::Color(110, 80, 80, 80));
            const int barW = ScaleDip(3, dpi);
            g.FillRectangle(&thumbBrush, static_cast<float>(w - barW - ScaleDip(3, dpi)), thumbY,
                            static_cast<float>(barW), thumbH);
        }

        Gdiplus::Graphics screenG(hdc);
        screenG.DrawImage(&backBuffer, 0, 0);
    }

    LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam) {
        switch (msg) {
        case WM_PAINT: {
            PAINTSTRUCT ps = {};
            HDC hdc = BeginPaint(hwnd, &ps);
            if (hdc) Paint(hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_SETTINGCHANGE:
            darkMode = IsSystemDarkMode();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED: {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            if (suggested) {
                workArea = MonitorWorkAreaForRect(*suggested);
                SetWindowPos(hwnd, nullptr,
                             suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            MeasureAndResize();
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lParam) == HTCLIENT) {
                SetCursor(LoadCursorW(nullptr, dragMoved ? IDC_SIZEALL : IDC_ARROW));
                return TRUE;
            }
            break;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;
        case WM_MOUSEMOVE: {
            if (pointerDown) {
                POINT cur = {};
                GetCursorPos(&cur);
                const int dx = cur.x - dragOriginCursor.x;
                const int dy = cur.y - dragOriginCursor.y;
                if (!dragMoved) {
                    const int threshX = (std::max)(4, GetSystemMetrics(SM_CXDRAG));
                    const int threshY = (std::max)(4, GetSystemMetrics(SM_CYDRAG));
                    if (std::abs(dx) >= threshX || std::abs(dy) >= threshY) {
                        dragMoved = true;
                        SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    }
                }
                if (dragMoved) {
                    const int nx = dragOriginWindow.x + dx;
                    const int ny = dragOriginWindow.y + dy;
                    // Mark userMoved BEFORE SetWindowPos so a synchronous WM_DPICHANGED
                    // on cross-monitor drag keeps the dragged position instead of snapping back.
                    userMoved = true;
                    SetWindowPos(hwnd, nullptr, nx, ny, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
                }
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            singleClickCopyPending = false;
            KillTimer(hwnd, kTimerSingleClickCopy);
            if (replacementId || ctrlReleaseDeadline) return 0;
            ctrlClick = (wParam & MK_CONTROL) != 0;
            if (ctrlClick && (pending || (wParam & MK_SHIFT) || (GetKeyState(VK_MENU) & 0x8000))) return 0;
            pointerDown = true;
            dragMoved = false;
            GetCursorPos(&dragOriginCursor);
            RECT wr = {};
            GetWindowRect(hwnd, &wr);
            dragOriginWindow = POINT{wr.left, wr.top};
            SetCapture(hwnd);
            return 0;
        }
        case WM_LBUTTONUP: {
            const bool wasSingleClick = pointerDown && !dragMoved;
            const bool replace = ctrlClick;
            pointerDown = false;
            dragMoved = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (replace || (wParam & MK_CONTROL)) {
                RECT client = {};
                GetClientRect(hwnd, &client);
                const POINT up{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (wasSingleClick && replace && (wParam & MK_CONTROL) && !(wParam & MK_SHIFT) &&
                    !(GetKeyState(VK_MENU) & 0x8000) && PtInRect(&client, up)) RequestReplacement();
                return 0;
            }
            if (wasSingleClick && !pending && !displayText.empty()) {
                // Match the OS double-click interval so normal double-clicks cancel
                // this timer before touching the clipboard; CloseWindow flushes it
                // if the overlay closes within the delay (e.g. autoHideOnBlur).
                singleClickCopyPending = true;
                const UINT delayMs = (std::clamp)(GetDoubleClickTime(), 250u, 550u);
                SetTimer(hwnd, kTimerSingleClickCopy, delayMs, nullptr);
            }
            return 0;
        }
        case WM_CAPTURECHANGED:
            pointerDown = false;
            rightButtonDown = false;
            middleButtonDown = false;
            dragMoved = false;
            return 0;
        case WM_LBUTTONDBLCLK:
            singleClickCopyPending = false;
            pointerDown = false;
            dragMoved = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            if (!(wParam & MK_CONTROL) && !replacementId && !ctrlReleaseDeadline) ExpandToFullWindow();
            return 0;
        case WM_RBUTTONDOWN:
            rightButtonDown = true;
            return 0;
        case WM_RBUTTONUP:
            if (rightButtonDown) {
                rightButtonDown = false;
                CloseWindow();
            }
            return 0;
        case WM_MBUTTONDOWN:
            middleButtonDown = true;
            return 0;
        case WM_MBUTTONUP:
            if (middleButtonDown) {
                middleButtonDown = false;
                pinned = !pinned;
                OverlayHookHub::Instance().UpdateFlags(hwnd, autoHideOnBlur, pinned);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_TIMER:
            if (wParam == kTimerCtrlRelease) {
                if (!ctrlReleaseDeadline || closing) return 0;
                const bool expired = GetTickCount64() >= ctrlReleaseDeadline;
                if (!expired && (GetAsyncKeyState(VK_CONTROL) & 0x8000)) return 0;
                KillTimer(hwnd, kTimerCtrlRelease);
                ctrlReleaseDeadline = 0;
                if (expired) {
                    ShowReplaceWarning(IsChineseUi() ? L"按住 Ctrl 单击后请松开 Ctrl。"
                                                     : L"Release Ctrl after clicking to replace the selection.");
                } else {
                    ReplaceOriginal();
                }
                return 0;
            }
            if (wParam == kTimerSingleClickCopy) {
                KillTimer(hwnd, kTimerSingleClickCopy);
                if (!singleClickCopyPending) return 0;
                singleClickCopyPending = false;
                CopyTranslationWithFlash();
                return 0;
            }
            if (wParam == kTimerCopyFlash) {
                KillTimer(hwnd, kTimerCopyFlash);
                copyFlashActive = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam == kTimerPersistFont) {
                KillTimer(hwnd, kTimerPersistFont);
                FlushPendingFontPersist();
                return 0;
            }
            break;
        case kMsgReplaceDone:
            if (!closing && replacementId && wParam == replacementId) {
                replacementId = 0;
                const auto outcome = static_cast<selection::ReplacementOutcome>(lParam);
                if (outcome == selection::ReplacementOutcome::Succeeded) CloseWindow(false);
                else ShowReplaceWarning(selection::ReplacementOutcomeMessage(outcome));
            }
            return 0;
        case kMsgDismissByEsc:
            if (!pinned) CloseWindow();
            return 0;
        case kMsgAutoHideBlur:
            if (autoHideOnBlur && !pinned && !closing) CloseWindow();
            return 0;
        case kMsgWheelZoom:
            ApplyWheelZoomDelta(static_cast<short>(wParam));
            return 0;
        case kMsgFontZoomKey:
            HandleFontZoomKey(wParam);
            return 0;
        case kMsgPinShortcut:
            pinned = !pinned;
            OverlayHookHub::Instance().UpdateFlags(hwnd, autoHideOnBlur, pinned);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case kMsgDictMissFallback:
            if (!closed.load() && !closing && pending && !batchGeneration) {
                operation.reset();
                StartEngineTranslation();
            }
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                if (!pinned) CloseWindow();
                return 0;
            }
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                if (wParam == 'C') {
                    singleClickCopyPending = false;
                    KillTimer(hwnd, kTimerSingleClickCopy);
                    CopyTranslationWithFlash();
                    return 0;
                }
                if (wParam == 'P') {
                    pinned = !pinned;
                    OverlayHookHub::Instance().UpdateFlags(hwnd, autoHideOnBlur, pinned);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                if (wParam == VK_OEM_PLUS || wParam == VK_ADD ||
                    wParam == VK_OEM_MINUS || wParam == VK_SUBTRACT ||
                    wParam == '0' || wParam == VK_NUMPAD0) {
                    HandleFontZoomKey(wParam);
                    return 0;
                }
            }
            break;
        case WM_MOUSEWHEEL: {
            const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                ApplyWheelZoomDelta(delta);
                return 0;
            }
            ApplyWheelScrollDelta(delta);
            return 0;
        }
        case WM_ACTIVATE:
            if (autoHideOnBlur && !pinned && !closing && LOWORD(wParam) == WA_INACTIVE &&
                !OverlayHookHub::Instance().Contains(reinterpret_cast<HWND>(lParam))) {
                CloseWindow();
                return 0;
            }
            break;
        case kMsgStreamPartial: {
            std::unique_ptr<std::wstring> text(reinterpret_cast<std::wstring*>(lParam));
            if (text && !closed.load() && !closing && pending && wParam == batchGeneration) {
                displayText = translatedPrefix + *text;
                MeasureAndResize();
            }
            return 0;
        }
        case kMsgStreamDone: {
            std::unique_ptr<TranslationResult> res(reinterpret_cast<TranslationResult*>(lParam));
            if (res && !closed.load() && !closing && pending && wParam == batchGeneration &&
                currentRun < batchEnd && batchEnd <= runs.size()) {
                pending = false;
                operation.reset();
                bool valid = res->success && res->translations.size() == batchEnd - currentRun;
                for (size_t i = currentRun; valid && i < batchEnd; ++i) {
                    const auto& item = res->translations[i - currentRun];
                    valid = item.id == L"s" + std::to_wstring(i + 1) && !IsBlankSegment(item.text);
                }
                if (valid) {
                    for (const auto& item : res->translations) {
                        translatedPrefix += item.text;
                        const size_t end = runs[currentRun++].end;
                        const size_t next = currentRun < runs.size() ? runs[currentRun].begin : preparedText.size();
                        translatedPrefix.append(preparedText, end, next - end);
                    }
                    displayText = translatedPrefix;
                    if (!res->detectedSourceLanguage.empty() && res->detectedSourceLanguage != L"und") {
                        detectedSourceLanguage = res->detectedSourceLanguage;
                    }
                    if (currentRun < runs.size()) {
                        pending = true;
                        MeasureAndResize();
                        TranslateNextBatch();
                        return 0;
                    }
                    completedSuccess = true;
                    errorBanner.clear();
                } else {
                    completedSuccess = false;
                    if (!res->partialText.empty()) {
                        displayText = translatedPrefix + res->partialText;
                    }
                    errorBanner = res->error.empty()
                        ? (IsChineseUi() ? L"翻译失败，请重试。" : L"Translation failed. Try again.")
                        : res->error;
                    scrollY = 0;
                }
                MeasureAndResize();
            }
            return 0;
        }
        case WM_NCDESTROY: {
            auto selfPin = shared_from_this();
            HWND origHwnd = hwnd;
            closing = true;
            singleClickCopyPending = false;
            if (origHwnd) {
                OverlayHookHub::Instance().Unregister(origHwnd);
                SetWindowLongPtrW(origHwnd, GWLP_USERDATA, 0);
            }
            FlushPendingFontPersist();
            CancelWork();
            if (origHwnd) {
                // Drain queued heap-allocated async payloads so closing mid-stream never leaks.
                MSG m = {};
                while (PeekMessageW(&m, origHwnd, kMsgStreamPartial, kMsgStreamPartial, PM_REMOVE)) {
                    delete reinterpret_cast<std::wstring*>(m.lParam);
                }
                while (PeekMessageW(&m, origHwnd, kMsgStreamDone, kMsgStreamDone, PM_REMOVE)) {
                    delete reinterpret_cast<TranslationResult*>(m.lParam);
                }
            }
            hwnd = nullptr;
            manager.CleanupClosed();
            return 0;
        }
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
        if (msg == WM_NCCREATE) {
            const auto* cs = reinterpret_cast<const CREATESTRUCTW*>(lParam);
            auto* inst = static_cast<OverlayInstance*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(inst));
            if (inst) inst->hwnd = hwnd;
            return TRUE;
        }
        auto* inst = reinterpret_cast<OverlayInstance*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!inst) return DefWindowProcW(hwnd, msg, wParam, lParam);
        // Pin lifetime across nested synchronous DestroyWindow / WM_NCDESTROY dispatch.
        auto selfPin = inst->shared_from_this();
        return inst->HandleMessage(msg, wParam, lParam);
    }

    static void EnsureClassRegistered() {
        static bool registered = false;
        if (registered) return;
        WNDCLASSEXW wc = {sizeof(wc)};
        wc.lpfnWndProc = &OverlayInstance::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kMinimalOverlayClassName;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.style = CS_DROPSHADOW | CS_DBLCLKS;
        RegisterClassExW(&wc);
        registered = true;
    }
};

MinimalTranslationOverlayManager::~MinimalTranslationOverlayManager() {
    CloseAll();
}

void MinimalTranslationOverlayManager::CleanupClosed() {
    overlays_.erase(
        std::remove_if(overlays_.begin(), overlays_.end(),
            [](const std::shared_ptr<OverlayInstance>& item) {
                return !item || !item->hwnd || !IsWindow(item->hwnd);
            }),
        overlays_.end());
}

void MinimalTranslationOverlayManager::CancelPendingSingleClickCopies() {
    for (auto& item : overlays_) {
        if (!item || !item->singleClickCopyPending) continue;
        item->singleClickCopyPending = false;
        if (item->hwnd && IsWindow(item->hwnd)) {
            KillTimer(item->hwnd, kTimerSingleClickCopy);
        }
    }
}

void MinimalTranslationOverlayManager::CloseAll() {
    auto copy = std::move(overlays_);
    overlays_.clear();
    // Unregister every overlay from the global low-level hooks up front so
    // none stay hooked while earlier overlays run FlushPendingFontPersist/Join.
    for (auto& item : copy) {
        if (item && item->hwnd) {
            OverlayHookHub::Instance().Unregister(item->hwnd);
        }
    }
    for (auto& item : copy) {
        if (item) item->CloseWindow(/*flushPendingCopy=*/false);
    }
}

size_t MinimalTranslationOverlayManager::ActiveCount() const {
    size_t count = 0;
    for (const auto& item : overlays_) {
        if (item && item->hwnd && IsWindow(item->hwnd)) ++count;
    }
    return count;
}

HWND MinimalTranslationOverlayManager::ShowTranslation(
    const std::wstring& sourceText,
    const TranslationLaunchContext& context,
    const TranslationSettings& settings,
    ExpandCallback onExpand,
    std::shared_ptr<ITranslationEngine> engineOverride) {
    CleanupClosed();
    while (overlays_.size() >= kMaxCoexistingOverlays) {
        auto evictIt = std::find_if(overlays_.begin(), overlays_.end(),
            [](const std::shared_ptr<OverlayInstance>& item) { return !item || !item->pinned; });
        if (evictIt == overlays_.end()) evictIt = overlays_.begin();
        auto oldest = *evictIt;
        overlays_.erase(evictIt);
        if (oldest) oldest->CloseWindow();
    }

    OverlayInstance::EnsureClassRegistered();
    auto inst = std::make_shared<OverlayInstance>(*this);
    inst->sourceText = sourceText;
    inst->context = context;
    const RECT& anchorRect = context.anchorRect;
    inst->workArea = MonitorWorkAreaForRect(anchorRect);
    inst->autoHideOnBlur = settings.minimalOverlayAutoHideOnBlur;
    inst->darkMode = IsSystemDarkMode();
    inst->fontDip = (std::clamp)(settings.minimalOverlayFontDip, kMinFontDip, kMaxFontDip);
    inst->launchSettings = settings;
    inst->engineOverride = std::move(engineOverride);
    inst->onExpand = std::move(onExpand);

    // Keep WS_EX_NOACTIVATE so left-click copy, drag, middle-click pin, and
    // right-click dismiss never steal foreground focus from the user's editor or
    // browser. Hover-scoped gestures (Esc, Ctrl+Wheel, Ctrl+ +/-/0, Ctrl+C/P) and
    // autoHideOnBlur clicks outside are routed via OverlayHookHub while open.
    const DWORD exStyle = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_NOACTIVATE;
    HWND hwnd = CreateWindowExW(
        exStyle,
        kMinimalOverlayClassName,
        L"",
        WS_POPUP | WS_CLIPCHILDREN,
        anchorRect.left, anchorRect.bottom + 8, 180, 44,
        nullptr, nullptr, GetModuleHandleW(nullptr), inst.get());
    if (!hwnd) return nullptr;

    SetLayeredWindowAttributes(hwnd, 0, kOverlayAlpha, LWA_ALPHA);
    const DWM_WINDOW_CORNER_PREFERENCE corner = DWMWCP_ROUND;
    DwmSetWindowAttribute(hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &corner, sizeof(corner));

    overlays_.push_back(inst);
    OverlayHookHub::Instance().Register(hwnd, inst->autoHideOnBlur, inst->pinned);
    inst->MeasureAndResize();
    ShowWindow(hwnd, SW_SHOWNOACTIVATE);

    SourcePreprocessOptions preOpts;
    preOpts.flattenNewlines = settings.preprocessFlattenNewlines;
    preOpts.splitIdentifiers = settings.preprocessSplitIdentifiers;
    preOpts.stripCodeComments = settings.preprocessStripCodeComments;
    preOpts.stripMarkdown = settings.preprocessStripMarkdown;
    inst->preparedText = preOpts.AnyEnabled()
        ? PreprocessTranslationSource(sourceText, preOpts)
        : sourceText;
    if (inst->preparedText.empty()) {
        inst->pending = false;
        inst->errorBanner = IsChineseUi()
            ? L"清理后的原文为空。"
            : L"Source text is empty after preprocessing.";
        inst->MeasureAndResize();
        return hwnd;
    }

    const std::wstring prose = inst->PrepareRuns();
    if (inst->runs.empty()) {
        inst->pending = false;
        inst->completedSuccess = true;
        inst->displayText = inst->preparedText;
        inst->MeasureAndResize();
        return hwnd;
    }
    TranslationRequest req;
    req.sourceLanguage = NormalizeLanguageCode(settings.sourceLanguage, true);
    req.targetLanguage = ResolveTargetLanguageForText(settings.targetLanguage, req.sourceLanguage, prose);
    inst->resolvedTargetLanguage = req.targetLanguage;
    req.preserveParagraphs = settings.preserveParagraphs;
    inst->pendingRequest = req;

    // Instant local offline dictionary quick-lookup for single English words -> zh-Hans.
    const bool allowDictQuickLookup =
        settings.offlineDictionaryQuickLookup && !inst->engineOverride &&
        (req.sourceLanguage == L"auto" || req.sourceLanguage == L"en") &&
        req.targetLanguage == L"zh-Hans" &&
        IsSingleEnglishWordCandidate(inst->preparedText) &&
        OfflineDictionaryStore::Shared().HasDictionaryFile();
    if (allowDictQuickLookup) {
        if (OfflineDictionaryStore::Shared().IsLoaded()) {
            if (const auto entry = OfflineDictionaryStore::Shared().Lookup(inst->preparedText)) {
                inst->pending = false;
                inst->completedSuccess = true;
                inst->detectedSourceLanguage = L"en";
                inst->displayText = inst->translatedPrefix + FormatOfflineDictionaryPlain(*entry) +
                    inst->preparedText.substr(inst->runs.front().end);
                inst->MeasureAndResize();
                return hwnd;
            }
        } else {
            // Cold-start decompression runs off the UI thread so the overlay paints immediately.
            std::weak_ptr<OverlayInstance> weakInst = inst;
            const std::wstring word = inst->preparedText;
            auto foundEntry = std::make_shared<std::optional<OfflineDictionaryEntry>>();
            inst->operation = AsyncHttpRequest::StartTask(
                [word, foundEntry](const std::atomic<bool>& cancelled) -> HttpResponse {
                    if (cancelled.load()) return HttpResponse{0, {}, {}, {}, L"Request cancelled."};
                    *foundEntry = OfflineDictionaryStore::Shared().Lookup(word);
                    return HttpResponse{200, {}, {}, {}, {}};
                },
                [weakInst, hwnd, foundEntry](HttpResponse resp) {
                    auto self = weakInst.lock();
                    if (!self || self->closed.load()) return;
                    if (resp.error.empty() && foundEntry->has_value()) {
                        auto* res = new TranslationResult();
                        res->success = true;
                        res->detectedSourceLanguage = L"en";
                        res->translations.push_back({L"s1", FormatOfflineDictionaryPlain(**foundEntry)});
                        if (!PostMessageW(hwnd, kMsgStreamDone, 0, reinterpret_cast<LPARAM>(res))) {
                            delete res;
                        }
                    } else {
                        // Fall back to the active translation engine on miss or
                        // cold-start dictionary task error so the overlay never stalls.
                        PostMessageW(hwnd, kMsgDictMissFallback, 0, 0);
                    }
                });
            return hwnd;
        }
    }

    inst->StartEngineTranslation();
    return hwnd;
}

} // namespace translation
