#pragma once

#include <cwctype>
#include <string>
#include <string_view>
#include <vector>

// L0 catalog of shared llama.cpp runtime builds used by local PaddleOCR-VL
// models.  Versions that share the same requiredLlamaRuntimeId reuse one copy
// under <modelRoot>\shared\llama\<slotDir>\ instead of duplicating binaries.

struct OcrLlamaRuntimeDescriptor {
    const wchar_t* id = L"";                 // "llama-b11000-cpu-x64"
    const wchar_t* slotDir = L"";            // "b11000"
    const wchar_t* relativeSharedDir = L"";  // "shared\\llama\\b11000"
    const wchar_t* receiptFileName = L"";    // ".zencrop-llama-b11000.receipt"
    const wchar_t* backend = L"";            // "cpu"
    const wchar_t* buildTag = L"";           // "b11000"
    // Optional older slot that is tested-compatible with the same models.  It is
    // only used as a last-resort lookup when this runtime's own slot is absent
    // (e.g. a user who installed the previous release and has not yet downloaded
    // the new runtime).  Empty = no fallback.
    const wchar_t* fallbackSlotDir = L"";
};

inline bool OcrLlamaRuntimeEqualsNoCase(std::wstring_view a, std::wstring_view b)
{
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::towlower(a[i]) != std::towlower(b[i])) return false;
    }
    return true;
}

// b11000 is the stability pick: it fixes the greedy-decoding repetition loop that
// b9128 showed on two-column pages, while keeping the vision encoder on the same
// numerics as b9128 (b11232+ switched the CPU vision path and dropped content on
// bilingual pages).  Do not move past b11227 without re-running the A/B corpus.
inline const wchar_t* DefaultOcrLlamaRuntimeId()
{
    return L"llama-b11000-cpu-x64";
}

inline const std::vector<OcrLlamaRuntimeDescriptor>& OcrLlamaRuntimeCatalog()
{
    static const std::vector<OcrLlamaRuntimeDescriptor> kCatalog = {
        {
            L"llama-b11000-cpu-x64",
            L"b11000",
            L"shared\\llama\\b11000",
            L".zencrop-llama-b11000.receipt",
            L"cpu",
            L"b11000",
            L"b9128",
        },
        // Previous pin, kept so existing b9128 installs keep resolving until the
        // new runtime is downloaded.  No model requires it any more.
        {
            L"llama-b9128-cpu-x64",
            L"b9128",
            L"shared\\llama\\b9128",
            L".zencrop-llama-b9128.receipt",
            L"cpu",
            L"b9128",
            L"",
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
