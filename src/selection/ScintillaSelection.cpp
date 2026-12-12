#include "ScintillaSelection.h"

#include "ClipboardCopyPolicy.h"
#include "ClipboardCopyTransaction.h"
#include "SelectionReplacementController.h"
#include "core/WideTextOps.h"

#include <algorithm>
#include <optional>

namespace selection {
namespace {

// Scintilla's public message API (https://www.scintilla.org/ScintillaDoc.html).
// Only scalar messages work across processes. Treat the document token as an
// opaque ID, and never pass a local text buffer to a foreign editor.
constexpr UINT kGetCharAt = 2007, kGetCodePage = 2137, kGetReadOnly = 2140;
constexpr UINT kGetSelectionStart = 2143, kGetSelectionEnd = 2145, kGetDocPointer = 2357;
constexpr UINT kGetSelectionMode = 2423, kGetSelections = 2570;
constexpr UINT kGetCaretVirtualSpace = 2581, kGetAnchorVirtualSpace = 2583;
// Each byte is a bounded cross-process message. Use protected copy for long
// selections, then allow more time to confirm the copied bytes independently.
constexpr size_t kMaxDirectBytes = 8192;
constexpr size_t kMaxVerifyBytes = 32768;

struct EditorRead {
    HWND editor;
    ULONGLONG deadline;
    std::stop_token stop;

    std::optional<DWORD_PTR> Query(UINT message, WPARAM param = 0) const {
        const auto now = GetTickCount64();
        if (stop.stop_requested() || now >= deadline) return {};
        DWORD_PTR value = 0;
        const auto timeout = static_cast<UINT>((std::min<ULONGLONG>)(deadline - now, 50));
        if (!SendMessageTimeoutW(editor, message, param, 0, SMTO_BLOCK | SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
                                 timeout, &value)) return {};
        return value;
    }

    std::optional<NativeSelectionRange> Range() const {
        if (!IsWindowEnabled(editor) || Query(kGetSelections) != 1 || Query(kGetSelectionMode) != 0 ||
            Query(kGetCaretVirtualSpace) != 0 || Query(kGetAnchorVirtualSpace) != 0) return {};
        const auto doc = Query(kGetDocPointer);
        const auto start = Query(kGetSelectionStart);
        const auto end = Query(kGetSelectionEnd);
        if (!doc || !*doc || !start || !end || *end < *start || *end > UINT_MAX) return {};
        return NativeSelectionRange{{}, static_cast<unsigned>(*start), static_cast<unsigned>(*end), *doc};
    }

    std::wstring Text(const NativeSelectionRange& range) const {
        const auto size = range.end - range.start;
        if (!size || size > kMaxVerifyBytes) return {};
        const auto cp = Query(kGetCodePage);
        if (!cp || *cp > UINT_MAX) return {};
        std::string bytes(size, '\0');
        for (unsigned i = 0; i < size; ++i) {
            const auto ch = Query(kGetCharAt, range.start + i);
            if (!ch || !(*ch & 0xff)) return {};
            bytes[i] = static_cast<char>(*ch & 0xff);
        }
        if (Query(kGetCodePage) != cp || Range() != range) return {};
        std::wstring text(size, L'\0');
        const int units = MultiByteToWideChar(static_cast<UINT>(*cp), MB_ERR_INVALID_CHARS,
                                               bytes.data(), static_cast<int>(size), text.data(), static_cast<int>(size));
        if (!units) return {};
        text.resize(units);
        return text;
    }
};

} // namespace

bool IsScintillaEditor(HWND window) {
    wchar_t name[32] = {};
    return window && GetClassNameW(window, name, ARRAYSIZE(name)) && _wcsicmp(name, L"Scintilla") == 0;
}

SelectionAcquisitionResult AcquireScintillaSelection(
    const SelectionTargetSnapshot& snapshot, ClipboardCopyTransaction& clipboard, std::stop_token stop) {
    SelectionAcquisitionResult result;
    result.generation = snapshot.generation;
    result.cursor = snapshot.cursor;
    result.anchorRect = CursorAnchorRect(snapshot.cursor);
    const auto focused = [&] {
        GUITHREADINFO info{sizeof(info)};
        DWORD pid = 0;
        return !stop.stop_requested() && TopLevelWindow(GetForegroundWindow()) == snapshot.topLevelWindow &&
            GetWindowThreadProcessId(snapshot.focusWindow, &pid) == snapshot.foregroundThreadId &&
            pid == snapshot.processId && GetGUIThreadInfo(snapshot.foregroundThreadId, &info) &&
            info.hwndFocus == snapshot.focusWindow && TopLevelWindow(info.hwndFocus) == snapshot.topLevelWindow;
    };
    if (!focused()) {
        result.error = SelectionAcquisitionError::TargetChanged;
        return result;
    }
    const EditorRead read{snapshot.focusWindow, (std::min)(snapshot.deadlineTick, GetTickCount64() + 250), stop};
    const auto range = read.Range();
    if (range && range->start == range->end) {
        // Scintilla can copy the entire line at an empty caret.
        result.error = SelectionAcquisitionError::NoSelection;
        return result;
    }
    if (range && range->end - range->start <= kMaxDirectBytes) result.content.plainText = read.Text(*range);
    if (!result.content.plainText.empty() && focused()) {
        result.error = SelectionAcquisitionError::None;
        result.source = SelectionAcquisitionSource::Scintilla;
        result.diagnosticCode = L"SCINTILLA_SELECTION";
        if (read.Query(kGetReadOnly) == 0) result.nativeRange = std::make_shared<NativeSelectionRange>(*range);
    } else if (snapshot.copyFallbackEnabled && focused() && !ShouldSuppressSyntheticCopyForTarget(snapshot.topLevelWindow)) {
        if (range && EditorRead{snapshot.focusWindow, snapshot.deadlineTick, stop}.Range() != range) {
            result.error = SelectionAcquisitionError::TargetChanged;
            return result;
        }
        result = clipboard.Acquire(snapshot);
        if (range && IsSelectionResultSuccess(result) && focused() &&
            result.clipboardDisposition == ClipboardDisposition::Restored) {
            const EditorRead check{snapshot.focusWindow, (std::min)(snapshot.deadlineTick, GetTickCount64() + 350), stop};
            if (check.Range() != range) {
                result.error = SelectionAcquisitionError::TargetChanged;
            } else if (check.Query(kGetReadOnly) == 0 && !result.content.plainText.empty() &&
                       WideNormalizeNewlines(check.Text(*range)) == WideNormalizeNewlines(result.content.plainText)) {
                result.nativeRange = std::make_shared<NativeSelectionRange>(*range);
            }
        }
    } else {
        result.error = focused() ? SelectionAcquisitionError::UiaSelectionUnavailable : SelectionAcquisitionError::TargetChanged;
    }
    return result;
}

bool VerifyScintillaSelection(const SelectionReplacementTarget& target, std::stop_token stop) {
    const EditorRead read{target.focusWindow, GetTickCount64() + 350, stop};
    if (!target.nativeRange || !IsScintillaEditor(read.editor) || read.Query(kGetReadOnly) != 0 ||
        read.Range() != *target.nativeRange) return false;
    const auto text = read.Text(*target.nativeRange);
    return !text.empty() && WideNormalizeNewlines(text) == WideNormalizeNewlines(target.originalSelectionText);
}

} // namespace selection
