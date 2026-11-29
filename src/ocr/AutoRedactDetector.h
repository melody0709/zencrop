#pragma once

#include "ocr/OcrTextGeometry.h"
#include <windows.h>
#include <stop_token>
#include <string>
#include <vector>

enum class AutoRedactKind {
    Phone = 0,
    Email = 1,
    IdCard = 2,
    BankCard = 3,
    IpAddress = 4,
    TokenKey = 5,
    AvatarOrBubble = 6,
};

struct AutoRedactCandidate {
    RECT bounds = {};
    RECT fullLineBounds = {};
    AutoRedactKind kind = AutoRedactKind::Phone;
    std::wstring matchedText;
};

struct AutoRedactOverlayResult {
    uint64_t generation = 0;
    RECT sourceRect = {};
    int mosaicMode = 0;
    bool textScanCompleted = false;
    std::vector<AutoRedactCandidate> candidates;
};

std::vector<AutoRedactCandidate> DetectPiiInOcrLines(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight,
    int safeMarginPx = 6,
    bool wholeLineFallback = false);

std::vector<AutoRedactCandidate> DetectVisualRedactRegions(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken = {});
