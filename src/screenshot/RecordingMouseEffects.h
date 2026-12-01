#pragma once

#include "window/ScreenRecording.h"

#include <array>
#include <atomic>
#include <mutex>
#include <optional>
#include <span>
#include <vector>
#include <windows.h>

using RecordingMouseEffectLayer = zencrop::capture::ScreenRecordingEffectLayer;

class RecordingMouseEffects {
public:
    std::atomic<DWORD> trailColor{0};
    std::atomic<DWORD> clickColor{0};
    std::atomic_bool highlight{false};
    std::atomic_uint trailDurationMs{500};
    std::atomic_uint rippleDurationMs{450};

    void SetToolbarRects(std::span<const RECT> toolbar);
    void AddClick(POINT screen, DWORD messageTime, bool recording = false);
    void Clear();
    bool Sample(const RECT& selection, int64_t activeTime, std::optional<POINT> screen = std::nullopt);
    void RenderPreview(RecordingMouseEffectLayer& layer, UINT width, UINT height, float trailScale = 1.0f) const;
    void RenderRecording(RecordingMouseEffectLayer& layer, UINT width, UINT height, const RECT& selection, ULONGLONG nowMs);

private:
    struct Click {
        POINT screen;
        DWORD tick;
        bool previewPending;
        bool recordingPending;
        bool seenByRecorder = false;
    };
    struct Mark { POINT point; int64_t tick; bool connected = false; };
    struct Snapshot {
        void ExpireTrail();

        SIZE source{};
        DWORD trail = 0;
        DWORD ripple = 0;
        bool spotlight = false;
        std::optional<POINT> cursor;
        int64_t now = 0;
        int64_t trailLifetime = 0;
        int64_t rippleLifetime = 0;
        std::array<Mark, 160> trailMarks{};
        size_t trailCount = 0;
        std::array<Mark, 16> ripples{};
        size_t rippleCount = 0;
        bool visible = false;
    };

    void DropConsumedClicks();
    static void Draw(const Snapshot* state, RecordingMouseEffectLayer& layer, UINT width, UINT height, float trailScale);

    mutable std::mutex mutex_;
    std::vector<RECT> toolbar_;
    std::optional<DWORD> discardClicksThrough_;
    std::array<Click, 16> queuedClicks_{};
    size_t clickCount_ = 0;
    Snapshot sampled_;
};
