#include "window/DisplayHdrCaptureBackend.h"

#include <d3d11.h>
#include <d3d11_4.h>
#include <dxgi1_2.h>
#include <inspectable.h>
#include <objbase.h>
#include <unknwn.h>
#include <winrt/base.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Metadata.h>
#include <winrt/Windows.Graphics.Capture.h>
#include <winrt/Windows.Graphics.DirectX.h>
#include <winrt/Windows.Graphics.DirectX.Direct3D11.h>
#include <Windows.Graphics.Capture.Interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include "window/MonitorGraphicsCapture.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>

namespace zencrop::capture {
namespace {

constexpr float kTonemapShoulderKnee = 0.85f;
constexpr float kTonemapShoulderHeadroom = 1.0f - kTonemapShoulderKnee;
constexpr float kMinSdrWhiteScale = 0.5f;
constexpr float kMaxSdrWhiteScale = 12.5f;
constexpr float kHdrHighlightThreshold = 1.05f;

#ifndef DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2
constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kDeviceInfoAdvancedColor2 =
    static_cast<DISPLAYCONFIG_DEVICE_INFO_TYPE>(15);
#else
constexpr DISPLAYCONFIG_DEVICE_INFO_TYPE kDeviceInfoAdvancedColor2 =
    DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2;
#endif

constexpr UINT32 kColorModeSdr = 0;
constexpr UINT32 kColorModeWcg = 1;
constexpr UINT32 kColorModeHdr = 2;

struct ComApartmentGuard {
    bool shouldUninit = false;
    ComApartmentGuard() noexcept {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        shouldUninit = (hr == S_OK || hr == S_FALSE);
    }
    ~ComApartmentGuard() {
        if (shouldUninit) {
            CoUninitialize();
        }
    }
    ComApartmentGuard(const ComApartmentGuard&) = delete;
    ComApartmentGuard& operator=(const ComApartmentGuard&) = delete;
};

struct DisplayColorEntry {
    std::wstring deviceName;
    DisplayColorClassification classification = DisplayColorClassification::Sdr;
    float sdrWhiteScale = 1.0f;
};

float QuerySdrWhiteScaleForTarget(LUID adapterId, UINT32 targetId) noexcept {
    DISPLAYCONFIG_SDR_WHITE_LEVEL level = {};
    level.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    level.header.size = sizeof(level);
    level.header.adapterId = adapterId;
    level.header.id = targetId;
    if (DisplayConfigGetDeviceInfo(&level.header) == ERROR_SUCCESS && level.SDRWhiteLevel > 0) {
        const float scale = static_cast<float>(level.SDRWhiteLevel) / 1000.0f;
        return std::clamp(scale, kMinSdrWhiteScale, kMaxSdrWhiteScale);
    }
    return 1.0f;
}

std::vector<DisplayColorEntry> QueryDisplayConfigColorEntries() {
    std::vector<DisplayColorEntry> entries;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;

    LONG status = ERROR_SUCCESS;
    for (int attempt = 0; attempt < 4; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        status = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount);
        if (status != ERROR_SUCCESS || pathCount == 0) {
            return entries;
        }
        paths.resize(pathCount);
        modes.resize(modeCount);
        status = QueryDisplayConfig(
            QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        if (status == ERROR_SUCCESS) {
            paths.resize(pathCount);
            break;
        }
        if (status != ERROR_INSUFFICIENT_BUFFER) {
            return entries;
        }
    }
    if (status != ERROR_SUCCESS) {
        return entries;
    }

    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName = {};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = path.sourceInfo.adapterId;
        sourceName.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS ||
            sourceName.viewGdiDeviceName[0] == L'\0') {
            continue;
        }

        DisplayColorProbeInput probe;
#if defined(NTDDI_WIN11_GA) && (NTDDI_VERSION >= NTDDI_WIN11_GA)
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 info2 = {};
        info2.header.type = kDeviceInfoAdvancedColor2;
        info2.header.size = sizeof(info2);
        info2.header.adapterId = path.targetInfo.adapterId;
        info2.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&info2.header) == ERROR_SUCCESS) {
            probe.info2Available = true;
            probe.activeColorMode = static_cast<UINT32>(info2.activeColorMode);
            probe.advancedColorSupported = info2.advancedColorSupported != 0;
            probe.advancedColorActiveOrEnabled = info2.advancedColorActive != 0;
            probe.highDynamicRangeSupported = info2.highDynamicRangeSupported != 0;
            probe.highDynamicRangeUserEnabled = info2.highDynamicRangeUserEnabled != 0;
            probe.wideColorUserEnabled = info2.wideColorUserEnabled != 0;
        }
#endif
        if (!probe.info2Available) {
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO info1 = {};
            info1.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
            info1.header.size = sizeof(info1);
            info1.header.adapterId = path.targetInfo.adapterId;
            info1.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&info1.header) == ERROR_SUCCESS) {
                probe.advancedColorSupported = info1.advancedColorSupported != 0;
                probe.advancedColorActiveOrEnabled = info1.advancedColorEnabled != 0;
                probe.wideColorEnforced = info1.wideColorEnforced != 0;
            }
        }

        const DisplayColorClassification classification = ClassifyDisplayAdvancedColorInfo(probe);
        const float whiteScale = (classification == DisplayColorClassification::ActiveHdr)
            ? QuerySdrWhiteScaleForTarget(path.targetInfo.adapterId, path.targetInfo.id)
            : 1.0f;

        bool merged = false;
        for (auto& existing : entries) {
            if (_wcsicmp(existing.deviceName.c_str(), sourceName.viewGdiDeviceName) == 0) {
                if (classification == DisplayColorClassification::ActiveHdr) {
                    existing.classification = classification;
                    existing.sdrWhiteScale = whiteScale;
                }
                merged = true;
                break;
            }
        }
        if (!merged) {
            entries.push_back(DisplayColorEntry{
                sourceName.viewGdiDeviceName,
                classification,
                whiteScale,
            });
        }
    }

    return entries;
}

winrt::com_ptr<IDXGIAdapter1> FindAdapterForMonitor(HMONITOR targetMonitor) {
    if (!targetMonitor) return {};
    winrt::com_ptr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(factory.put())))) {
        return {};
    }
    for (UINT adapterIndex = 0;; ++adapterIndex) {
        winrt::com_ptr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(adapterIndex, adapter.put()) == DXGI_ERROR_NOT_FOUND) {
            break;
        }
        for (UINT outputIndex = 0;; ++outputIndex) {
            winrt::com_ptr<IDXGIOutput> output;
            if (adapter->EnumOutputs(outputIndex, output.put()) == DXGI_ERROR_NOT_FOUND) {
                break;
            }
            DXGI_OUTPUT_DESC desc = {};
            if (SUCCEEDED(output->GetDesc(&desc)) && desc.Monitor == targetMonitor) {
                return adapter;
            }
        }
    }
    return {};
}

bool CreateD3D11DeviceForMonitor(
    HMONITOR hMonitor,
    winrt::com_ptr<ID3D11Device>& outDevice,
    winrt::com_ptr<ID3D11DeviceContext>& outContext) {
    constexpr D3D_FEATURE_LEVEL kLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_1,
        D3D_FEATURE_LEVEL_10_0,
    };
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    winrt::com_ptr<IDXGIAdapter1> adapter = FindAdapterForMonitor(hMonitor);
    if (adapter) {
        if (SUCCEEDED(D3D11CreateDevice(
                adapter.get(),
                D3D_DRIVER_TYPE_UNKNOWN,
                nullptr,
                flags,
                kLevels,
                static_cast<UINT>(std::size(kLevels)),
                D3D11_SDK_VERSION,
                outDevice.put(),
                nullptr,
                outContext.put()))) {
            if (auto mt = outDevice.try_as<ID3D11Multithread>()) {
                mt->SetMultithreadProtected(TRUE);
            }
            return true;
        }
        outDevice = nullptr;
        outContext = nullptr;
    }

    if (SUCCEEDED(D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            flags,
            kLevels,
            static_cast<UINT>(std::size(kLevels)),
            D3D11_SDK_VERSION,
            outDevice.put(),
            nullptr,
            outContext.put()))) {
        if (auto mt = outDevice.try_as<ID3D11Multithread>()) {
            mt->SetMultithreadProtected(TRUE);
        }
        return true;
    }
    return false;
}

struct CachedMonitorCaptureResources {
    HMONITOR monitor = nullptr;
    winrt::com_ptr<ID3D11Device> device;
    winrt::com_ptr<ID3D11DeviceContext> context;
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDevice{ nullptr };
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };
};

} // namespace

struct HdrDeviceSessionCache {
    std::mutex mtx;
    std::vector<CachedMonitorCaptureResources> entries;

    bool Acquire(
        HMONITOR hMonitor,
        winrt::com_ptr<ID3D11Device>& outDevice,
        winrt::com_ptr<ID3D11DeviceContext>& outContext,
        winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& outWinrtDevice,
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem& outItem) {
        std::lock_guard<std::mutex> lock(mtx);
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->monitor == hMonitor) {
                if (it->device && SUCCEEDED(it->device->GetDeviceRemovedReason()) &&
                    it->context && it->winrtDevice && it->item) {
                    outDevice = it->device;
                    outContext = it->context;
                    outWinrtDevice = it->winrtDevice;
                    outItem = it->item;
                    return true;
                }
                entries.erase(it);
                break;
            }
        }
        return false;
    }

    void Store(
        HMONITOR hMonitor,
        const winrt::com_ptr<ID3D11Device>& device,
        const winrt::com_ptr<ID3D11DeviceContext>& context,
        const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
        const winrt::Windows::Graphics::Capture::GraphicsCaptureItem& item) {
        std::lock_guard<std::mutex> lock(mtx);
        for (auto& e : entries) {
            if (e.monitor == hMonitor) {
                e.device = device;
                e.context = context;
                e.winrtDevice = winrtDevice;
                e.item = item;
                return;
            }
        }
        entries.push_back(CachedMonitorCaptureResources{ hMonitor, device, context, winrtDevice, item });
    }

    void Evict(HMONITOR hMonitor) {
        std::lock_guard<std::mutex> lock(mtx);
        std::erase_if(entries, [hMonitor](const CachedMonitorCaptureResources& e) {
            return e.monitor == hMonitor;
        });
    }
};

bool BuildMonitorCaptureResources(
    HMONITOR hMonitor,
    winrt::com_ptr<ID3D11Device>& outDevice,
    winrt::com_ptr<ID3D11DeviceContext>& outContext,
    winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& outWinrtDevice,
    winrt::Windows::Graphics::Capture::GraphicsCaptureItem& outItem) {
    outDevice = nullptr;
    outContext = nullptr;
    outWinrtDevice = nullptr;
    outItem = nullptr;

    if (!CreateD3D11DeviceForMonitor(hMonitor, outDevice, outContext)) {
        return false;
    }

    winrt::com_ptr<IDXGIDevice> dxgiDevice = outDevice.try_as<IDXGIDevice>();
    if (!dxgiDevice) {
        return false;
    }

    winrt::com_ptr<IInspectable> deviceInspectable;
    if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgiDevice.get(), deviceInspectable.put()))) {
        return false;
    }
    outWinrtDevice =
        deviceInspectable.as<winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
    if (!outWinrtDevice) {
        return false;
    }

    auto interop = winrt::get_activation_factory<
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem,
        IGraphicsCaptureItemInterop>();
    if (FAILED(interop->CreateForMonitor(
            hMonitor,
            winrt::guid_of<winrt::Windows::Graphics::Capture::GraphicsCaptureItem>(),
            winrt::put_abi(outItem))) ||
        !outItem) {
        return false;
    }

    return true;
}

namespace {

using WgcClock = std::chrono::steady_clock;

bool CaptureWgcFrameWithResources(
    const MonitorBlitPlan& plan,
    WgcClock::time_point deadline,
    DWORD* destSurfaceTopDown,
    int destWidth,
    const winrt::com_ptr<ID3D11Device>& device,
    const winrt::com_ptr<ID3D11DeviceContext>& context,
    const winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice& winrtDevice,
    const winrt::Windows::Graphics::Capture::GraphicsCaptureItem& item) {
    if (WgcClock::now() >= deadline) return false;
    try {
        const auto itemSize = item.Size();
        if (itemSize.Width <= 0 || itemSize.Height <= 0) {
            return false;
        }

        auto framePool =
            winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool::CreateFreeThreaded(
                winrtDevice,
                winrt::Windows::Graphics::DirectX::DirectXPixelFormat::R16G16B16A16Float,
                1,
                itemSize);
        if (!framePool) {
            return false;
        }

        auto session = framePool.CreateCaptureSession(item);
        if (!session) {
            framePool.Close();
            return false;
        }

        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession",
                    L"IsCursorCaptureEnabled")) {
                session.IsCursorCaptureEnabled(false);
            }
        } catch (...) {
        }
        try {
            if (winrt::Windows::Foundation::Metadata::ApiInformation::IsPropertyPresent(
                    L"Windows.Graphics.Capture.GraphicsCaptureSession",
                    L"IsBorderRequired")) {
                session.IsBorderRequired(false);
            }
        } catch (...) {
        }

        struct AsyncCaptureState {
            std::mutex mtx;
            std::condition_variable cv;
            bool completed = false;
            std::atomic<bool> cancelled{false};
            winrt::com_ptr<ID3D11Device> device;
            winrt::com_ptr<ID3D11DeviceContext> context;
            winrt::com_ptr<ID3D11Texture2D> stagingTex;
            DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
            int copyWidth = 0;
            int copyHeight = 0;
            int srcOffsetX = 0;
            int srcOffsetY = 0;
        };

        auto asyncState = std::make_shared<AsyncCaptureState>();
        asyncState->device = device;
        asyncState->context = context;
        asyncState->srcOffsetX = plan.srcOffsetX;
        asyncState->srcOffsetY = plan.srcOffsetY;
        asyncState->copyWidth = plan.width;
        asyncState->copyHeight = plan.height;

        const auto token = framePool.FrameArrived(
            [asyncState](
                const winrt::Windows::Graphics::Capture::Direct3D11CaptureFramePool& pool,
                const winrt::Windows::Foundation::IInspectable&) {
                if (asyncState->cancelled.load(std::memory_order_acquire)) {
                    return;
                }
                std::lock_guard<std::mutex> lock(asyncState->mtx);
                if (asyncState->completed || asyncState->cancelled.load(std::memory_order_acquire)) {
                    return;
                }
                try {
                    auto frame = pool.TryGetNextFrame();
                    if (!frame) return;
                    auto surface = frame.Surface();
                    if (!surface) {
                        frame.Close();
                        return;
                    }
                    auto access = surface.as<
                        ::Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess>();
                    winrt::com_ptr<ID3D11Texture2D> frameTex;
                    if (FAILED(access->GetInterface(IID_PPV_ARGS(frameTex.put()))) || !frameTex) {
                        frame.Close();
                        return;
                    }

                    D3D11_TEXTURE2D_DESC frameDesc = {};
                    frameTex->GetDesc(&frameDesc);
                    const int maxW = static_cast<int>(frameDesc.Width) - asyncState->srcOffsetX;
                    const int maxH = static_cast<int>(frameDesc.Height) - asyncState->srcOffsetY;
                    const int cw = (std::min)(asyncState->copyWidth, maxW);
                    const int ch = (std::min)(asyncState->copyHeight, maxH);
                    if (asyncState->srcOffsetX < 0 || asyncState->srcOffsetY < 0 || cw <= 0 || ch <= 0) {
                        frame.Close();
                        asyncState->completed = true;
                        asyncState->cv.notify_all();
                        return;
                    }

                    D3D11_TEXTURE2D_DESC stagingDesc = {};
                    stagingDesc.Width = static_cast<UINT>(cw);
                    stagingDesc.Height = static_cast<UINT>(ch);
                    stagingDesc.MipLevels = 1;
                    stagingDesc.ArraySize = 1;
                    stagingDesc.Format = frameDesc.Format;
                    stagingDesc.SampleDesc.Count = 1;
                    stagingDesc.SampleDesc.Quality = 0;
                    stagingDesc.Usage = D3D11_USAGE_STAGING;
                    stagingDesc.BindFlags = 0;
                    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                    stagingDesc.MiscFlags = 0;

                    winrt::com_ptr<ID3D11Texture2D> staging;
                    if (SUCCEEDED(asyncState->device->CreateTexture2D(&stagingDesc, nullptr, staging.put())) &&
                        staging) {
                        const D3D11_BOX box = {
                            static_cast<UINT>(asyncState->srcOffsetX),
                            static_cast<UINT>(asyncState->srcOffsetY),
                            0u,
                            static_cast<UINT>(asyncState->srcOffsetX + cw),
                            static_cast<UINT>(asyncState->srcOffsetY + ch),
                            1u,
                        };
                        asyncState->context->CopySubresourceRegion(
                            staging.get(), 0, 0, 0, 0, frameTex.get(), 0, &box);
                        asyncState->context->Flush();
                        asyncState->stagingTex = staging;
                        asyncState->format = frameDesc.Format;
                        asyncState->copyWidth = cw;
                        asyncState->copyHeight = ch;
                    }
                    frame.Close();
                } catch (...) {
                }
                asyncState->completed = true;
                asyncState->cv.notify_all();
            });

        session.StartCapture();

        bool gotFrame = false;
        {
            std::unique_lock<std::mutex> lock(asyncState->mtx);
            gotFrame = asyncState->cv.wait_until(
                lock,
                deadline,
                [&]() { return asyncState->completed; });
        }

        asyncState->cancelled.store(true, std::memory_order_release);
        framePool.FrameArrived(token);
        try {
            session.Close();
        } catch (...) {
        }
        try {
            framePool.Close();
        } catch (...) {
        }

        if (!gotFrame) {
            return false;
        }

        std::lock_guard<std::mutex> lock(asyncState->mtx);
        if (!asyncState->stagingTex || asyncState->copyWidth <= 0 || asyncState->copyHeight <= 0) {
            return false;
        }

        D3D11_MAPPED_SUBRESOURCE mapped = {};
        HRESULT mapResult = DXGI_ERROR_WAS_STILL_DRAWING;
        while (WgcClock::now() < deadline) {
            mapResult = context->Map(asyncState->stagingTex.get(), 0,
                D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
            if (mapResult != DXGI_ERROR_WAS_STILL_DRAWING) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        if (FAILED(mapResult) || !mapped.pData) {
            return false;
        }

        bool copied = false;
        const int cw = asyncState->copyWidth;
        const int ch = asyncState->copyHeight;
        if (asyncState->format == DXGI_FORMAT_R16G16B16A16_FLOAT) {
            const size_t totalBytes = static_cast<size_t>(mapped.RowPitch) * static_cast<size_t>(ch);
            const auto* rawHalf = static_cast<const uint16_t*>(mapped.pData);
            copied = TonemapRgbaHalfBufferToBgra32(
                std::span<const uint16_t>(rawHalf, totalBytes / sizeof(uint16_t)),
                mapped.RowPitch,
                cw,
                ch,
                plan.sdrWhiteScale,
                destSurfaceTopDown,
                destWidth,
                plan.destOffsetX,
                plan.destOffsetY);
        } else if (asyncState->format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                   asyncState->format == DXGI_FORMAT_R8G8B8A8_UNORM) {
            const bool isRgba = (asyncState->format == DXGI_FORMAT_R8G8B8A8_UNORM);
            const auto* srcBase = static_cast<const uint8_t*>(mapped.pData);
            for (int y = 0; y < ch; ++y) {
                const auto* srcRow = reinterpret_cast<const DWORD*>(
                    srcBase + static_cast<size_t>(y) * mapped.RowPitch);
                DWORD* dstRow = destSurfaceTopDown +
                    static_cast<size_t>(plan.destOffsetY + y) * static_cast<size_t>(destWidth) +
                    plan.destOffsetX;
                for (int x = 0; x < cw; ++x) {
                    DWORD px = srcRow[x];
                    if (isRgba) {
                        const DWORD r = px & 0xFFu;
                        const DWORD g = (px >> 8) & 0xFFu;
                        const DWORD b = (px >> 16) & 0xFFu;
                        px = (r << 16) | (g << 8) | b;
                    }
                    dstRow[x] = 0xFF000000u | (px & 0x00FFFFFFu);
                }
            }
            copied = true;
        }

        context->Unmap(asyncState->stagingTex.get(), 0);
        return copied;
    } catch (...) {
        return false;
    }
}

bool TryCaptureWgcMonitorSubRect(
    const MonitorBlitPlan& plan,
    DWORD timeoutMs,
    DWORD* destSurfaceTopDown,
    int destWidth,
    HdrDeviceSessionCache* sessionCache) {
    if (!plan.hMonitor || plan.width <= 0 || plan.height <= 0 ||
        !destSurfaceTopDown || destWidth <= 0) {
        return false;
    }

    const auto deadline = WgcClock::now() + std::chrono::milliseconds(timeoutMs > 0 ? timeoutMs : 150u);
    ComApartmentGuard comGuard;
    try {
        if (!winrt::Windows::Graphics::Capture::GraphicsCaptureSession::IsSupported()) {
            return false;
        }

        winrt::com_ptr<ID3D11Device> device;
        winrt::com_ptr<ID3D11DeviceContext> context;
        winrt::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice winrtDevice{ nullptr };
        winrt::Windows::Graphics::Capture::GraphicsCaptureItem item{ nullptr };

        if (sessionCache && sessionCache->Acquire(plan.hMonitor, device, context, winrtDevice, item)) {
            if (CaptureWgcFrameWithResources(
                    plan, deadline, destSurfaceTopDown, destWidth, device, context, winrtDevice, item)) {
                return true;
            }
            sessionCache->Evict(plan.hMonitor);
        }

        if (WgcClock::now() >= deadline ||
            !BuildMonitorCaptureResources(plan.hMonitor, device, context, winrtDevice, item)) {
            return false;
        }
        if (!CaptureWgcFrameWithResources(
                plan, deadline, destSurfaceTopDown, destWidth, device, context, winrtDevice, item)) {
            return false;
        }
        if (sessionCache) {
            sessionCache->Store(plan.hMonitor, device, context, winrtDevice, item);
        }
        return true;
    } catch (...) {
        return false;
    }
}

uint16_t MaxFinitePositiveHalfBits(
    std::span<const uint16_t> srcRgbaHalf,
    size_t srcRowStrideBytes,
    int copyWidth,
    int copyHeight) noexcept {
    uint16_t maxPositive = 0;
    const size_t strideHalfs = srcRowStrideBytes / sizeof(uint16_t);
    for (int y = 0; y < copyHeight; ++y) {
        const uint16_t* row = srcRgbaHalf.data() + static_cast<size_t>(y) * strideHalfs;
        for (int x = 0; x < copyWidth; ++x) {
            const size_t idx = static_cast<size_t>(x) * 4u;
            for (size_t c = 0; c < 3; ++c) {
                const uint16_t bits = row[idx + c];
                if ((bits & 0x8000u) == 0 && bits < 0x7C00u && bits > maxPositive) {
                    maxPositive = bits;
                }
            }
        }
    }
    return maxPositive;
}

} // namespace

DisplayColorClassification ClassifyDisplayAdvancedColorInfo(const DisplayColorProbeInput& input) noexcept {
    if (input.info2Available) {
        if (!input.advancedColorActiveOrEnabled) {
            return DisplayColorClassification::Sdr;
        }
        if (input.activeColorMode == kColorModeHdr) {
            return DisplayColorClassification::ActiveHdr;
        }
        if (input.activeColorMode == kColorModeWcg) {
            return DisplayColorClassification::WideColorGamutSdr;
        }
        return DisplayColorClassification::Sdr;
    }

    if (!input.advancedColorActiveOrEnabled) {
        return DisplayColorClassification::Sdr;
    }
    if (input.wideColorEnforced) {
        return DisplayColorClassification::WideColorGamutSdr;
    }
    return DisplayColorClassification::ActiveHdr;
}

float HalfBitsToFloat(uint16_t h) noexcept {
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    const uint32_t mant = h & 0x03FFu;
    if (exp == 0) {
        if (mant == 0) {
            float out = 0.0f;
            std::memcpy(&out, &sign, sizeof(out));
            return out;
        }
        const float val = std::ldexp(static_cast<float>(mant), -24);
        return (h & 0x8000u) ? -val : val;
    }
    const uint32_t bits = (exp == 0x1Fu)
        ? (sign | 0x7F800000u | (mant << 13))
        : (sign | ((exp + 112u) << 23) | (mant << 13));
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

uint8_t TonemapScRgbChannelToSrgb8(
    float linearScRgb,
    float sdrWhiteScale,
    float peakScaledLuma) noexcept {
    if (std::isnan(linearScRgb) || linearScRgb <= 0.0f) {
        return 0;
    }
    if (!std::isfinite(linearScRgb)) {
        return 255;
    }

    const float safeScale = std::clamp(sdrWhiteScale, kMinSdrWhiteScale, kMaxSdrWhiteScale);
    const float scaled = linearScRgb / safeScale;

    float compressed = scaled;
    if (peakScaledLuma > kHdrHighlightThreshold && scaled > kTonemapShoulderKnee) {
        const float excess = scaled - kTonemapShoulderKnee;
        compressed = kTonemapShoulderKnee +
            kTonemapShoulderHeadroom * (excess / (excess + kTonemapShoulderHeadroom));
    }
    compressed = std::clamp(compressed, 0.0f, 1.0f);

    const float srgb = (compressed <= 0.0031308f)
        ? (compressed * 12.92f)
        : (1.055f * std::pow(compressed, 1.0f / 2.4f) - 0.055f);
    const long q = std::lround(std::clamp(srgb, 0.0f, 1.0f) * 255.0f);
    return static_cast<uint8_t>(std::clamp(q, 0L, 255L));
}

std::vector<MonitorBlitPlan> BuildMixedCapturePlan(
    const RECT& targetRect,
    std::span<const MonitorCaptureRegion> monitors) {
    std::vector<MonitorBlitPlan> plans;
    if (targetRect.right <= targetRect.left || targetRect.bottom <= targetRect.top) {
        return plans;
    }

    for (const auto& mon : monitors) {
        RECT sub = {};
        if (!IntersectRect(&sub, &targetRect, &mon.monitorRect)) {
            continue;
        }
        if (sub.right <= sub.left || sub.bottom <= sub.top) {
            continue;
        }
        MonitorBlitPlan plan;
        plan.hMonitor = mon.hMonitor;
        plan.captureSubRect = sub;
        plan.srcOffsetX = sub.left - mon.monitorRect.left;
        plan.srcOffsetY = sub.top - mon.monitorRect.top;
        plan.destOffsetX = sub.left - targetRect.left;
        plan.destOffsetY = sub.top - targetRect.top;
        plan.width = sub.right - sub.left;
        plan.height = sub.bottom - sub.top;
        plan.useHdrBackend = mon.isActiveHdr;
        plan.sdrWhiteScale = mon.sdrWhiteScale;
        plans.push_back(plan);
    }
    return plans;
}

namespace {

struct CachedTonemapLut {
    int whiteScaleMilli = -1;
    bool hasHdrHighlights = false;
    std::array<uint8_t, 65536u> lut = {};
};

std::mutex g_tonemapLutMutex;
std::vector<CachedTonemapLut> g_tonemapLutCache;

std::array<uint8_t, 65536u> ResolveTonemapLut(float safeScale, float peakScaledLuma) {
    const int scaleMilli = static_cast<int>(std::lround(safeScale * 1000.0f));
    const bool hasHdrHighlights = peakScaledLuma > kHdrHighlightThreshold;
    {
        std::lock_guard<std::mutex> lock(g_tonemapLutMutex);
        for (const auto& entry : g_tonemapLutCache) {
            if (entry.whiteScaleMilli == scaleMilli &&
                entry.hasHdrHighlights == hasHdrHighlights) {
                return entry.lut;
            }
        }
    }

    CachedTonemapLut built;
    built.whiteScaleMilli = scaleMilli;
    built.hasHdrHighlights = hasHdrHighlights;
    const float effectivePeak = hasHdrHighlights ? 2.0f : 1.0f;
    for (uint32_t i = 0; i < 65536u; ++i) {
        built.lut[i] = TonemapScRgbChannelToSrgb8(
            HalfBitsToFloat(static_cast<uint16_t>(i)), safeScale, effectivePeak);
    }

    {
        std::lock_guard<std::mutex> lock(g_tonemapLutMutex);
        for (const auto& entry : g_tonemapLutCache) {
            if (entry.whiteScaleMilli == scaleMilli &&
                entry.hasHdrHighlights == hasHdrHighlights) {
                return entry.lut;
            }
        }
        if (g_tonemapLutCache.size() >= 8u) {
            g_tonemapLutCache.erase(g_tonemapLutCache.begin());
        }
        g_tonemapLutCache.push_back(built);
    }
    return built.lut;
}

} // namespace

bool TonemapRgbaHalfBufferToBgra32(
    std::span<const uint16_t> srcRgbaHalf,
    size_t srcRowStrideBytes,
    int copyWidth,
    int copyHeight,
    float sdrWhiteScale,
    DWORD* destSurface,
    int destStridePixels,
    int destOffsetX,
    int destOffsetY) noexcept {
    if (copyWidth <= 0 || copyHeight <= 0 || !destSurface || destStridePixels <= 0 ||
        destOffsetX < 0 || destOffsetY < 0) {
        return false;
    }
    if (srcRowStrideBytes < static_cast<size_t>(copyWidth) * 4u * sizeof(uint16_t) ||
        (srcRowStrideBytes % sizeof(uint16_t)) != 0) {
        return false;
    }
    const size_t strideHalfs = srcRowStrideBytes / sizeof(uint16_t);
    const size_t requiredHalfs =
        static_cast<size_t>(copyHeight - 1) * strideHalfs + static_cast<size_t>(copyWidth) * 4u;
    if (srcRgbaHalf.size() < requiredHalfs) {
        return false;
    }

    const float safeScale = std::clamp(sdrWhiteScale, kMinSdrWhiteScale, kMaxSdrWhiteScale);
    const uint16_t maxHalfBits =
        MaxFinitePositiveHalfBits(srcRgbaHalf, srcRowStrideBytes, copyWidth, copyHeight);
    const float peakScaledLuma = HalfBitsToFloat(maxHalfBits) / safeScale;
    const auto lut = ResolveTonemapLut(safeScale, peakScaledLuma);

    for (int y = 0; y < copyHeight; ++y) {
        const uint16_t* srcRow = srcRgbaHalf.data() + static_cast<size_t>(y) * strideHalfs;
        DWORD* dstRow = destSurface +
            static_cast<size_t>(destOffsetY + y) * static_cast<size_t>(destStridePixels) +
            destOffsetX;
        for (int x = 0; x < copyWidth; ++x) {
            const size_t base = static_cast<size_t>(x) * 4u;
            const uint32_t r = lut[srcRow[base + 0]];
            const uint32_t g = lut[srcRow[base + 1]];
            const uint32_t b = lut[srcRow[base + 2]];
            dstRow[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    return true;
}

void EnsureOpaqueBgraAlpha(std::span<DWORD> pixels) noexcept {
    for (DWORD& px : pixels) {
        px |= 0xFF000000u;
    }
}

std::vector<MonitorCaptureRegion> QueryDisplayColorRegions() {
    std::vector<MonitorCaptureRegion> regions;
    const auto entries = QueryDisplayConfigColorEntries();

    struct EnumContext {
        const std::vector<DisplayColorEntry>* entries;
        std::vector<MonitorCaptureRegion>* regions;
    } ctx = { &entries, &regions };

    EnumDisplayMonitors(
        nullptr,
        nullptr,
        [](HMONITOR hMon, HDC, LPRECT, LPARAM lParam) -> BOOL {
            auto* c = reinterpret_cast<EnumContext*>(lParam);
            MONITORINFOEXW mi = {};
            mi.cbSize = sizeof(mi);
            if (!GetMonitorInfoW(hMon, &mi)) {
                return TRUE;
            }
            MonitorCaptureRegion region;
            region.hMonitor = hMon;
            region.monitorRect = mi.rcMonitor;
            region.deviceName = mi.szDevice;
            for (const auto& entry : *c->entries) {
                if (_wcsicmp(entry.deviceName.c_str(), mi.szDevice) == 0) {
                    region.isActiveHdr = (entry.classification == DisplayColorClassification::ActiveHdr);
                    region.sdrWhiteScale = entry.sdrWhiteScale;
                    break;
                }
            }
            c->regions->push_back(std::move(region));
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    return regions;
}

void DestroyHdrDeviceSessionCache(HdrDeviceSessionCache* ptr) noexcept {
    delete ptr;
}

std::unique_ptr<HdrDeviceSessionCache, HdrDeviceSessionCacheDeleter> CreateHdrDeviceSessionCache() {
    return std::unique_ptr<HdrDeviceSessionCache, HdrDeviceSessionCacheDeleter>(
        new HdrDeviceSessionCache());
}

bool ApplyHdrCaptureRegionsOverBgraSurface(
    const RECT& targetRect,
    DWORD* destSurfaceTopDown,
    int destWidth,
    int destHeight,
    DWORD timeoutMs,
    HdrDeviceSessionCache* sessionCache) {
    if (!destSurfaceTopDown || destWidth <= 0 || destHeight <= 0 ||
        targetRect.right - targetRect.left != destWidth ||
        targetRect.bottom - targetRect.top != destHeight) {
        return false;
    }

    const auto regions = QueryDisplayColorRegions();
    const auto plans = BuildMixedCapturePlan(targetRect, regions);
    std::vector<const MonitorBlitPlan*> hdrPlans;
    for (const auto& plan : plans) {
        if (plan.useHdrBackend) {
            hdrPlans.push_back(&plan);
        }
    }
    if (hdrPlans.empty()) {
        return false;
    }

    std::atomic<bool> anyWgcReplaced{false};
    if (hdrPlans.size() == 1u) {
        if (TryCaptureWgcMonitorSubRect(
                *hdrPlans[0], timeoutMs, destSurfaceTopDown, destWidth, sessionCache)) {
            anyWgcReplaced.store(true, std::memory_order_relaxed);
        }
    } else {
        std::vector<std::jthread> workers;
        workers.reserve(hdrPlans.size());
        for (const MonitorBlitPlan* plan : hdrPlans) {
            workers.emplace_back([plan, timeoutMs, destSurfaceTopDown, destWidth, sessionCache, &anyWgcReplaced]() {
                if (TryCaptureWgcMonitorSubRect(
                        *plan, timeoutMs, destSurfaceTopDown, destWidth, sessionCache)) {
                    anyWgcReplaced.store(true, std::memory_order_relaxed);
                }
            });
        }
    }

    const bool replaced = anyWgcReplaced.load(std::memory_order_acquire);
    if (replaced) {
        EnsureOpaqueBgraAlpha(
            std::span<DWORD>(destSurfaceTopDown, static_cast<size_t>(destWidth) * static_cast<size_t>(destHeight)));
    }
    return replaced;
}

} // namespace zencrop::capture
