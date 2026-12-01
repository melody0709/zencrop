#pragma once

#include "window/ScreenRecordingFormat.h"

#include <windows.h>
#include <wincodec.h>
#include <winrt/base.h>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace zencrop::capture {

class ScreenAnimationWriter {
public:
    ScreenAnimationWriter(ScreenRecordingFormat format, bool loop) : format_(format), loop_(loop) {}
    void Open(const wchar_t* path, UINT width, UINT height);
    void Update(const BYTE* bgra, UINT stride, UINT sourceWidth, UINT sourceHeight);
    void Write(int64_t startTicks, int64_t endTicks);
    HRESULT Finalize() noexcept;
    void Close() noexcept;
    bool wroteSample = false;

private:
    WICRect ChangedArea() const;
    void WritePendingFrame();
    void OpenGif();
    void WriteGifFrame();
    void OpenApng();
    void WriteApngFrame();
    void WriteApngControl();
    void OpenWebP();
    void WriteWebPFrame();
    HRESULT FinalizeContainer();
    void WritePngChunk(std::string_view type, std::span<const BYTE> data, std::span<const BYTE> prefix = {});
    void WriteBytes(std::span<const BYTE> bytes);
    void Seek(uint32_t offset);
    uint32_t PendingMilliseconds() const;

    ScreenRecordingFormat format_;
    bool loop_;
    winrt::com_ptr<IWICImagingFactory> factory_;
    winrt::com_ptr<IWICStream> stream_;
    winrt::com_ptr<IWICBitmapEncoder> encoder_;
    std::vector<BYTE> pixels_;
    std::vector<BYTE> pendingPixels_;
    WICRect pendingArea_{};
    bool updated_ = false;
    int64_t pendingStart_ = 0;
    int64_t pendingEnd_ = 0;
    HRESULT frameError_ = S_OK;
    UINT width_ = 0;
    UINT height_ = 0;
    uint32_t frameCount_ = 0;
    uint32_t pngSequence_ = 0;
    uint32_t webpSize_ = 0;
    std::vector<BYTE> pngRows_;
    std::vector<BYTE> pngCompressed_;
};

} // namespace zencrop::capture
