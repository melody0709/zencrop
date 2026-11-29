#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>
#include <windows.h>

namespace zencrop::capture {

enum class DisplayColorClassification {
    Sdr = 0,
    WideColorGamutSdr,
    ActiveHdr,
};

struct DisplayColorProbeInput {
    bool info2Available = false;
    UINT32 activeColorMode = 0;
    bool advancedColorSupported = false;
    bool advancedColorActiveOrEnabled = false;
    bool wideColorEnforced = false;
    bool highDynamicRangeSupported = false;
    bool highDynamicRangeUserEnabled = false;
    bool wideColorUserEnabled = false;
};

struct MonitorCaptureRegion {
    HMONITOR hMonitor = nullptr;
    RECT monitorRect = {};
    bool isActiveHdr = false;
    float sdrWhiteScale = 1.0f;
    std::wstring deviceName;
};

struct MonitorBlitPlan {
    HMONITOR hMonitor = nullptr;
    RECT captureSubRect = {};
    int srcOffsetX = 0;
    int srcOffsetY = 0;
    int destOffsetX = 0;
    int destOffsetY = 0;
    int width = 0;
    int height = 0;
    bool useHdrBackend = false;
    float sdrWhiteScale = 1.0f;
};

DisplayColorClassification ClassifyDisplayAdvancedColorInfo(const DisplayColorProbeInput& input) noexcept;

float HalfBitsToFloat(uint16_t bits) noexcept;

uint8_t TonemapScRgbChannelToSrgb8(
    float linearScRgb,
    float sdrWhiteScale,
    float peakScaledLuma = 2.0f) noexcept;

std::vector<MonitorBlitPlan> BuildMixedCapturePlan(
    const RECT& targetRect,
    std::span<const MonitorCaptureRegion> monitors);

bool TonemapRgbaHalfBufferToBgra32(
    std::span<const uint16_t> srcRgbaHalf,
    size_t srcRowStrideBytes,
    int copyWidth,
    int copyHeight,
    float sdrWhiteScale,
    DWORD* destSurface,
    int destStridePixels,
    int destOffsetX,
    int destOffsetY) noexcept;

void EnsureOpaqueBgraAlpha(std::span<DWORD> pixels) noexcept;

std::vector<MonitorCaptureRegion> QueryDisplayColorRegions();

struct HdrDeviceSessionCache;

void DestroyHdrDeviceSessionCache(HdrDeviceSessionCache* ptr) noexcept;

struct HdrDeviceSessionCacheDeleter {
    void operator()(HdrDeviceSessionCache* ptr) const noexcept {
        DestroyHdrDeviceSessionCache(ptr);
    }
};

std::unique_ptr<HdrDeviceSessionCache, HdrDeviceSessionCacheDeleter> CreateHdrDeviceSessionCache();

bool ApplyHdrCaptureRegionsOverBgraSurface(
    const RECT& targetRect,
    DWORD* destSurfaceTopDown,
    int destWidth,
    int destHeight,
    DWORD timeoutMs = 150,
    HdrDeviceSessionCache* sessionCache = nullptr);

} // namespace zencrop::capture
