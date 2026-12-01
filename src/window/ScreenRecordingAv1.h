#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <string>
#include <windows.h>

namespace zencrop::capture {

class ScreenRecordingAv1 {
public:
    static std::optional<ScreenRecordingAv1> Probe(const std::wstring& samplePath, unsigned width, unsigned height,
        unsigned fps, unsigned quality, std::stop_token stop);
    HRESULT Export(const std::wstring& source, const std::wstring& target, int64_t durationUs,
        const std::atomic_bool& cancel, std::atomic<int>& percent, std::wstring& diagnostic) const;

private:
    std::wstring executable_;
    std::wstring encoderArgs_;
};

} // namespace zencrop::capture
