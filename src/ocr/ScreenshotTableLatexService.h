#pragma once

#include "ocr/IVisionOcrPort.h"
#include "ocr/OcrTextGeometry.h"
#include "ocr/OcrUtils.h"

#include <windows.h>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct TableClusterResult {
    int rows = 0;
    int cols = 0;
    std::vector<std::vector<std::wstring>> grid;
    std::wstring tsv;
    std::wstring markdown;
    std::wstring html;
};

struct LatexFormatResult {
    std::wstring rawTex;
    std::wstring inlineDollar;
    std::wstring blockDollar;
    std::wstring previewMarkdown;
};

TableClusterResult ClusterTextLinesToTable(const std::vector<OcrTextLineBox>& lines);
LatexFormatResult FormatLatexResult(std::wstring_view rawOutput);
std::string BuildClipboardHtmlFragmentUtf8(std::wstring_view htmlTable);
bool CopyTableToClipboard(HWND owner, const std::wstring& tsv, const std::wstring& htmlTable);
ocr::VisionOcrResult BuildVisionOcrResultFromOcrOutput(
    ocr::VisionOcrTask task,
    bool ocrSuccess,
    std::wstring_view ocrText,
    const std::vector<OcrTextLineBox>& textLines,
    std::wstring_view ocrError,
    bool tableClusterFallback = false);

class ScreenshotTableLatexService {
public:
    static void ConfigureVisionOcrPort(std::shared_ptr<ocr::IVisionOcrPort> port);
    static bool HasVisionOcrPort();

    static void ExecuteAsync(
        ocr::VisionOcrTask task,
        HBITMAP copiedBitmapOwned,
        std::shared_ptr<ocr::IVisionOcrPort> docOrCloudPort,
        std::shared_ptr<ocr::IVisionOcrPort> fallbackTablePort,
        std::function<void(ocr::VisionOcrResult)> callback);
};
