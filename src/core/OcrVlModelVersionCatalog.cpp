#include "OcrVlModelVersionCatalog.h"

#include <algorithm>
#include <cwctype>

namespace {

std::wstring LowerTrimmed(std::wstring_view raw)
{
    size_t start = 0;
    while (start < raw.size() && std::iswspace(raw[start])) ++start;
    size_t end = raw.size();
    while (end > start && std::iswspace(raw[end - 1])) --end;

    std::wstring out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        out.push_back(static_cast<wchar_t>(std::towlower(raw[i])));
    }
    return out;
}

bool ContainsAsciiNoCase(std::wstring_view haystack, std::wstring_view needle)
{
    if (needle.empty() || haystack.size() < needle.size()) return false;
    const size_t limit = haystack.size() - needle.size();
    for (size_t i = 0; i <= limit; ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (std::towlower(haystack[i + j]) != std::towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (match) return true;
    }
    return false;
}

} // namespace

const std::vector<OcrVlVersionDescriptor>& OcrVlVersionCatalog()
{
    static const std::vector<OcrVlVersionDescriptor> kCatalog = {
        {
            L"paddleocr-vl-1.6",
            L"paddleocr-vl-1.6",
            L"PaddleOCR-VL 1.6",
            L"PaddleOCR-VL 1.6",
            L"PaddleOCR-VL-1.6",
            L"paddleocr-vl-1.6",
            L"paddleocr-vl-1.6.jinja",
            DefaultOcrLlamaRuntimeId(),
            OcrVlProtocolKind::PaddleVlV1LlamaOpenAi,
            OcrVlTableOutputFormat::Otsl,
            160,
            32768,
            3,
            true,
            true,
            false,
        },
        {
            L"paddleocr-vl-1.8",
            L"paddleocr-vl-1.8",
            L"PaddleOCR-VL 1.8",
            L"PaddleOCR-VL 1.8",
            L"PaddleOCR-VL-1.8",
            L"paddleocr-vl-1.8",
            L"paddleocr-vl-1.6.jinja",
            DefaultOcrLlamaRuntimeId(),
            OcrVlProtocolKind::PaddleVlV1LlamaOpenAi,
            OcrVlTableOutputFormat::Otsl,
            180,
            32768,
            3,
            true,
            true,
            true,
        },
    };
    return kCatalog;
}

const OcrVlVersionDescriptor* FindOcrVlVersionById(std::wstring_view id)
{
    const std::wstring lowered = LowerTrimmed(id);
    if (lowered.empty() || lowered == L"auto") return nullptr;
    for (const auto& entry : OcrVlVersionCatalog()) {
        if (lowered == entry.id) return &entry;
    }
    return nullptr;
}

const OcrVlVersionDescriptor* DetectOcrVlVersionFromFilename(std::wstring_view filenameOrPath)
{
    if (filenameOrPath.empty()) return nullptr;
    // Check higher-priority (newer) versions first so longer/newer tokens win deterministically.
    for (const OcrVlVersionDescriptor* desc : OcrVlLocalVersionsByPriorityDesc()) {
        if (!desc) continue;
        if (ContainsAsciiNoCase(filenameOrPath, desc->filenameToken)) return desc;
        std::wstring underscored = desc->filenameToken;
        std::replace(underscored.begin(), underscored.end(), L'-', L'_');
        if (ContainsAsciiNoCase(filenameOrPath, underscored)) return desc;
    }
    return nullptr;
}

std::wstring NormalizeOcrVlVersionId(std::wstring_view raw)
{
    std::wstring normalized = LowerTrimmed(raw);
    if (normalized.empty() || normalized == L"auto") return L"auto";

    std::replace(normalized.begin(), normalized.end(), L'_', L'-');
    if (const OcrVlVersionDescriptor* exact = FindOcrVlVersionById(normalized)) {
        return exact->id;
    }

    // Friendly aliases (e.g. "1.6", "vl-1.6", "1.8", "vl-1.8").
    if (normalized == L"1.6" || normalized == L"vl-1.6" || normalized == L"vl1.6") {
        return L"paddleocr-vl-1.6";
    }
    if (normalized == L"1.8" || normalized == L"vl-1.8" || normalized == L"vl1.8") {
        return L"paddleocr-vl-1.8";
    }

    return L"auto";
}

std::vector<const OcrVlVersionDescriptor*> OcrVlLocalVersionsByPriorityDesc()
{
    std::vector<const OcrVlVersionDescriptor*> result;
    for (const auto& entry : OcrVlVersionCatalog()) {
        if (entry.supportsLocalGguf) result.push_back(&entry);
    }
    std::sort(result.begin(), result.end(),
        [](const OcrVlVersionDescriptor* a, const OcrVlVersionDescriptor* b) {
            return a->autoPriority > b->autoPriority;
        });
    return result;
}
