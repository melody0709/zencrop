#pragma once

#include "screenshot/PinnedImageState.h"
#include <windows.h>
#include <string>
#include <vector>

enum PinnedImageMenuCmd : UINT {
    IDM_PIN_COPY = 40001,
    IDM_PIN_COPY_RAW = 40002,
    IDM_PIN_SAVE_AS = 40003,
    IDM_PIN_INPLACE_OCR = 40004,
    IDM_PIN_ANNOTATE = 40005,
    IDM_PIN_RESET_ZOOM_100 = 40006,
    IDM_PIN_TOGGLE_BORDER = 40007,
    IDM_PIN_TOGGLE_CHECKERBOARD = 40008,
    IDM_PIN_ROTATE_LEFT = 40009,
    IDM_PIN_ROTATE_RIGHT = 40010,
    IDM_PIN_FLIP_H = 40011,
    IDM_PIN_FLIP_V = 40012,
    IDM_PIN_RESET_TRANSFORM = 40013,
    IDM_PIN_OPACITY_100 = 40014,
    IDM_PIN_OPACITY_75 = 40015,
    IDM_PIN_OPACITY_50 = 40016,
    IDM_PIN_OPACITY_25 = 40017,
    IDM_PIN_TOGGLE_THUMBNAIL = 40018,
    IDM_PIN_TOGGLE_COLLAPSE = 40019,
    IDM_PIN_TOGGLE_LOCK = 40020,
    IDM_PIN_TOGGLE_CLICK_THROUGH = 40021,
    IDM_PIN_CLOSE = 40022,
    IDM_PIN_CLOSE_ALL = 40023,
};

struct PinnedRasterData {
    int width = 0;
    int height = 0;
    std::vector<DWORD> pixelsTopDown;
    std::wstring error;
};

enum class ClipboardPinKind {
    Empty,
    Pixels,
    FilePaths,
    TextCard,
};

struct ClipboardPinInput {
    ClipboardPinKind kind = ClipboardPinKind::Empty;
    PinnedRasterData raster;
    std::vector<std::wstring> filePaths;
};

HMENU BuildPinnedImageContextMenu(
    const PinnedImageState& state,
    bool inPlaceOcrActive,
    bool canAnnotate,
    bool annotationEditActive);

bool IsSupportedPinImageFileExtension(const std::wstring& path);
PinnedRasterData DecodeImageFileToPixels(const std::wstring& path);
PinnedRasterData RenderTextCardPixels(const std::wstring& text, UINT dpi);
ClipboardPinInput ReadClipboardForPin(HWND owner, UINT dpi);
