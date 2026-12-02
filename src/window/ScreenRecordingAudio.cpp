#include "window/ScreenRecordingAudio.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <memory>
#include <utility>

namespace zencrop::capture {
namespace {

constexpr int64_t TicksPerSecond = 10'000'000;
constexpr int64_t JitterDeadbandTicks = TicksPerSecond / 100;                   // 10 ms
constexpr int64_t JitterDeadbandFrames = ScreenRecordingAudioMixer::Rate / 100; // 10 ms (480 frames)
constexpr int64_t ResyncGapTicks = TicksPerSecond / 20;                         // 50 ms
constexpr int64_t ResyncGapFrames = ScreenRecordingAudioMixer::Rate / 20;       // 50 ms (2400 frames)
constexpr size_t BiasConfirmPackets = 3;
constexpr size_t BiasDecayPackets = 8;
constexpr int64_t BiasDecayMinSpanTicks = TicksPerSecond / 16;                  // 62.5 ms
constexpr uint64_t MaxQueuedFrames = ScreenRecordingAudioMixer::Rate * 6;       // 6 s bounded backlog

int64_t AudioTicksNow() {
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    return now.QuadPart / frequency.QuadPart * TicksPerSecond +
           now.QuadPart % frequency.QuadPart * TicksPerSecond / frequency.QuadPart;
}

int64_t NearestFrame(int64_t time) {
    if (time <= 0) return 0;
    return time / TicksPerSecond * ScreenRecordingAudioMixer::Rate +
           (time % TicksPerSecond * ScreenRecordingAudioMixer::Rate + TicksPerSecond / 2) / TicksPerSecond;
}

bool AudioEndpointLost(HRESULT error) {
    return error == AUDCLNT_E_DEVICE_INVALIDATED || error == AUDCLNT_E_RESOURCES_INVALIDATED ||
           error == AUDCLNT_E_SERVICE_NOT_RUNNING;
}

bool WindowHasSuspension(const ScreenRecordingClock& clock, int64_t startTick, int64_t endTick) {
    if (endTick <= startTick) return false;
    for (int64_t t = (std::max)(startTick, clock.origin); t < endTick;) {
        const auto slice = clock.At(t);
        if (slice.suspended) return true;
        const int64_t next = (std::min)(endTick, slice.until);
        if (next <= t) break;
        t = next;
    }
    return false;
}

bool WindowHasActive(const ScreenRecordingClock& clock, int64_t startTick, int64_t endTick) {
    if (endTick <= startTick) return false;
    for (int64_t t = (std::max)(startTick, clock.origin); t < endTick;) {
        const auto slice = clock.At(t);
        if (!slice.suspended) return true;
        const int64_t next = (std::min)(endTick, slice.until);
        if (next <= t) break;
        t = next;
    }
    return false;
}

struct FreeModule {
    void operator()(HMODULE module) const noexcept { if (module) FreeLibrary(module); }
};

class ScopedMmcssAudio {
public:
    ScopedMmcssAudio() {
        module_.reset(LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32));
        if (!module_) return;
        using SetCharacteristicsProc = HANDLE(WINAPI*)(LPCWSTR, LPDWORD);
        revert_ = reinterpret_cast<RevertProc>(GetProcAddress(module_.get(), "AvRevertMmThreadCharacteristics"));
        if (const auto set = reinterpret_cast<SetCharacteristicsProc>(
                GetProcAddress(module_.get(), "AvSetMmThreadCharacteristicsW"))) {
            DWORD taskIndex = 0;
            handle_ = set(L"Audio", &taskIndex);
        }
    }

    ~ScopedMmcssAudio() {
        if (handle_ && revert_) revert_(handle_);
    }

    ScopedMmcssAudio(const ScopedMmcssAudio&) = delete;
    ScopedMmcssAudio& operator=(const ScopedMmcssAudio&) = delete;

private:
    using RevertProc = BOOL(WINAPI*)(HANDLE);
    std::unique_ptr<std::remove_pointer_t<HMODULE>, FreeModule> module_;
    RevertProc revert_ = nullptr;
    HANDLE handle_ = nullptr;
};

} // namespace

ScreenRecordingAudioMixer::ScreenRecordingAudioMixer() : mix_(Capacity * Channels) {}

int64_t ScreenRecordingAudioMixer::Frames(int64_t time) {
    return time / TicksPerSecond * Rate + time % TicksPerSecond * Rate / TicksPerSecond;
}

int64_t ScreenRecordingAudioMixer::Time(int64_t frames) {
    return frames / Rate * TicksPerSecond + frames % Rate * TicksPerSecond / Rate;
}

void ScreenRecordingAudioMixer::ResetSource(size_t index) {
    if (index >= sources_.size()) return;
    ResetSource(index, hasLastClock_ ? lastClock_ : ScreenRecordingClock{});
}

void ScreenRecordingAudioMixer::ResetSource(size_t index, const ScreenRecordingClock& clock) {
    if (index >= sources_.size()) return;
    auto& src = sources_[index];
    if (!src.pendingAhead.empty()) {
        FlushPendingAhead(index, true, clock);
    }
    if (!src.pendingDecay.empty()) {
        FlushPendingDecay(index, false, clock);
    }
    // Preserve mixedUntil so a newly opened device never double-adds frames already mixed by the prior device.
    src.hasCursor = false;
    src.seenPacket = false;
    src.qpcBias = 0;
    src.lastArrivalTick = 0;
    src.lastPacketEnd = 0;
    src.pendingAhead.clear();
    src.pendingDecay.clear();
}

void ScreenRecordingAudioMixer::MixPacket(size_t index, std::span<const int16_t> pcm, uint32_t frames, DWORD flags,
    int64_t qpc, int64_t arrivalTick, const ScreenRecordingClock& clock) {
    lastClock_ = clock;
    hasLastClock_ = true;
    if (index >= sources_.size() || frames == 0) return;
    auto& src = sources_[index];

    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
    if (!silent && pcm.size() < static_cast<size_t>(frames) * Channels) return;

    const bool discontinuity = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
    const bool badTimestamp = (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0 || qpc <= 0;
    const int64_t packetDuration = Time(frames);
    const int64_t rawEnd = qpc + packetDuration;
    const int64_t ahead = badTimestamp ? 0 : (std::max)(int64_t{0}, rawEnd - arrivalTick);

    // Require consecutive ahead packets before shifting qpcBias so one timestamp spike cannot pull paused audio backward.
    const bool unconfirmedJump = !badTimestamp && !(discontinuity && src.seenPacket) &&
                                 (rawEnd - src.qpcBias > arrivalTick + JitterDeadbandTicks);
    if (unconfirmedJump) {
        if (!src.pendingDecay.empty()) {
            FlushPendingDecay(index, false, clock);
        }
        if (!src.pendingAhead.empty() && (arrivalTick - src.pendingAhead.back().arrivalTick) > (TicksPerSecond / 10)) {
            FlushPendingAhead(index, true, clock);
        }
        PendingPacket held;
        held.frames = frames;
        held.flags = flags;
        held.qpc = qpc;
        held.arrivalTick = arrivalTick;
        if (!silent) held.pcm.assign(pcm.begin(), pcm.begin() + static_cast<size_t>(frames) * Channels);
        src.pendingAhead.push_back(std::move(held));

        if (src.pendingAhead.size() >= BiasConfirmPackets) {
            const auto measuredBias = [](const PendingPacket& packet) {
                return packet.qpc + Time(packet.frames) - packet.arrivalTick;
            };
            const auto [lowest, highest] = std::ranges::minmax_element(src.pendingAhead, {}, measuredBias);
            const int64_t lowerBias = measuredBias(*lowest);
            const bool consistent = measuredBias(*highest) - lowerBias <= JitterDeadbandTicks;
            if (consistent) src.qpcBias = lowerBias;
            FlushPendingAhead(index, !consistent, clock);
        }
        return;
    }

    if (!src.pendingAhead.empty()) {
        FlushPendingAhead(index, true, clock);
    }

    if (src.qpcBias > 0 && !badTimestamp) {
        const int64_t calibratedEnd = rawEnd - src.qpcBias;
        const int64_t calibratedStart = (std::min)(qpc - src.qpcBias, arrivalTick - packetDuration);
        const int64_t arrivalStart = arrivalTick - packetDuration;
        if (!src.pendingDecay.empty() && (arrivalTick - src.pendingDecay.back().arrivalTick) > (TicksPerSecond / 10)) {
            FlushPendingDecay(index, false, clock);
        }
        const bool continuingDecay = !src.pendingDecay.empty();
        const int64_t refArrival = continuingDecay ? src.pendingDecay.back().arrivalTick : src.lastArrivalTick;
        const bool continuousInterval = refArrival != 0 && (arrivalTick - refArrival) <= (TicksPerSecond / 10);
        const int64_t lag = arrivalTick - calibratedEnd;
        const bool nearSuspension = lag > 0 && WindowHasSuspension(clock, calibratedStart, arrivalTick);
        const bool lagCandidate = nearSuspension ||
                                  (continuousInterval && (lag > ResyncGapTicks || (lag > 0 && continuingDecay)));
        if (lagCandidate && !(discontinuity && src.seenPacket)) {
            PendingPacket held;
            held.frames = frames;
            held.flags = flags;
            held.qpc = qpc;
            held.arrivalTick = arrivalTick;
            if (!silent) held.pcm.assign(pcm.begin(), pcm.begin() + static_cast<size_t>(frames) * Channels);
            src.pendingDecay.push_back(std::move(held));

            if (src.pendingDecay.size() >= BiasDecayPackets &&
                (src.pendingDecay.back().arrivalTick - src.pendingDecay.front().arrivalTick) >= BiasDecayMinSpanTicks) {
                FlushPendingDecay(index, true, clock);
            }
            return;
        }
        if (!src.pendingDecay.empty()) {
            FlushPendingDecay(index, false, clock);
        }
        const bool afterIdleGap = src.lastArrivalTick != 0 && (arrivalTick - src.lastArrivalTick) > (TicksPerSecond / 5);
        if ((afterIdleGap || (discontinuity && src.seenPacket)) && calibratedEnd < (arrivalTick - ResyncGapTicks)) {
            src.qpcBias = ahead;
        }
    } else if (!src.pendingDecay.empty()) {
        FlushPendingDecay(index, false, clock);
    }

    MixSinglePacket(index, pcm, frames, flags, qpc, arrivalTick, clock, false);
}

void ScreenRecordingAudioMixer::FlushPendingAhead(size_t index, bool useFallback, const ScreenRecordingClock& clock) {
    auto& src = sources_[index];
    auto held = std::move(src.pendingAhead);
    src.pendingAhead.clear();
    for (const auto& candidate : held) {
        MixSinglePacket(index, candidate.pcm, candidate.frames, candidate.flags,
            candidate.qpc, candidate.arrivalTick, clock, useFallback);
    }
}

void ScreenRecordingAudioMixer::FlushPendingDecay(size_t index, bool confirmed, const ScreenRecordingClock& clock) {
    auto& src = sources_[index];
    auto held = std::move(src.pendingDecay);
    src.pendingDecay.clear();
    if (held.empty()) return;

    if (confirmed) {
        int64_t confirmedBias = 0;
        for (const auto& candidate : held) {
            confirmedBias = (std::max)(confirmedBias,
                (std::max)(int64_t{0}, candidate.qpc + Time(candidate.frames) - candidate.arrivalTick));
        }
        src.qpcBias = confirmedBias;
        for (const auto& candidate : held) {
            MixSinglePacket(index, candidate.pcm, candidate.frames, candidate.flags,
                candidate.qpc, candidate.arrivalTick, clock, false);
        }
        return;
    }

    for (const auto& candidate : held) {
        const int64_t packetDuration = Time(candidate.frames);
        const int64_t arrivalStart = candidate.arrivalTick - packetDuration;
        const int64_t calibratedStart = (std::min)(candidate.qpc - src.qpcBias, arrivalStart);
        const int64_t ambiguityStart = (std::min)(calibratedStart, arrivalStart);
        if (WindowHasSuspension(clock, ambiguityStart, candidate.arrivalTick)) {
            if (WindowHasActive(clock, arrivalStart, candidate.arrivalTick)) {
                interrupted_ = true;
            }
            src.hasCursor = false;
            src.lastArrivalTick = candidate.arrivalTick;
            src.lastPacketEnd = candidate.arrivalTick;
            continue;
        }
        MixSinglePacket(index, candidate.pcm, candidate.frames, candidate.flags,
            candidate.qpc, candidate.arrivalTick, clock, false);
    }
}

void ScreenRecordingAudioMixer::MixSinglePacket(size_t index, std::span<const int16_t> pcm, uint32_t frames, DWORD flags,
    int64_t qpc, int64_t arrivalTick, const ScreenRecordingClock& clock, bool forceArrivalFallback) {
    auto& src = sources_[index];
    const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
    const bool discontinuity = (flags & AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY) != 0;
    const bool badTimestamp = forceArrivalFallback || (flags & AUDCLNT_BUFFERFLAGS_TIMESTAMP_ERROR) != 0 || qpc <= 0;
    if (!silent && pcm.size() < static_cast<size_t>(frames) * Channels) return;

    // Packet #0 after IAudioClient::Start normally carries DATA_DISCONTINUITY; only flag subsequent mid-stream losses.
    if (discontinuity && src.seenPacket) {
        src.hasCursor = false;
        if (!clock.At(arrivalTick).suspended) interrupted_ = true;
    }
    src.seenPacket = true;

    const int64_t packetDuration = Time(frames);
    const int64_t arrivalStart = arrivalTick - packetDuration;
    int64_t packetStart = arrivalStart;
    if (!badTimestamp) {
        packetStart = (std::min)(qpc - src.qpcBias, arrivalStart);
        if (src.hasCursor && packetStart < clock.origin && arrivalTick > clock.origin &&
            !clock.At(arrivalTick).suspended) {
            packetStart = (std::max)(clock.origin, (std::min)(src.lastPacketEnd, arrivalStart));
        }
    } else {
        if (src.hasCursor && src.lastArrivalTick != 0 && (arrivalTick - src.lastArrivalTick) <= (TicksPerSecond / 10)) {
            packetStart = (std::min)(src.lastPacketEnd, arrivalStart);
        }
        const int64_t ambiguityStart = (std::min)(packetStart, arrivalStart);
        if (WindowHasSuspension(clock, ambiguityStart, arrivalTick)) {
            if (WindowHasActive(clock, arrivalStart, arrivalTick)) {
                interrupted_ = true;
            }
            src.hasCursor = false;
            src.lastArrivalTick = arrivalTick;
            src.lastPacketEnd = arrivalTick;
            return;
        }
    }
    src.lastArrivalTick = arrivalTick;
    const int64_t clampedEnd = (std::min)(arrivalTick, packetStart + packetDuration);
    src.lastPacketEnd = (src.hasCursor && clampedEnd < src.lastPacketEnd - ResyncGapTicks)
        ? (std::min)(arrivalTick, src.lastPacketEnd + packetDuration)
        : clampedEnd;

    const auto indexAt = [&](int64_t tick) {
        const int64_t delta = (std::max)(int64_t{0}, tick - packetStart);
        const int64_t sample = Frames(delta);
        return (std::min)(sample + (Time(sample) < delta ? 1 : 0), static_cast<int64_t>(frames));
    };

    // A calibrated timestamp and arrival can disagree. Both must place a sample in the same active slice.
    const int64_t arrivalLag = !badTimestamp && src.qpcBias > 0 ? arrivalStart - packetStart : 0;
    const int64_t limit = indexAt(clock.now);
    for (int64_t idx = indexAt(clock.origin); idx < limit;) {
        const auto slice = clock.At(packetStart + Time(idx));
        const int64_t next = (std::min)(limit, indexAt(slice.until));
        if (next <= idx) break;

        const int64_t safeEnd = arrivalLag > 0 ? (std::min)(next, indexAt(slice.until - arrivalLag)) : next;
        const int64_t span = safeEnd - idx;
        if (!slice.suspended && span > 0) {
            const int64_t rawMediaFrame = NearestFrame(slice.mediaTime);
            int64_t targetStart = rawMediaFrame;
            int64_t targetCount = span;

            if (!src.hasCursor) {
                src.hasCursor = true;
            } else {
                const int64_t drift = rawMediaFrame - src.nextFrame;
                if (std::abs(drift) <= JitterDeadbandFrames) {
                    targetStart = src.nextFrame;
                } else if (std::abs(drift) < ResyncGapFrames) {
                    targetStart = src.nextFrame;
                    const int64_t maxAdjust = (std::max)(int64_t{1}, span / 48);
                    int64_t adjust = drift / 8;
                    if (adjust == 0) adjust = drift > 0 ? 1 : -1;
                    adjust = std::clamp(adjust, -maxAdjust, maxAdjust);
                    targetCount = (std::max)(int64_t{1}, span + adjust);
                } else if (drift < 0) {
                    // Never rewind behind the already-mixed cursor on a backward timestamp glitch.
                    targetStart = src.nextFrame;
                }
            }

            const int64_t first = (std::max)({targetStart, written_, src.mixedUntil});
            const int64_t end = (std::min)(targetStart + targetCount, written_ + static_cast<int64_t>(Capacity));
            if (targetStart + targetCount > written_ + static_cast<int64_t>(Capacity)) {
                interrupted_ = true;
            }

            if (!silent && first < end) {
                if (targetCount == span) {
                    for (int64_t i = first; i < end; ++i) {
                        auto* dst = mix_.data() + (i % Capacity) * Channels;
                        const size_t srcOffset = static_cast<size_t>(idx + i - targetStart) * Channels;
                        for (size_t ch = 0; ch < Channels; ++ch) dst[ch] += pcm[srcOffset + ch];
                    }
                } else {
                    for (int64_t i = first; i < end; ++i) {
                        auto* dst = mix_.data() + (i % Capacity) * Channels;
                        const double pos = static_cast<double>(i - targetStart) * static_cast<double>(span) /
                                           static_cast<double>(targetCount);
                        const int64_t s0 = (std::min)(static_cast<int64_t>(pos), span - 1);
                        const int64_t s1 = (std::min)(s0 + 1, span - 1);
                        const double frac = pos - static_cast<double>(s0);
                        const size_t off0 = static_cast<size_t>(idx + s0) * Channels;
                        const size_t off1 = static_cast<size_t>(idx + s1) * Channels;
                        for (size_t ch = 0; ch < Channels; ++ch) {
                            const double a = pcm[off0 + ch];
                            const double b = pcm[off1 + ch];
                            dst[ch] += static_cast<int32_t>(std::llround(a + (b - a) * frac));
                        }
                    }
                }
            }

            if (first < end) src.mixedUntil = end;
            src.nextFrame = (std::max)(targetStart + targetCount, written_);
        }
        idx = next;
    }
}

void ScreenRecordingAudioMixer::Flush(const ScreenRecordingClock& clock) {
    lastClock_ = clock;
    hasLastClock_ = true;
    for (size_t i = 0; i < sources_.size(); ++i) {
        if (!sources_[i].pendingAhead.empty()) {
            FlushPendingAhead(i, true, clock);
        }
        if (!sources_[i].pendingDecay.empty()) {
            FlushPendingDecay(i, false, clock);
        }
    }
}

std::span<const int16_t> ScreenRecordingAudioMixer::Take(uint32_t frames) {
    const uint32_t count = (std::min)(frames, BlockFrames);
    if (hasLastClock_) {
        const int64_t clockMediaEnd = Frames(lastClock_.At(lastClock_.now).mediaTime);
        for (size_t i = 0; i < sources_.size(); ++i) {
            auto& src = sources_[i];
            if (!src.pendingAhead.empty()) {
                const auto slice = lastClock_.At(src.pendingAhead.front().arrivalTick);
                if (written_ + count >= clockMediaEnd ||
                    (!slice.suspended && written_ + count > Frames(slice.mediaTime) + JitterDeadbandFrames)) {
                    FlushPendingAhead(i, true, lastClock_);
                }
            }
            if (!src.pendingDecay.empty()) {
                const auto slice = lastClock_.At(src.pendingDecay.front().arrivalTick);
                if (written_ + count >= clockMediaEnd ||
                    (!slice.suspended && written_ + count > Frames(slice.mediaTime) + JitterDeadbandFrames)) {
                    FlushPendingDecay(i, false, lastClock_);
                }
            }
        }
    }
    for (uint32_t i = 0; i < count; ++i) {
        auto* samples = mix_.data() + ((written_ + i) % Capacity) * Channels;
        for (size_t ch = 0; ch < Channels; ++ch) {
            block_[i * Channels + ch] = static_cast<int16_t>(std::clamp(samples[ch], -32768, 32767));
            samples[ch] = 0;
        }
    }
    written_ += count;
    return std::span(block_).first(static_cast<size_t>(count) * Channels);
}

ScreenRecordingAudio::~ScreenRecordingAudio() {
    StopCapture();
}

void ScreenRecordingAudio::Open(ScreenRecordingAudioOptions options) {
    StopCapture();

    enabled_ = {options.system, options.microphone};
    if (!enabled_[0] && !enabled_[1]) return;

    stopEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    startEvent_.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    if (!stopEvent_ || !startEvent_) winrt::throw_hresult(HRESULT_FROM_WIN32(GetLastError()));

    for (size_t i = 0; i < enabled_.size(); ++i) {
        if (!enabled_[i]) continue;
        sourceEvents_[i].reset(CreateEventW(nullptr, FALSE, FALSE, nullptr));
        if (!sourceEvents_[i]) winrt::throw_hresult(HRESULT_FROM_WIN32(GetLastError()));
    }

    {
        std::lock_guard lock(syncMutex_);
        openDone_ = false;
        startRequested_ = false;
        startDone_ = false;
        captureExited_ = false;
        openError_ = nullptr;
        startError_ = nullptr;
    }

    captureThread_ = std::jthread([this](std::stop_token stop) { CaptureLoop(stop); });

    std::exception_ptr err;
    {
        std::unique_lock lock(syncMutex_);
        syncCv_.wait(lock, [this] { return openDone_ || captureExited_; });
        err = openError_;
    }
    if (err) {
        StopCapture();
        std::rethrow_exception(err);
    }
}

void ScreenRecordingAudio::OpenEndpoint(IMMDeviceEnumerator& devices, size_t index, Source& source, bool start) {
    winrt::com_ptr<IMMDevice> device;
    winrt::check_hresult(devices.GetDefaultAudioEndpoint(source.flow, eConsole, device.put()));
    LPWSTR id = nullptr;
    winrt::check_hresult(device->GetId(&id));
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> endpoint{id, CoTaskMemFree};
    if (source.client && source.endpoint == endpoint.get()) return;

    source.capture = nullptr;
    source.client = nullptr;
    sourceReady_[index].store(false);

    const WAVEFORMATEX format{WAVE_FORMAT_PCM, Channels, Rate, Rate * Channels * sizeof(int16_t),
        Channels * sizeof(int16_t), sizeof(int16_t) * 8, 0};
    winrt::com_ptr<IAudioClient> candidateClient;
    winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
        candidateClient.put_void()));

    DWORD baseFlags = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
    if (source.flow == eRender) baseFlags |= AUDCLNT_STREAMFLAGS_LOOPBACK;

    bool eventDriven = false;
    if (source.event) {
        HRESULT hr = candidateClient->Initialize(AUDCLNT_SHAREMODE_SHARED,
            baseFlags | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, TicksPerSecond, 0, &format, nullptr);
        if (SUCCEEDED(hr)) {
            ResetEvent(source.event);
            hr = candidateClient->SetEventHandle(source.event);
            eventDriven = SUCCEEDED(hr);
        }
        if (!eventDriven) {
            // Re-activate cleanly before falling back to polling mode.
            candidateClient = nullptr;
            winrt::check_hresult(device->Activate(__uuidof(IAudioClient), CLSCTX_INPROC_SERVER, nullptr,
                candidateClient.put_void()));
        }
    }
    if (!eventDriven) {
        winrt::check_hresult(candidateClient->Initialize(
            AUDCLNT_SHAREMODE_SHARED, baseFlags, TicksPerSecond, 0, &format, nullptr));
    }

    winrt::com_ptr<IAudioCaptureClient> candidateCapture;
    winrt::check_hresult(candidateClient->GetService(IID_PPV_ARGS(candidateCapture.put())));
    if (start) winrt::check_hresult(candidateClient->Start());

    source.client = std::move(candidateClient);
    source.capture = std::move(candidateCapture);
    source.endpoint = endpoint.get();
    source.eventDriven = eventDriven;
    sourceReady_[index].store(true);

    CapturedPacket resetMarker;
    resetMarker.sourceIndex = index;
    resetMarker.endpointReset = true;
    EnqueuePacket(std::move(resetMarker));
}

void ScreenRecordingAudio::Start() {
    if (!enabled_[0] && !enabled_[1]) return;
    if (!captureThread_.joinable()) return;

    {
        std::lock_guard lock(syncMutex_);
        startRequested_ = true;
    }
    if (startEvent_) SetEvent(startEvent_.get());

    std::exception_ptr err;
    {
        std::unique_lock lock(syncMutex_);
        syncCv_.wait(lock, [this] { return startDone_ || captureExited_; });
        err = startError_;
    }
    if (err) {
        StopCapture();
        std::rethrow_exception(err);
    }
}

void ScreenRecordingAudio::EnqueuePacket(CapturedPacket&& packet) {
    std::lock_guard lock(queueMutex_);
    if (!packet.endpointReset) {
        queuedFrames_ += packet.frames;
        while (queuedFrames_ > MaxQueuedFrames && !queue_.empty()) {
            const auto& front = queue_.front();
            if (!front.endpointReset) {
                queuedFrames_ -= front.frames;
                captureInterrupted_.store(true);
            }
            queue_.pop_front();
        }
    }
    queue_.push_back(std::move(packet));
}

void ScreenRecordingAudio::DrainCaptureClient(size_t index, IAudioCaptureClient& capture,
    const std::function<void(CapturedPacket&&)>& onPacket) {
    std::vector<CapturedPacket> batch;
    const auto flushBatch = [&] {
        if (batch.empty()) return;
        const int64_t batchEndTick = AudioTicksNow();
        int64_t trailingTicks = 0;
        for (size_t i = batch.size(); i-- > 0;) {
            batch[i].arrivalTick = batchEndTick - trailingTicks;
            trailingTicks += Time(batch[i].frames);
        }
        for (auto& pkt : batch) {
            onPacket(std::move(pkt));
        }
        batch.clear();
    };

    try {
        for (unsigned packets = 0; packets < 256; ++packets) {
            UINT32 available = 0;
            winrt::check_hresult(capture.GetNextPacketSize(&available));
            if (!available) break;

            BYTE* bytes = nullptr;
            UINT32 count = 0;
            DWORD flags = 0;
            UINT64 qpc = 0;
            winrt::check_hresult(capture.GetBuffer(&bytes, &count, &flags, nullptr, &qpc));
            if (!count) {
                winrt::check_hresult(capture.ReleaseBuffer(0));
                break;
            }

            CapturedPacket pkt;
            pkt.sourceIndex = index;
            pkt.frames = count;
            pkt.flags = flags;
            pkt.qpc = static_cast<int64_t>(qpc);
            if (!(flags & AUDCLNT_BUFFERFLAGS_SILENT) && bytes) {
                const auto* pcm = reinterpret_cast<const int16_t*>(bytes);
                pkt.pcm.assign(pcm, pcm + static_cast<size_t>(count) * Channels);
            }
            winrt::check_hresult(capture.ReleaseBuffer(count));
            batch.push_back(std::move(pkt));
        }
    } catch (...) {
        flushBatch();
        throw;
    }
    flushBatch();
}

void ScreenRecordingAudio::DrainSource(size_t index, Source& source) {
    DrainCaptureClient(index, *source.capture, [this](CapturedPacket&& pkt) {
        EnqueuePacket(std::move(pkt));
    });
}

void ScreenRecordingAudio::CaptureLoop(std::stop_token stop) {
    winrt::init_apartment();
    const auto uninit = [](void*) { winrt::uninit_apartment(); };
    const std::unique_ptr<void, decltype(uninit)> apartment{this, uninit};

    const auto markExited = [this](void*) {
        {
            std::lock_guard lock(syncMutex_);
            captureExited_ = true;
        }
        syncCv_.notify_all();
    };
    const std::unique_ptr<void, decltype(markExited)> exitGuard{this, markExited};

    // Keep all WASAPI/COM interfaces strictly thread-local to this capture thread from creation to release.
    winrt::com_ptr<IMMDeviceEnumerator> devices;
    std::array<Source, 2> sources{{{eRender}, {eCapture}}};

    try {
        winrt::check_hresult(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
            IID_PPV_ARGS(devices.put())));
        for (size_t i = 0; i < sources.size(); ++i) {
            sources[i].enabled = enabled_[i];
            sources[i].event = sourceEvents_[i].get();
            if (!sources[i].enabled) continue;
            OpenEndpoint(*devices, i, sources[i], false);
        }
    } catch (...) {
        {
            std::lock_guard lock(syncMutex_);
            openError_ = std::current_exception();
            openDone_ = true;
        }
        syncCv_.notify_all();
        return;
    }

    {
        std::lock_guard lock(syncMutex_);
        openDone_ = true;
    }
    syncCv_.notify_all();

    const std::stop_callback wakeOnStop(stop, [this] {
        if (stopEvent_) SetEvent(stopEvent_.get());
    });

    std::array<HANDLE, 2> startWaitHandles{stopEvent_.get(), startEvent_.get()};
    for (;;) {
        if (stop.stop_requested()) return;
        {
            std::lock_guard lock(syncMutex_);
            if (startRequested_) break;
        }
        WaitForMultipleObjects(static_cast<DWORD>(startWaitHandles.size()), startWaitHandles.data(), FALSE, INFINITE);
    }

    try {
        for (size_t i = 0; i < sources.size(); ++i) {
            auto& source = sources[i];
            if (!source.enabled || !source.client) continue;
            const HRESULT started = source.client->Start();
            if (!AudioEndpointLost(started)) {
                winrt::check_hresult(started);
                continue;
            }
            source.capture = nullptr;
            source.client = nullptr;
            sourceReady_[i].store(false);
            captureInterrupted_.store(true);
        }
    } catch (...) {
        {
            std::lock_guard lock(syncMutex_);
            startError_ = std::current_exception();
            startDone_ = true;
        }
        syncCv_.notify_all();
        return;
    }

    {
        std::lock_guard lock(syncMutex_);
        startDone_ = true;
    }
    syncCv_.notify_all();

    const ScopedMmcssAudio mmcss;
    int64_t nextEndpointCheck = AudioTicksNow() + TicksPerSecond;

    std::array<HANDLE, 3> handles{};
    DWORD handleCount = 0;
    if (stopEvent_) handles[handleCount++] = stopEvent_.get();
    for (const auto& source : sources) {
        if (source.enabled && source.event) handles[handleCount++] = source.event;
    }

    while (!stop.stop_requested()) {
        const int64_t now = AudioTicksNow();
        const bool checkDefaults = now >= nextEndpointCheck;
        if (checkDefaults) nextEndpointCheck = now + TicksPerSecond;

        for (size_t i = 0; i < sources.size(); ++i) {
            auto& source = sources[i];
            if (!source.enabled) continue;
            if (checkDefaults) {
                try {
                    OpenEndpoint(*devices, i, source, true);
                } catch (...) {
                    source.capture = nullptr;
                    source.client = nullptr;
                    sourceReady_[i].store(false);
                }
            }
            if (source.capture) {
                try {
                    DrainSource(i, source);
                } catch (const winrt::hresult_error& e) {
                    source.capture = nullptr;
                    source.client = nullptr;
                    sourceReady_[i].store(false);
                    if (AudioEndpointLost(e.code())) {
                        // Mixer marks interrupted when recording is active during Pump().
                    } else {
                        captureInterrupted_.store(true);
                    }
                } catch (...) {
                    source.capture = nullptr;
                    source.client = nullptr;
                    sourceReady_[i].store(false);
                    captureInterrupted_.store(true);
                }
            }
        }

        if (stop.stop_requested()) break;
        if (handleCount > 0) {
            WaitForMultipleObjects(handleCount, handles.data(), FALSE, 10);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }

    for (size_t i = 0; i < sources.size(); ++i) {
        auto& source = sources[i];
        if (source.capture) {
            try {
                DrainSource(i, source);
            } catch (const winrt::hresult_error& e) {
                sourceReady_[i].store(false);
                if (!AudioEndpointLost(e.code())) captureInterrupted_.store(true);
            } catch (...) {
                sourceReady_[i].store(false);
                captureInterrupted_.store(true);
            }
        }
        if (source.client) {
            source.client->Stop();
        }
    }
}

void ScreenRecordingAudio::StopCapture() {
    if (captureThread_.joinable()) {
        captureThread_.request_stop();
        if (stopEvent_) SetEvent(stopEvent_.get());
        captureThread_.join();
    }
}

void ScreenRecordingAudio::Pump(const ScreenRecordingClock& clock, bool finishing) {
    if (finishing) StopCapture();

    const bool active = !clock.At(clock.now).suspended;
    for (size_t i = 0; i < enabled_.size(); ++i) {
        if (enabled_[i] && !sourceReady_[i].load() && active) {
            mixer_.MarkInterrupted();
        }
    }

    std::deque<CapturedPacket> ready;
    int64_t maxArrival = clock.now;
    {
        std::lock_guard lock(queueMutex_);
        while (!queue_.empty()) {
            const auto& front = queue_.front();
            if (!finishing && !front.endpointReset && front.arrivalTick > clock.now) break;
            if (!front.endpointReset) {
                queuedFrames_ -= front.frames;
                maxArrival = (std::max)(maxArrival, front.arrivalTick);
            }
            ready.push_back(std::move(queue_.front()));
            queue_.pop_front();
        }
    }

    ScreenRecordingClock effectiveClock = clock;
    if (finishing && maxArrival > effectiveClock.now) {
        effectiveClock.now = maxArrival;
    }

    for (const auto& pkt : ready) {
        if (pkt.endpointReset) {
            mixer_.ResetSource(pkt.sourceIndex, effectiveClock);
        } else {
            mixer_.MixPacket(pkt.sourceIndex, pkt.pcm, pkt.frames, pkt.flags, pkt.qpc, pkt.arrivalTick, effectiveClock);
        }
    }
    if (finishing) {
        mixer_.Flush(effectiveClock);
    }
}

std::span<const int16_t> ScreenRecordingAudio::Take(uint32_t frames) {
    return mixer_.Take(frames);
}

} // namespace zencrop::capture
