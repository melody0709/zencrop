#pragma once

#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

// L0 catalog of shared llama.cpp runtime builds used by local PaddleOCR-VL
// models.  Versions that share the same requiredLlamaRuntimeId reuse one copy
// under <modelRoot>\shared\llama\<slotDir>\ instead of duplicating binaries.

struct OcrLlamaRuntimeDescriptor {
    const wchar_t* id = L"";                 // "llama-b9128-cpu-x64"
    const wchar_t* slotDir = L"";            // "b9128"
    const wchar_t* relativeSharedDir = L"";  // "shared\\llama\\b9128"
    const wchar_t* receiptFileName = L"";    // ".zencrop-llama-b9128.receipt"
    const wchar_t* backend = L"";            // "cpu"
    const wchar_t* buildTag = L"";           // "b9128"
};

inline bool OcrLlamaRuntimeEqualsNoCase(std::wstring_view a, std::wstring_view b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

inline const wchar_t* DefaultOcrLlamaRuntimeId()
{
    return L"llama-b9128-cpu-x64";
}

inline const std::vector<OcrLlamaRuntimeDescriptor>& OcrLlamaRuntimeCatalog()
{
    static const std::vector<OcrLlamaRuntimeDescriptor> kCatalog = {
        {
            L"llama-b9128-cpu-x64",
            L"b9128",
            L"shared\\llama\\b9128",
            L".zencrop-llama-b9128.receipt",
            L"cpu",
            L"b9128",
        },
    };
    return kCatalog;
}

inline const OcrLlamaRuntimeDescriptor* FindOcrLlamaRuntimeById(std::wstring_view id)
{
    for (const auto& entry : OcrLlamaRuntimeCatalog()) {
        if (OcrLlamaRuntimeEqualsNoCase(id, entry.id)) return &entry;
    }
    return nullptr;
}

inline const OcrLlamaRuntimeDescriptor* FindOcrLlamaRuntimeBySlotDir(std::wstring_view slotDir)
{
    for (const auto& entry : OcrLlamaRuntimeCatalog()) {
        if (OcrLlamaRuntimeEqualsNoCase(slotDir, entry.slotDir)) return &entry;
    }
    return nullptr;
}
