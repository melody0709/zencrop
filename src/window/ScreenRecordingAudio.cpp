#include "window/ScreenRecordingAudio.h"

#include <algorithm>
#include <memory>
#include <utility>

namespace zencrop::capture {
namespace {
constexpr int64_t TicksPerSecond = 10'000'000;

bool AudioEndpointLost(HRESULT error) {
    return error == AUDCLNT_E_DEVICE_INVALIDATED || error == AUDCLNT_E_RESOURCES_INVALIDATED ||
        error == AUDCLNT_E_SERVICE_NOT_RUNNING;
}
}

int64_t ScreenRecordingAudio::Frames(int64_t time) {
    return time / TicksPerSecond * Rate + time % TicksPerSecond * Rate / TicksPerSecond;
}

int64_t ScreenRecordingAudio::Time(int64_t frames) {
    return frames / Rate * TicksPerSecond + frames % Rate * TicksPerSecond / Rate;
}

void ScreenRecordingAudio::Open(ScreenRecordingAudioOptions options) {
    winrt::check_hresult(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(devices_.put())));
    sources_[0].enabled = options.system;
    sources_[1].enabled = options.microphone;
    for (auto& source : sources_) {
        if (source.enabled) OpenEndpoint(source, false);
    }
    mix_.resize(Capacity * Channels);
}

void ScreenRecordingAudio::OpenEndpoint(Source& source, bool start) {
    winrt::com_ptr<IMMDevice> device;
    winrt::check_hresult(devices_->GetDefaultAudioEndpoint(source.flow, eConsole, device.put()));
    LPWSTR id = nullptr;
    winrt::check_hresult(device->GetId(&id));
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> endpoint{id, CoTaskMemFree};
    if (source.client && source.endpoint == endpoint.get()) return;
    source.capture = nullptr;
    source.client = nullptr;

    const WAVEFORMATEX format{WAVE_FORMAT_PCM, Channels, Rate, Rate * Channels * sizeof(int16_t),
        Channels * sizeof(int16_t), sizeof(int16_t) * 8, 0};
    Source candidate{source.flow, true};
    winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr, candidate.client.put_void()));
    DWORD flags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (source.flow == eRender) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
    winrt::check_hresult(candidate.client->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, TicksPerSecond / 2, 0,
        &format, nullptr));
    winrt::check_hresult(candidate.client->GetService(IID_PPV_ARGS(candidate.capture.put())));
    candidate.endpoint = endpoint.get();
    candidate.mixedUntil = source.mixedUntil;
    if (start) winrt::check_hresult(candidate.client->Start());
    source = std::move(candidate);
}

void ScreenRecordingAudio::Start() {
    for (auto& source : sources_) {
        if (!source.client) continue;
        const HRESULT started = source.client->Start();
        if (!AudioEndpointLost(started)) {
            winrt::check_hresult(started);
            continue;
        }
        source.capture = nullptr;
        source.client = nullptr;
        interrupted_ = true;
    }
}

void ScreenRecordingAudio::Pump(const ScreenRecordingClock& clock, bool finishing) {
    const bool checkDefaults = !finishing && clock.now >= nextEndpointCheck_;
    const bool active = !clock.At(clock.now).suspended;
    if (checkDefaults) nextEndpointCheck_ = clock.now + TicksPerSecond;
    for (auto& source : sources_) {
        if (!source.enabled) continue;
        if (checkDefaults) {
            try {
                OpenEndpoint(source, true);
            } catch (const winrt::hresult_error&) {
                source.capture = nullptr;
                source.client = nullptr;
            }
        }
        if (source.capture) {
            try {
                PumpSource(source, clock, finishing);
            } catch (const winrt::hresult_error& e) {
                if (!AudioEndpointLost(e.code())) throw;
                source.capture = nullptr;
                source.client = nullptr;
            }
        }
        if (!source.capture && active) interrupted_ = true;
    }
}

void ScreenRecordingAudio::PumpSource(Source& source, const ScreenRecordingClock& clock, bool finishing) {
    for (unsigned packets = 0; packets < 64; ++packets) {
        UINT32 available = 0;
        winrt::check_hresult(source.capture->GetNextPacketSize(&available));
        if (!available) break;
        BYTE* bytes = nullptr;
        UINT32 count = 0;
        DWORD flags = 0;
        UINT64 qpc = 0;
        winrt::check_hresult(source.capture->GetBuffer(&bytes, &count, &flags, nullptr, &qpc));
        if (!count) break;
        if (!(flags & (AUDCLNT_BUFFERFLAGS_SILENT | AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR))) {
            const auto packetStart = static_cast<int64_t>(qpc);
            if (!finishing && packetStart + Time(count - 1) >= clock.now) {
                // Loopback can deliver audio ahead of its QPC time, before its pause state is known.
                winrt::check_hresult(source.capture->ReleaseBuffer(0));
                break;
            }
            const auto indexAt = [&](int64_t tick) {
                const auto delta = (std::max)(int64_t{0}, tick - packetStart);
                const auto index = Frames(delta);
                return (std::min)(index + (Time(index) < delta ? 1 : 0), static_cast<int64_t>(count));
            };
            const auto* pcm = reinterpret_cast<const int16_t*>(bytes);
            const auto limit = indexAt(clock.now);
            for (auto index = indexAt(clock.origin); index < limit;) {
                const auto slice = clock.At(packetStart + Time(index));
                const auto next = (std::min)(limit, indexAt(slice.until));
                if (!slice.suspended) {
                    const auto mediaFrame = Frames(slice.mediaTime);
                    const auto first = (std::max)({mediaFrame, written_, source.mixedUntil});
                    const auto end = (std::min)(mediaFrame + next - index, written_ + static_cast<int64_t>(Capacity));
                    for (auto i = first; i < end; ++i) {
                        auto* dst = mix_.data() + (i % Capacity) * Channels;
                        const auto* src = pcm + (index + i - mediaFrame) * Channels;
                        for (size_t channel = 0; channel < Channels; ++channel) dst[channel] += src[channel];
                    }
                    if (first < end) source.mixedUntil = end;
                }
                index = next;
            }
        }
        winrt::check_hresult(source.capture->ReleaseBuffer(count));
    }
}

std::span<const int16_t> ScreenRecordingAudio::Take(uint32_t frames) {
    for (uint32_t i = 0; i < frames; ++i) {
        auto* samples = mix_.data() + ((written_ + i) % Capacity) * Channels;
        for (size_t channel = 0; channel < Channels; ++channel) {
            block_[i * Channels + channel] = static_cast<int16_t>(std::clamp(samples[channel], -32768, 32767));
            samples[channel] = 0;
        }
    }
    written_ += frames;
    return std::span(block_).first(frames * Channels);
}

} // namespace zencrop::capture
