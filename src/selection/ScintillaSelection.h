#pragma once

#include "SelectionTypes.h"

#include <stop_token>

namespace selection {

class ClipboardCopyTransaction;
struct SelectionReplacementTarget;

bool IsScintillaEditor(HWND window);
SelectionAcquisitionResult AcquireScintillaSelection(
    const SelectionTargetSnapshot& snapshot, ClipboardCopyTransaction& clipboard, std::stop_token stop);
bool VerifyScintillaSelection(const SelectionReplacementTarget& target, std::stop_token stop);

} // namespace selection
