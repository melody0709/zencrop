#include "window/ScreenRecordingScaler.h"

#include <algorithm>
#include <cstring>

namespace zencrop::capture {

bool ScreenRecordingScaler::Open(ID3D11Device& device, ID3D11DeviceContext& context,
    UINT sourceWidth, UINT sourceHeight, UINT outputWidth, UINT outputHeight, UINT fps) {
    winrt::com_ptr<ID3D11VideoDevice> videoDevice;
    if (FAILED(device.QueryInterface(IID_PPV_ARGS(videoDevice.put()))) ||
        FAILED(context.QueryInterface(IID_PPV_ARGS(video_.put())))) return false;

    const D3D11_VIDEO_PROCESSOR_CONTENT_DESC content{D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE,
        {fps, 1}, sourceWidth, sourceHeight, {fps, 1}, outputWidth, outputHeight, D3D11_VIDEO_USAGE_PLAYBACK_NORMAL};
    winrt::com_ptr<ID3D11VideoProcessorEnumerator> formats;
    if (FAILED(videoDevice->CreateVideoProcessorEnumerator(&content, formats.put()))) return false;
    const auto conversions = formats.try_as<ID3D11VideoProcessorEnumerator1>();
    constexpr auto rgb = DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709;
    constexpr auto yuv = DXGI_COLOR_SPACE_YCBCR_STUDIO_G22_LEFT_P709;
    BOOL supported = FALSE;
    if (!conversions || FAILED(conversions->CheckVideoProcessorFormatConversion(
            DXGI_FORMAT_B8G8R8A8_UNORM, rgb, DXGI_FORMAT_NV12, yuv, &supported)) || !supported ||
        FAILED(videoDevice->CreateVideoProcessor(formats.get(), 0, processor_.put()))) return false;

    const D3D11_TEXTURE2D_DESC source{sourceWidth, sourceHeight, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM,
        {1, 0}, D3D11_USAGE_DEFAULT, 0, 0, 0};
    D3D11_TEXTURE2D_DESC output{outputWidth, outputHeight, 1, 1, DXGI_FORMAT_NV12,
        {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
    if (FAILED(device.CreateTexture2D(&source, nullptr, source_.put())) ||
        FAILED(device.CreateTexture2D(&output, nullptr, output_.put()))) return false;
    output.Usage = D3D11_USAGE_STAGING;
    output.BindFlags = 0;
    output.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(device.CreateTexture2D(&output, nullptr, staging_.put()))) return false;

    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC inputView{};
    inputView.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC outputView{};
    outputView.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    if (FAILED(videoDevice->CreateVideoProcessorInputView(source_.get(), formats.get(), &inputView, inputView_.put())) ||
        FAILED(videoDevice->CreateVideoProcessorOutputView(output_.get(), formats.get(), &outputView, outputView_.put()))) {
        return false;
    }

    const RECT from{0, 0, static_cast<LONG>(sourceWidth), static_cast<LONG>(sourceHeight)};
    const RECT to{0, 0, static_cast<LONG>(outputWidth), static_cast<LONG>(outputHeight)};
    video_->VideoProcessorSetStreamAutoProcessingMode(processor_.get(), 0, FALSE);
    video_->VideoProcessorSetStreamColorSpace1(processor_.get(), 0, rgb);
    video_->VideoProcessorSetOutputColorSpace1(processor_.get(), yuv);
    video_->VideoProcessorSetStreamSourceRect(processor_.get(), 0, TRUE, &from);
    video_->VideoProcessorSetStreamDestRect(processor_.get(), 0, TRUE, &to);
    video_->VideoProcessorSetOutputTargetRect(processor_.get(), TRUE, &to);
    return true;
}

HRESULT ScreenRecordingScaler::Map(ID3D11DeviceContext& context, D3D11_MAPPED_SUBRESOURCE& mapped) {
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = inputView_.get();
    const HRESULT processed = video_->VideoProcessorBlt(processor_.get(), outputView_.get(), 0, 1, &stream);
    if (FAILED(processed)) return processed;
    context.CopyResource(staging_.get(), output_.get());
    return context.Map(staging_.get(), 0, D3D11_MAP_READ, 0, &mapped);
}

void ScreenRecordingScaler::Unmap(ID3D11DeviceContext& context) {
    context.Unmap(staging_.get(), 0);
}

ScreenRecordingBgraScaler::Axis::Axis(UINT source, UINT output) {
    if (source == output) return;
    ranges.reserve(output);
    for (UINT i = 0; i < output; ++i) {
        const UINT begin = i * source, end = begin + source;
        const UINT first = begin / output;
        const auto offset = static_cast<UINT>(weights.size());
        unsigned previous = 0;
        // Quantize cumulative area so each destination pixel still has exactly 256 units of weight.
        for (UINT boundary = (first + 1) * output;; boundary += output) {
            const auto consumed = (std::min)(boundary, end) - begin;
            const unsigned weight = (consumed * 256 + source / 2) / source;
            weights.push_back(static_cast<uint16_t>(weight - previous));
            if (boundary >= end) break;
            previous = weight;
        }
        ranges.push_back({first, offset, static_cast<UINT>(weights.size())});
    }
}

ScreenRecordingBgraScaler::ScreenRecordingBgraScaler(UINT sourceWidth, UINT sourceHeight, UINT outputWidth,
    UINT outputHeight)
    : width_(outputWidth), height_(outputHeight), sameWidth_(sourceWidth == outputWidth),
      sameHeight_(sourceHeight == outputHeight), columns_(sourceWidth, outputWidth), rows_(sourceHeight, outputHeight),
      row_(sameHeight_ ? 0 : width_), sums_(sameHeight_ ? 0 : width_) {}

void ScreenRecordingBgraScaler::Copy(const BYTE* source, UINT pitch, std::span<DWORD> output) {
    const auto zero = _mm_setzero_si128();
    const auto rounded = _mm_set1_epi16(128);
    const auto unpack = [&](DWORD pixel) { return _mm_unpacklo_epi8(_mm_cvtsi32_si128(static_cast<int>(pixel)), zero); };
    const auto pack = [&](auto sum) {
        return static_cast<DWORD>(_mm_cvtsi128_si32(_mm_packus_epi16(_mm_srli_epi16(_mm_add_epi16(sum, rounded), 8), zero)));
    };
    const auto horizontal = [&](const DWORD* src, DWORD* dst) {
        if (sameWidth_) {
            std::memcpy(dst, src, width_ * sizeof(DWORD));
            return;
        }
        for (UINT x = 0; x < width_; ++x) {
            const auto [first, offset, end] = columns_.ranges[x];
            auto sum = zero;
            for (UINT tap = offset, index = first; tap < end; ++tap, ++index) {
                sum = _mm_add_epi16(sum, _mm_mullo_epi16(unpack(src[index]), _mm_set1_epi16(columns_.weights[tap])));
            }
            dst[x] = pack(sum);
        }
    };
    UINT lastSourceRow = UINT_MAX;
    for (UINT y = 0; y < height_; ++y) {
        auto* dst = output.data() + y * size_t{width_};
        if (sameHeight_) {
            horizontal(reinterpret_cast<const DWORD*>(source + y * size_t{pitch}), dst);
            continue;
        }
        const auto [first, offset, end] = rows_.ranges[y];
        std::ranges::fill(sums_, zero);
        for (UINT tap = offset, row = first; tap < end; ++tap, ++row) {
            if (row != lastSourceRow) {
                horizontal(reinterpret_cast<const DWORD*>(source + row * size_t{pitch}), row_.data());
                lastSourceRow = row;
            }
            const auto weight = _mm_set1_epi16(rows_.weights[tap]);
            for (UINT x = 0; x < width_; ++x) {
                sums_[x] = _mm_add_epi16(sums_[x], _mm_mullo_epi16(unpack(row_[x]), weight));
            }
        }
        for (UINT x = 0; x < width_; ++x) dst[x] = pack(sums_[x]);
    }
}

} // namespace zencrop::capture
