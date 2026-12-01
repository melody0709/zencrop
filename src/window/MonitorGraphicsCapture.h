#pragma once

#include <d3d11.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>

namespace zencrop::capture {

bool BuildMonitorCaptureResources(
    HMONITOR monitor,
    winrt::com_ptr<ID3D11Device>& device,
    winrt::com_ptr<ID3D11DeviceContext>& context,
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem& item);

} // namespace zencrop::capture
