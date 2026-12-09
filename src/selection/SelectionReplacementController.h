#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace selection {

struct SelectionReplacementTarget {
    HWND topLevelWindow = nullptr;
    HWND focusWindow = nullptr;
    DWORD processId = 0;
    std::wstring originalSourceText;

    bool IsPopulated() const noexcept {
        return topLevelWindow != nullptr && processId != 0 && !originalSourceText.empty();
    }

    void Clear() noexcept {
        topLevelWindow = nullptr;
        focusWindow = nullptr;
        processId = 0;
        originalSourceText.clear();
    }
};

enum class ReplacementOutcome {
    Succeeded,
    InvalidTarget,
    SourceModified,
    FocusRestoreFailed,
    ClipboardBusy,
    PasteFailed,
};

// Pure validation helper: confirms the target window still exists, belongs to
// the captured process, and the user has not edited the source text.
bool CanApplySelectionReplacement(
    const SelectionReplacementTarget& target,
    const std::wstring& currentSourceText,
    bool pinned) noexcept;

// Executes a verified clipboard-safe paste back into `target` on a background
// worker thread. Restores the user's previous clipboard unless another process
// modified the clipboard in the meantime.
void ApplySelectionReplacementAsync(
    SelectionReplacementTarget target,
    std::wstring replacementText,
    std::function<void(ReplacementOutcome)> onComplete);

// Joins any in-flight replacement worker cleanly before process exit.
void ShutdownSelectionReplacement();

std::wstring ReplacementOutcomeMessage(ReplacementOutcome outcome);

} // namespace selection
