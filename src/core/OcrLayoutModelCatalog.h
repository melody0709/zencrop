#pragma once

#include <algorithm>
#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

// L0 catalog of supported PP-DocLayout model families.
// Shared across Settings (L0), OcrModelRegistry (L0), LayoutEngine plugins (L2),
// and Settings UI (L4) without upward includes.

enum class LayoutModelFamily {
    Auto,
    PPDocLayoutV4,
    PPDocLayoutV3,
    PPDocLayoutV2,
    Unknown,
};

struct OcrLayoutVersionDescriptor {
    LayoutModelFamily family = LayoutModelFamily::Unknown;
    const wchar_t* settingsId = L"";       // "pp_doclayout_v4" / "pp_doclayout_v3" / "pp_doclayout_v2"
    const wchar_t* displayNameEn = L"";    // "PP-DocLayoutV4"
    const wchar_t* displayNameZh = L"";    // "PP-DocLayoutV4"
    const wchar_t* defaultFileName = L"";  // "PP-DocLayoutV4.onnx"
    const wchar_t* shortAlias = L"";       // "v4" / "v3" / "v2"
    const wchar_t* dashedAlias = L"";      // "pp-doclayoutv4"
    const wchar_t* compactToken = L"";     // "doclayoutv4"
    bool supportsPolygonMask = false;
    bool supportsQuadGeometry = false;
    bool supportsD2Ro = false;
    bool supportsLayoutDeform = false;
};

inline std::wstring OcrLayoutLowerTrimmed(std::wstring_view value)
{
    size_t start = 0;
    while (start < value.size() && std::iswspace(value[start])) ++start;
    size_t end = value.size();
    while (end > start && std::iswspace(value[end - 1])) --end;

    std::wstring out;
    out.reserve(end - start);
    for (size_t i = start; i < end; ++i) {
        out.push_back(static_cast<wchar_t>(std::towlower(value[i])));
    }
    return out;
}

inline const std::vector<OcrLayoutVersionDescriptor>& OcrLayoutModelCatalog()
{
    static const std::vector<OcrLayoutVersionDescriptor> kCatalog = {
        {
            LayoutModelFamily::PPDocLayoutV4,
            L"pp_doclayout_v4",
            L"PP-DocLayoutV4",
            L"PP-DocLayoutV4",
            L"PP-DocLayoutV4.onnx",
            L"v4",
            L"pp-doclayoutv4",
            L"doclayoutv4",
            false,
            true,
            true,
            true,
        },
        {
            LayoutModelFamily::PPDocLayoutV3,
            L"pp_doclayout_v3",
            L"PP-DocLayoutV3",
            L"PP-DocLayoutV3",
            L"PP-DocLayoutV3.onnx",
            L"v3",
            L"pp-doclayoutv3",
            L"doclayoutv3",
            true,
            false,
            false,
            false,
        },
        {
            LayoutModelFamily::PPDocLayoutV2,
            L"pp_doclayout_v2",
            L"PP-DocLayoutV2",
            L"PP-DocLayoutV2",
            L"PP-DocLayoutV2.onnx",
            L"v2",
            L"pp-doclayoutv2",
            L"doclayoutv2",
            false,
            false,
            false,
            false,
        },
    };
    return kCatalog;
}

inline const OcrLayoutVersionDescriptor* FindOcrLayoutVersionByFamily(LayoutModelFamily family)
{
    for (const auto& entry : OcrLayoutModelCatalog()) {
        if (entry.family == family) return &entry;
    }
    return nullptr;
}

inline const OcrLayoutVersionDescriptor* FindOcrLayoutVersionById(std::wstring_view id)
{
    const std::wstring normalized = OcrLayoutLowerTrimmed(id);
    for (const auto& entry : OcrLayoutModelCatalog()) {
        if (normalized == entry.settingsId ||
            normalized == entry.dashedAlias ||
            normalized == entry.shortAlias) {
            return &entry;
        }
    }
    return nullptr;
}

inline LayoutModelFamily ParseLayoutModelFamily(const std::wstring& value)
{
    const std::wstring normalized = OcrLayoutLowerTrimmed(value);
    if (normalized.empty() || normalized == L"auto") return LayoutModelFamily::Auto;
    if (const OcrLayoutVersionDescriptor* desc = FindOcrLayoutVersionById(normalized)) {
        return desc->family;
    }
    return LayoutModelFamily::Unknown;
}

inline LayoutModelFamily DetectLayoutModelFamilyFromPath(const std::wstring& modelPath)
{
    const std::wstring normalized = OcrLayoutLowerTrimmed(modelPath);
    for (const auto& entry : OcrLayoutModelCatalog()) {
        if (normalized.find(entry.dashedAlias) != std::wstring::npos ||
            normalized.find(entry.settingsId) != std::wstring::npos ||
            normalized.find(entry.compactToken) != std::wstring::npos) {
            return entry.family;
        }
        // Also match "pp_doclayoutv4" style (underscore before doclayout, no underscore before vN)
        std::wstring alt = entry.dashedAlias;
        std::replace(alt.begin(), alt.end(), L'-', L'_');
        if (normalized.find(alt) != std::wstring::npos) {
            return entry.family;
        }
    }
    return LayoutModelFamily::Unknown;
}

inline LayoutModelFamily ResolveLayoutModelFamily(
    const std::wstring& configuredFamily,
    const std::wstring& modelPath)
{
    const LayoutModelFamily configured = ParseLayoutModelFamily(configuredFamily);
    if (configured != LayoutModelFamily::Auto) {
        return configured;
    }
    return DetectLayoutModelFamilyFromPath(modelPath);
}

inline const wchar_t* LayoutModelFamilyName(LayoutModelFamily family)
{
    if (family == LayoutModelFamily::Auto) return L"auto";
    if (const OcrLayoutVersionDescriptor* desc = FindOcrLayoutVersionByFamily(family)) {
        return desc->settingsId;
    }
    return L"unknown";
}

inline std::wstring NormalizeLayoutModelFamilySetting(const std::wstring& raw)
{
    const LayoutModelFamily family = ParseLayoutModelFamily(raw);
    if (FindOcrLayoutVersionByFamily(family) != nullptr) {
        return LayoutModelFamilyName(family);
    }
    return L"auto";
}
