#include "window/ScreenAnimationWriter.h"

#include <algorithm>
#include <cstring>

namespace zencrop::capture {

void ScreenAnimationWriter::Open(const wchar_t* path, UINT width, UINT height) {
    width_ = width;
    height_ = height;
    pixels_.resize(width * height * 4);
    pendingPixels_.resize(pixels_.size());
    winrt::check_hresult(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(factory_.put())));
    winrt::check_hresult(factory_->CreateStream(stream_.put()));
    winrt::check_hresult(stream_->InitializeFromFilename(path, GENERIC_WRITE));
    switch (format_) {
    case ScreenRecordingFormat::Gif: OpenGif(); break;
    case ScreenRecordingFormat::Apng: OpenApng(); break;
    case ScreenRecordingFormat::WebP: OpenWebP(); break;
    default: winrt::throw_hresult(E_INVALIDARG);
    }
}

void ScreenAnimationWriter::OpenGif() {
    winrt::check_hresult(factory_->CreateEncoder(GUID_ContainerFormatGif, nullptr, encoder_.put()));
    winrt::check_hresult(encoder_->Initialize(stream_.get(), WICBitmapEncoderNoCache));

    if (!loop_) return;
    winrt::com_ptr<IWICMetadataQueryWriter> metadata;
    winrt::check_hresult(encoder_->GetMetadataQueryWriter(metadata.put()));
    BYTE application[]{'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0'};
    BYTE repeat[]{3, 1, 0, 0};
    PROPVARIANT value{};
    value.vt = VT_UI1 | VT_VECTOR;
    value.caub = {static_cast<ULONG>(std::size(application)), application};
    winrt::check_hresult(metadata->SetMetadataByName(L"/appext/Application", &value));
    value.caub = {static_cast<ULONG>(std::size(repeat)), repeat};
    winrt::check_hresult(metadata->SetMetadataByName(L"/appext/Data", &value));
}

void ScreenAnimationWriter::Update(const BYTE* bgra, UINT stride, UINT sourceWidth, UINT sourceHeight) {
    updated_ = true;
    if (width_ != sourceWidth || height_ != sourceHeight) {
        winrt::com_ptr<IWICBitmap> source;
        winrt::check_hresult(factory_->CreateBitmapFromMemory(sourceWidth, sourceHeight, GUID_WICPixelFormat32bppBGR,
            stride, stride * (sourceHeight - 1) + sourceWidth * 4, const_cast<BYTE*>(bgra), source.put()));
        winrt::com_ptr<IWICBitmapScaler> scaler;
        winrt::check_hresult(factory_->CreateBitmapScaler(scaler.put()));
        winrt::check_hresult(scaler->Initialize(source.get(), width_, height_, WICBitmapInterpolationModeFant));
        winrt::check_hresult(scaler->CopyPixels(nullptr, width_ * 4, static_cast<UINT>(pixels_.size()), pixels_.data()));
        return;
    }
    for (UINT y = 0; y < height_; ++y) {
        std::memcpy(pixels_.data() + y * width_ * 4, bgra + y * stride, width_ * 4);
    }
}

void ScreenAnimationWriter::Write(int64_t startTicks, int64_t endTicks) {
    const auto changed = wroteSample && updated_ ? ChangedArea() : WICRect{};
    if (wroteSample && startTicks == pendingEnd_ && changed.Width == 0) {
        pendingEnd_ = endTicks;
        updated_ = false;
        return;
    }
    if (wroteSample) {
        try {
            WritePendingFrame();
        } catch (...) {
            frameError_ = winrt::to_hresult();
            throw;
        }
    }
    pendingArea_ = changed.Width > 0 ? changed : WICRect{0, 0, static_cast<INT>(width_), static_cast<INT>(height_)};
    if (updated_) pendingPixels_.swap(pixels_);
    pendingStart_ = startTicks;
    pendingEnd_ = endTicks;
    updated_ = false;
    wroteSample = true;
}

WICRect ScreenAnimationWriter::ChangedArea() const {
    const auto width = static_cast<INT>(width_);
    const auto height = static_cast<INT>(height_);
    const auto stride = width_ * 4;
    INT left = width, right = 0, top = height, bottom = 0;
    for (INT y = 0; y < height; ++y) {
        const auto* row = pixels_.data() + y * stride;
        const auto* previous = pendingPixels_.data() + y * stride;
        if (!std::memcmp(row, previous, stride)) continue;
        INT x = 0;
        while (x < left && !std::memcmp(row + 4 * x, previous + 4 * x, 4)) ++x;
        left = (std::min)(left, x);
        x = width;
        while (x > right && !std::memcmp(row + 4 * (x - 1), previous + 4 * (x - 1), 4)) --x;
        right = (std::max)(right, x);
        top = (std::min)(top, y);
        bottom = y + 1;
    }
    return right > left ? WICRect{left, top, right - left, bottom - top} : WICRect{};
}

void ScreenAnimationWriter::WritePendingFrame() {
    switch (format_) {
    case ScreenRecordingFormat::Gif: WriteGifFrame(); break;
    case ScreenRecordingFormat::Apng: WriteApngFrame(); break;
    case ScreenRecordingFormat::WebP: WriteWebPFrame(); break;
    default: winrt::throw_hresult(E_INVALIDARG);
    }
    ++frameCount_;
}

void ScreenAnimationWriter::WriteGifFrame() {
    const auto area = pendingArea_;
    const UINT stride = width_ * 4;
    auto* firstPixel = pendingPixels_.data() + area.Y * stride + area.X * 4;
    winrt::com_ptr<IWICBitmap> bitmap;
    winrt::check_hresult(factory_->CreateBitmapFromMemory(area.Width, area.Height, GUID_WICPixelFormat32bppBGR,
        stride, stride * (area.Height - 1) + area.Width * 4, firstPixel, bitmap.put()));
    winrt::com_ptr<IWICPalette> palette;
    winrt::check_hresult(factory_->CreatePalette(palette.put()));
    winrt::check_hresult(palette->InitializeFromBitmap(bitmap.get(), 256, FALSE));
    winrt::com_ptr<IWICFormatConverter> indexed;
    winrt::check_hresult(factory_->CreateFormatConverter(indexed.put()));
    winrt::check_hresult(indexed->Initialize(bitmap.get(), GUID_WICPixelFormat8bppIndexed,
        WICBitmapDitherTypeNone, palette.get(), 0.0, WICBitmapPaletteTypeCustom));

    winrt::com_ptr<IWICBitmapFrameEncode> frame;
    winrt::check_hresult(encoder_->CreateNewFrame(frame.put(), nullptr));
    winrt::check_hresult(frame->Initialize(nullptr));
    winrt::check_hresult(frame->SetSize(area.Width, area.Height));
    auto pixelFormat = GUID_WICPixelFormat8bppIndexed;
    winrt::check_hresult(frame->SetPixelFormat(&pixelFormat));
    winrt::check_hresult(frame->SetPalette(palette.get()));
    winrt::com_ptr<IWICMetadataQueryWriter> metadata;
    winrt::check_hresult(frame->GetMetadataQueryWriter(metadata.put()));
    PROPVARIANT offset{};
    offset.vt = VT_UI2;
    offset.uiVal = static_cast<USHORT>(area.X);
    winrt::check_hresult(metadata->SetMetadataByName(L"/imgdesc/Left", &offset));
    offset.uiVal = static_cast<USHORT>(area.Y);
    winrt::check_hresult(metadata->SetMetadataByName(L"/imgdesc/Top", &offset));
    PROPVARIANT disposal{};
    disposal.vt = VT_UI1;
    disposal.bVal = 1;
    winrt::check_hresult(metadata->SetMetadataByName(L"/grctlext/Disposal", &disposal));
    PROPVARIANT delay{};
    delay.vt = VT_UI2;
    const auto centiseconds = (pendingEnd_ + 50'000) / 100'000 - (pendingStart_ + 50'000) / 100'000;
    delay.uiVal = static_cast<USHORT>(std::clamp<int64_t>(centiseconds, 1, 65'535));
    winrt::check_hresult(metadata->SetMetadataByName(L"/grctlext/Delay", &delay));
    winrt::check_hresult(frame->WriteSource(indexed.get(), nullptr));
    winrt::check_hresult(frame->Commit());
}

HRESULT ScreenAnimationWriter::Finalize() noexcept {
    if (FAILED(frameError_)) return frameError_;
    if (!wroteSample) return S_OK;
    try {
        WritePendingFrame();
        return encoder_ ? encoder_->Commit() : FinalizeContainer();
    } catch (...) {
        return winrt::to_hresult();
    }
}

void ScreenAnimationWriter::Close() noexcept {
    encoder_ = nullptr;
    stream_ = nullptr;
}

} // namespace zencrop::capture
