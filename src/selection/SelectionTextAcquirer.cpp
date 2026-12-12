#include "SelectionTextAcquirer.h"
#include "SelectionReplacementController.h"
#include "ScintillaSelection.h"

#include "ClipboardCopyPolicy.h"
#include "ClipboardCopyTransaction.h"
#include "AppMessages.h"
#include "detect/BrowserDomDetector.h"
#include "net/BrowserCompanionBridge.h"

#include <uiautomation.h>
#include <wrl/client.h>
#include <stop_token>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace selection {
namespace {

using Microsoft::WRL::ComPtr;

constexpr DWORD kUiaConnectionTimeoutMs = 400;
constexpr DWORD kUiaTransactionTimeoutMs = 700;
constexpr DWORD kUiaWorkflowBudgetMs = 850;
constexpr DWORD kUiaWaitSliceMs = 12;
constexpr DWORD kUiaWorkerShutdownWaitMs = 500;
// A cold accessibility provider answers the first query with no text pattern at
// all while it is still building its tree, and it answers in milliseconds -- it
// does not consume kUiaWorkflowBudgetMs. Measured against Edge on an 8000-node
// page, the first query returned UIA_TEXT_PATTERN_UNAVAILABLE in well under
// 150ms; the following attempts then returned the selected text with *empty*
// line rectangles before finally returning real ones. Text without geometry
// still resolves the anchor to the cursor point, so the retry has to outlast
// both stages. This gap is an order of magnitude above a single failure latency
// and still leaves several attempts inside the workflow budget.
constexpr DWORD kUiaColdRetryBackoffMs = 100;
constexpr int kMaximumPatternParentDepth = 12;
constexpr int kMaximumIdentityParentDepth = 32;

enum class CandidateStatus {
    Success,
    NoSelection,
    Secure,
    TooLong,
    Unavailable,
};

struct CandidateResult {
    CandidateStatus status = CandidateStatus::Unavailable;
    bool exactEditorText = false;
    std::wstring text;
    std::vector<RECT> rectangles;
    std::shared_ptr<const NativeSelectionRange> nativeRange;
    std::wstring diagnosticCode;
};

SelectionAcquisitionResult BaseResult(
    const SelectionTargetSnapshot& snapshot) {
    SelectionAcquisitionResult result;
    result.generation = snapshot.generation;
    result.cursor = snapshot.cursor;
    result.anchorRect = CursorAnchorRect(snapshot.cursor);
    result.clipboardDisposition = ClipboardDisposition::Untouched;
    return result;
}

enum class NativeIdentity {
    Absent,
    MatchesTarget,
    MismatchesTarget,
};

NativeIdentity ElementNativeIdentity(
    IUIAutomationElement* element,
    const SelectionTargetSnapshot& snapshot) {
    if (!element) return NativeIdentity::MismatchesTarget;
    UIA_HWND nativeValue = nullptr;
    if (FAILED(element->get_CurrentNativeWindowHandle(&nativeValue)) ||
        !nativeValue) {
        return NativeIdentity::Absent;
    }
    const HWND nativeWindow = static_cast<HWND>(nativeValue);
    return TopLevelWindow(nativeWindow) == snapshot.topLevelWindow
        ? NativeIdentity::MatchesTarget
        : NativeIdentity::MismatchesTarget;
}

bool SameAutomationElement(
    IUIAutomation* automation,
    IUIAutomationElement* left,
    IUIAutomationElement* right) {
    if (!automation || !left || !right) return false;
    BOOL same = FALSE;
    return SUCCEEDED(automation->CompareElements(left, right, &same)) && same;
}

CandidateStatus ElementSecurityStatus(IUIAutomationElement* element) {
    if (!element) return CandidateStatus::Unavailable;
    BOOL isPassword = FALSE;
    const HRESULT passwordResult = element->get_CurrentIsPassword(&isPassword);
    if (SUCCEEDED(passwordResult) && isPassword) {
        return CandidateStatus::Secure;
    }
    CONTROLTYPEID controlType = 0;
    const HRESULT typeResult = element->get_CurrentControlType(&controlType);
    if (FAILED(passwordResult) && SUCCEEDED(typeResult) &&
        controlType == UIA_EditControlTypeId) {
        return CandidateStatus::Secure;
    }
    return CandidateStatus::Unavailable;
}

bool CapturedTargetIdentityStillValid(
    const SelectionTargetSnapshot& snapshot) {
    if (!snapshot.topLevelWindow || !IsWindow(snapshot.topLevelWindow) ||
        TopLevelWindow(snapshot.topLevelWindow) != snapshot.topLevelWindow) {
        return false;
    }
    DWORD processId = 0;
    const DWORD threadId = GetWindowThreadProcessId(
        snapshot.topLevelWindow, &processId);
    return threadId != 0 && processId == snapshot.processId &&
        threadId == snapshot.foregroundThreadId;
}

void AppendBoundingRectangles(
    IUIAutomationTextRange* range, std::vector<RECT>& rectangles) {
    if (!range) return;
    SAFEARRAY* bounds = nullptr;
    if (FAILED(range->GetBoundingRectangles(&bounds)) || !bounds) return;
    if (SafeArrayGetDim(bounds) != 1) {
        SafeArrayDestroy(bounds);
        return;
    }
    LONG lower = 0;
    LONG upper = -1;
    if (FAILED(SafeArrayGetLBound(bounds, 1, &lower)) ||
        FAILED(SafeArrayGetUBound(bounds, 1, &upper)) ||
        upper < lower || ((upper - lower + 1) % 4) != 0) {
        SafeArrayDestroy(bounds);
        return;
    }
    double* values = nullptr;
    if (FAILED(SafeArrayAccessData(bounds,
            reinterpret_cast<void**>(&values))) || !values) {
        SafeArrayDestroy(bounds);
        return;
    }
    const LONG count = upper - lower + 1;
    for (LONG index = 0; index + 3 < count; index += 4) {
        const double x = values[index];
        const double y = values[index + 1];
        const double width = values[index + 2];
        const double height = values[index + 3];
        if (!std::isfinite(x) || !std::isfinite(y) ||
            !std::isfinite(width) || !std::isfinite(height) ||
            width <= 0.0 || height <= 0.0 ||
            std::abs(x) > 10000000.0 || std::abs(y) > 10000000.0 ||
            width > 10000000.0 || height > 10000000.0) {
            continue;
        }
        const double right = x + width;
        const double bottom = y + height;
        if (!std::isfinite(right) || !std::isfinite(bottom) ||
            right > static_cast<double>((std::numeric_limits<LONG>::max)()) ||
            bottom > static_cast<double>((std::numeric_limits<LONG>::max)()) ||
            x < static_cast<double>((std::numeric_limits<LONG>::min)()) ||
            y < static_cast<double>((std::numeric_limits<LONG>::min)())) {
            continue;
        }
        RECT rectangle = {
            static_cast<LONG>(std::lround(x)),
            static_cast<LONG>(std::lround(y)),
            static_cast<LONG>(std::lround(right)),
            static_cast<LONG>(std::lround(bottom)),
        };
        if (rectangle.right > rectangle.left &&
            rectangle.bottom > rectangle.top &&
            MonitorFromRect(&rectangle, MONITOR_DEFAULTTONULL)) {
            rectangles.push_back(rectangle);
        }
    }
    SafeArrayUnaccessData(bounds);
    SafeArrayDestroy(bounds);
}

// A virtual edit can share a text provider with the surrounding transcript.
// Moving backwards by character may cross the editor boundary. Measure only
// within this editor's DocumentRange, retaining lengths, never the prefix.
bool EditorOffset(IUIAutomationTextRange* document, IUIAutomationTextRange* selected,
                  TextPatternRangeEndpoint endpoint, std::wstring& text, NativeSelectionRange& location) {
    constexpr int limit = static_cast<int>(kMaxSelectionTextUnits * 2);
    const bool atStart = endpoint == TextPatternRangeEndpoint_Start;
    auto& position = atStart ? location.start : location.end;
    int order = 0;
    if (FAILED(selected->CompareEndpoints(endpoint, document, TextPatternRangeEndpoint_Start, &order)) ||
        order < 0) return false;
    if (order == 0) {
        position = 0;
        return true;
    }
    if (FAILED(selected->CompareEndpoints(endpoint, document, TextPatternRangeEndpoint_End, &order))) return false;
    // Select All can end just beyond the editor's terminal insertion point.
    // Never expand into the transcript. Accept only the exact in-editor suffix.
    const bool beyondEnd = order > 0;
    if (beyondEnd && atStart) return false;
    ComPtr<IUIAutomationTextRange> prefix;
    if (FAILED(document->Clone(&prefix)) || !prefix) return false;
    if (!beyondEnd &&
        (FAILED(prefix->MoveEndpointByRange(TextPatternRangeEndpoint_End, selected, endpoint)) ||
         FAILED(prefix->CompareEndpoints(TextPatternRangeEndpoint_Start, document, TextPatternRangeEndpoint_Start, &order)) ||
         order != 0 ||
         FAILED(prefix->CompareEndpoints(TextPatternRangeEndpoint_End, selected, endpoint, &order)) ||
         order != 0)) return false;
    BSTR value = nullptr;
    const HRESULT hr = prefix->GetText(limit + 1, &value);
    const UINT length = SysStringLen(value);
    const auto release = std::unique_ptr<OLECHAR, decltype(&SysFreeString)>(value, SysFreeString);
    if (FAILED(hr) || !length || length > limit) return false;
    if (!atStart) return location.FinishEditorRange({value, length}, beyondEnd, text);
    position = length;
    return true;
}

bool IsWin32Edit(HWND window) {
    wchar_t name[32] = {};
    return window && GetClassNameW(window, name, ARRAYSIZE(name)) && _wcsicmp(name, L"Edit") == 0;
}

std::shared_ptr<const NativeSelectionRange> CaptureNativeRange(
    IUIAutomationElement* element, IUIAutomationTextPattern* pattern,
    IUIAutomationTextRange* selected, std::wstring& text, bool& exactEditorText) {
    ComPtr<IUIAutomationTextRange> document;
    ComPtr<IUIAutomationTextRange> cursor;
    if (FAILED(pattern->get_DocumentRange(&document)) || !document) return {};
    CONTROLTYPEID type = 0;
    UIA_HWND native = nullptr;
    const bool editType = SUCCEEDED(element->get_CurrentControlType(&type)) && type == UIA_EditControlTypeId;
    const bool hasHandleProperty = SUCCEEDED(element->get_CurrentNativeWindowHandle(&native));
    const bool virtualEdit = editType && hasHandleProperty && !native;
    // The UIA proxy can expose a native multiline Edit as another control type.
    const bool nativeEdit = hasHandleProperty && IsWin32Edit(static_cast<HWND>(native));
    if (!virtualEdit && (FAILED(selected->Clone(&cursor)) || !cursor)) return {};
    auto identity = std::make_shared<NativeSelectionRange>();
    const auto offset = [&](TextPatternRangeEndpoint endpoint, unsigned int& position) {
        if (virtualEdit) return EditorOffset(document.Get(), selected, endpoint, text, *identity);
        constexpr int limit = static_cast<int>(kMaxSelectionTextUnits * 2);
        int moved = 0;
        int comparison = 0;
        if (FAILED(cursor->MoveEndpointByUnit(endpoint, TextUnit_Character, -limit, &moved)) ||
            moved > 0 || moved < -limit ||
            FAILED(cursor->CompareEndpoints(endpoint, document.Get(), TextPatternRangeEndpoint_Start, &comparison)) ||
            comparison != 0) return false;
        position = static_cast<unsigned int>(-moved);
        return true;
    };
    if (!offset(TextPatternRangeEndpoint_Start, identity->start) ||
        !offset(TextPatternRangeEndpoint_End, identity->end) ||
        identity->start >= identity->end) return {};

    if (virtualEdit) {
        BOOL enabled = TRUE;
        if (SUCCEEDED(element->get_CurrentIsEnabled(&enabled)) && !enabled) return {};
        VARIANT readOnly = {};
        const HRESULT attribute = selected->GetAttributeValue(UIA_IsReadOnlyAttributeId, &readOnly);
        const bool blocked = SUCCEEDED(attribute) && readOnly.vt == VT_BOOL && readOnly.boolVal != VARIANT_FALSE;
        VariantClear(&readOnly);
        if (blocked) return {};
    } else if (nativeEdit || (editType && native)) {
        const HWND editor = static_cast<HWND>(native);
        if (!IsWindowEnabled(editor) || (GetWindowLongPtrW(editor, GWL_STYLE) & ES_READONLY)) return {};
    }

    SAFEARRAY* id = nullptr;
    if (FAILED(element->GetRuntimeId(&id)) || !id) return {};
    const auto release = std::unique_ptr<SAFEARRAY, decltype(&SafeArrayDestroy)>(id, SafeArrayDestroy);
    if (SafeArrayGetDim(id) != 1 || SafeArrayGetElemsize(id) != sizeof(int) ||
        !id->rgsabound[0].cElements || id->rgsabound[0].cElements > 128) return {};
    identity->runtimeId.resize(id->rgsabound[0].cElements);
    void* data = nullptr;
    if (FAILED(SafeArrayAccessData(id, &data))) return {};
    std::copy_n(static_cast<const int*>(data), identity->runtimeId.size(), identity->runtimeId.begin());
    SafeArrayUnaccessData(id);
    exactEditorText = editType || nativeEdit;
    return identity;
}

CandidateResult ReadPatternSelection(IUIAutomationElement* element, IUIAutomationTextPattern* pattern) {
    CandidateResult result;
    if (!pattern) return result;
    ComPtr<IUIAutomationTextRangeArray> ranges;
    if (FAILED(pattern->GetSelection(&ranges)) || !ranges) {
        result.diagnosticCode = L"UIA_GET_SELECTION_FAILED";
        return result;
    }
    int count = 0;
    if (FAILED(ranges->get_Length(&count)) || count <= 0) {
        result.status = CandidateStatus::NoSelection;
        result.diagnosticCode = L"UIA_SELECTION_EMPTY";
        return result;
    }

    bool appended = false;
    for (int index = 0; index < count; ++index) {
        ComPtr<IUIAutomationTextRange> range;
        if (FAILED(ranges->GetElement(index, &range)) || !range) {
            result.status = CandidateStatus::Unavailable;
            result.text.clear();
            result.rectangles.clear();
            result.diagnosticCode = L"UIA_SELECTION_RANGE_UNAVAILABLE";
            return result;
        }
        int endpointComparison = 0;
        if (SUCCEEDED(range->CompareEndpoints(
                TextPatternRangeEndpoint_Start, range.Get(),
                TextPatternRangeEndpoint_End, &endpointComparison)) &&
            endpointComparison == 0) {
            continue;
        }

        const size_t separatorUnits = appended ? 1 : 0;
        if (result.text.size() + separatorUnits >= kMaxSelectionTextUnits) {
            result.status = CandidateStatus::TooLong;
            result.text.clear();
            result.diagnosticCode = L"UIA_SELECTION_TOO_LONG";
            return result;
        }
        const size_t remaining = kMaxSelectionTextUnits -
            result.text.size() - separatorUnits;
        BSTR value = nullptr;
        const int requestLength = static_cast<int>((std::min)(
            remaining + 1,
            static_cast<size_t>((std::numeric_limits<int>::max)())));
        const HRESULT textResult = range->GetText(requestLength, &value);
        std::wstring segment;
        if (SUCCEEDED(textResult) && value) segment.assign(value, SysStringLen(value));
        SysFreeString(value);
        while (!segment.empty() && segment.back() == L'\0') segment.pop_back();
        if (count == 1 && SUCCEEDED(textResult) && (endpointComparison < 0 || !segment.empty()) &&
            segment.size() <= remaining) {
            result.nativeRange = CaptureNativeRange(element, pattern, range.Get(), segment, result.exactEditorText);
        }
        if (FAILED(textResult) && segment.empty()) {
            result.status = CandidateStatus::Unavailable;
            result.text.clear();
            result.rectangles.clear();
            result.diagnosticCode = L"UIA_SELECTION_TEXT_UNAVAILABLE";
            return result;
        }
        if (segment.find(L'\0') != std::wstring::npos ||
            !IsValidSelectionUtf16(segment)) {
            result.status = CandidateStatus::Unavailable;
            result.text.clear();
            result.rectangles.clear();
            result.diagnosticCode = L"UIA_SELECTION_INVALID_UTF16";
            return result;
        }
        if (segment.size() > remaining) {
            result.status = CandidateStatus::TooLong;
            result.text.clear();
            result.rectangles.clear();
            result.diagnosticCode = L"UIA_SELECTION_TOO_LONG";
            return result;
        }
        if (!HasNonWhitespace(segment)) continue;
        if (appended) result.text.push_back(L'\n');
        result.text += segment;
        appended = true;
        AppendBoundingRectangles(range.Get(), result.rectangles);
    }
    if (!appended) {
        result.status = CandidateStatus::NoSelection;
        result.diagnosticCode = L"UIA_SELECTION_WHITESPACE_OR_DEGENERATE";
        return result;
    }
    result.status = CandidateStatus::Success;
    result.diagnosticCode = L"UIA_SELECTION_SUCCESS";
    return result;
}

CandidateResult ReadElementSelection(
    IUIAutomation* automation,
    IUIAutomationElement* candidate,
    IUIAutomationElement* trustedTargetRoot,
    const SelectionTargetSnapshot& snapshot) {
    CandidateResult last;
    if (!automation || !candidate) {
        last.diagnosticCode = L"UIA_TARGET_IDENTITY_MISMATCH";
        return last;
    }
    ComPtr<IUIAutomationTreeWalker> walker;
    automation->get_ControlViewWalker(&walker);
    ComPtr<IUIAutomationElement> current = candidate;
    std::vector<ComPtr<IUIAutomationElement>> candidateChain;
    bool targetIdentityConfirmed = false;
    bool identityDepthLimitReached = false;
    HRESULT parentResult = S_OK;
    int deepestVisited = -1;
    int identityAnchorDepth = -1;
    bool identityAnchoredByTrustedRoot = false;
    int nativeHandleCount = 0;
    for (int depth = 0;
         current && depth <= kMaximumIdentityParentDepth;
         ++depth) {
        deepestVisited = depth;
        const NativeIdentity nativeIdentity = ElementNativeIdentity(
            current.Get(), snapshot);
        if (nativeIdentity == NativeIdentity::MismatchesTarget) {
            last.status = CandidateStatus::Unavailable;
            last.diagnosticCode = L"UIA_TARGET_WINDOW_MISMATCH";
            return last;
        }
        if (nativeIdentity == NativeIdentity::MatchesTarget) {
            ++nativeHandleCount;
            targetIdentityConfirmed = true;
            identityAnchorDepth = depth;
        }
        if (ElementSecurityStatus(current.Get()) == CandidateStatus::Secure) {
            last.status = CandidateStatus::Secure;
            last.diagnosticCode = L"UIA_PASSWORD_ELEMENT";
            return last;
        }
        if (depth <= kMaximumPatternParentDepth) {
            candidateChain.push_back(current);
        }

        if (targetIdentityConfirmed) {
            break;
        }
        if (SameAutomationElement(
                automation, current.Get(), trustedTargetRoot)) {
            targetIdentityConfirmed = true;
            identityAnchorDepth = depth;
            identityAnchoredByTrustedRoot = true;
            break;
        }
        if (!walker) {
            parentResult = E_NOINTERFACE;
            break;
        }
        if (depth == kMaximumIdentityParentDepth) {
            identityDepthLimitReached = true;
            break;
        }
        ComPtr<IUIAutomationElement> parent;
        parentResult = walker->GetParentElement(current.Get(), &parent);
        if (FAILED(parentResult) || !parent) {
            break;
        }
        current = std::move(parent);
    }
    if (!targetIdentityConfirmed) {
        last.status = CandidateStatus::Unavailable;
        last.diagnosticCode =
            L"UIA_TARGET_ROOT_UNCONFIRMED:depth=" +
            std::to_wstring(deepestVisited) +
            L",limit=" + std::to_wstring(identityDepthLimitReached ? 1 : 0) +
            L",trusted=" + std::to_wstring(trustedTargetRoot ? 1 : 0) +
            L",native=" + std::to_wstring(nativeHandleCount) +
            L",parentHr=" +
            std::to_wstring(static_cast<unsigned long>(parentResult));
        return last;
    }

    // Modern browsers and Electron can expose document nodes from a renderer
    // process whose UIA ProcessId differs from the native top-level browser
    // HWND. Do not read selection text until the bounded parent chain above
    // has been anchored to the captured top-level HWND. Native handles that
    // point at another root have already been rejected.
    for (const auto& element : candidateChain) {
        if (ElementSecurityStatus(element.Get()) == CandidateStatus::Secure) {
            last.status = CandidateStatus::Secure;
            last.diagnosticCode = L"UIA_PASSWORD_ELEMENT";
            return last;
        }
        ComPtr<IUIAutomationTextPattern> pattern;
        ComPtr<IUIAutomationTextPattern2> pattern2;
        if (SUCCEEDED(element->GetCurrentPatternAs(
                UIA_TextPattern2Id, IID_PPV_ARGS(&pattern2))) && pattern2) {
            pattern2.As(&pattern);
        }
        if (!pattern) {
            element->GetCurrentPatternAs(
                UIA_TextPatternId, IID_PPV_ARGS(&pattern));
        }
        if (pattern) {
            CandidateResult read = ReadPatternSelection(element.Get(), pattern.Get());
            if (read.status == CandidateStatus::Success ||
                read.status == CandidateStatus::TooLong) {
                return read;
            } else {
                last = std::move(read);
            }
        }
    }
    if (last.diagnosticCode.empty()) {
        last.status = CandidateStatus::Unavailable;
        last.diagnosticCode =
            L"UIA_TEXT_PATTERN_UNAVAILABLE:anchorDepth=" +
            std::to_wstring(identityAnchorDepth) +
            L",trusted=" +
            std::to_wstring(identityAnchoredByTrustedRoot ? 1 : 0) +
            L",inspected=" + std::to_wstring(candidateChain.size());
    }
    return last;
}

ComPtr<IUIAutomationElement> FindScopedElementAtPoint(
    IUIAutomation* automation, IUIAutomationElement* root, POINT point) {
    ComPtr<IUIAutomationTreeWalker> walker;
    if (!root || FAILED(automation->get_ControlViewWalker(&walker)) || !walker) return {};
    ComPtr<IUIAutomationElement> current = root;
    // Stay inside the captured HWND subtree even if another app covers the point mid-call.
    for (int visited = 0, depth = 0; visited < 256 && depth < kMaximumIdentityParentDepth; ++depth) {
        ComPtr<IUIAutomationElement> child;
        if (FAILED(walker->GetFirstChildElement(current.Get(), &child))) return {};
        while (child) {
            if (++visited > 256) return {};
            RECT bounds = {};
            if (SUCCEEDED(child->get_CurrentBoundingRectangle(&bounds)) && PtInRect(&bounds, point)) break;
            ComPtr<IUIAutomationElement> next;
            if (FAILED(walker->GetNextSiblingElement(child.Get(), &next))) return {};
            child = std::move(next);
        }
        if (!child) return current;
        current = std::move(child);
    }
    return {};
}

CandidateResult AcquireByUiAutomation(
    IUIAutomation* automation,
    const SelectionTargetSnapshot& snapshot, bool focusedOnly) {
    CandidateResult focusedResult;
    if (!automation) {
        focusedResult.diagnosticCode = L"UIA_AUTOMATION_UNAVAILABLE";
        return focusedResult;
    }
    if (!CapturedTargetIdentityStillValid(snapshot)) {
        focusedResult.diagnosticCode = L"UIA_TARGET_SNAPSHOT_CHANGED";
        return focusedResult;
    }
    const HWND foreground = GetForegroundWindow();
    if (!foreground || TopLevelWindow(foreground) != snapshot.topLevelWindow) {
        focusedResult.diagnosticCode = L"UIA_TARGET_FOREGROUND_CHANGED";
        return focusedResult;
    }
    if (browser_companion::IsBrowserWindow(foreground, L"")) {
        focusedResult.diagnosticCode = L"UIA_FOREGROUND_IS_BROWSER";
        return focusedResult;
    }
    if (IsNativePasswordEdit(snapshot.focusWindow)) {
        focusedResult.status = CandidateStatus::Secure;
        focusedResult.diagnosticCode = L"NATIVE_PASSWORD_EDIT";
        return focusedResult;
    }

    ComPtr<IUIAutomationElement> trustedTargetRoot;
    automation->ElementFromHandle(
        snapshot.topLevelWindow, &trustedTargetRoot);

    ComPtr<IUIAutomationElement> focused;
    // A focused Win32 Edit already has an unambiguous child HWND. Avoid a
    // subtree search (and its provider startup cost) for this common case.
    GUITHREADINFO gui{sizeof(gui)};
    if (snapshot.focusWindow && GetGUIThreadInfo(snapshot.foregroundThreadId, &gui) &&
        gui.hwndFocus == snapshot.focusWindow && TopLevelWindow(gui.hwndFocus) == snapshot.topLevelWindow &&
        IsWin32Edit(gui.hwndFocus)) {
        automation->ElementFromHandle(gui.hwndFocus, &focused);
    }
    VARIANT hasFocus = {};
    hasFocus.vt = VT_BOOL;
    hasFocus.boolVal = VARIANT_TRUE;
    ComPtr<IUIAutomationCondition> focusedCondition;
    if (!focused && trustedTargetRoot && SUCCEEDED(automation->CreatePropertyCondition(
            UIA_HasKeyboardFocusPropertyId, hasFocus, &focusedCondition))) {
        // Some hosts report focus on both the native wrapper and its virtual
        // editor. Use the same editor-first lookup for capture and both checks.
        VARIANT edit = {};
        edit.vt = VT_I4;
        edit.lVal = UIA_EditControlTypeId;
        ComPtr<IUIAutomationCondition> editType, focusedEdit;
        if (SUCCEEDED(automation->CreatePropertyCondition(UIA_ControlTypePropertyId, edit, &editType)) &&
            SUCCEEDED(automation->CreateAndCondition(focusedCondition.Get(), editType.Get(), &focusedEdit))) {
            trustedTargetRoot->FindFirst(TreeScope_Subtree, focusedEdit.Get(), &focused);
        }
        if (!focused) trustedTargetRoot->FindFirst(TreeScope_Subtree, focusedCondition.Get(), &focused);
    }
    if (!focused && snapshot.focusWindow && IsWindow(snapshot.focusWindow) &&
        TopLevelWindow(snapshot.focusWindow) == snapshot.topLevelWindow) {
        automation->ElementFromHandle(snapshot.focusWindow, &focused);
    }
    if (!focused && !focusedOnly && trustedTargetRoot) {
        focused = trustedTargetRoot;
    }
    if (focused) {
        focusedResult = ReadElementSelection(
            automation, focused.Get(), trustedTargetRoot.Get(), snapshot);
        if (focusedResult.status == CandidateStatus::Success ||
            focusedResult.status == CandidateStatus::Secure ||
            focusedResult.status == CandidateStatus::TooLong) {
            return focusedResult;
        }
    } else {
        focusedResult.diagnosticCode = L"UIA_FOCUSED_ELEMENT_UNAVAILABLE";
    }

    if (focusedOnly) return focusedResult;
    RECT targetRect = {};
    if (!snapshot.topLevelWindow ||
        !GetWindowRect(snapshot.topLevelWindow, &targetRect) ||
        !PtInRect(&targetRect, snapshot.cursor)) {
        return focusedResult;
    }
    const HWND pointWindow = WindowFromPoint(snapshot.cursor);
    if (!pointWindow || TopLevelWindow(pointWindow) != snapshot.topLevelWindow ||
        browser_companion::IsBrowserWindow(pointWindow, L"")) {
        return focusedResult;
    }
    ComPtr<IUIAutomationElement> pointed;
    ComPtr<IUIAutomationElement> pointRoot;
    automation->ElementFromHandle(pointWindow, &pointRoot);
    pointed = FindScopedElementAtPoint(automation, pointRoot.Get(), snapshot.cursor);
    if (!pointed) {
        return focusedResult;
    }
    int pointedPid = 0;
    if (SUCCEEDED(pointed->get_CurrentProcessId(&pointedPid)) && pointedPid != 0 &&
        static_cast<DWORD>(pointedPid) != snapshot.processId) {
        return focusedResult;
    }
    if (focused) {
        BOOL same = FALSE;
        if (SUCCEEDED(automation->CompareElements(
                focused.Get(), pointed.Get(), &same)) && same) {
            return focusedResult;
        }
    }
    CandidateResult pointedResult = ReadElementSelection(
        automation, pointed.Get(), trustedTargetRoot.Get(), snapshot);
    if (pointedResult.status == CandidateStatus::Unavailable &&
        !focusedResult.diagnosticCode.empty()) {
        pointedResult.diagnosticCode = focusedResult.diagnosticCode + L";" +
            pointedResult.diagnosticCode;
    }
    return pointedResult;
}

ComPtr<IUIAutomation> CreateAutomationClient() {
    ComPtr<IUIAutomation> automation;
    HRESULT result = CoCreateInstance(CLSID_CUIAutomation8, nullptr,
        CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation));
    if (FAILED(result) || !automation) {
        automation.Reset();
        result = CoCreateInstance(CLSID_CUIAutomation, nullptr,
            CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&automation));
    }
    if (FAILED(result) || !automation) return {};
    ComPtr<IUIAutomation2> automation2;
    if (SUCCEEDED(automation.As(&automation2)) && automation2) {
        automation2->put_ConnectionTimeout(kUiaConnectionTimeoutMs);
        automation2->put_TransactionTimeout(kUiaTransactionTimeoutMs);
    }
    return automation;
}

struct UiaThreadJob {
    explicit UiaThreadJob(const SelectionTargetSnapshot& value)
        : snapshot(value), done(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

    ~UiaThreadJob() {
        if (done) CloseHandle(done);
    }

    SelectionTargetSnapshot snapshot;
    bool focusedOnly = false;
    CandidateResult result;
    HANDLE done = nullptr;
};

struct UiaWorkerState {
    UiaWorkerState()
        : exitEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

    ~UiaWorkerState() {
        if (exitEvent) CloseHandle(exitEvent);
    }

    std::mutex mutex;
    std::condition_variable condition;
    std::shared_ptr<UiaThreadJob> pending;
    bool stopping = false;
    HANDLE exitEvent = nullptr;
};

struct UiaWorkerSlot {
    ~UiaWorkerSlot() {
        // A quarantined provider call cannot be force-cancelled. Its thread
        // captures shared state only, so detaching is safe if its bounded join
        // was not possible during shutdown.
        if (thread.joinable()) thread.detach();
    }

    std::shared_ptr<UiaWorkerState> state;
    std::thread thread;
};

std::unique_ptr<UiaWorkerSlot> CreateUiaWorker() {
    auto state = std::make_shared<UiaWorkerState>();
    if (!state->exitEvent) return {};
    auto slot = std::make_unique<UiaWorkerSlot>();
    slot->state = state;
    try {
        slot->thread = std::thread([state] {
            const HRESULT initResult = CoInitializeEx(
                nullptr, COINIT_MULTITHREADED);
            const bool comReady = SUCCEEDED(initResult);
            ComPtr<IUIAutomation> automation = comReady
                ? CreateAutomationClient() : ComPtr<IUIAutomation>{};

            for (;;) {
                std::shared_ptr<UiaThreadJob> job;
                {
                    std::unique_lock<std::mutex> lock(state->mutex);
                    state->condition.wait(lock, [&] {
                        return state->stopping || state->pending != nullptr;
                    });
                    if (state->stopping && !state->pending) break;
                    job = std::move(state->pending);
                }
                if (!job) continue;
                if (GetTickCount64() >= job->snapshot.deadlineTick) {
                    job->result.status = CandidateStatus::Unavailable;
                    job->result.diagnosticCode =
                        L"UIA_WORKFLOW_DEADLINE_EXPIRED";
                } else {
                    job->result = AcquireByUiAutomation(
                        automation.Get(), job->snapshot, job->focusedOnly);
                }
                if (job->done) SetEvent(job->done);
            }

            if (comReady) CoUninitialize();
            SetEvent(state->exitEvent);
        });
    } catch (...) {
        return {};
    }
    return slot;
}

bool SubmitUiaJob(
    UiaWorkerSlot& worker, const std::shared_ptr<UiaThreadJob>& job) {
    if (!worker.state || !job || !job->done) return false;
    {
        std::lock_guard<std::mutex> lock(worker.state->mutex);
        if (worker.state->stopping || worker.state->pending) return false;
        worker.state->pending = job;
    }
    worker.state->condition.notify_one();
    return true;
}

void StopUiaWorker(UiaWorkerSlot* worker) {
    if (!worker || !worker->state) return;
    std::shared_ptr<UiaThreadJob> abandoned;
    {
        std::lock_guard<std::mutex> lock(worker->state->mutex);
        if (worker->state->stopping) return;
        worker->state->stopping = true;
        abandoned = std::move(worker->state->pending);
    }
    if (abandoned) {
        abandoned->result.status = CandidateStatus::Unavailable;
        abandoned->result.diagnosticCode = L"UIA_WORKER_STOPPED";
        if (abandoned->done) SetEvent(abandoned->done);
    }
    worker->state->condition.notify_all();
}

bool JoinExitedUiaWorker(
    std::unique_ptr<UiaWorkerSlot>& worker, DWORD waitMilliseconds) {
    if (!worker) return true;
    if (!worker->state || !worker->state->exitEvent ||
        WaitForSingleObject(worker->state->exitEvent, waitMilliseconds) !=
            WAIT_OBJECT_0) {
        return false;
    }
    if (worker->thread.joinable()) worker->thread.join();
    worker.reset();
    return true;
}

void DisposeUiaWorker(
    std::unique_ptr<UiaWorkerSlot>& worker, DWORD waitMilliseconds) {
    if (!worker) return;
    StopUiaWorker(worker.get());
    if (!JoinExitedUiaWorker(worker, waitMilliseconds)) {
        worker->thread.detach();
        worker.reset();
    }
}

std::wstring NormalizeNewlines(std::wstring_view input) {
    std::wstring out;
    out.reserve(input.size());
    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == L'\r') {
            if (i + 1 < input.size() && input[i + 1] == L'\n') {
                continue;
            }
            out.push_back(L'\n');
        } else {
            out.push_back(input[i]);
        }
    }
    return out;
}

bool RequiresBrowserPath(HWND window, DWORD pid) {
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return true;
    wchar_t path[MAX_PATH] = {};
    DWORD length = MAX_PATH;
    const bool read = QueryFullProcessImageNameW(process, 0, path, &length) != FALSE;
    CloseHandle(process);
    const wchar_t* leaf = wcsrchr(path, L'\\');
    return !read || browser_companion::IsBrowserWindow(window, leaf ? leaf + 1 : path);
}

bool PostResult(
    HWND deliveryWindow, SelectionAcquisitionResult result,
    const std::shared_ptr<std::mutex>& deliveryMutex,
    const std::shared_ptr<std::atomic<bool>>& deliveryClosed) {
    std::lock_guard<std::mutex> lock(*deliveryMutex);
    if (deliveryClosed->load(std::memory_order_acquire) ||
        !deliveryWindow || !IsWindow(deliveryWindow)) {
        return false;
    }
    auto* payload = new (std::nothrow)
        SelectionAcquisitionResult(std::move(result));
    if (!payload) return false;
    if (!PostMessageW(deliveryWindow, WM_APP_SELECTION_TEXT_ACQUIRED,
            static_cast<WPARAM>(payload->generation),
            reinterpret_cast<LPARAM>(payload))) {
        delete payload;
        return false;
    }
    return true;
}

} // namespace

bool VerifyReplacementSelection(const SelectionReplacementTarget& target, std::stop_token stop) {
    if (!target.IsPopulated() || stop.stop_requested()) return false;
    const ULONGLONG deadline = GetTickCount64() + kUiaWorkflowBudgetMs;
    if (target.browserDocument || RequiresBrowserPath(target.topLevelWindow, target.processId)) {
        if (!target.browserDocument || target.browserDocument->selectionKey.empty()) return false;
        const auto viewports = browser_companion::FindBrowserViewports(target.topLevelWindow);
        static std::atomic_uint64_t nextVerification{0};
        const auto id = std::to_string(++nextVerification);
        auto result = browser_companion::Bridge::Instance().QuerySelection(
            target.topLevelWindow, viewports, deadline, "replace_" + id, "verify_" + id,
            stop, *target.browserDocument);
        return result && result->status == browser_companion::SelectionWireStatus::Success &&
            NormalizeNewlines(result->text) == NormalizeNewlines(target.originalSelectionText);
    }

    if (!target.nativeRange) return false;
    if (target.nativeRange->scintillaDocument) return VerifyScintillaSelection(target, stop);
    // Only one replacement runs at a time. Never strand a second worker behind a hung provider.
    static std::weak_ptr<UiaWorkerState> previousWorker;
    if (!previousWorker.expired()) return false;
    SelectionTargetSnapshot snapshot;
    snapshot.topLevelWindow = target.topLevelWindow;
    snapshot.foregroundThreadId = GetWindowThreadProcessId(target.topLevelWindow, nullptr);
    snapshot.focusWindow = target.focusWindow;
    snapshot.processId = target.processId;
    snapshot.deadlineTick = deadline;
    auto worker = CreateUiaWorker();
    if (!worker) return false;
    auto job = std::make_shared<UiaThreadJob>(snapshot);
    job->focusedOnly = true;
    bool matched = false;
    if (SubmitUiaJob(*worker, job)) {
        while (!stop.stop_requested() && GetTickCount64() < deadline) {
            const DWORD wait = WaitForSingleObject(job->done, kUiaWaitSliceMs);
            if (wait == WAIT_TIMEOUT) continue;
            matched = wait == WAIT_OBJECT_0 && job->result.status == CandidateStatus::Success &&
                job->result.nativeRange && *job->result.nativeRange == *target.nativeRange &&
                NormalizeNewlines(job->result.text) == NormalizeNewlines(target.originalSelectionText);
            break;
        }
    }
    if (job->done && WaitForSingleObject(job->done, 0) != WAIT_OBJECT_0) previousWorker = worker->state;
    DisposeUiaWorker(worker, 0);
    return matched;
}

struct SelectionTextAcquirer::State {
    explicit State(HWND window)
        : deliveryWindow(window),
          deliveryMutex(std::make_shared<std::mutex>()),
          deliveryClosed(std::make_shared<std::atomic<bool>>(false)),
          clipboard(std::make_shared<ClipboardCopyTransaction>()),
          exitEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr)) {}

    ~State() {
        if (exitEvent) CloseHandle(exitEvent);
    }

    HWND deliveryWindow = nullptr;
    std::mutex mutex;
    std::condition_variable condition;
    std::optional<SelectionTargetSnapshot> pending;
    std::atomic<uint64_t> latestGeneration{0};
    bool stopping = false;
    std::stop_source currentAcquisitionStopSource;
    std::shared_ptr<std::mutex> deliveryMutex;
    std::shared_ptr<std::atomic<bool>> deliveryClosed;
    std::shared_ptr<ClipboardCopyTransaction> clipboard;
    HANDLE exitEvent = nullptr;
};

SelectionTextAcquirer::SelectionTextAcquirer(HWND deliveryWindow)
    : state_(std::make_shared<State>(deliveryWindow)) {
    const auto state = state_;
    worker_ = std::jthread([state](std::stop_token stopToken) {
        std::unique_ptr<UiaWorkerSlot> healthyUia = CreateUiaWorker();
        std::unique_ptr<UiaWorkerSlot> quarantinedUia;

        for (;;) {
            SelectionTargetSnapshot snapshot;
            std::stop_token acquisitionStopToken;
            {
                std::unique_lock<std::mutex> lock(state->mutex);
                state->condition.wait(lock, [&] {
                    return stopToken.stop_requested() || state->stopping || state->pending.has_value();
                });
                if ((stopToken.stop_requested() || state->stopping) && !state->pending) break;
                snapshot = *state->pending;
                state->pending.reset();
                acquisitionStopToken = state->currentAcquisitionStopSource.get_token();
            }

            const bool isBrowser = RequiresBrowserPath(snapshot.topLevelWindow, snapshot.processId);

            if (isBrowser) {
                SelectionAcquisitionResult result = BaseResult(snapshot);
                if (acquisitionStopToken.stop_requested() ||
                    state->latestGeneration.load(std::memory_order_acquire) != snapshot.generation) {
                    result.error = SelectionAcquisitionError::Cancelled;
                    result.diagnosticCode = L"ACQUISITION_SUPERSEDED";
                    if (state->latestGeneration.load(std::memory_order_acquire) == snapshot.generation) {
                        PostResult(state->deliveryWindow, std::move(result),
                                   state->deliveryMutex, state->deliveryClosed);
                    }
                    continue;
                }

                const std::vector<RECT> viewports = browser_companion::FindBrowserViewports(snapshot.topLevelWindow);
                const std::string session = "sel_" + std::to_string(snapshot.generation);
                const std::string request = "req_" + std::to_string(snapshot.generation);

                auto domResult = browser_companion::Bridge::Instance().QuerySelection(
                    snapshot.topLevelWindow, viewports, snapshot.deadlineTick,
                    session, request, acquisitionStopToken, std::nullopt);

                if (acquisitionStopToken.stop_requested() ||
                    state->latestGeneration.load(std::memory_order_acquire) != snapshot.generation) {
                    result.error = SelectionAcquisitionError::Cancelled;
                    result.diagnosticCode = L"ACQUISITION_SUPERSEDED";
                } else if (!domResult) {
                    const std::string& err = domResult.error();
                    if (err == "cancelled") {
                        result.error = SelectionAcquisitionError::Cancelled;
                        result.diagnosticCode = L"BROWSER_DOM_CANCELLED";
                    } else if (snapshot.copyFallbackEnabled && !ShouldSuppressSyntheticCopyForTarget(snapshot.topLevelWindow)) {
                        SelectionAcquisitionResult copied = state->clipboard->Acquire(snapshot);
                        result = std::move(copied);
                        result.anchorRect = CursorAnchorRect(snapshot.cursor);
                        if (result.diagnosticCode.empty()) {
                            result.diagnosticCode = L"BROWSER_DOM_" + std::wstring(err.begin(), err.end());
                        } else {
                            result.diagnosticCode = L"BROWSER_DOM_" + std::wstring(err.begin(), err.end()) + L";" + result.diagnosticCode;
                        }
                    } else if (ShouldSuppressSyntheticCopyForTarget(snapshot.topLevelWindow)) {
                        result.error = SelectionAcquisitionError::SyntheticCopySuppressed;
                        result.diagnosticCode = L"COPY_FALLBACK_SUPPRESSED_CONSOLE_TARGET";
                    } else {
                        result.error = SelectionAcquisitionError::BrowserSelectionUnavailable;
                        result.diagnosticCode = L"BROWSER_DOM_" + std::wstring(err.begin(), err.end());
                    }
                } else {
                    switch (domResult->status) {
                    case browser_companion::SelectionWireStatus::Success: {
                        if (snapshot.preferPlainText || !snapshot.copyFallbackEnabled ||
                            ShouldSuppressSyntheticCopyForTarget(snapshot.topLevelWindow)) {
                            result.error = SelectionAcquisitionError::None;
                            result.source = SelectionAcquisitionSource::BrowserCompanion;
                            result.content.plainText = std::move(domResult->text);
                            result.content.kind = SelectionContentKind::Plain;
                            result.content.fidelity = SelectionFidelity::Plain;
                            result.anchorRect = domResult->lineRectangles.empty()
                                ? CursorAnchorRect(snapshot.cursor)
                                : ChooseSelectionAnchor(domResult->lineRectangles, snapshot.cursor);
                            result.diagnosticCode = L"BROWSER_DOM_SUCCESS";
                        } else {
                            const HWND currentForeground = GetForegroundWindow();
                            if (!currentForeground || TopLevelWindow(currentForeground) != snapshot.topLevelWindow) {
                                result.error = SelectionAcquisitionError::TargetChanged;
                                result.diagnosticCode = L"BROWSER_FOREGROUND_CHANGED_BEFORE_COPY";
                                break;
                            }
                            bool verified = false;
                            const ULONGLONG now = GetTickCount64();
                            if (now < snapshot.deadlineTick && (snapshot.deadlineTick - now) > 40 && domResult->document) {
                                auto verifyResult = browser_companion::Bridge::Instance().QuerySelection(
                                    snapshot.topLevelWindow, viewports, snapshot.deadlineTick,
                                    session, "verify_" + std::to_string(snapshot.generation),
                                    acquisitionStopToken, domResult->document);
                                if (!verifyResult) {
                                    if (verifyResult.error() == "cancelled") {
                                        result.error = SelectionAcquisitionError::Cancelled;
                                        result.diagnosticCode = L"BROWSER_DOM_VERIFY_CANCELLED";
                                        break;
                                    }
                                    // Transient bridge timeout/busy while foreground stayed unchanged:
                                    // leave verified=false so the fallback below delivers domResult->text
                                    // rather than falsely claiming window/focus changed.
                                    const HWND postVerifyFg = GetForegroundWindow();
                                    if (!postVerifyFg || TopLevelWindow(postVerifyFg) != snapshot.topLevelWindow) {
                                        result.error = SelectionAcquisitionError::TargetChanged;
                                        result.diagnosticCode = L"BROWSER_DOM_VERIFY_TARGET_CHANGED";
                                        break;
                                    }
                                } else if (verifyResult->status != browser_companion::SelectionWireStatus::Success ||
                                           NormalizeNewlines(verifyResult->text) != NormalizeNewlines(domResult->text)) {
                                    result.error = SelectionAcquisitionError::TargetChanged;
                                    result.diagnosticCode = L"BROWSER_DOM_VERIFY_TARGET_CHANGED";
                                    break;
                                } else {
                                    verified = true;
                                }
                            }

                            if (!verified) {
                                // Plan §7.2: 若采集 deadline 已过则按超时进手动输入；若尚未超时但预算不足或无法复核，跳过盲目复制并在前台顶层窗口未变前提下交付初次已成功读取的 DOM 纯文本。
                                if (now >= snapshot.deadlineTick) {
                                    result.error = SelectionAcquisitionError::BrowserSelectionUnavailable;
                                    result.diagnosticCode = L"BROWSER_DOM_VERIFY_TIMEOUT";
                                    break;
                                }
                                result.error = SelectionAcquisitionError::None;
                                result.source = SelectionAcquisitionSource::BrowserCompanion;
                                result.content.plainText = std::move(domResult->text);
                                result.content.kind = SelectionContentKind::Plain;
                                result.content.fidelity = SelectionFidelity::Plain;
                                result.anchorRect = domResult->lineRectangles.empty()
                                    ? CursorAnchorRect(snapshot.cursor)
                                    : ChooseSelectionAnchor(domResult->lineRectangles, snapshot.cursor);
                                result.diagnosticCode = L"BROWSER_DOM_SUCCESS_UNVERIFIED_COPY_SKIPPED";
                                break;
                            }

                            SelectionAcquisitionResult copied = state->clipboard->Acquire(snapshot);
                            if (IsSelectionResultSuccess(copied)) {
                                if (NormalizeNewlines(copied.content.plainText) == NormalizeNewlines(domResult->text)) {
                                    result = std::move(copied);
                                    result.anchorRect = domResult->lineRectangles.empty()
                                        ? CursorAnchorRect(snapshot.cursor)
                                        : ChooseSelectionAnchor(domResult->lineRectangles, snapshot.cursor);
                                    result.diagnosticCode = L"BROWSER_DOM_COPY_SUCCESS;" + result.diagnosticCode;
                                } else {
                                    result.error = SelectionAcquisitionError::TargetChanged;
                                    result.clipboardDisposition = copied.clipboardDisposition;
                                    result.diagnosticCode = L"BROWSER_DOM_COPY_TEXT_MISMATCH;" + copied.diagnosticCode;
                                }
                            } else if (copied.error == SelectionAcquisitionError::Cancelled ||
                                       copied.error == SelectionAcquisitionError::TargetChanged ||
                                       copied.error == SelectionAcquisitionError::SecureField ||
                                       copied.error == SelectionAcquisitionError::TextTooLong ||
                                       copied.error == SelectionAcquisitionError::TriggerKeysHeld ||
                                       copied.error == SelectionAcquisitionError::CopyShortcutConflict) {
                                result = std::move(copied);
                            } else {
                                result.error = SelectionAcquisitionError::None;
                                result.source = SelectionAcquisitionSource::BrowserCompanion;
                                result.clipboardDisposition = copied.clipboardDisposition;
                                result.content.plainText = std::move(domResult->text);
                                result.content.kind = SelectionContentKind::Plain;
                                result.content.fidelity = SelectionFidelity::Plain;
                                result.anchorRect = domResult->lineRectangles.empty()
                                    ? CursorAnchorRect(snapshot.cursor)
                                    : ChooseSelectionAnchor(domResult->lineRectangles, snapshot.cursor);
                                result.diagnosticCode = L"BROWSER_DOM_PLAIN_AFTER_" + copied.diagnosticCode;
                            }
                        }
                        break;
                    }
                    case browser_companion::SelectionWireStatus::NoSelection:
                        result.error = SelectionAcquisitionError::NoSelection;
                        result.diagnosticCode = L"BROWSER_DOM_NO_SELECTION";
                        break;
                    case browser_companion::SelectionWireStatus::SecureField:
                        result.error = SelectionAcquisitionError::SecureField;
                        result.diagnosticCode = L"BROWSER_DOM_SECURE_FIELD";
                        break;
                    case browser_companion::SelectionWireStatus::TextTooLong:
                        result.error = SelectionAcquisitionError::TextTooLong;
                        result.diagnosticCode = L"BROWSER_DOM_TEXT_TOO_LONG";
                        break;
                    case browser_companion::SelectionWireStatus::TargetChanged:
                        result.error = SelectionAcquisitionError::TargetChanged;
                        result.diagnosticCode = L"BROWSER_DOM_TARGET_CHANGED";
                        break;
                    case browser_companion::SelectionWireStatus::Cancelled:
                        result.error = SelectionAcquisitionError::Cancelled;
                        result.diagnosticCode = L"BROWSER_DOM_CANCELLED";
                        break;
                    default:
                        if (snapshot.copyFallbackEnabled && !ShouldSuppressSyntheticCopyForTarget(snapshot.topLevelWindow)) {
                            SelectionAcquisitionResult copied = state->clipboard->Acquire(snapshot);
                            result = std::move(copied);
                            result.anchorRect = CursorAnchorRect(snapshot.cursor);
                            if (result.diagnosticCode.empty()) {
                                result.diagnosticCode = L"BROWSER_DOM_FALLBACK";
                            } else {
                                result.diagnosticCode = L"BROWSER_DOM_FALLBACK;" + result.diagnosticCode;
                            }
                        } else if (ShouldSuppressSyntheticCopyForTarget(snapshot.topLevelWindow)) {
                            result.error = SelectionAcquisitionError::SyntheticCopySuppressed;
                            result.diagnosticCode = L"COPY_FALLBACK_SUPPRESSED_CONSOLE_TARGET";
                        } else {
                            result.error = SelectionAcquisitionError::BrowserSelectionUnavailable;
                            result.diagnosticCode = L"BROWSER_SELECTION_UNAVAILABLE";
                        }
                        break;
                    }
                }

                if (domResult && domResult->status == browser_companion::SelectionWireStatus::Success &&
                    domResult->document && !domResult->document->selectionKey.empty() && IsSelectionResultSuccess(result)) {
                    result.browserDocument = std::make_shared<browser_companion::ExpectedDocumentTarget>(
                        std::move(*domResult->document));
                }
                if (state->latestGeneration.load(std::memory_order_acquire) == snapshot.generation) {
                    PostResult(state->deliveryWindow, std::move(result),
                               state->deliveryMutex, state->deliveryClosed);
                }
                continue;
            }

            if (IsScintillaEditor(snapshot.focusWindow)) {
                auto result = AcquireScintillaSelection(snapshot, *state->clipboard, acquisitionStopToken);
                if (state->latestGeneration.load(std::memory_order_acquire) == snapshot.generation) {
                    PostResult(state->deliveryWindow, std::move(result),
                               state->deliveryMutex, state->deliveryClosed);
                }
                continue;
            }

            if (quarantinedUia &&
                JoinExitedUiaWorker(quarantinedUia, 0)) {
                healthyUia = CreateUiaWorker();
            }
            // A quarantined worker holds a provider call that cannot be
            // cancelled. Refusing to start a second provider call while it is
            // in flight is what keeps the number of blocked provider threads at
            // one: batching past that gate would strand an untracked, still
            // blocked thread per timed-out attempt.
            if (!healthyUia && !quarantinedUia) {
                healthyUia = CreateUiaWorker();
            }

            SelectionAcquisitionResult result = BaseResult(snapshot);
            CandidateResult uia;
            uia.diagnosticCode = quarantinedUia
                ? L"UIA_WORKER_QUARANTINED"
                : L"UIA_WORKER_UNAVAILABLE";
            int uiaAttempts = 0;
            // A later Unavailable must not discard text an earlier attempt
            // already read. NoSelection, Secure, and TooLong stay authoritative;
            // replacing them could reuse a stale selection or mask a block.
            CandidateResult lastSuccess;
            bool haveLastSuccess = false;

            enum class UiaWaitStatus {
                NotStarted,
                Completed,
                Superseded,
                Stopping,
                TimedOut,
            } waitStatus = UiaWaitStatus::NotStarted;

            if (healthyUia) {
                const ULONGLONG uiaDeadline = (std::min)(
                    snapshot.deadlineTick,
                    GetTickCount64() +
                        static_cast<ULONGLONG>(kUiaWorkflowBudgetMs));
                // A cold provider fails fast with no pattern at all while its
                // tree is still being built, which would send the placement
                // down the cursor-anchor path. Retrying inside the same budget
                // is what turns that first, geometry-less answer into the real
                // rectangles.
                for (;;) {
                    auto job = std::make_shared<UiaThreadJob>(snapshot);
                    if (!job->done || !SubmitUiaJob(*healthyUia, job)) {
                        // Keep an earlier attempt's specific code rather than
                        // flattening the whole acquisition to a submit failure.
                        if (uiaAttempts == 0) {
                            uia.diagnosticCode = L"UIA_WORKER_SUBMIT_FAILED";
                        }
                        break;
                    }
                    ++uiaAttempts;
                    for (;;) {
                        if (WaitForSingleObject(job->done, 0) ==
                            WAIT_OBJECT_0) {
                            waitStatus = UiaWaitStatus::Completed;
                            break;
                        }
                        bool stopping = false;
                        {
                            std::lock_guard<std::mutex> lock(state->mutex);
                            stopping = state->stopping;
                        }
                        if (stopping || acquisitionStopToken.stop_requested()) {
                            waitStatus = UiaWaitStatus::Stopping;
                            break;
                        }
                        if (state->latestGeneration.load(
                                std::memory_order_acquire) !=
                            snapshot.generation) {
                            waitStatus = UiaWaitStatus::Superseded;
                            break;
                        }
                        const ULONGLONG now = GetTickCount64();
                        if (now >= uiaDeadline) {
                            waitStatus = UiaWaitStatus::TimedOut;
                            break;
                        }
                        const DWORD waitSlice = static_cast<DWORD>((std::min)(
                            uiaDeadline - now,
                            static_cast<ULONGLONG>(kUiaWaitSliceMs)));
                        if (WaitForSingleObject(job->done, waitSlice) ==
                            WAIT_OBJECT_0) {
                            waitStatus = UiaWaitStatus::Completed;
                            break;
                        }
                    }

                    if (waitStatus != UiaWaitStatus::Completed) {
                        // The gate above never starts a provider call while a
                        // quarantined one is still in flight, so this hands the
                        // only live worker over instead of overwriting a slot
                        // that is still being tracked.
                        StopUiaWorker(healthyUia.get());
                        quarantinedUia = std::move(healthyUia);
                        uia.status = CandidateStatus::Unavailable;
                        switch (waitStatus) {
                        case UiaWaitStatus::Superseded:
                            uia.diagnosticCode = L"UIA_WORKFLOW_SUPERSEDED";
                            break;
                        case UiaWaitStatus::Stopping:
                            uia.diagnosticCode = L"UIA_WORKFLOW_STOPPING";
                            break;
                        default:
                            uia.diagnosticCode = L"UIA_WORKFLOW_TIMEOUT";
                            break;
                        }
                        break;
                    }

                    uia = std::move(job->result);
                    if (uia.status == CandidateStatus::Success) {
                        lastSuccess = uia;
                        haveLastSuccess = true;
                    }
                    // A cold provider has two stages to get past: first no
                    // element exposes a text pattern at all, then one does but
                    // its line rectangles are still empty. Text without
                    // geometry still resolves the anchor to the cursor point,
                    // so the retry may only stop once the anchor can be built.
                    const bool geometryMissing =
                        uia.status == CandidateStatus::Unavailable ||
                        (uia.status == CandidateStatus::Success &&
                         uia.rectangles.empty());
                    if (!geometryMissing ||
                        GetTickCount64() >= uiaDeadline) {
                        break;
                    }
                    // Give the provider time to finish building before asking
                    // again; retrying faster than it can make progress would
                    // only add load without shortening the wait. The backoff is
                    // clamped to the workflow deadline, and the deadline is
                    // re-checked before the next submit: a job issued past the
                    // deadline would be judged a timeout and would wrongly
                    // quarantine a healthy worker.
                    bool abandoned = false;
                    const ULONGLONG retryAt = (std::min)(uiaDeadline,
                        GetTickCount64() +
                            static_cast<ULONGLONG>(kUiaColdRetryBackoffMs));
                    while (GetTickCount64() < retryAt) {
                        bool stopping = false;
                        {
                            std::lock_guard<std::mutex> lock(state->mutex);
                            stopping = state->stopping;
                        }
                        if (stopping || acquisitionStopToken.stop_requested() ||
                            state->latestGeneration.load(
                                std::memory_order_acquire) !=
                            snapshot.generation) {
                            abandoned = true;
                            break;
                        }
                        Sleep(static_cast<DWORD>((std::min)(
                            retryAt - GetTickCount64(),
                            static_cast<ULONGLONG>(kUiaWaitSliceMs))));
                    }
                    if (abandoned || GetTickCount64() >= uiaDeadline) break;
                }
            }
            // An unavailable retry must not discard an earlier successful read.
            // NoSelection remains authoritative if the user cleared the selection.
            if (haveLastSuccess && uia.status == CandidateStatus::Unavailable) {
                const std::wstring failedCode = uia.diagnosticCode;
                uia = std::move(lastSuccess);
                if (!failedCode.empty()) {
                    uia.diagnosticCode +=
                        L";UIA_LAST_ATTEMPT=" + failedCode;
                }
            }
            // Retry count is the only way to tell a cold tree that needed a
            // couple of attempts from a target that never exposes a pattern and
            // merely burned the whole budget; the trigger set cannot be narrowed
            // without it.
            if (uiaAttempts > 1) {
                uia.diagnosticCode +=
                    L";UIA_ATTEMPTS=" + std::to_wstring(uiaAttempts);
            }

            if (state->latestGeneration.load(std::memory_order_acquire) !=
                    snapshot.generation) {
                result.error = SelectionAcquisitionError::Cancelled;
                result.diagnosticCode = L"ACQUISITION_SUPERSEDED";
            } else if (uia.status == CandidateStatus::Secure) {
                result.error = SelectionAcquisitionError::SecureField;
                result.diagnosticCode = uia.diagnosticCode;
            } else if (uia.status == CandidateStatus::TooLong) {
                result.error = SelectionAcquisitionError::TextTooLong;
                result.diagnosticCode = uia.diagnosticCode;
            } else if (uia.status == CandidateStatus::Success && (snapshot.preferPlainText || uia.exactEditorText)) {
                result.error = SelectionAcquisitionError::None;
                result.source = SelectionAcquisitionSource::UiAutomation;
                result.content.plainText = uia.text;
                result.content.kind = SelectionContentKind::Plain;
                result.content.fidelity = SelectionFidelity::Plain;
                result.anchorRect = ChooseSelectionAnchor(
                    uia.rectangles, snapshot.cursor);
                result.diagnosticCode = uia.diagnosticCode;
            } else if (!snapshot.copyFallbackEnabled) {
                result.error = uia.status == CandidateStatus::Success
                    ? SelectionAcquisitionError::None
                    : SelectionAcquisitionError::UiaSelectionUnavailable;
                if (uia.status == CandidateStatus::Success) {
                    result.source = SelectionAcquisitionSource::UiAutomation;
                    result.content.plainText = uia.text;
                    result.content.kind = SelectionContentKind::Plain;
                    result.content.fidelity = SelectionFidelity::Plain;
                    result.anchorRect = ChooseSelectionAnchor(
                        uia.rectangles, snapshot.cursor);
                }
                result.diagnosticCode = uia.diagnosticCode;
            } else if (ShouldSuppressSyntheticCopyForTarget(
                           snapshot.topLevelWindow)) {
                result.error = uia.status == CandidateStatus::Success
                    ? SelectionAcquisitionError::None
                    : SelectionAcquisitionError::SyntheticCopySuppressed;
                if (uia.status == CandidateStatus::Success) {
                    result.source = SelectionAcquisitionSource::UiAutomation;
                    result.content.plainText = uia.text;
                    result.content.kind = SelectionContentKind::Plain;
                    result.content.fidelity = SelectionFidelity::Plain;
                    result.anchorRect = ChooseSelectionAnchor(
                        uia.rectangles, snapshot.cursor);
                }
                result.diagnosticCode = uia.diagnosticCode;
                if (!result.diagnosticCode.empty()) {
                    result.diagnosticCode += L";";
                }
                result.diagnosticCode +=
                    L"COPY_FALLBACK_SUPPRESSED_CONSOLE_TARGET";
            } else {
                SelectionAcquisitionResult copied =
                    state->clipboard->Acquire(snapshot);
                if (IsSelectionResultSuccess(copied)) {
                    result = std::move(copied);
                    result.anchorRect = ChooseSelectionAnchor(
                        uia.rectangles, snapshot.cursor);
                } else if (uia.status == CandidateStatus::Success) {
                    result.error = SelectionAcquisitionError::None;
                    result.source = SelectionAcquisitionSource::UiAutomation;
                    result.clipboardDisposition = copied.clipboardDisposition;
                    result.content.plainText = uia.text;
                    result.content.kind = SelectionContentKind::Plain;
                    result.content.fidelity = SelectionFidelity::Plain;
                    result.anchorRect = ChooseSelectionAnchor(
                        uia.rectangles, snapshot.cursor);
                    result.diagnosticCode = L"UIA_PLAIN_AFTER_" +
                        copied.diagnosticCode;
                } else {
                    result = std::move(copied);
                }
                if (result.diagnosticCode.empty()) {
                    result.diagnosticCode = uia.diagnosticCode;
                } else if (!uia.diagnosticCode.empty()) {
                    result.diagnosticCode = uia.diagnosticCode + L";" +
                        result.diagnosticCode;
                }
            }

            if (uia.status == CandidateStatus::Success && uia.nativeRange &&
                IsSelectionResultSuccess(result) &&
                NormalizeNewlines(uia.text) == NormalizeNewlines(result.content.plainText)) {
                result.nativeRange = std::move(uia.nativeRange);
            }
            if (state->latestGeneration.load(std::memory_order_acquire) ==
                    snapshot.generation) {
                PostResult(state->deliveryWindow, std::move(result),
                    state->deliveryMutex, state->deliveryClosed);
            }
        }

        DisposeUiaWorker(healthyUia, kUiaWorkerShutdownWaitMs);
        DisposeUiaWorker(quarantinedUia, kUiaWorkerShutdownWaitMs);
        SetEvent(state->exitEvent);
    });
}

SelectionTextAcquirer::~SelectionTextAcquirer() {
    Shutdown();
}

bool SelectionTextAcquirer::Start(
    const SelectionTargetSnapshot& snapshot) {
    const auto state = state_;
    if (!state || !snapshot.topLevelWindow || snapshot.processId == 0 ||
        snapshot.foregroundThreadId == 0 || snapshot.generation == 0) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->stopping) return false;
        state->currentAcquisitionStopSource.request_stop();
        state->currentAcquisitionStopSource = std::stop_source();
        state->latestGeneration.store(snapshot.generation,
            std::memory_order_release);
        state->pending = snapshot;
    }
    state->condition.notify_one();
    return true;
}

void SelectionTextAcquirer::Cancel() {
    const auto state = state_;
    if (!state) return;
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        state->pending.reset();
        state->latestGeneration.fetch_add(1, std::memory_order_acq_rel);
        state->currentAcquisitionStopSource.request_stop();
    }
    state->clipboard->Cancel();
    state->condition.notify_one();
}

void SelectionTextAcquirer::Shutdown() {
    const auto state = state_;
    if (!state) return;
    {
        std::lock_guard<std::mutex> deliveryLock(*state->deliveryMutex);
        state->deliveryClosed->store(true, std::memory_order_release);
    }
    {
        std::lock_guard<std::mutex> lock(state->mutex);
        if (state->stopping) return;
        state->stopping = true;
        state->pending.reset();
        state->latestGeneration.fetch_add(1, std::memory_order_acq_rel);
        state->currentAcquisitionStopSource.request_stop();
    }
    state->condition.notify_all();
    state->clipboard->Shutdown();
    worker_.request_stop();
    if (worker_.joinable()) {
        if (WaitForSingleObject(state->exitEvent, 1600) == WAIT_OBJECT_0) {
            worker_.join();
        } else {
            // UIA providers are out-of-process and cannot be force-cancelled.
            // The detached worker owns only shared state and a closed delivery
            // gate, so it cannot touch the destroyed controller or HWND.
            worker_.detach();
        }
    }
    state_.reset();
}

} // namespace selection
