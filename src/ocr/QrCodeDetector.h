#pragma once

#include <windows.h>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

struct QrDetectionResult {
    bool found = false;
    std::wstring text;
    bool isSafeHttpUrl = false;
    RECT bounds = {};
};

bool IsSafeHttpUrl(std::wstring_view url);

QrDetectionResult DetectQrCodeFromBgraPixels(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken = {});

std::vector<RECT> DetectQrCodeBoundsFromBgraPixels(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken = {});
