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

#ifdef ZENCROP_WITH_OPENCV_OBJDETECT
namespace {

struct PreparedQrMat {
    cv::Mat detectMat;
    double invScale = 1.0;
};

PreparedQrMat PrepareQrDetectMat(const DWORD* pixelsTopDown, int width, int height) {
    PreparedQrMat out;
    cv::Mat bgra(height, width, CV_8UC4, const_cast<DWORD*>(pixelsTopDown));
    cv::Mat gray;
    cv::cvtColor(bgra, gray, cv::COLOR_BGRA2GRAY);

    constexpr int kMaxDetectEdge = 1280;
    const int maxDim = (std::max)(width, height);
    if (maxDim > kMaxDetectEdge) {
        const double scale = static_cast<double>(kMaxDetectEdge) / static_cast<double>(maxDim);
        const int dw = (std::max)(21, static_cast<int>(width * scale));
        const int dh = (std::max)(21, static_cast<int>(height * scale));
        cv::resize(gray, out.detectMat, cv::Size(dw, dh), 0.0, 0.0, cv::INTER_AREA);
        out.invScale = 1.0 / scale;
    } else {
        out.detectMat = gray;
        out.invScale = 1.0;
    }
    return out;
}

RECT QuadPointsToBounds(
    const std::vector<cv::Point2f>& points,
    double invScale,
    int width,
    int height) {
    if (points.empty()) return {};
    double minX = points[0].x, maxX = points[0].x;
    double minY = points[0].y, maxY = points[0].y;
    for (const auto& pt : points) {
        minX = (std::min)(minX, static_cast<double>(pt.x));
        maxX = (std::max)(maxX, static_cast<double>(pt.x));
        minY = (std::min)(minY, static_cast<double>(pt.y));
        maxY = (std::max)(maxY, static_cast<double>(pt.y));
    }
    return RECT{
        (std::clamp)(static_cast<LONG>(minX * invScale), 0L, static_cast<LONG>(width)),
        (std::clamp)(static_cast<LONG>(minY * invScale), 0L, static_cast<LONG>(height)),
        (std::clamp)(static_cast<LONG>(std::ceil(maxX * invScale)), 0L, static_cast<LONG>(width)),
        (std::clamp)(static_cast<LONG>(std::ceil(maxY * invScale)), 0L, static_cast<LONG>(height)),
    };
}

} // namespace
#endif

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
        const PreparedQrMat prep = PrepareQrDetectMat(pixelsTopDown, width, height);
        if (stopToken.stop_requested()) return out;

        cv::QRCodeDetector detector;
        std::vector<cv::Point2f> points;
        std::string decoded = detector.detectAndDecode(prep.detectMat, points);
        if (stopToken.stop_requested()) return out;

        if (decoded.empty() && points.size() == 4) {
            decoded = detector.decodeCurved(prep.detectMat, points);
        }
        if (decoded.empty()) return out;

        out.text = Utf8ToWideLocal(decoded);
        if (out.text.empty()) return out;
        out.found = true;
        out.isSafeHttpUrl = IsSafeHttpUrl(out.text);
        out.bounds = QuadPointsToBounds(points, prep.invScale, width, height);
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

std::vector<RECT> DetectQrCodeBoundsFromBgraPixels(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken) {
    std::vector<RECT> out;
    if (!pixelsTopDown || width < 21 || height < 21 || stopToken.stop_requested()) {
        return out;
    }

#ifdef ZENCROP_WITH_OPENCV_OBJDETECT
    try {
        const PreparedQrMat prep = PrepareQrDetectMat(pixelsTopDown, width, height);
        if (stopToken.stop_requested()) return out;

        cv::QRCodeDetector detector;
        cv::Mat multiPts;
        if (detector.detectMulti(prep.detectMat, multiPts) && !multiPts.empty()) {
            const int rows = multiPts.rows;
            out.reserve(static_cast<size_t>(rows));
            for (int r = 0; r < rows; ++r) {
                if (stopToken.stop_requested()) return {};
                std::vector<cv::Point2f> quad;
                quad.reserve(4);
                for (int c = 0; c < 4 && c < multiPts.cols; ++c) {
                    const cv::Point2f p = multiPts.at<cv::Point2f>(r, c);
                    quad.push_back(p);
                }
                const RECT rc = QuadPointsToBounds(quad, prep.invScale, width, height);
                if (rc.right - rc.left >= 12 && rc.bottom - rc.top >= 12) {
                    out.push_back(rc);
                }
            }
        }
        if (out.empty() && !stopToken.stop_requested()) {
            std::vector<cv::Point2f> singlePts;
            if (detector.detect(prep.detectMat, singlePts) && singlePts.size() == 4) {
                const RECT rc = QuadPointsToBounds(singlePts, prep.invScale, width, height);
                if (rc.right - rc.left >= 12 && rc.bottom - rc.top >= 12) {
                    out.push_back(rc);
                }
            }
        }
    } catch (...) {
        return {};
    }
#else
    (void)pixelsTopDown;
    (void)width;
    (void)height;
    (void)stopToken;
#endif
    return out;
}
