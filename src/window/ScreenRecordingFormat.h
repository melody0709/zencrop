#pragma once

#include <string_view>

namespace zencrop::capture {

enum class ScreenRecordingFormat { Mp4, Gif, Apng, WebP };

constexpr std::wstring_view ScreenRecordingExtension(ScreenRecordingFormat format) {
    switch (format) {
    case ScreenRecordingFormat::Mp4: return L"mp4";
    case ScreenRecordingFormat::Gif: return L"gif";
    case ScreenRecordingFormat::Apng: return L"apng";
    case ScreenRecordingFormat::WebP: return L"webp";
    }
    return {};
}

} // namespace zencrop::capture
