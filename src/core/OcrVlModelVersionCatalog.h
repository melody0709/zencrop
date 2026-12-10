#pragma once

#include "OcrLlamaRuntimeCatalog.h"

#include <string>
#include <string_view>
#include <vector>

// L0 registry of supported PaddleOCR-VL model versions.
// Adding a new VL version (e.g. 1.9 / 2.0) registers one descriptor here so
// Settings, ModelRegistry, LlamaServerManager, DownloadCatalog, and UI stay
// driven by a single authority without hardcoding version branches everywhere.

enum class OcrVlProtocolKind {
    PaddleVlV1LlamaOpenAi = 0,
};

enum class OcrVlTableOutputFormat {
    Otsl = 0,
    Html,
    Markdown,
};

struct OcrVlVersionDescriptor {
    const wchar_t* id = L"";                     // "paddleocr-vl-1.6" / "paddleocr-vl-1.8"
    const wchar_t* relativeDir = L"";            // "paddleocr-vl-1.6" / "paddleocr-vl-1.8"
    const wchar_t* displayNameEn = L"";          // "PaddleOCR-VL 1.6"
    const wchar_t* displayNameZh = L"";          // "PaddleOCR-VL 1.6"
    const wchar_t* canonicalModelName = L"";     // "PaddleOCR-VL-1.6"
    const wchar_t* filenameToken = L"";          // "paddleocr-vl-1.6"
    const wchar_t* chatTemplateFilename = L"";   // "paddleocr-vl-1.6.jinja"
    const wchar_t* requiredLlamaRuntimeId = L""; // "llama-b9128-cpu-x64"
    OcrVlProtocolKind protocolKind = OcrVlProtocolKind::PaddleVlV1LlamaOpenAi;
    OcrVlTableOutputFormat tableOutputFormat = OcrVlTableOutputFormat::Otsl;
    int autoPriority = 0;                        // 1.6 = 160, 1.8 = 180
    int recommendedCtxSize = 0;                  // 0 = follow GGUF metadata
    int recommendedParallelSlots = 0;            // 0 = llama-server default
    bool supportsLocalGguf = true;
    bool supportsCloudJobs = true;
    bool supportsCloudNativePdf = false;
};

const std::vector<OcrVlVersionDescriptor>& OcrVlVersionCatalog();

const OcrVlVersionDescriptor* FindOcrVlVersionById(std::wstring_view id);

const OcrVlVersionDescriptor* DetectOcrVlVersionFromFilename(std::wstring_view filenameOrPath);

// Normalizes settings strings to "auto" or a canonical version id
// ("paddleocr-vl-1.6", "paddleocr-vl-1.8", ...). Unknown/empty -> "auto".
std::wstring NormalizeOcrVlVersionId(std::wstring_view raw);

// Returns all local-capable versions ordered by descending autoPriority.
std::vector<const OcrVlVersionDescriptor*> OcrVlLocalVersionsByPriorityDesc();
