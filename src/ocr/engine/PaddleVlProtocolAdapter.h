#pragma once

#include "PaddleVlLlamaClient.h"
#include "core/OcrVlModelVersionCatalog.h"

#include <string>
#include <string_view>

// Strategy adapter decoupling OCR engines from version-specific VLM wire
// protocol and table output formats (e.g. OTSL vs direct HTML/Markdown in
// future PaddleOCR-VL 2.x releases).

const OcrVlVersionDescriptor& ResolveActivePaddleVlVersion(
    std::wstring_view configuredVersion,
    const std::string& runningModelName);

PaddleVlLlamaResult SendPaddleVlProtocolRequest(
    const OcrVlVersionDescriptor& version,
    HBITMAP bitmap,
    const std::wstring& endpoint,
    const std::string& modelName,
    const std::wstring& prompt,
    bool tableContent,
    int timeoutMs = 120000,
    int maxTokens = 4096,
    PaddleVlImageEncoding encoding = PaddleVlImageEncoding::Png);

std::wstring PostprocessPaddleVlTableOutput(
    const OcrVlVersionDescriptor& version,
    const std::wstring& rawText);
