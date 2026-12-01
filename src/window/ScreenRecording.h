#pragma once

#include "window/ScreenRecordingFormat.h"

#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <stop_token>
#include <string>
#include <vector>
#include <windows.h>

namespace zencrop::capture {

enum class ScreenRecordingCodec { H264 = 0, Hevc = 1, Av1 = 2 };

struct ScreenRecordingAudioOptions {
    bool system = false;
    bool microphone = false;
};

struct ScreenRecordingOutput {
    ScreenRecordingFormat format;
    unsigned height;
    unsigned fps;
    unsigned quality;
    bool loopAnimation;
    ScreenRecordingCodec codec = ScreenRecordingCodec::H264;
};

struct ScreenRecordingClock {
    struct Change {
        int64_t tick = 0;
        int64_t skipped = 0;
        bool suspended = false;
    };
    struct Slice {
        int64_t mediaTime;
        int64_t until;
        bool suspended;
    };

    int64_t now = 0;
    int64_t origin = 0;
    int64_t skippedAtOrigin = 0;
    std::vector<Change> changes;

    Slice At(int64_t tick) const;
    void SetOrigin();
};

struct ScreenRecordingEffectLayer {
    RECT bounds{};
    std::vector<DWORD> pixels;
    static DWORD Blend(DWORD base, DWORD over);
    void BlendInto(std::span<DWORD> frame, UINT width) const;
};

struct ScreenRecordingControl {
    enum class Composite { Clean, Unchanged, Changed, Failed };
    std::atomic_bool started{false};
    std::atomic_bool finalizing{false};
    std::atomic_bool exportingAv1{false};
    std::atomic_bool cancelExport{false};
    std::atomic<int> exportPercent{-1};
    std::atomic_bool includeCursor{true};
    std::atomic<uint32_t> elapsedSeconds{0};
    ScreenRecordingAudioOptions audio;

    // Changed supplies tightly packed BGRA valid until the next callback.
    std::function<Composite(std::span<const DWORD>, std::span<const DWORD>&, UINT, UINT, int64_t, bool)> composite;
    // An optional worker predicate permits using the last clean desktop while overlays are inactive.
    std::function<bool()> needsComposite;
    // Premultiplied mouse effects are drawn at the encoder's output dimensions.
    std::function<void(ScreenRecordingEffectLayer&, UINT, UINT)> outputEffects;
    std::function<void()> onStarted;

    void SetTrayMenuOpen(bool open);
    bool SurfaceSuspended() const;
    void SetPaused(bool paused);
    bool IsPaused() const;
    void ReadClock(ScreenRecordingClock& clock);
    void ResetClock();

private:
    void RecordClockChange();
    mutable std::mutex clockMutex_;
    unsigned suspendedSurfaces_ = 0;
    bool paused_ = false;
    ScreenRecordingClock::Change current_;
    std::vector<ScreenRecordingClock::Change> pendingChanges_;
};

struct ScreenRecordingResult {
    enum class Status {
        Saved, Partial, Cancelled, MediaUnavailable, UnsupportedDisplay, CaptureFailed, SaveFailed, Incomplete,
        UnsupportedWindows, AudioUnavailable, OutputTooSmall, CodecUnavailable, Av1Unavailable, Av1ExportFailed
    };
    Status status = Status::CaptureFailed;
    HRESULT error = S_OK;
    std::wstring path;
    bool audioInterrupted = false;
    std::wstring diagnostic;
    std::wstring sourcePath;
};

HMONITOR GetScreenRecordingMonitor(const RECT& selection);
bool ScreenRecordingOutputFits(const RECT& selection, unsigned heightLimit);
ScreenRecordingResult RecordScreen(
    const RECT& selection, const std::wstring& destination, const ScreenRecordingOutput& output,
    ScreenRecordingControl& control, std::stop_token stop);

} // namespace zencrop::capture
