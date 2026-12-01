#pragma once

#include "ocr/OcrTextGeometry.h"
#include <array>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>
#include <windows.h>

// Classification categories for multimodal auto-redaction.
enum class AutoRedactKind {
    Text = 0,
    Number = 1,
    Phone = 2,
    Email = 3,
    IpAddress = 4,
    Url = 5,
    Nickname = 6,
    Avatar = 7,
    Button = 8,
    QrCode = 9,
    IdCard = 10,
    BankCard = 11,
    TokenKey = 12,
};

inline bool AutoRedactKindIsHighPriorityGroup(AutoRedactKind kind) {
    return kind != AutoRedactKind::Text && kind != AutoRedactKind::Number;
}

inline bool AutoRedactKindDefaultEnabled(AutoRedactKind kind) {
    switch (kind) {
    case AutoRedactKind::Text:
    case AutoRedactKind::Number:
    case AutoRedactKind::Button:
        return false;
    default:
        return true;
    }
}

struct AutoRedactCandidate {
    RECT bounds = {};
    RECT fullLineBounds = {};
    AutoRedactKind kind = AutoRedactKind::Text;
    int groupId = 0;
    bool autoEnabled = false;
    std::wstring matchedText;
    std::array<uint8_t, 64> visualHash = {};
    bool hasVisualHash = false;
};

struct AutoRedactOverlayResult {
    uint64_t generation = 0;
    RECT sourceRect = {};
    int mosaicMode = 0;
    bool textScanCompleted = false;
    bool autoProcessPrivacyMosaic = true;
    std::vector<AutoRedactCandidate> candidates;
    bool cancelled = false;
};

// Normalize full-width bracket punctuation before computing text group IDs.
std::wstring NormalizeAutoRedactPunctuation(std::wstring_view text);

// Compute a 64-byte binarized DCT perceptual hash on a top-down BGRA ROI.
bool ComputeDctPerceptualHash64(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    RECT roi,
    std::array<uint8_t, 64>& outBits);

int HammingDistance64(const std::array<uint8_t, 64>& a, const std::array<uint8_t, 64>& b);

// Group spatially contiguous OCR lines in the same paragraph/column into block boxes.
std::vector<OcrTextLineBox> GroupOcrLinesIntoParagraphBlocks(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight);

// Classify OCR text lines into non-overlapping PII spans, Numbers, and paragraph-level Text items.
std::vector<AutoRedactCandidate> DetectPiiInOcrLines(
    const std::vector<OcrTextLineBox>& lines,
    int imageWidth,
    int imageHeight,
    int safeMarginPx = 4,
    bool wholeLineFallback = false);

// Detect visual UI regions (Avatar / Button / adjacent Nickname) and cluster via pHash.
// Any pixels inside shieldedRects (e.g. OCR text lines & QR codes) are masked out before contour extraction.
std::vector<AutoRedactCandidate> DetectVisualRedactRegions(
    const DWORD* pixelsTopDown,
    int width,
    int height,
    std::stop_token stopToken = {},
    const std::vector<RECT>& shieldedRects = {});

// Combine visual candidates, QR bounds, and OCR line items:
// assigns stable groupIds, runs OCR-side Avatar->Nickname promotion, and deduplicates overlaps.
std::vector<AutoRedactCandidate> BuildAutoRedactObjects(
    const std::vector<OcrTextLineBox>& lines,
    const std::vector<AutoRedactCandidate>& visualObjects,
    const std::vector<RECT>& qrBounds,
    int imageWidth,
    int imageHeight,
    int safeMarginPx = 4,
    bool wholeLineFallback = false);
