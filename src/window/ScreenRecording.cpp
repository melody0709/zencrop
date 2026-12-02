#include "window/ScreenRecording.h"
#include "window/DisplayHdrCaptureBackend.h"

#include <d3d11.h>
#include <dwmapi.h>
#include <codecapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mftransform.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include "window/MonitorGraphicsCapture.h"
#include "window/ScreenAnimationWriter.h"
#include "window/ScreenRecordingAudio.h"
#include "window/ScreenRecordingAv1.h"
#include "window/ScreenRecordingScaler.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

namespace zencrop::capture {
namespace {

using Status = ScreenRecordingResult::Status;
using Codec = ScreenRecordingCodec;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace Wgc = winrt::Windows::Graphics::Capture;
namespace DirectX = winrt::Windows::Graphics::DirectX;

using MediaTime = std::chrono::duration<int64_t, std::ratio<1, 10'000'000>>;

constexpr int64_t FrameTime(int64_t slot, unsigned fps) {
    return slot * MediaTime::period::den / fps;
}

int64_t CompositorTimeNow() {
    LARGE_INTEGER now{}, frequency{};
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&frequency);
    // WGC frame times use the compositor's QPC clock expressed in 100 ns units.
    constexpr auto ticks = MediaTime::period::den;
    return now.QuadPart / frequency.QuadPart * ticks + now.QuadPart % frequency.QuadPart * ticks / frequency.QuadPart;
}

struct VideoSize {
    UINT32 width;
    UINT32 height;
    DWORD ByteCount() const { return width * height * 3 / 2; }
};

constexpr VideoSize FitVideoSize(UINT32 width, UINT32 height, unsigned heightLimit) {
    const double shortLimit = heightLimit;
    const double longLimit = shortLimit * (16.0 / 9.0);
    const double limitWidth = height > width ? shortLimit : longLimit;
    const double limitHeight = height > width ? longLimit : shortLimit;
    const double scale = (std::min)({1.0, limitWidth / width, limitHeight / height});
    return {static_cast<UINT32>(width * scale + 1e-6) & ~1u,
            static_cast<UINT32>(height * scale + 1e-6) & ~1u};
}

static_assert(FitVideoSize(3840, 2160, 1080).width == 1920 && FitVideoSize(3840, 2160, 1080).height == 1080);
static_assert(FitVideoSize(801, 601, 1080).width == 800 && FitVideoSize(801, 601, 1080).height == 600);
static_assert(FitVideoSize(3840, 2160, 540).width == 960);
static_assert(FitVideoSize(1080, 1920, 1080).width == 1080 && FitVideoSize(1080, 1920, 1080).height == 1920);
static_assert(FitVideoSize(2161, 3841, 540).width == 540 && FitVideoSize(2161, 3841, 540).height == 958);
static_assert(FrameTime(24 * 3600, 24) == 36'000'000'000);
static_assert(FrameTime(15, 15) == 10'000'000 && FrameTime(1, 60) == 166'666);

UINT32 VideoBitrate(VideoSize size, const ScreenRecordingOutput& output, bool captureSource) {
    const auto base = (std::max)(500'000u, size.width * size.height * 4);
    if (captureSource) return static_cast<UINT32>((std::min)(35'000'000ull, 3ull * base * output.fps / 30));
    return static_cast<UINT32>(uint64_t{base} * output.fps * output.quality / (30 * 80));
}

struct FreeModule {
    void operator()(HMODULE module) const noexcept { FreeLibrary(module); }
};

struct MediaFoundation {
    const std::unique_ptr<std::remove_pointer_t<HMODULE>, FreeModule> platform{
        LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    const std::unique_ptr<std::remove_pointer_t<HMODULE>, FreeModule> readWrite{
        LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32)};
    const decltype(&MFStartup) startup = Resolve<decltype(&MFStartup)>(platform.get(), "MFStartup");
    const decltype(&MFShutdown) shutdown = Resolve<decltype(&MFShutdown)>(platform.get(), "MFShutdown");
    const decltype(&MFCreateMediaType) createType = Resolve<decltype(&MFCreateMediaType)>(platform.get(), "MFCreateMediaType");
    const decltype(&MFCreateSample) createSample = Resolve<decltype(&MFCreateSample)>(platform.get(), "MFCreateSample");
    const decltype(&MFCreateMemoryBuffer) createBuffer =
        Resolve<decltype(&MFCreateMemoryBuffer)>(platform.get(), "MFCreateMemoryBuffer");
    const decltype(&MFCreateAttributes) createAttributes =
        Resolve<decltype(&MFCreateAttributes)>(platform.get(), "MFCreateAttributes");
    const decltype(&MFCreateSinkWriterFromURL) createWriter =
        Resolve<decltype(&MFCreateSinkWriterFromURL)>(readWrite.get(), "MFCreateSinkWriterFromURL");
    const decltype(&MFCreateSourceReaderFromURL) createReader =
        Resolve<decltype(&MFCreateSourceReaderFromURL)>(readWrite.get(), "MFCreateSourceReaderFromURL");
    bool started = false;

    HRESULT Start() {
        if (!startup || !shutdown || !createType || !createSample || !createBuffer || !createWriter) {
            return HRESULT_FROM_WIN32(ERROR_MOD_NOT_FOUND);
        }
        const HRESULT hr = startup(MF_VERSION, MFSTARTUP_FULL);
        started = SUCCEEDED(hr);
        return hr;
    }

    ~MediaFoundation() { if (started) shutdown(); }

private:
    template <typename Proc>
    static Proc Resolve(HMODULE module, const char* name) {
        return module ? reinterpret_cast<Proc>(GetProcAddress(module, name)) : nullptr;
    }
};

GUID VideoSubtype(Codec codec) {
    if (codec == Codec::Av1) return MFVideoFormat_AV1;
    if (codec == Codec::Hevc) return MFVideoFormat_HEVC;
    return MFVideoFormat_H264;
}

winrt::com_ptr<IMFMediaType> MakeVideoType(const MediaFoundation& mf, VideoSize size, GUID subtype, unsigned fps) {
    winrt::com_ptr<IMFMediaType> type;
    winrt::check_hresult(mf.createType(type.put()));
    winrt::check_hresult(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
    winrt::check_hresult(type->SetGUID(MF_MT_SUBTYPE, subtype));
    winrt::check_hresult(MFSetAttributeSize(type.get(), MF_MT_FRAME_SIZE, size.width, size.height));
    winrt::check_hresult(MFSetAttributeRatio(type.get(), MF_MT_FRAME_RATE, fps, 1));
    winrt::check_hresult(MFSetAttributeRatio(type.get(), MF_MT_PIXEL_ASPECT_RATIO, 1, 1));
    winrt::check_hresult(type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive));
    winrt::check_hresult(type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709));
    winrt::check_hresult(type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235));
    winrt::check_hresult(type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709));
    winrt::check_hresult(type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709));
    return type;
}

constexpr BYTE Luma(int r, int g, int b) {
    return static_cast<BYTE>(16 + ((47 * r + 157 * g + 16 * b + 128) >> 8));
}

static_assert(Luma(0, 0, 0) == 16 && Luma(255, 255, 255) == 235);

void CopyNv12(const BYTE* input, UINT stride, VideoSize size, BYTE* target) {
    BYTE* uv = target + size.width * size.height;
    for (UINT32 y = 0; y < size.height; y += 2) {
        const BYTE* row0 = input + y * stride;
        const BYTE* row1 = row0 + stride;
        BYTE* y0 = target + y * size.width;
        BYTE* y1 = y0 + size.width;
        for (UINT32 x = 0; x < size.width; x += 2) {
            const BYTE* a = row0 + x * 4;
            const BYTE* b = a + 4;
            const BYTE* c = row1 + x * 4;
            const BYTE* d = c + 4;
            y0[x] = Luma(a[2], a[1], a[0]);
            y0[x + 1] = Luma(b[2], b[1], b[0]);
            y1[x] = Luma(c[2], c[1], c[0]);
            y1[x + 1] = Luma(d[2], d[1], d[0]);
            const int red = (a[2] + b[2] + c[2] + d[2] + 2) / 4;
            const int green = (a[1] + b[1] + c[1] + d[1] + 2) / 4;
            const int blue = (a[0] + b[0] + c[0] + d[0] + 2) / 4;
            *uv++ = static_cast<BYTE>(128 + ((-26 * red - 86 * green + 112 * blue + 128) >> 8));
            *uv++ = static_cast<BYTE>(128 + ((112 * red - 102 * green - 10 * blue + 128) >> 8));
        }
    }
}

void VerifyHardwareVideoEncoder(IMFSinkWriter& sink, DWORD stream) {
    winrt::com_ptr<IMFSinkWriterEx> inspector;
    winrt::check_hresult(sink.QueryInterface(IID_PPV_ARGS(inspector.put())));
    for (DWORD index = 0;; ++index) {
        GUID category{};
        winrt::com_ptr<IMFTransform> transform;
        winrt::check_hresult(inspector->GetTransformForStream(stream, index, &category, transform.put()));
        if (category != MFT_CATEGORY_VIDEO_ENCODER) continue;
        winrt::com_ptr<IMFAttributes> attributes;
        UINT32 length = 0;
        winrt::check_hresult(transform->GetAttributes(attributes.put()));
        winrt::check_hresult(attributes->GetStringLength(MFT_ENUM_HARDWARE_URL_Attribute, &length));
        if (!length) winrt::throw_hresult(E_NOINTERFACE);
        return;
    }
}

struct Mp4Writer {
    const MediaFoundation& mf;
    const ScreenRecordingOutput& settings;
    Codec codec;
    bool allowHardware = false;
    bool captureSource = false;
    std::optional<ScreenRecordingAudio> audio;
    winrt::com_ptr<IMFSinkWriter> sink;
    winrt::com_ptr<IMFMediaBuffer> pending;
    DWORD stream = 0;
    DWORD audioStream = 0;
    VideoSize size{};
    int64_t videoEnd = 0;
    bool wroteSample = false;

    void Open(const wchar_t* path, UINT width, UINT height) {
        size = {width, height};
        winrt::com_ptr<IMFAttributes> attributes;
        if (allowHardware && mf.createAttributes) {
            winrt::check_hresult(mf.createAttributes(attributes.put(), 1));
            winrt::check_hresult(attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE));
        }
        winrt::check_hresult(mf.createWriter(path, nullptr, attributes.get(), sink.put()));
        auto output = MakeVideoType(mf, size, VideoSubtype(codec), settings.fps);
        const auto bitrate = VideoBitrate(size, settings, captureSource);
        winrt::check_hresult(output->SetUINT32(MF_MT_AVG_BITRATE, bitrate));
        winrt::check_hresult(sink->AddStream(output.get(), &stream));
        auto input = MakeVideoType(mf, size, MFVideoFormat_NV12, settings.fps);
        winrt::check_hresult(input->SetUINT32(MF_MT_DEFAULT_STRIDE, size.width));
        winrt::com_ptr<IMFAttributes> encoder;
        if (codec == Codec::H264 && allowHardware) {
            // Set rate control before negotiation, or some hardware pads static frames to a fixed rate.
            winrt::check_hresult(mf.createAttributes(encoder.put(), 3));
            winrt::check_hresult(encoder->SetUINT32(CODECAPI_AVEncCommonRateControlMode,
                eAVEncCommonRateControlMode_PeakConstrainedVBR));
            winrt::check_hresult(encoder->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, bitrate));
            winrt::check_hresult(encoder->SetUINT32(CODECAPI_AVEncCommonMaxBitRate, bitrate));
        }
        winrt::check_hresult(sink->SetInputMediaType(stream, input.get(), encoder.get()));
        if (audio) {
            const auto audioType = [&](const GUID& subtype) {
                winrt::com_ptr<IMFMediaType> type;
                winrt::check_hresult(mf.createType(type.put()));
                winrt::check_hresult(type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio));
                winrt::check_hresult(type->SetGUID(MF_MT_SUBTYPE, subtype));
                winrt::check_hresult(type->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, ScreenRecordingAudio::Rate));
                winrt::check_hresult(type->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ScreenRecordingAudio::Channels));
                winrt::check_hresult(type->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16));
                return type;
            };
            auto aac = audioType(MFAudioFormat_AAC);
            winrt::check_hresult(aac->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16'000));
            winrt::check_hresult(sink->AddStream(aac.get(), &audioStream));
            auto pcm = audioType(MFAudioFormat_PCM);
            constexpr UINT32 blockAlign = ScreenRecordingAudio::Channels * sizeof(int16_t);
            winrt::check_hresult(pcm->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, blockAlign));
            winrt::check_hresult(pcm->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, blockAlign * ScreenRecordingAudio::Rate));
            winrt::check_hresult(sink->SetInputMediaType(audioStream, pcm.get(), nullptr));
        }
        winrt::check_hresult(sink->BeginWriting());
        if (encoder) VerifyHardwareVideoEncoder(*sink.get(), stream);
    }

    void Update(const BYTE* bgra, UINT stride, UINT sourceWidth, UINT sourceHeight) {
        if (sourceWidth != size.width || sourceHeight != size.height) winrt::throw_hresult(E_INVALIDARG);
        SetVideoPixels([&](BYTE* target) { CopyNv12(bgra, stride, size, target); });
    }

    void UpdateNv12(const D3D11_MAPPED_SUBRESOURCE& mapped) {
        SetVideoPixels([&](BYTE* target) {
            const auto* source = static_cast<const BYTE*>(mapped.pData);
            for (UINT row = 0; row < size.height * 3 / 2; ++row) {
                std::memcpy(target + row * size.width, source + row * mapped.RowPitch, size.width);
            }
        });
    }

    void SetVideoPixels(const auto& copy) {
        const DWORD byteCount = size.ByteCount();
        winrt::com_ptr<IMFMediaBuffer> pixels;
        winrt::check_hresult(mf.createBuffer(byteCount, pixels.put()));
        BYTE* target = nullptr;
        winrt::check_hresult(pixels->Lock(&target, nullptr, nullptr));
        copy(target);
        winrt::check_hresult(pixels->Unlock());
        winrt::check_hresult(pixels->SetCurrentLength(byteCount));
        pending = std::move(pixels);
    }

    void WriteSample(DWORD streamId, IMFMediaBuffer* buffer, int64_t start, int64_t end) {
        winrt::com_ptr<IMFSample> sample;
        winrt::check_hresult(mf.createSample(sample.put()));
        winrt::check_hresult(sample->AddBuffer(buffer));
        winrt::check_hresult(sample->SetSampleTime(start));
        winrt::check_hresult(sample->SetSampleDuration(end - start));
        winrt::check_hresult(sink->WriteSample(streamId, sample.get()));
    }

    void Write(int64_t start, int64_t end) {
        WriteSample(stream, pending.get(), start, end);
        wroteSample = true;
        videoEnd = end;
        // Give both shared-mode endpoints and any endpoint lag time to deliver samples before Take() advances.
        if (audio) WriteAudioUntil(end - 2'500'000, false);
    }

    void WriteAudioUntil(int64_t end, bool flush) {
        const auto limit = ScreenRecordingAudio::Frames(end);
        while (audio->WrittenFrames() < limit) {
            const auto first = audio->WrittenFrames();
            const auto remaining = limit - first;
            if (!flush && remaining < ScreenRecordingAudio::BlockFrames) break;
            const auto count = static_cast<uint32_t>((std::min)(remaining,
                static_cast<int64_t>(ScreenRecordingAudio::BlockFrames)));
            const auto pcm = std::as_bytes(audio->Take(count));
            const auto bytes = static_cast<DWORD>(pcm.size());
            winrt::com_ptr<IMFMediaBuffer> buffer;
            winrt::check_hresult(mf.createBuffer(bytes, buffer.put()));
            BYTE* target = nullptr;
            winrt::check_hresult(buffer->Lock(&target, nullptr, nullptr));
            std::memcpy(target, pcm.data(), bytes);
            winrt::check_hresult(buffer->Unlock());
            winrt::check_hresult(buffer->SetCurrentLength(bytes));
            WriteSample(audioStream, buffer.get(), ScreenRecordingAudio::Time(first),
                ScreenRecordingAudio::Time(first + count));
        }
    }

    HRESULT Finalize() noexcept { return wroteSample ? sink->Finalize() : S_OK; }
    void Close() noexcept { sink = nullptr; }
};

HRESULT ProbeNativeCodec(const MediaFoundation& mf, const ScreenRecordingOutput& output, VideoSize size,
    const std::wstring& path, Codec codec, bool allowHardware, bool captureSource, std::stop_token stop) {
    constexpr int frames = 8;
    HRESULT result = E_FAIL;
    try {
        Mp4Writer writer{mf, output, codec, allowHardware, captureSource};
        writer.Open(path.c_str(), size.width, size.height);
        std::vector<DWORD> pixels(static_cast<size_t>(size.width) * size.height, 0xff526a81);
        for (int i = 0; i < frames && !stop.stop_requested(); ++i) {
            pixels[i] = 0xffffffff;
            writer.Update(reinterpret_cast<const BYTE*>(pixels.data()), size.width * sizeof(DWORD), size.width, size.height);
            writer.Write(FrameTime(i, output.fps), FrameTime(i + 1, output.fps));
        }
        if (stop.stop_requested()) winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_CANCELLED));
        winrt::check_hresult(writer.Finalize());
        writer.Close();
        if (codec == Codec::H264 && allowHardware) {
            WIN32_FILE_ATTRIBUTE_DATA file{};
            winrt::check_bool(GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &file));
            const uint64_t bytes = (uint64_t{file.nFileSizeHigh} << 32) | file.nFileSizeLow;
            const auto budget = uint64_t{VideoBitrate(size, output, captureSource)} * frames / (8 * output.fps);
            // Allow container headers and keyframe overhead in the short, nearly static probe.
            if (bytes > budget + 32 * 1024) winrt::throw_hresult(E_FAIL);
        }

        if (!mf.createReader) winrt::throw_hresult(E_NOTIMPL);
        winrt::com_ptr<IMFSourceReader> reader;
        winrt::check_hresult(mf.createReader(path.c_str(), nullptr, reader.put()));
        constexpr DWORD stream = MF_SOURCE_READER_FIRST_VIDEO_STREAM;
        winrt::com_ptr<IMFMediaType> input;
        winrt::check_hresult(mf.createType(input.put()));
        winrt::check_hresult(input->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video));
        winrt::check_hresult(input->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12));
        winrt::check_hresult(reader->SetCurrentMediaType(stream, nullptr, input.get()));
        for (int i = 0; i < 12 && !stop.stop_requested(); ++i) {
            winrt::com_ptr<IMFSample> sample;
            DWORD flags = 0;
            winrt::check_hresult(reader->ReadSample(stream, 0, nullptr, &flags, nullptr, sample.put()));
            if (sample) {
                result = S_OK;
                break;
            }
            if (flags & (MF_SOURCE_READERF_ERROR | MF_SOURCE_READERF_ENDOFSTREAM)) break;
        }
    } catch (const winrt::hresult_error& e) {
        result = e.code();
    } catch (...) {
        result = E_FAIL;
    }
    DeleteFileW(path.c_str());
    return result;
}

struct PendingFrame {
    bool ready = false;
    int64_t start = 0;
    int64_t end = 0;

    void Write(auto& writer, int64_t until, unsigned fps) const {
        writer.Write(FrameTime(start, fps), FrameTime(until, fps));
    }
};

void CaptureFrames(HMONITOR monitor, const RECT& monitorRect, const RECT& selection, VideoSize size,
                   auto& writer, const ScreenRecordingOutput& output, ScreenRecordingControl& control,
                   std::stop_token stop, PendingFrame& pending) {
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    DirectX::Direct3D11::IDirect3DDevice winrtDevice{nullptr};
    Wgc::GraphicsCaptureItem item{nullptr};
    if (!Wgc::GraphicsCaptureSession::IsSupported() ||
        !BuildMonitorCaptureResources(monitor, device, context, winrtDevice, item)) {
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED));
    }
    const auto itemSize = item.Size();
    if (itemSize.Width != monitorRect.right - monitorRect.left || itemSize.Height != monitorRect.bottom - monitorRect.top) {
        winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_NOT_SUPPORTED));
    }

    const D3D11_BOX crop{
        static_cast<UINT>(selection.left - monitorRect.left), static_cast<UINT>(selection.top - monitorRect.top), 0,
        static_cast<UINT>(selection.right - monitorRect.left), static_cast<UINT>(selection.bottom - monitorRect.top), 1};
    const D3D11_TEXTURE2D_DESC description{
        crop.right - crop.left, crop.bottom - crop.top, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0},
        D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
    winrt::com_ptr<ID3D11Texture2D> staging;
    const auto ensureStaging = [&] {
        if (!staging) winrt::check_hresult(device->CreateTexture2D(&description, nullptr, staging.put()));
    };
    std::optional<ScreenRecordingScaler> scaler;
    if constexpr (requires(D3D11_MAPPED_SUBRESOURCE mapped) { writer.UpdateNv12(mapped); }) {
        if (description.Width > size.width || description.Height > size.height) {
            if (!scaler.emplace().Open(*device.get(), *context.get(), description.Width, description.Height,
                    size.width, size.height, output.fps)) scaler.reset();
        }
    }
    if (!scaler) ensureStaging();
    const auto withDesktop = [&](const auto& read) {
        ensureStaging();
        if (scaler) context->CopyResource(staging.get(), scaler->Source());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        winrt::check_hresult(context->Map(staging.get(), 0, D3D11_MAP_READ, 0, &mapped));
        try {
            read(static_cast<const BYTE*>(mapped.pData), mapped.RowPitch);
        } catch (...) {
            context->Unmap(staging.get(), 0);
            throw;
        }
        context->Unmap(staging.get(), 0);
    };

    const auto closed = std::make_shared<std::atomic_bool>(false);
    auto closedEvent = item.Closed(winrt::auto_revoke, [closed](auto&&, auto&&) { closed->store(true); });
    auto pool = Wgc::Direct3D11CaptureFramePool::CreateFreeThreaded(
        winrtDevice, DirectX::DirectXPixelFormat::B8G8R8A8UIntNormalized, 2, itemSize);
    auto session = pool.CreateCaptureSession(item);
    bool includeCursor = control.includeCursor.load();
    session.IsCursorCaptureEnabled(includeCursor);
    int64_t cursorFramesFrom = 0;
    DwmFlush();
    session.StartCapture();

    auto nextDisplayCheck = Clock::now();
    ScreenRecordingClock clock;
    control.ReadClock(clock);
    clock.SetOrigin();
    const bool animation = output.format != ScreenRecordingFormat::Mp4;
    const int64_t animationLimit = 60 * output.fps;
    int64_t lastOutputTime = 0;
    ScreenRecordingEffectLayer effects;
    std::vector<DWORD> clean;
    std::vector<DWORD> outputBase, outputWithEffects;
    std::optional<ScreenRecordingBgraScaler> cpuScaler;
    bool cleanCurrent = false;
    bool composedLast = false, baseAnnotated = false, hadEffects = false;
    RECT previousEffects{};
    const UINT outputStride = size.width * sizeof(DWORD);
    const auto writeOutput = [&](std::span<const DWORD> pixels) {
        writer.Update(reinterpret_cast<const BYTE*>(pixels.data()), outputStride, size.width, size.height);
    };
    const auto scaleOutput = [&](const BYTE* pixels, UINT pitch) {
        if (!cpuScaler) cpuScaler.emplace(description.Width, description.Height, size.width, size.height);
        outputBase.resize(static_cast<size_t>(size.width) * size.height);
        cpuScaler->Copy(pixels, pitch, outputBase);
    };
    const auto renderFrame = [&](int64_t timestamp, bool fresh) {
        const bool hasEffects = !effects.pixels.empty();
        const bool annotate = control.composite && (!control.needsComposite || control.needsComposite());
        if (!annotate && !hasEffects) {
            if (fresh || composedLast) {
                bool reduced = false;
                if constexpr (requires(D3D11_MAPPED_SUBRESOURCE mapped) { writer.UpdateNv12(mapped); }) {
                    if (scaler) {
                        D3D11_MAPPED_SUBRESOURCE mapped{};
                        if (SUCCEEDED(scaler->Map(*context.get(), mapped))) {
                            try {
                                writer.UpdateNv12(mapped);
                            } catch (...) {
                                scaler->Unmap(*context.get());
                                throw;
                            }
                            scaler->Unmap(*context.get());
                            reduced = true;
                        }
                    }
                }
                if (!reduced) {
                    withDesktop([&](const BYTE* pixels, UINT stride) {
                        if (description.Width == size.width && description.Height == size.height) {
                            writer.Update(pixels, stride, size.width, size.height);
                        } else {
                            scaleOutput(pixels, stride);
                            writeOutput(outputBase);
                        }
                    });
                    scaler.reset();
                }
            }
            composedLast = baseAnnotated = hadEffects = false;
            return;
        }
        if (annotate && !cleanCurrent) {
            clean.resize(static_cast<size_t>(description.Width) * description.Height);
            withDesktop([&](const BYTE* pixels, UINT stride) {
                const auto rowBytes = description.Width * sizeof(DWORD);
                for (UINT y = 0; y < description.Height; ++y) {
                    std::memcpy(clean.data() + y * static_cast<size_t>(description.Width), pixels + y * stride, rowBytes);
                }
            });
            cleanCurrent = true;
        }
        using Composite = ScreenRecordingControl::Composite;
        std::span<const DWORD> pixels;
        const auto result = annotate ? control.composite(clean, pixels, description.Width, description.Height, timestamp,
            fresh || !baseAnnotated) : Composite::Clean;
        if (result == Composite::Failed) winrt::throw_hresult(E_FAIL);
        const bool annotated = result == Composite::Changed;
        const bool baseChanged = fresh || !composedLast || annotated || (baseAnnotated && result == Composite::Clean);
        if (result == Composite::Unchanged && !baseAnnotated) winrt::throw_hresult(E_UNEXPECTED);
        if (annotated) {
            if (pixels.size() != clean.size()) winrt::throw_hresult(E_INVALIDARG);
            scaleOutput(reinterpret_cast<const BYTE*>(pixels.data()), description.Width * sizeof(DWORD));
        } else if (baseChanged && result == Composite::Clean) {
            if (cleanCurrent) {
                scaleOutput(reinterpret_cast<const BYTE*>(clean.data()), description.Width * sizeof(DWORD));
            } else {
                withDesktop(scaleOutput);
            }
        }
        if (hasEffects) {
            if (!baseChanged && hadEffects) {
                const auto width = previousEffects.right - previousEffects.left;
                for (LONG y = previousEffects.top; y < previousEffects.bottom; ++y) {
                    const auto first = size_t{size.width} * y + previousEffects.left;
                    std::copy_n(outputBase.begin() + first, width, outputWithEffects.begin() + first);
                }
            } else {
                outputWithEffects = outputBase;
            }
            effects.BlendInto(outputWithEffects, size.width);
            writeOutput(outputWithEffects);
            previousEffects = effects.bounds;
        } else if (baseChanged || hadEffects) {
            writeOutput(outputBase);
        }
        baseAnnotated = result != Composite::Clean;
        hadEffects = hasEffects;
        composedLast = true;
    };
    const auto flushAudio = [&] {
        if constexpr (requires { writer.audio; }) {
            if (writer.audio && control.started.load()) {
                control.ReadClock(clock);
                writer.audio->Pump(clock, true);
            }
        }
    };
    try {
        while (!stop.stop_requested()) {
        const auto now = Clock::now();
        const bool requestedCursor = control.includeCursor.load();
        if (includeCursor != requestedCursor) {
            session.IsCursorCaptureEnabled(requestedCursor);
            includeCursor = requestedCursor;
            cursorFramesFrom = CompositorTimeNow();
        }
        if (closed->load()) winrt::throw_hresult(DXGI_ERROR_ACCESS_LOST);
        if (now >= nextDisplayCheck) {
            winrt::check_hresult(device->GetDeviceRemovedReason());
            MONITORINFO info{sizeof(info)};
            if (!GetMonitorInfoW(monitor, &info) || !EqualRect(&monitorRect, &info.rcMonitor)) {
                winrt::throw_hresult(DXGI_ERROR_ACCESS_LOST);
            }
            nextDisplayCheck = now + 1s;
        }

        control.ReadClock(clock);
        auto time = clock.At(clock.now);
        if constexpr (requires { writer.audio; }) {
            if (writer.audio && pending.ready) writer.audio->Pump(clock);
        }
        auto slot = time.mediaTime * output.fps / MediaTime::period::den;
        if (pending.ready) {
            control.elapsedSeconds.store(static_cast<uint32_t>(slot / output.fps));
            if (animation && slot >= animationLimit) {
                pending.end = animationLimit;
                break;
            }
        }
        if (time.suspended || (pending.ready && slot < pending.end)) {
            std::this_thread::sleep_for(5ms);
            continue;
        }

        Wgc::Direct3D11CaptureFrame frame{nullptr};
        for (int i = 0; i < 2; ++i) {
            auto newer = pool.TryGetNextFrame();
            if (!newer) break;
            if (frame) frame.Close();
            frame = std::move(newer);
        }
        if (frame) {
            control.ReadClock(clock);
            time = clock.At(clock.now);
            if (time.suspended) continue;
            const int64_t framesFrom = clock.changes.empty() ? 0 : clock.changes.back().tick;
            if (frame.SystemRelativeTime().count() < (std::max)(framesFrom, cursorFramesFrom)) {
                frame.Close();
                frame = nullptr;
            }
            slot = time.mediaTime * output.fps / MediaTime::period::den;
            if (animation && pending.ready && slot >= animationLimit) {
                pending.end = animationLimit;
                break;
            }
        }
        if (!frame && !pending.ready) {
            if (time.mediaTime >= std::chrono::duration_cast<MediaTime>(3s).count()) {
                winrt::throw_hresult(HRESULT_FROM_WIN32(ERROR_TIMEOUT));
            }
            std::this_thread::sleep_for(5ms);
            continue;
        }

        if (pending.ready) {
            pending.Write(writer, slot, output.fps);
            pending.ready = false;
        }
        const bool freshFrame = static_cast<bool>(frame);
        if (frame) {
            if (frame.ContentSize().Width != itemSize.Width || frame.ContentSize().Height != itemSize.Height) {
                winrt::throw_hresult(DXGI_ERROR_ACCESS_LOST);
            }
            winrt::com_ptr<ID3D11Texture2D> texture;
            winrt::check_hresult(frame.Surface().as<::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>()->GetInterface(
                __uuidof(ID3D11Texture2D), texture.put_void()));
            context->CopySubresourceRegion(scaler ? scaler->Source() : staging.get(), 0, 0, 0, 0, texture.get(), 0, &crop);
            cleanCurrent = false;
        }

        lastOutputTime = control.started.load() ? time.mediaTime : 0;
        if (control.outputEffects) control.outputEffects(effects, size.width, size.height);
        renderFrame(lastOutputTime, freshFrame);
        if (frame) frame.Close();

        if (!control.started.load()) {
            pending.start = 0;
            control.ReadClock(clock);
            clock.SetOrigin();
            if constexpr (requires { writer.audio; }) {
                if (writer.audio) writer.audio->Start();
            }
            control.started.store(true);
            if (control.onStarted) control.onStarted();
        } else {
            pending.start = slot;
        }
        pending.end = pending.start + 1;
        pending.ready = true;
        }
    } catch (...) {
        flushAudio();
        throw;
    }
    flushAudio();
    if (stop.stop_requested() && pending.ready && (control.composite || control.outputEffects)) {
        renderFrame(lastOutputTime, false);
    }
    session.Close();
    pool.Close();
}

ScreenRecordingResult WriteRecording(auto& writer, HMONITOR monitor, const RECT& monitorRect,
    const RECT& selection, const std::wstring& destination, const std::wstring& temporary, VideoSize size,
    const ScreenRecordingOutput& output, ScreenRecordingControl& control, std::stop_token stop) {
    try {
        writer.Open(temporary.c_str(), size.width, size.height);
    } catch (const winrt::hresult_error& e) {
        writer.Close();
        DeleteFileW(temporary.c_str());
        return {Status::SaveFailed, e.code()};
    }

    PendingFrame pending;
    HRESULT captureError = S_OK;
    try {
        CaptureFrames(monitor, monitorRect, selection, size, writer, output, control, stop, pending);
    } catch (const winrt::hresult_error& e) {
        captureError = e.code();
    } catch (...) {
        captureError = E_FAIL;
    }
    control.finalizing.store(true);
    HRESULT writeError = S_OK;
    try {
        if (pending.ready) pending.Write(writer, pending.end, output.fps);
        if constexpr (requires { writer.audio; }) {
            if (writer.audio && writer.wroteSample) writer.WriteAudioUntil(writer.videoEnd, true);
        }
    } catch (const winrt::hresult_error& e) {
        writeError = e.code();
    }
    const HRESULT finalized = writer.Finalize();
    writer.Close();
    if (!writer.wroteSample) {
        DeleteFileW(temporary.c_str());
        if (FAILED(writeError)) return {Status::SaveFailed, writeError};
        return FAILED(captureError) ? ScreenRecordingResult{Status::CaptureFailed, captureError}
                                   : ScreenRecordingResult{Status::Cancelled};
    }
    if (FAILED(finalized)) return {Status::Incomplete, finalized, temporary};
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        return {Status::SaveFailed, HRESULT_FROM_WIN32(GetLastError()), temporary};
    }
    auto result = FAILED(captureError) || FAILED(writeError)
        ? ScreenRecordingResult{Status::Partial, FAILED(captureError) ? captureError : writeError, destination}
        : ScreenRecordingResult{Status::Saved, S_OK, destination};
    if constexpr (requires { writer.audio; }) {
        result.audioInterrupted = writer.audio && writer.audio->Interrupted();
    }
    return result;
}

} // namespace

DWORD ScreenRecordingEffectLayer::Blend(DWORD base, DWORD over) {
    const unsigned remainder = 255 - (over >> 24);
    const auto channel = [=](int shift) {
        return (((over >> shift) & 255u) + (((base >> shift) & 255u) * remainder + 127) / 255) << shift;
    };
    return channel(24) | channel(16) | channel(8) | channel(0);
}

void ScreenRecordingEffectLayer::BlendInto(std::span<DWORD> frame, UINT width) const {
    if (pixels.empty()) return;
    const auto columns = bounds.right - bounds.left;
    const auto rows = bounds.bottom - bounds.top;
    if (!width || bounds.left < 0 || bounds.top < 0 || columns <= 0 || rows <= 0 ||
        static_cast<UINT>(bounds.right) > width || static_cast<size_t>(bounds.bottom) > frame.size() / width ||
        static_cast<size_t>(columns) * rows != pixels.size()) winrt::throw_hresult(E_INVALIDARG);

    for (LONG y = 0; y < rows; ++y) {
        const auto* source = pixels.data() + static_cast<size_t>(y) * columns;
        auto* target = frame.data() + static_cast<size_t>(bounds.top + y) * width + bounds.left;
        for (LONG x = 0; x < columns; ++x) {
            if (source[x]) target[x] = Blend(target[x] | 0xff000000u, source[x]);
        }
    }
}

ScreenRecordingClock::Slice ScreenRecordingClock::At(int64_t tick) const {
    const auto next = std::ranges::upper_bound(changes, tick, {}, &Change::tick);
    const auto state = next == changes.begin() ? Change{} : *std::prev(next);
    const auto excluded = state.skipped + (state.suspended ? tick - state.tick : 0);
    return {tick - origin - (excluded - skippedAtOrigin), next == changes.end() ? now : next->tick, state.suspended};
}

void ScreenRecordingClock::SetOrigin() {
    const auto state = changes.empty() ? Change{} : changes.back();
    skippedAtOrigin = state.skipped + (state.suspended ? now - state.tick : 0);
    origin = now;
}

void ScreenRecordingControl::RecordClockChange() {
    const bool suspend = paused_ || suspendedSurfaces_;
    if (suspend == current_.suspended) return;
    const auto now = CompositorTimeNow();
    const auto skipped = current_.skipped + (current_.suspended ? now - current_.tick : 0);
    current_ = {now, skipped, suspend};
    pendingChanges_.push_back(current_);
}

void ScreenRecordingControl::SetTrayMenuOpen(bool open) {
    if (!open && SurfaceSuspended()) DwmFlush();
    std::lock_guard lock(clockMutex_);
    if (open) ++suspendedSurfaces_;
    else if (suspendedSurfaces_) --suspendedSurfaces_;
    RecordClockChange();
}

bool ScreenRecordingControl::SurfaceSuspended() const {
    std::lock_guard lock(clockMutex_);
    return suspendedSurfaces_ != 0;
}

void ScreenRecordingControl::SetPaused(bool paused) {
    std::lock_guard lock(clockMutex_);
    paused_ = paused;
    RecordClockChange();
}

bool ScreenRecordingControl::IsPaused() const {
    std::lock_guard lock(clockMutex_);
    return paused_;
}

void ScreenRecordingControl::ReadClock(ScreenRecordingClock& clock) {
    std::lock_guard lock(clockMutex_);
    clock.changes.insert(clock.changes.end(), pendingChanges_.begin(), pendingChanges_.end());
    pendingChanges_.clear();
    clock.now = CompositorTimeNow();
}

void ScreenRecordingControl::ResetClock() {
    std::lock_guard lock(clockMutex_);
    pendingChanges_.clear();
    current_ = {};
    paused_ = false;
    RecordClockChange();
}

HMONITOR GetScreenRecordingMonitor(const RECT& selection) {
    if (selection.right - selection.left < 16 || selection.bottom - selection.top < 16) return nullptr;
    HMONITOR monitor = MonitorFromRect(&selection, MONITOR_DEFAULTTONULL);
    MONITORINFO info{sizeof(info)};
    RECT intersection{};
    if (!monitor || !GetMonitorInfoW(monitor, &info) || !IntersectRect(&intersection, &selection, &info.rcMonitor) ||
        !EqualRect(&intersection, &selection)) return nullptr;
    return monitor;
}

bool ScreenRecordingOutputFits(const RECT& selection, unsigned heightLimit) {
    if (selection.right <= selection.left || selection.bottom <= selection.top || !heightLimit) return false;
    const auto size = FitVideoSize(selection.right - selection.left, selection.bottom - selection.top, heightLimit);
    return size.width >= 16 && size.height >= 16;
}

ScreenRecordingResult RecordScreen(const RECT& selection, const std::wstring& destination, const ScreenRecordingOutput& output,
                                  ScreenRecordingControl& control, std::stop_token stop) {
    const HMONITOR monitor = GetScreenRecordingMonitor(selection);
    MONITORINFO info{sizeof(info)};
    if (!monitor || !GetMonitorInfoW(monitor, &info)) return {Status::UnsupportedDisplay};
    for (const auto& region : QueryDisplayColorRegions()) {
        if (region.hMonitor == monitor && region.isActiveHdr) return {Status::UnsupportedDisplay};
    }
    const auto extension = ScreenRecordingExtension(output.format);
    if (extension.empty() || output.height == 0 || output.height > 1080 || output.fps == 0 || output.fps > 60 ||
        output.quality == 0 || output.quality > 100) return {Status::SaveFailed, E_INVALIDARG};
    const auto size = FitVideoSize(selection.right - selection.left, selection.bottom - selection.top, output.height);
    if (!ScreenRecordingOutputFits(selection, output.height)) return {Status::OutputTooSmall};
    if (stop.stop_requested()) return {Status::Cancelled};

    winrt::init_apartment();
    const auto uninit = [](void*) { winrt::uninit_apartment(); };
    const std::unique_ptr<void, decltype(uninit)> apartment{&control, uninit};
    if (!winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
            L"Windows.Graphics.Capture.GraphicsCaptureSession", L"IsCursorCaptureEnabled")) {
        return {Status::UnsupportedWindows};
    }
    GUID id{};
    winrt::check_hresult(CoCreateGuid(&id));
    wchar_t suffix[39]{};
    StringFromGUID2(id, suffix, static_cast<int>(std::size(suffix)));
    const auto folderEnd = destination.find_last_of(L"\\/");
    const auto folder = folderEnd == std::wstring::npos ? L"" : destination.substr(0, folderEnd + 1);
    const auto temporary = std::format(L"{}ZenCrop-{}.part.{}", folder, suffix, extension);
    if (output.format != ScreenRecordingFormat::Mp4) {
        ScreenAnimationWriter writer(output.format, output.loopAnimation);
        return WriteRecording(writer, monitor, info.rcMonitor, selection, destination, temporary, size, output, control, stop);
    }
    MediaFoundation mf;
    const HRESULT startup = mf.Start();
    if (FAILED(startup)) return {Status::MediaUnavailable, startup};
    if (output.codec != Codec::H264 && output.codec != Codec::Hevc && output.codec != Codec::Av1) {
        return {Status::CodecUnavailable, E_INVALIDARG};
    }
    Codec nativeCodec = output.codec;
    bool allowHardware = mf.createAttributes != nullptr;
    std::optional<ScreenRecordingAv1> av1;
    const auto probe = temporary + L".probe.mp4";
    if (output.codec != Codec::H264) {
        HRESULT supported = ProbeNativeCodec(mf, output, size, probe, output.codec, allowHardware, false, stop);
        if (FAILED(supported) && allowHardware && !stop.stop_requested()) {
            allowHardware = false;
            supported = ProbeNativeCodec(mf, output, size, probe, output.codec, false, false, stop);
        }
        if (stop.stop_requested()) return {Status::Cancelled};
        if (FAILED(supported)) {
            if (output.codec == Codec::Hevc) return {Status::CodecUnavailable, supported};
            av1 = ScreenRecordingAv1::Probe(probe, size.width, size.height, output.fps, output.quality, stop);
            if (stop.stop_requested()) return {Status::Cancelled};
            if (!av1) return {Status::Av1Unavailable, supported};
            nativeCodec = Codec::H264;
        }
    }
    if (nativeCodec == Codec::H264) {
        allowHardware = mf.createAttributes &&
            SUCCEEDED(ProbeNativeCodec(mf, output, size, probe, nativeCodec, true, av1.has_value(), stop));
        if (stop.stop_requested()) return {Status::Cancelled};
    }
    Mp4Writer writer{mf, output, nativeCodec, allowHardware, av1.has_value()};
    if (control.audio.system || control.audio.microphone) {
        try {
            writer.audio.emplace();
            writer.audio->Open(control.audio);
        } catch (const winrt::hresult_error& e) {
            return {Status::AudioUnavailable, e.code()};
        }
    }
    const auto source = av1 ? std::filesystem::path(destination).replace_extension(L".av1-source.mp4").native()
                            : destination;
    auto result = WriteRecording(writer, monitor, info.rcMonitor, selection, source, temporary, size, output, control, stop);
    if (writer.allowHardware && result.status == Status::SaveFailed &&
        result.path.empty() && !control.started.load() && !stop.stop_requested()) {
        writer.allowHardware = false;
        result = WriteRecording(writer, monitor, info.rcMonitor, selection, source, temporary, size, output, control, stop);
    }
    if (!av1 || (result.status != Status::Saved && result.status != Status::Partial)) return result;

    control.exportPercent.store(-1);
    control.exportingAv1.store(true);
    HRESULT converted = E_FAIL;
    try {
        converted = av1->Export(source, temporary, writer.videoEnd / 10, control.cancelExport,
            control.exportPercent, result.diagnostic);
    } catch (...) {
        // The source has already been finalized and remains available for recovery.
    }
    control.exportingAv1.store(false);
    if (FAILED(converted)) {
        DeleteFileW(temporary.c_str());
        result.status = Status::Av1ExportFailed;
        result.error = converted;
        return result;
    }
    if (!MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_WRITE_THROUGH)) {
        result.error = HRESULT_FROM_WIN32(GetLastError());
        result.status = Status::SaveFailed;
        result.sourcePath = source;
        result.path = temporary;
        return result;
    }
    DeleteFileW(source.c_str());
    result.path = destination;
    return result;
}

} // namespace zencrop::capture
