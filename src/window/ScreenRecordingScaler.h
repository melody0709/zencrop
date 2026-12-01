#pragma once

#include <d3d11_1.h>
#include <winrt/base.h>
#include <emmintrin.h>
#include <span>
#include <vector>

namespace zencrop::capture {

class ScreenRecordingScaler {
public:
    bool Open(ID3D11Device& device, ID3D11DeviceContext& context, UINT sourceWidth, UINT sourceHeight,
        UINT outputWidth, UINT outputHeight, UINT fps);
    ID3D11Texture2D* Source() const { return source_.get(); }
    HRESULT Map(ID3D11DeviceContext& context, D3D11_MAPPED_SUBRESOURCE& mapped);
    void Unmap(ID3D11DeviceContext& context);

private:
    winrt::com_ptr<ID3D11VideoContext1> video_;
    winrt::com_ptr<ID3D11VideoProcessor> processor_;
    winrt::com_ptr<ID3D11Texture2D> source_, output_, staging_;
    winrt::com_ptr<ID3D11VideoProcessorInputView> inputView_;
    winrt::com_ptr<ID3D11VideoProcessorOutputView> outputView_;
};

class ScreenRecordingBgraScaler {
public:
    ScreenRecordingBgraScaler(UINT sourceWidth, UINT sourceHeight, UINT outputWidth, UINT outputHeight);
    void Copy(const BYTE* source, UINT pitch, std::span<DWORD> output);

private:
    struct Axis {
        struct Range { UINT first, offset, end; };
        Axis(UINT source, UINT output);
        std::vector<Range> ranges;
        std::vector<uint16_t> weights;
    };

    UINT width_, height_;
    bool sameWidth_, sameHeight_;
    Axis columns_, rows_;
    std::vector<DWORD> row_;
    std::vector<__m128i> sums_;
};

} // namespace zencrop::capture
