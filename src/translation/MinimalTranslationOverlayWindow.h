#pragma once

#include "TranslationEngine.h"
#include "TranslationLaunchContext.h"

#include <windows.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

struct TranslationSettings;

namespace translation {

// Pure placement helper for the minimal floating overlay: places below the
// anchor rect when space allows, flips above otherwise, and clamps strictly
// inside `workArea` (including negative-coordinate multi-monitor layouts).
RECT ComputeMinimalOverlayRect(
    const RECT& workArea,
    const RECT& anchorRect,
    int width,
    int height,
    int gap) noexcept;

// Manages independent coexisting minimal pure-translation floating overlays.
// Pure-text zero-button design: each overlay runs its own streaming session
// and supports left-drag positioning, single-click copy (with brief border
// flash), Ctrl+click to replace the original selection, double-click expand, right-click / Esc
// dismissal, middle-click / Ctrl+P pin toggle, wheel scrolling, Ctrl+wheel /
// Ctrl+ +/-/0 font zoom (persisted), and optional auto-hide on blur.
struct MinimalOverlayHandover {
    std::wstring sourceText;
    std::wstring translatedText;
    std::wstring detectedSourceLanguage;
    std::wstring resolvedTargetLanguage;
    RECT anchorRect = {};
    bool hasCompletedTranslation = false;
    std::wstring error;
};

class MinimalTranslationOverlayManager {
public:
    using ExpandCallback = std::function<void(const MinimalOverlayHandover& handover)>;

    static constexpr size_t kMaxCoexistingOverlays = 8;

    MinimalTranslationOverlayManager() = default;
    ~MinimalTranslationOverlayManager();

    MinimalTranslationOverlayManager(const MinimalTranslationOverlayManager&) = delete;
    MinimalTranslationOverlayManager& operator=(const MinimalTranslationOverlayManager&) = delete;

    // Launches a new minimal overlay window near `anchorRect` and begins
    // translating `sourceText` (streaming when supported by the active engine).
    // Optional `engineOverride` allows deterministic testing without network.
    HWND ShowTranslation(
        const std::wstring& sourceText,
        const TranslationLaunchContext& context,
        const TranslationSettings& settings,
        ExpandCallback onExpand = {},
        std::shared_ptr<ITranslationEngine> engineOverride = {});

    void CloseAll();
    void CleanupClosed();
    // Cancels any deferred single-click-copy timers so a new selection
    // translation cannot race with a delayed clipboard write from an overlay.
    void CancelPendingSingleClickCopies();
    size_t ActiveCount() const;

private:
    struct OverlayInstance;
    std::vector<std::shared_ptr<OverlayInstance>> overlays_;
};

} // namespace translation
