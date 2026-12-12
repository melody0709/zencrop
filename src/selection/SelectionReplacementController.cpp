#include "SelectionReplacementController.h"

#include "ClipboardDataSnapshot.h"
#include "SelectionTextAcquirer.h"
#include "translation/TranslationTextUtils.h"

#include <objbase.h>
#include <ole2.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

namespace selection {
namespace {

constexpr DWORD kFocusWaitMs = 350;
constexpr DWORD kPasteSettleMs = 420;
constexpr int kClipboardRetries = 10;
constexpr int kOleGetRetries = 5;
constexpr DWORD kClipboardRetryDelayMs = 15;

struct ReplacementRunnerState {
    std::mutex mutex;
    std::jthread worker;
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> inFlight{false};
};

ReplacementRunnerState& RunnerState() {
    static ReplacementRunnerState state;
    return state;
}

struct OleInitGuard {
    HRESULT hr = E_FAIL;
    OleInitGuard() : hr(OleInitialize(nullptr)) {}
    ~OleInitGuard() {
        if (SUCCEEDED(hr)) OleUninitialize();
    }
};

struct MessageOwnerGuard {
    HWND hwnd = nullptr;
    MessageOwnerGuard() {
        hwnd = CreateWindowExW(
            0, L"STATIC", L"", 0, 0, 0, 0, 0,
            HWND_MESSAGE, nullptr, GetModuleHandleW(nullptr), nullptr);
    }
    ~MessageOwnerGuard() {
        if (hwnd) DestroyWindow(hwnd);
    }
};

void PumpStaMessages() noexcept {
    MSG msg = {};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

void SleepWithStaPump(DWORD totalMs, const std::atomic<bool>& stopFlag) noexcept {
    const ULONGLONG deadline = GetTickCount64() + totalMs;
    while (!stopFlag.load(std::memory_order_acquire)) {
        PumpStaMessages();
        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;
        const DWORD remaining = static_cast<DWORD>((std::min<ULONGLONG>)(deadline - now, 15));
        MsgWaitForMultipleObjectsEx(0, nullptr, remaining, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    }
    PumpStaMessages();
}

bool IsTargetFocused(const SelectionReplacementTarget& target) noexcept {
    if (TopLevelWindow(GetForegroundWindow()) != target.topLevelWindow) return false;
    DWORD pid = 0;
    const DWORD threadId = GetWindowThreadProcessId(target.topLevelWindow, &pid);
    GUITHREADINFO info{sizeof(info)};
    return threadId && pid == target.processId && GetGUIThreadInfo(threadId, &info) &&
        info.hwndFocus == target.focusWindow && TopLevelWindow(info.hwndFocus) == target.topLevelWindow;
}

bool OpenClipboardWithRetry(HWND owner) noexcept {
    for (int i = 0; i < kClipboardRetries; ++i) {
        if (OpenClipboard(owner)) return true;
        PumpStaMessages();
        Sleep(kClipboardRetryDelayMs);
    }
    return false;
}

bool WriteClipboardUnicodeText(HWND owner, const std::wstring& text, DWORD originalSeq,
                               bool wasEmpty, const SelectionReplacementTarget& target,
                               DWORD& writtenSeq) {
    const size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes);
    if (!mem) return false;
    void* dst = GlobalLock(mem);
    if (!dst) {
        GlobalFree(mem);
        return false;
    }
    std::memcpy(dst, text.c_str(), bytes);
    GlobalUnlock(mem);
    bool changed = false;
    if (OpenClipboardWithRetry(owner)) {
        if (GetClipboardSequenceNumber() == originalSeq &&
            (CountClipboardFormats() == 0) == wasEmpty &&
            !RunnerState().shuttingDown.load() && IsTargetFocused(target) && EmptyClipboard()) {
            changed = true;
            if (SetClipboardData(CF_UNICODETEXT, mem)) mem = nullptr;
        }
        CloseClipboard();
    }
    if (mem) GlobalFree(mem);
    if (changed) {
        const DWORD seq = GetClipboardSequenceNumber();
        if (GetClipboardOwner() == owner) writtenSeq = seq;
    }
    return !mem && writtenSeq != 0;
}

void RestoreClipboardBestEffort(
    HWND owner, bool wasEmpty, bool hasBackup, IDataObject* dataObject, DWORD expectedSeq) {
    if (GetClipboardSequenceNumber() != expectedSeq) return;
    if (wasEmpty) {
        if (OpenClipboardWithRetry(owner)) {
            if (GetClipboardSequenceNumber() == expectedSeq) {
                EmptyClipboard();
            }
            CloseClipboard();
        }
        return;
    }
    if (!hasBackup || !dataObject) return;
    for (int i = 0; i < kClipboardRetries; ++i) {
        if (GetClipboardSequenceNumber() != expectedSeq) return;
        const HRESULT setHr = OleSetClipboard(dataObject);
        if (SUCCEEDED(setHr)) {
            for (int j = 0; j < kClipboardRetries; ++j) {
                PumpStaMessages();
                if (SUCCEEDED(OleFlushClipboard())) return;
                Sleep(kClipboardRetryDelayMs);
            }
            // Flush did not complete before OleUninitialize(); detach delayed
            // rendering ownership cleanly so teardown does not dangle.
            if (OleIsCurrentClipboard(dataObject) == S_OK) OleSetClipboard(nullptr);
            PumpStaMessages();
            return;
        }
        PumpStaMessages();
        Sleep(kClipboardRetryDelayMs);
    }
}

bool SendCtrlVInput() {
    std::vector<INPUT> inputs;
    auto pushKey = [&](WORD vk, DWORD flags) {
        INPUT in = {};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
        in.ki.dwFlags = flags;
        if (vk == VK_RMENU || vk == VK_RCONTROL || vk == VK_LWIN || vk == VK_RWIN) {
            in.ki.dwFlags |= KEYEVENTF_EXTENDEDKEY;
        }
        inputs.push_back(in);
    };
    // Release specific left/right modifiers before injecting Ctrl+V (no duplicate generic VK_MENU/VK_SHIFT).
    for (const WORD mod : {VK_LMENU, VK_RMENU, VK_LSHIFT, VK_RSHIFT, VK_LWIN, VK_RWIN}) {
        if ((GetAsyncKeyState(mod) & 0x8000) != 0) {
            pushKey(mod, KEYEVENTF_KEYUP);
        }
    }
    const size_t ctrlDownIndex = inputs.size();
    pushKey(VK_CONTROL, 0);
    pushKey('V', 0);
    pushKey('V', KEYEVENTF_KEYUP);
    pushKey(VK_CONTROL, KEYEVENTF_KEYUP);
    const UINT sent = SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    if (sent == inputs.size()) return true;
    // Safety release if VK_CONTROL down was injected but VK_CONTROL up was not.
    if (sent > ctrlDownIndex) {
        INPUT ctrlUp = {};
        ctrlUp.type = INPUT_KEYBOARD;
        ctrlUp.ki.wVk = VK_CONTROL;
        ctrlUp.ki.wScan = static_cast<WORD>(MapVirtualKeyW(VK_CONTROL, MAPVK_VK_TO_VSC));
        ctrlUp.ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(1, &ctrlUp, sizeof(INPUT));
    }
    return false;
}

bool WaitForTargetForeground(
    const SelectionReplacementTarget& target, DWORD timeoutMs, const std::atomic<bool>& stopFlag) {
    const HWND targetTopLevel = target.topLevelWindow;
    if (!IsWindow(targetTopLevel) || IsIconic(targetTopLevel)) return false;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    SetForegroundWindow(targetTopLevel);
    while (GetTickCount64() <= deadline && !stopFlag.load(std::memory_order_acquire)) {
        if (IsTargetFocused(target)) return true;
        PumpStaMessages();
        Sleep(15);
    }
    return IsTargetFocused(target);
}

} // namespace

bool CanApplySelectionReplacement(
    const SelectionReplacementTarget& target,
    const std::wstring& currentSourceText,
    bool pinned) noexcept {
    if (pinned || !target.IsPopulated()) return false;
    if (!IsWindow(target.topLevelWindow) || IsIconic(target.topLevelWindow) ||
        !IsWindow(target.focusWindow) || TopLevelWindow(target.focusWindow) != target.topLevelWindow) {
        return false;
    }
    DWORD pid = 0;
    GetWindowThreadProcessId(target.topLevelWindow, &pid);
    if (pid != target.processId) return false;
    return currentSourceText == target.originalSourceText;
}

void ApplySelectionReplacementAsync(
    SelectionReplacementTarget target,
    std::wstring replacementText,
    std::function<void(ReplacementOutcome)> onComplete,
    ReplacementFocus focus) {
    if (replacementText.empty() || !CanApplySelectionReplacement(target, target.originalSourceText, false)) {
        if (onComplete) onComplete(ReplacementOutcome::InvalidTarget);
        return;
    }
    auto& runner = RunnerState();
    if (runner.shuttingDown.load(std::memory_order_acquire)) {
        if (onComplete) onComplete(ReplacementOutcome::InvalidTarget);
        return;
    }
    if (runner.inFlight.exchange(true, std::memory_order_acq_rel)) {
        if (onComplete) onComplete(ReplacementOutcome::ClipboardBusy);
        return;
    }

    std::jthread prevWorker;
    {
        std::lock_guard<std::mutex> lock(runner.mutex);
        if (runner.shuttingDown.load(std::memory_order_acquire)) {
            runner.inFlight.store(false, std::memory_order_release);
            if (onComplete) onComplete(ReplacementOutcome::InvalidTarget);
            return;
        }
        prevWorker = std::move(runner.worker);
        runner.worker = std::jthread([target = std::move(target),
                                      replacementText = std::move(replacementText),
                                      onComplete = std::move(onComplete), focus](std::stop_token stop) mutable {
            struct InFlightGuard {
                std::atomic<bool>& flag;
                ~InFlightGuard() noexcept { flag.store(false, std::memory_order_release); }
            } inFlightGuard{RunnerState().inFlight};

            ReplacementOutcome outcome = ReplacementOutcome::Succeeded;
            const auto& shuttingDown = RunnerState().shuttingDown;
            {
                // Declare OleInitGuard BEFORE ClipboardDataSnapshot so snapshot's
                // COM DataObject releases strictly before OleUninitialize().
                OleInitGuard oleGuard;
                MessageOwnerGuard ownerGuard;
                if (FAILED(oleGuard.hr) || !ownerGuard.hwnd) {
                    outcome = ReplacementOutcome::ClipboardBusy;
                } else if (focus == ReplacementFocus::RequireCurrent
                               ? !IsTargetFocused(target)
                               : !WaitForTargetForeground(target, kFocusWaitMs, shuttingDown)) {
                    outcome = ReplacementOutcome::FocusRestoreFailed;
                } else {
                    const DWORD originalSeq = GetClipboardSequenceNumber();
                    const bool wasEmpty = (CountClipboardFormats() == 0);
                    ClipboardDataSnapshot snapshot;
                    bool hasBackup = false;
                    if (!wasEmpty) {
                        for (int attempt = 0;
                             attempt < kOleGetRetries && !hasBackup &&
                             !shuttingDown.load(std::memory_order_acquire);
                             ++attempt) {
                            IDataObject* liveClipboard = nullptr;
                            if (SUCCEEDED(OleGetClipboard(&liveClipboard)) && liveClipboard) {
                                hasBackup = snapshot.Capture(liveClipboard);
                                liveClipboard->Release();
                                if (hasBackup) break;
                            }
                            PumpStaMessages();
                            Sleep(kClipboardRetryDelayMs);
                        }
                        if (!hasBackup && !shuttingDown.load(std::memory_order_acquire)) {
                            // Fall back to direct OpenClipboard/EnumClipboardFormats snapshot
                            // (which has its own 20-attempt retry loop).
                            hasBackup = snapshot.Capture(nullptr);
                        }
                    }

                    if (originalSeq == 0 || GetClipboardSequenceNumber() != originalSeq ||
                        (!wasEmpty && (!hasBackup || snapshot.Gap() == ClipboardSnapshotGap::ContentDropped))) {
                        outcome = ReplacementOutcome::ClipboardBusy;
                    } else if (stop.stop_requested() || !IsTargetFocused(target)) {
                        outcome = ReplacementOutcome::FocusRestoreFailed;
                    } else if (!VerifyReplacementSelection(target, stop)) {
                        outcome = ReplacementOutcome::SourceModified;
                    } else {
                        DWORD seqAfterWrite = 0;
                        if (!WriteClipboardUnicodeText(ownerGuard.hwnd, replacementText, originalSeq,
                                                       wasEmpty, target, seqAfterWrite)) {
                            outcome = ReplacementOutcome::ClipboardBusy;
                        } else if (!VerifyReplacementSelection(target, stop)) {
                            // Opening the clipboard may have retried, and EmptyClipboard
                            // synchronously notifies the old owner. Either can move the selection.
                            outcome = ReplacementOutcome::SourceModified;
                        } else if (stop.stop_requested() || !IsTargetFocused(target)) {
                            outcome = ReplacementOutcome::FocusRestoreFailed;
                        } else if (GetClipboardSequenceNumber() != seqAfterWrite) {
                            outcome = ReplacementOutcome::ClipboardBusy;
                        } else if (!SendCtrlVInput()) {
                            outcome = ReplacementOutcome::PasteFailed;
                        } else {
                            SleepWithStaPump(kPasteSettleMs, shuttingDown);
                        }
                        // EmptyClipboard may have succeeded even when SetClipboardData failed.
                        if (seqAfterWrite != 0) {
                            RestoreClipboardBestEffort(
                                ownerGuard.hwnd, wasEmpty, hasBackup, snapshot.DataObject(), seqAfterWrite);
                        }
                    }
                }
            }
            if (onComplete) onComplete(outcome);
        });
    }
    if (prevWorker.joinable()) prevWorker.join();
}

void ShutdownSelectionReplacement() {
    auto& runner = RunnerState();
    runner.shuttingDown.store(true, std::memory_order_release);
    std::jthread toJoin;
    {
        std::lock_guard<std::mutex> lock(runner.mutex);
        toJoin = std::move(runner.worker);
    }
    if (toJoin.joinable()) {
        toJoin.request_stop();
        toJoin.join();
    }
}

std::wstring ReplacementOutcomeMessage(ReplacementOutcome outcome) {
    const bool zh = translation::IsChineseUi(); // IsChinese
    switch (outcome) {
    case ReplacementOutcome::Succeeded:
        return zh ? L"已替换为译文。" : L"Replaced selected text with translation.";
    case ReplacementOutcome::SourceModified:
        return zh ? L"原选区已改变或无法核实，已取消替换。" : L"The original selection changed or could not be verified. Replacement cancelled.";
    case ReplacementOutcome::FocusRestoreFailed:
        return zh ? L"未能切回原应用窗口，已取消替换。" : L"Could not return focus to the original application.";
    case ReplacementOutcome::ClipboardBusy:
        return zh ? L"剪贴板正被占用，替换失败。" : L"Clipboard is busy; replacement failed.";
    case ReplacementOutcome::PasteFailed:
        return zh ? L"当前位置无法粘贴译文。" : L"Could not paste the translation into the target.";
    case ReplacementOutcome::InvalidTarget:
    default:
        return zh ? L"原窗口已不可用，无法替换。" : L"The original target window is no longer available.";
    }
}

} // namespace selection
