#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace browser_companion { struct ExpectedDocumentTarget; }

namespace selection {

struct NativeSelectionRange;

struct SelectionReplacementTarget {
    HWND topLevelWindow = nullptr;
    HWND focusWindow = nullptr;
    DWORD processId = 0;
    std::wstring originalSourceText; // Displayed source, possibly Markdown.
    std::wstring originalSelectionText; // Plain text captured from the application.

    std::shared_ptr<const browser_companion::ExpectedDocumentTarget> browserDocument;
    std::shared_ptr<const NativeSelectionRange> nativeRange;

    bool IsPopulated() const noexcept {
        return topLevelWindow && focusWindow && processId != 0 &&
            !originalSourceText.empty() && !originalSelectionText.empty() && (browserDocument || nativeRange);
    }

    void Clear() noexcept { *this = {}; }
};

enum class ReplacementOutcome {
    Succeeded,
    InvalidTarget,
    SourceModified,
    FocusRestoreFailed,
    ClipboardBusy,
    PasteFailed,
};

// A non-activating overlay must never bring an old selection's application forward.
enum class ReplacementFocus { Restore, RequireCurrent };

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
    std::function<void(ReplacementOutcome)> onComplete,
    ReplacementFocus focus = ReplacementFocus::Restore);

// Joins any in-flight replacement worker cleanly before process exit.
void ShutdownSelectionReplacement();

std::wstring ReplacementOutcomeMessage(ReplacementOutcome outcome);

} // namespace selection
