#include "ocr/QrCodeDetector.h"

#ifdef ZENCROP_WITH_OPENCV_OBJDETECT
#include <opencv2/imgproc.hpp>
#include <opencv2/objdetect.hpp>
#endif

#include <algorithm>
#include <cwctype>
#include <vector>

namespace {

bool StartsWithAsciiIgnoreCase(std::wstring_view s, std::wstring_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::towlower(s[i]) != std::towlower(prefix[i])) {
            return false;
        }
    }
    return true;
}

std::wstring TrimUrlView(std::wstring_view url) {
    size_t start = 0;
    while (start < url.size() && std::iswspace(url[start])) ++start;
    size_t end = url.size();
    while (end > start && std::iswspace(url[end - 1])) --end;
    return std::wstring(url.substr(start, end - start));
}

std::wstring Utf8ToWideLocal(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (len <= 0) return {};
    std::wstring out(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), len);
    return out;
}

} // namespace

bool IsSafeHttpUrl(std::wstring_view url) {
    const std::wstring trimmed = TrimUrlView(url);
    if (trimmed.size() < 10) return false;
    for (wchar_t ch : trimmed) {
        if (ch <= 0x1F || std::iswspace(ch)) return false;
    }
    return StartsWithAsciiIgnoreCase(trimmed, L"http://") ||
           StartsWithAsciiIgnoreCase(trimmed, L"https://");
}

QrDetectionResult DetectQrCodeFromBgraPixels(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken) {
    QrDetectionResult out;
    if (!pixelsTopDown || width < 21 || height < 21 || stopToken.stop_requested()) {
        return out;
    }

#ifdef ZENCROP_WITH_OPENCV_OBJDETECT
    try {
        cv::Mat bgra(height, width, CV_8UC4, const_cast<DWORD*>(pixelsTopDown));
        cv::Mat gray;
        cv::cvtColor(bgra, gray, cv::COLOR_BGRA2GRAY);
        if (stopToken.stop_requested()) return out;

        constexpr int kMaxDetectEdge = 1280;
        double scale = 1.0;
        cv::Mat detectMat = gray;
        const int maxDim = (std::max)(width, height);
        if (maxDim > kMaxDetectEdge) {
            scale = static_cast<double>(kMaxDetectEdge) / static_cast<double>(maxDim);
            const int dw = (std::max)(21, static_cast<int>(width * scale));
            const int dh = (std::max)(21, static_cast<int>(height * scale));
            cv::resize(gray, detectMat, cv::Size(dw, dh), 0.0, 0.0, cv::INTER_AREA);
        }
        if (stopToken.stop_requested()) return out;

        cv::QRCodeDetector detector;
        std::vector<cv::Point2f> points;
        std::string decoded = detector.detectAndDecode(detectMat, points);
        if (stopToken.stop_requested()) return out;

        if (decoded.empty() && points.size() == 4) {
            decoded = detector.decodeCurved(detectMat, points);
        }
        if (decoded.empty()) return out;

        out.text = Utf8ToWideLocal(decoded);
        if (out.text.empty()) return out;
        out.found = true;
        out.isSafeHttpUrl = IsSafeHttpUrl(out.text);

        if (!points.empty()) {
            double minX = points[0].x, maxX = points[0].x;
            double minY = points[0].y, maxY = points[0].y;
            for (const auto& pt : points) {
                minX = (std::min)(minX, static_cast<double>(pt.x));
                maxX = (std::max)(maxX, static_cast<double>(pt.x));
                minY = (std::min)(minY, static_cast<double>(pt.y));
                maxY = (std::max)(maxY, static_cast<double>(pt.y));
            }
            const double invScale = scale > 0.0 ? (1.0 / scale) : 1.0;
            out.bounds = RECT{
                (std::clamp)(static_cast<LONG>(minX * invScale), 0L, static_cast<LONG>(width)),
                (std::clamp)(static_cast<LONG>(minY * invScale), 0L, static_cast<LONG>(height)),
                (std::clamp)(static_cast<LONG>(std::ceil(maxX * invScale)), 0L, static_cast<LONG>(width)),
                (std::clamp)(static_cast<LONG>(std::ceil(maxY * invScale)), 0L, static_cast<LONG>(height)),
            };
        }
    } catch (...) {
        return QrDetectionResult{};
    }
#else
    (void)pixelsTopDown;
    (void)width;
    (void)height;
    (void)stopToken;
#endif
    return out;
}
