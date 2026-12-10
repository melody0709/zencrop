#include "PaddleVlProtocolAdapter.h"

#include "OcrUtils.h"

namespace {

std::wstring AsciiToWideModel(const std::string& value)
{
    std::wstring out;
    out.reserve(value.size());
    for (unsigned char ch : value) {
        out.push_back(static_cast<wchar_t>(ch));
    }
    return out;
}

} // namespace

const OcrVlVersionDescriptor& ResolveActivePaddleVlVersion(
    std::wstring_view configuredVersion,
    const std::string& runningModelName)
{
    if (!runningModelName.empty()) {
        if (const OcrVlVersionDescriptor* fromModel =
                DetectOcrVlVersionFromFilename(AsciiToWideModel(runningModelName))) {
            return *fromModel;
        }
    }
    if (const OcrVlVersionDescriptor* fromSetting =
            FindOcrVlVersionById(NormalizeOcrVlVersionId(configuredVersion))) {
        return *fromSetting;
    }
    if (const OcrVlVersionDescriptor* fallback = FindOcrVlVersionById(L"paddleocr-vl-1.6")) {
        return *fallback;
    }
    return OcrVlVersionCatalog().front();
}

PaddleVlLlamaResult SendPaddleVlProtocolRequest(
    const OcrVlVersionDescriptor& version,
    HBITMAP bitmap,
    const std::wstring& endpoint,
    const std::string& modelName,
    const std::wstring& prompt,
    bool tableContent,
    int timeoutMs,
    int maxTokens,
    PaddleVlImageEncoding encoding)
{
    switch (version.protocolKind) {
    case OcrVlProtocolKind::PaddleVlV1LlamaOpenAi:
    default:
        return SendPaddleVlLlamaRequest(
            bitmap,
            endpoint,
            modelName,
            prompt,
            tableContent,
            timeoutMs,
            maxTokens,
            encoding);
    }
}

std::wstring PostprocessPaddleVlTableOutput(
    const OcrVlVersionDescriptor& version,
    const std::wstring& rawText)
{
    switch (version.tableOutputFormat) {
    case OcrVlTableOutputFormat::Otsl:
        return ConvertOTSLToHTML(rawText);
    case OcrVlTableOutputFormat::Html:
    case OcrVlTableOutputFormat::Markdown:
    default:
        return rawText;
    }
}
