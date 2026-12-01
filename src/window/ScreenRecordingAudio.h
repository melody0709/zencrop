#pragma once

#include "window/ScreenRecording.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <winrt/base.h>

#include <array>
#include <vector>

namespace zencrop::capture {

// The capture worker owns the endpoints and the bounded PCM mix buffer.
class ScreenRecordingAudio {
public:
    static constexpr uint32_t Rate = 48'000;
    static constexpr uint32_t Channels = 2;
    static constexpr uint32_t BlockFrames = 1024;

    void Open(ScreenRecordingAudioOptions options);
    void Start();
    void Pump(const ScreenRecordingClock& clock, bool finishing = false);
    std::span<const int16_t> Take(uint32_t frames);
    int64_t WrittenFrames() const { return written_; }
    bool Interrupted() const { return interrupted_; }
    static int64_t Frames(int64_t mediaTime);
    static int64_t Time(int64_t frames);

private:
    struct Source {
        EDataFlow flow;
        bool enabled = false;
        winrt::com_ptr<IAudioClient> client;
        winrt::com_ptr<IAudioCaptureClient> capture;
        std::wstring endpoint;
        int64_t mixedUntil = 0;
    };

    void OpenEndpoint(Source& source, bool start);
    void PumpSource(Source& source, const ScreenRecordingClock& clock, bool finishing);

    static constexpr size_t Capacity = Rate;
    winrt::com_ptr<IMMDeviceEnumerator> devices_;
    std::array<Source, 2> sources_{{{eRender}, {eCapture}}};
    int64_t nextEndpointCheck_ = 0;
    std::vector<int32_t> mix_;
    std::array<int16_t, BlockFrames * Channels> block_{};
    int64_t written_ = 0;
    bool interrupted_ = false;
};

} // namespace zencrop::capture
