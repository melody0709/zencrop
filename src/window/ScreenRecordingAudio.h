#pragma once

#include "window/ScreenRecording.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <winrt/base.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace zencrop::capture {

// Aligns asynchronous WASAPI packets onto the effective recording clock while absorbing per-packet QPC jitter,
// slow hardware-clock drift, and render-ahead loopback timestamps without dropping frames or inserting zero-holes.
class ScreenRecordingAudioMixer {
public:
    static constexpr uint32_t Rate = 48'000;
    static constexpr uint32_t Channels = 2;
    static constexpr uint32_t BlockFrames = 1024;
    static constexpr size_t Capacity = Rate * 8;

    ScreenRecordingAudioMixer();

    void ResetSource(size_t index);
    void ResetSource(size_t index, const ScreenRecordingClock& clock);
    void MixPacket(size_t index, std::span<const int16_t> pcm, uint32_t frames, DWORD flags,
        int64_t qpc, int64_t arrivalTick, const ScreenRecordingClock& clock);
    void Flush(const ScreenRecordingClock& clock);
    std::span<const int16_t> Take(uint32_t frames);

    int64_t WrittenFrames() const { return written_; }
    bool Interrupted() const { return interrupted_; }
    void MarkInterrupted() { interrupted_ = true; }

    static int64_t Frames(int64_t mediaTime);
    static int64_t Time(int64_t frames);

private:
    struct PendingPacket {
        std::vector<int16_t> pcm;
        uint32_t frames = 0;
        DWORD flags = 0;
        int64_t qpc = 0;
        int64_t arrivalTick = 0;
    };

    struct SourceState {
        int64_t mixedUntil = 0;
        int64_t nextFrame = 0;
        int64_t qpcBias = 0;
        int64_t lastArrivalTick = 0;
        int64_t lastPacketEnd = 0;
        bool hasCursor = false;
        bool seenPacket = false;
        std::vector<PendingPacket> pendingAhead;
        std::vector<PendingPacket> pendingDecay;
    };

    void MixSinglePacket(size_t index, std::span<const int16_t> pcm, uint32_t frames, DWORD flags,
        int64_t qpc, int64_t arrivalTick, const ScreenRecordingClock& clock, bool forceArrivalFallback);
    void FlushPendingAhead(size_t index, bool useFallback, const ScreenRecordingClock& clock);
    void FlushPendingDecay(size_t index, bool confirmed, const ScreenRecordingClock& clock);

    std::array<SourceState, 2> sources_{};
    std::vector<int32_t> mix_;
    std::array<int16_t, BlockFrames * Channels> block_{};
    ScreenRecordingClock lastClock_{};
    bool hasLastClock_ = false;
    int64_t written_ = 0;
    bool interrupted_ = false;
};

// Dedicated event-driven WASAPI capture worker + bounded packet queue feeding ScreenRecordingAudioMixer.
class ScreenRecordingAudio {
public:
    static constexpr uint32_t Rate = ScreenRecordingAudioMixer::Rate;
    static constexpr uint32_t Channels = ScreenRecordingAudioMixer::Channels;
    static constexpr uint32_t BlockFrames = ScreenRecordingAudioMixer::BlockFrames;

    struct CapturedPacket {
        size_t sourceIndex = 0;
        std::vector<int16_t> pcm;
        uint32_t frames = 0;
        DWORD flags = 0;
        int64_t qpc = 0;
        int64_t arrivalTick = 0;
        bool endpointReset = false;
    };

    ScreenRecordingAudio() = default;
    ~ScreenRecordingAudio();

    ScreenRecordingAudio(const ScreenRecordingAudio&) = delete;
    ScreenRecordingAudio& operator=(const ScreenRecordingAudio&) = delete;
    ScreenRecordingAudio(ScreenRecordingAudio&&) = delete;
    ScreenRecordingAudio& operator=(ScreenRecordingAudio&&) = delete;

    void Open(ScreenRecordingAudioOptions options);
    void Start();
    void Pump(const ScreenRecordingClock& clock, bool finishing = false);
    std::span<const int16_t> Take(uint32_t frames);
    int64_t WrittenFrames() const { return mixer_.WrittenFrames(); }
    bool Interrupted() const { return mixer_.Interrupted() || captureInterrupted_.load(); }
    static int64_t Frames(int64_t mediaTime) { return ScreenRecordingAudioMixer::Frames(mediaTime); }
    static int64_t Time(int64_t frames) { return ScreenRecordingAudioMixer::Time(frames); }
    static void DrainCaptureClient(size_t index, IAudioCaptureClient& capture,
        const std::function<void(CapturedPacket&&)>& onPacket);

private:
    struct CloseKernelHandle {
        void operator()(HANDLE handle) const noexcept { if (handle) CloseHandle(handle); }
    };
    using ScopedHandle = std::unique_ptr<void, CloseKernelHandle>;

    struct Source {
        EDataFlow flow;
        bool enabled = false;
        winrt::com_ptr<IAudioClient> client;
        winrt::com_ptr<IAudioCaptureClient> capture;
        std::wstring endpoint;
        HANDLE event = nullptr;
        bool eventDriven = false;
    };

    void OpenEndpoint(IMMDeviceEnumerator& devices, size_t index, Source& source, bool start);
    void DrainSource(size_t index, Source& source);
    void CaptureLoop(std::stop_token stop);
    void StopCapture();
    void EnqueuePacket(CapturedPacket&& packet);

    std::array<bool, 2> enabled_{false, false};
    std::array<ScopedHandle, 2> sourceEvents_;
    std::array<std::atomic_bool, 2> sourceReady_{false, false};

    std::mutex syncMutex_;
    std::condition_variable syncCv_;
    bool openDone_ = false;
    bool startRequested_ = false;
    bool startDone_ = false;
    bool captureExited_ = false;
    std::exception_ptr openError_;
    std::exception_ptr startError_;

    std::mutex queueMutex_;
    std::deque<CapturedPacket> queue_;
    uint64_t queuedFrames_ = 0;

    ScreenRecordingAudioMixer mixer_;
    std::atomic_bool captureInterrupted_{false};
    ScopedHandle stopEvent_;
    ScopedHandle startEvent_;
    std::jthread captureThread_;
};

} // namespace zencrop::capture
