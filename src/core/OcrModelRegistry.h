#pragma once

#include "OcrLayoutModelCatalog.h"
#include "OcrLlamaRuntimeCatalog.h"
#include "OcrVlModelVersionCatalog.h"
#include "Settings.h"
#include "WideJsonUtils.h"
#include "WidePathUtils.h"

#include <windows.h>

#include <string>
#include <utility>
#include <vector>

// Stage 4-B production owner for local OCR model locations.  It only resolves
// names and reads file metadata; it never opens a model, starts a server or
// contacts a network endpoint.

enum class OcrModelFamily {
    Unknown = 0,
    PpOcrV6,
    PaddleOcrVl15,
    PaddleOcrVl16,
    PaddleOcrVl18,
    Shared,
    OnnxRuntime,
};

struct OcrModelRegistryEntry {
    OcrModelFamily family = OcrModelFamily::Unknown;
    const wchar_t* relativeDir = L"";
    const wchar_t* id = L"";
    bool requiredForDefaultLocal = false;
};

inline const std::vector<OcrModelRegistryEntry>& OcrModelRegistryCatalog()
{
    static const std::vector<OcrModelRegistryEntry> kCatalog = {
        { OcrModelFamily::PpOcrV6, L"pp-ocrv6", L"pp-ocrv6", true },
        { OcrModelFamily::PaddleOcrVl16, L"paddleocr-vl-1.6", L"paddleocr-vl-1.6", false },
        { OcrModelFamily::PaddleOcrVl18, L"paddleocr-vl-1.8", L"paddleocr-vl-1.8", false },
        { OcrModelFamily::Shared, L"shared", L"shared", false },
        { OcrModelFamily::OnnxRuntime, L"onnxruntime", L"onnxruntime", true },
    };
    return kCatalog;
}

inline const OcrModelRegistryEntry* OcrModelRegistryFindById(const std::wstring& id)
{
    for (const auto& entry : OcrModelRegistryCatalog()) {
        if (id == entry.id) return &entry;
    }
    return nullptr;
}

inline std::wstring OcrModelRegistryTrimPath(std::wstring path)
{
    while (!path.empty() && (path.back() == L'\\' || path.back() == L'/')) {
        path.pop_back();
    }
    return path;
}

inline std::wstring OcrModelRegistryNormalizePPOcrV6Variant(std::wstring variant)
{
    variant = WideToLower(std::move(variant));
    return variant == L"medium" ? L"medium" : L"small";
}

inline std::wstring OcrModelRegistryProcessDir()
{
    wchar_t modulePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, modulePath, MAX_PATH) == 0) return L"";
    return WideExeDirFromModulePath(modulePath);
}

struct OcrModelRegistryPPOcrV6Paths {
    std::wstring modelDir;
    std::wstring variant;
    std::wstring detModelPath;
    std::wstring recModelPath;
    std::wstring dictPath;
};

struct OcrModelRegistryPlan {
    std::wstring paddleVlRoot;
    std::wstring paddleVlVersion = L"auto";
    std::wstring docLayoutRoot;
    std::wstring explicitDocLayoutModelPath;
    std::wstring layoutModelFamily = L"auto";
    OcrModelRegistryPPOcrV6Paths ppocrv6;
};

// `processDir` is explicit for deterministic dry-run contracts. Production
// callers pass OcrModelRegistryProcessDir(); tests pass a synthetic directory.
inline OcrModelRegistryPlan OcrModelRegistryBuildPlan(
    const OcrSettings& settings,
    const std::wstring& processDir)
{
    OcrModelRegistryPlan plan;
    plan.paddleVlRoot = settings.paddleLocalModelDir.empty()
        ? processDir
        : OcrModelRegistryTrimPath(settings.paddleLocalModelDir);
    plan.paddleVlVersion = NormalizeOcrVlVersionId(settings.paddleVlVersion);
    plan.docLayoutRoot = settings.paddleLocalModelDir.empty()
        ? WideJoinPath(processDir, L"ocr")
        : OcrModelRegistryTrimPath(settings.paddleLocalModelDir);
    plan.explicitDocLayoutModelPath = settings.docLayoutModelPath;
    plan.layoutModelFamily = NormalizeLayoutModelFamilySetting(settings.layoutModelFamily);

    plan.ppocrv6.modelDir = OcrModelRegistryTrimPath(settings.ppocrv6ModelDir);
    plan.ppocrv6.variant = OcrModelRegistryNormalizePPOcrV6Variant(settings.ppocrv6Variant);
    const std::wstring variantDir = WideJoinPath(plan.ppocrv6.modelDir, plan.ppocrv6.variant);
    plan.ppocrv6.detModelPath = WideJoinPath(WideJoinPath(variantDir, L"det"), L"inference.onnx");
    plan.ppocrv6.recModelPath = WideJoinPath(WideJoinPath(variantDir, L"rec"), L"inference.onnx");
    plan.ppocrv6.dictPath = WideJoinPath(
        WideJoinPath(variantDir, L"rec"), L"ppocrv6_rec_dict.txt");
    return plan;
}

inline bool OcrModelRegistryPathExists(const std::wstring& path)
{
    return !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

inline bool OcrModelRegistryFindPaddleVlServerInDirectory(
    const std::wstring& directory,
    std::wstring& exePath)
{
    if (directory.empty()) return false;
    static const wchar_t* kCandidates[] = {
        L"llama-server.exe",
        L"llama-server-cuda.exe",
        L"llama-server-vulkan.exe",
        L"server.exe",
    };
    for (const wchar_t* name : kCandidates) {
        const std::wstring path = WideJoinPath(directory, name);
        if (OcrModelRegistryPathExists(path)) {
            exePath = path;
            return true;
        }
    }
    return false;
}

inline std::vector<std::wstring> OcrModelRegistryChildDirectories(
    const std::wstring& directory)
{
    std::vector<std::wstring> children;
    if (directory.empty()) return children;
    WIN32_FIND_DATAW findData = {};
    const std::wstring pattern = WideJoinPath(directory, L"*");
    HANDLE find = FindFirstFileW(pattern.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE) return children;
    do {
        if (!(findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            (findData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            findData.cFileName[0] == L'.') {
            continue;
        }
        children.push_back(WideJoinPath(directory, findData.cFileName));
    } while (FindNextFileW(find, &findData));
    FindClose(find);
    return children;
}

// Finds a consistent (model, mmproj) pair inside `directory`.
// - When `expectedDesc` is non-null: rejects any file clearly belonging to a
//   different registered version, and allows untagged custom filenames only
//   when `allowUntaggedInVersionDir` is true.
// - When `expectedDesc` is null (Auto): prefers matching pairs of the highest-
//   priority registered version present in `directory`, never mixing model and
//   mmproj from different versions.
inline bool OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
    const std::wstring& directory,
    const OcrVlVersionDescriptor* expectedDesc,
    bool allowUntaggedInVersionDir,
    std::wstring& modelPath,
    std::wstring& mmprojPath,
    const OcrVlVersionDescriptor** outDetectedDesc = nullptr)
{
    if (directory.empty()) return false;
    WIN32_FIND_DATAW findData = {};
    const std::wstring pattern = WideJoinPath(directory, L"*.gguf");
    HANDLE find = FindFirstFileW(pattern.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE) return false;

    struct GgufCandidate {
        std::wstring path;
        const OcrVlVersionDescriptor* version = nullptr;
        bool isMmproj = false;
    };
    std::vector<GgufCandidate> candidates;
    do {
        if (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        const std::wstring filename = findData.cFileName;
        const std::wstring lowerName = WideToLower(filename);
        GgufCandidate cand;
        cand.path = WideJoinPath(directory, filename);
        cand.version = DetectOcrVlVersionFromFilename(filename);
        cand.isMmproj = (lowerName.find(L"mmproj") != std::wstring::npos);
        candidates.push_back(std::move(cand));
    } while (FindNextFileW(find, &findData));
    FindClose(find);

    auto pickForVersion = [&](const OcrVlVersionDescriptor* target, bool allowUntagged) -> bool {
        std::wstring foundModel;
        std::wstring foundMmproj;
        for (const auto& c : candidates) {
            bool match = false;
            if (target != nullptr) {
                if (c.version == target) {
                    match = true;
                } else if (c.version == nullptr && allowUntagged) {
                    match = true;
                }
            } else {
                match = (c.version == nullptr);
            }
            if (!match) continue;
            if (c.isMmproj) {
                if (foundMmproj.empty()) foundMmproj = c.path;
            } else {
                if (foundModel.empty()) foundModel = c.path;
            }
        }
        if (foundModel.empty() || foundMmproj.empty()) return false;
        modelPath = std::move(foundModel);
        mmprojPath = std::move(foundMmproj);
        if (outDetectedDesc) {
            *outDetectedDesc = target ? target : DetectOcrVlVersionFromFilename(directory);
        }
        return true;
    };

    if (expectedDesc != nullptr) {
        // First require exact filename tag match; fall back to untagged only if inside dedicated version dir.
        if (pickForVersion(expectedDesc, false)) return true;
        if (allowUntaggedInVersionDir && pickForVersion(expectedDesc, true)) return true;
        return false;
    }

    // Auto mode: never mix versions. Try registered versions highest-priority first.
    for (const OcrVlVersionDescriptor* desc : OcrVlLocalVersionsByPriorityDesc()) {
        if (pickForVersion(desc, false)) return true;
    }
    // Finally allow an untagged custom pair (e.g. user-renamed GGUFs in a custom folder).
    return pickForVersion(nullptr, true);
}

inline bool OcrModelRegistryFindPaddleVlModelPairInDirectory(
    const std::wstring& directory,
    std::wstring& modelPath,
    std::wstring& mmprojPath)
{
    return OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
        directory, nullptr, true, modelPath, mmprojPath, nullptr);
}

struct OcrModelRegistryResolvedPaddleVl {
    std::wstring requestedVersionId = L"auto";
    std::wstring resolvedVersionId;
    const OcrVlVersionDescriptor* descriptor = nullptr;
    std::wstring modelPath;
    std::wstring mmprojPath;
    std::wstring serverPath;
    bool modelPairPresent = false;
    bool serverPresent = false;
};

// Finds llama-server.exe following the shared-runtime-first priority order:
//   1. <root>\shared\llama\<slotDir>\
//   2. <root>\<versionDir>\llama\ (and <versionDir>\llama when root is inside it)
//   3. <root>\shared\llama\
//   4. <root>\llama\ and <root>\
//   5. Sibling version <root>\<otherDir>\llama\ ONLY if it requires the same runtime id
//   6. Legacy generic depth-1/2 scan (only when no specific version descriptor is active)
inline bool OcrModelRegistryFindPaddleVlServerForVersion(
    const OcrModelRegistryPlan& plan,
    const OcrVlVersionDescriptor* desc,
    std::wstring& exePath)
{
    exePath.clear();
    if (plan.paddleVlRoot.empty()) return false;

    const OcrLlamaRuntimeDescriptor* runtimeDesc = desc
        ? FindOcrLlamaRuntimeById(desc->requiredLlamaRuntimeId)
        : FindOcrLlamaRuntimeById(DefaultOcrLlamaRuntimeId());

    std::vector<std::wstring> bases;
    bases.push_back(plan.paddleVlRoot);
    const std::wstring ocrSub = WideJoinPath(plan.paddleVlRoot, L"ocr");
    if (OcrModelRegistryPathExists(ocrSub)) {
        bases.push_back(ocrSub);
    }

    // Also inspect parent directory when the user pointed paddleLocalModelDir
    // directly at a leaf `model` folder (e.g. `...\paddleocr-vl-1.6\model`).
    const std::wstring rootLeaf = WideToLower(WideFileNameFromPath(plan.paddleVlRoot));
    const std::wstring rootParent = WideParentDirFromPath(plan.paddleVlRoot);

    // 1. Shared slot: <base>\shared\llama\<slotDir>
    if (runtimeDesc && runtimeDesc->relativeSharedDir && runtimeDesc->relativeSharedDir[0] != L'\0') {
        for (const auto& base : bases) {
            if (OcrModelRegistryFindPaddleVlServerInDirectory(
                    WideJoinPath(base, runtimeDesc->relativeSharedDir), exePath)) {
                return true;
            }
        }
        if (!rootParent.empty()) {
            const std::wstring grandParent = WideParentDirFromPath(rootParent);
            if (!grandParent.empty() &&
                OcrModelRegistryFindPaddleVlServerInDirectory(
                    WideJoinPath(grandParent, runtimeDesc->relativeSharedDir), exePath)) {
                return true;
            }
            if (OcrModelRegistryFindPaddleVlServerInDirectory(
                    WideJoinPath(rootParent, runtimeDesc->relativeSharedDir), exePath)) {
                return true;
            }
        }
    }

    // 1b. Tested-compatible older slot (only when the primary slot is absent).
    if (runtimeDesc && runtimeDesc->fallbackSlotDir && runtimeDesc->fallbackSlotDir[0] != L'\0') {
        const std::wstring fallbackRel =
            WideJoinPath(L"shared\\llama", runtimeDesc->fallbackSlotDir);
        for (const auto& base : bases) {
            if (OcrModelRegistryFindPaddleVlServerInDirectory(
                    WideJoinPath(base, fallbackRel), exePath)) {
                return true;
            }
        }
    }

    // 2. Dedicated version llama dir: <base>\<versionDir>\llama
    if (desc != nullptr) {
        for (const auto& base : bases) {
            const std::wstring versionDir = WideJoinPath(base, desc->relativeDir);
            if (OcrModelRegistryFindPaddleVlServerInDirectory(
                    WideJoinPath(versionDir, L"llama"), exePath)) {
                return true;
            }
            if (OcrModelRegistryFindPaddleVlServerInDirectory(versionDir, exePath)) {
                return true;
            }
        }
        if (rootLeaf == L"model" && !rootParent.empty()) {
            if (OcrModelRegistryFindPaddleVlServerInDirectory(
                    WideJoinPath(rootParent, L"llama"), exePath)) {
                return true;
            }
        }
    }

    // 3. Generic shared llama dir: <base>\shared\llama
    for (const auto& base : bases) {
        if (OcrModelRegistryFindPaddleVlServerInDirectory(
                WideJoinPath(WideJoinPath(base, L"shared"), L"llama"), exePath)) {
            return true;
        }
    }

    // 4. Root / <root>\llama
    if (OcrModelRegistryFindPaddleVlServerInDirectory(
            WideJoinPath(plan.paddleVlRoot, L"llama"), exePath)) {
        return true;
    }
    if (OcrModelRegistryFindPaddleVlServerInDirectory(plan.paddleVlRoot, exePath)) {
        return true;
    }

    // 5. Sibling version's llama dir ONLY when requiredLlamaRuntimeId matches.
    if (desc != nullptr) {
        for (const auto& sibling : OcrVlVersionCatalog()) {
            if (!sibling.supportsLocalGguf) continue;
            if (OcrLlamaRuntimeEqualsNoCase(sibling.id, desc->id)) continue;
            if (!OcrLlamaRuntimeEqualsNoCase(
                    sibling.requiredLlamaRuntimeId, desc->requiredLlamaRuntimeId)) {
                continue;
            }
            for (const auto& base : bases) {
                if (OcrModelRegistryFindPaddleVlServerInDirectory(
                        WideJoinPath(WideJoinPath(base, sibling.relativeDir), L"llama"),
                        exePath)) {
                    return true;
                }
            }
            if (!rootParent.empty()) {
                const std::wstring grandParent = WideParentDirFromPath(rootParent);
                const std::wstring sibRoot = (rootLeaf == L"model" && !grandParent.empty())
                    ? grandParent
                    : rootParent;
                if (OcrModelRegistryFindPaddleVlServerInDirectory(
                        WideJoinPath(WideJoinPath(sibRoot, sibling.relativeDir), L"llama"),
                        exePath)) {
                    return true;
                }
            }
        }
    }

    // 6. Legacy fallback depth-1/2 scan when no version descriptor matched
    // (preserves discovery for custom directory structures).
    if (desc == nullptr) {
        for (const std::wstring& child : OcrModelRegistryChildDirectories(plan.paddleVlRoot)) {
            if (OcrModelRegistryFindPaddleVlServerInDirectory(child, exePath)) return true;
            for (const std::wstring& grandchild : OcrModelRegistryChildDirectories(child)) {
                if (OcrModelRegistryFindPaddleVlServerInDirectory(grandchild, exePath)) {
                    return true;
                }
            }
        }
    }
    return false;
}

inline OcrModelRegistryResolvedPaddleVl OcrModelRegistryResolvePaddleVl(
    const OcrModelRegistryPlan& plan)
{
    OcrModelRegistryResolvedPaddleVl resolved;
    resolved.requestedVersionId = NormalizeOcrVlVersionId(plan.paddleVlVersion);
    if (plan.paddleVlRoot.empty()) return resolved;

    const OcrVlVersionDescriptor* explicitDesc =
        FindOcrVlVersionById(resolved.requestedVersionId);

    auto tryFindPairForDesc = [&](const OcrVlVersionDescriptor* desc) -> bool {
        if (!desc) return false;
        std::vector<std::wstring> bases;
        bases.push_back(plan.paddleVlRoot);
        const std::wstring ocrSub = WideJoinPath(plan.paddleVlRoot, L"ocr");
        if (OcrModelRegistryPathExists(ocrSub)) {
            bases.push_back(ocrSub);
        }

        // 1. Standard layout: <base>\<relativeDir>\model and <base>\<relativeDir>
        for (const auto& base : bases) {
            const std::wstring versionDir = WideJoinPath(base, desc->relativeDir);
            if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                    WideJoinPath(versionDir, L"model"),
                    desc, true,
                    resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
                resolved.descriptor = desc;
                return true;
            }
            if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                    versionDir,
                    desc, true,
                    resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
                resolved.descriptor = desc;
                return true;
            }
        }

        // 2. Direct root / <root>\model (only if filenames match `desc`, or root path itself names `desc`)
        const bool rootIsVersionDir =
            (DetectOcrVlVersionFromFilename(plan.paddleVlRoot) == desc);
        if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                plan.paddleVlRoot,
                desc, rootIsVersionDir,
                resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
            resolved.descriptor = desc;
            return true;
        }
        if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                WideJoinPath(plan.paddleVlRoot, L"model"),
                desc, rootIsVersionDir,
                resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
            resolved.descriptor = desc;
            return true;
        }
        return false;
    };

    if (explicitDesc != nullptr) {
        // Explicit version requested: NEVER silently fall back to another version!
        resolved.descriptor = explicitDesc;
        resolved.resolvedVersionId = explicitDesc->id;
        resolved.modelPairPresent = tryFindPairForDesc(explicitDesc);
        resolved.serverPresent = OcrModelRegistryFindPaddleVlServerForVersion(
            plan, explicitDesc, resolved.serverPath);
        return resolved;
    }

    // Auto mode:
    // 1. If paddleVlRoot itself directly holds a valid pair (legacy user pointing
    //    directly at `...\paddleocr-vl-1.6\model` or a custom folder), honor it first.
    if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
            plan.paddleVlRoot, nullptr, true,
            resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
        resolved.modelPairPresent = true;
    } else if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                   WideJoinPath(plan.paddleVlRoot, L"model"), nullptr, true,
                   resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
        resolved.modelPairPresent = true;
    }

    // 2. Check registered local versions in descending priority (1.8 > 1.6).
    if (!resolved.modelPairPresent) {
        for (const OcrVlVersionDescriptor* desc : OcrVlLocalVersionsByPriorityDesc()) {
            if (tryFindPairForDesc(desc)) {
                resolved.modelPairPresent = true;
                break;
            }
        }
    }

    // 3. Fallback generic depth-1/2 scan for custom subdirectory names (never mixing versions).
    if (!resolved.modelPairPresent) {
        for (const std::wstring& child : OcrModelRegistryChildDirectories(plan.paddleVlRoot)) {
            if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                    child, nullptr, true,
                    resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
                resolved.modelPairPresent = true;
                break;
            }
            for (const std::wstring& grandchild : OcrModelRegistryChildDirectories(child)) {
                if (OcrModelRegistryFindPaddleVlModelPairInDirectoryForVersion(
                        grandchild, nullptr, true,
                        resolved.modelPath, resolved.mmprojPath, &resolved.descriptor)) {
                    resolved.modelPairPresent = true;
                    break;
                }
            }
            if (resolved.modelPairPresent) break;
        }
    }

    if (resolved.descriptor != nullptr) {
        resolved.resolvedVersionId = resolved.descriptor->id;
    }
    resolved.serverPresent = OcrModelRegistryFindPaddleVlServerForVersion(
        plan, resolved.descriptor, resolved.serverPath);
    return resolved;
}

inline bool OcrModelRegistryFindPaddleVlServer(
    const OcrModelRegistryPlan& plan,
    std::wstring& exePath)
{
    const OcrModelRegistryResolvedPaddleVl resolved = OcrModelRegistryResolvePaddleVl(plan);
    exePath = resolved.serverPath;
    return resolved.serverPresent;
}

inline bool OcrModelRegistryFindPaddleVlModelPair(
    const OcrModelRegistryPlan& plan,
    std::wstring& modelPath,
    std::wstring& mmprojPath)
{
    const OcrModelRegistryResolvedPaddleVl resolved = OcrModelRegistryResolvePaddleVl(plan);
    modelPath = resolved.modelPath;
    mmprojPath = resolved.mmprojPath;
    return resolved.modelPairPresent;
}

// Formats a concise display name for the active PaddleOCR-VL version resolved
// from current settings and installed models (e.g. "PaddleOCR-VL 1.8",
// "PaddleOCR-VL 1.6", or fallback "PaddleOCR-VL" when unresolved).
inline std::wstring OcrModelRegistryActivePaddleVlDisplayName(
    const OcrModelRegistryPlan& plan)
{
    const OcrModelRegistryResolvedPaddleVl resolved = OcrModelRegistryResolvePaddleVl(plan);
    if (resolved.descriptor && resolved.descriptor->displayNameEn &&
        resolved.descriptor->displayNameEn[0] != L'\0') {
        return resolved.descriptor->displayNameEn;
    }
    if (const OcrVlVersionDescriptor* requested = FindOcrVlVersionById(plan.paddleVlVersion)) {
        if (requested->displayNameEn && requested->displayNameEn[0] != L'\0') {
            return requested->displayNameEn;
        }
    }
    return L"PaddleOCR-VL";
}

inline std::wstring OcrModelRegistryActivePaddleVlDisplayName(
    const OcrSettings& settings,
    const std::wstring& processDir = OcrModelRegistryProcessDir())
{
    return OcrModelRegistryActivePaddleVlDisplayName(
        OcrModelRegistryBuildPlan(settings, processDir));
}

inline std::wstring OcrModelRegistryActivePaddleVlDisplayNameFromSettings()
{
    return OcrModelRegistryActivePaddleVlDisplayName(LoadOcrSettings());
}

// Formats the actual executed PaddleOCR-VL model label recorded in Dashboard
// history/manifests (e.g. "PaddleOCR-VL 1.8 (V4)", "PaddleOCR-VL 1.6 (V3)",
// or "PaddleOCR-VL 1.8 Local" when document layout parsing is not active).
inline std::wstring FormatPaddleVlEngineModelLabel(
    const OcrVlVersionDescriptor& vlVersion,
    LayoutModelFamily layoutFamily = LayoutModelFamily::Unknown)
{
    const std::wstring base = (vlVersion.displayNameEn && vlVersion.displayNameEn[0] != L'\0')
        ? std::wstring(vlVersion.displayNameEn)
        : L"PaddleOCR-VL";
    switch (layoutFamily) {
    case LayoutModelFamily::PPDocLayoutV4: return base + L" (V4)";
    case LayoutModelFamily::PPDocLayoutV3: return base + L" (V3)";
    case LayoutModelFamily::PPDocLayoutV2: return base + L" (V2)";
    default: return base + L" Local";
    }
}

inline bool OcrModelRegistryFindDocLayoutModelInDirectory(
    const std::wstring& directory,
    std::wstring& modelPath,
    LayoutModelFamily preferredFamily = LayoutModelFamily::Auto)
{
    if (directory.empty()) return false;

    // If a specific family is requested, check its canonical filename first.
    if (const OcrLayoutVersionDescriptor* preferred = FindOcrLayoutVersionByFamily(preferredFamily)) {
        const std::wstring path = WideJoinPath(directory, preferred->defaultFileName);
        if (OcrModelRegistryPathExists(path)) {
            modelPath = path;
            return true;
        }
    }

    static const wchar_t* kCandidates[] = {
        L"PP-DocLayoutV4.onnx",
        L"PP-DocLayoutV3.onnx",
        L"PP-DocLayoutV2.onnx",
        L"doclayout_yolo.onnx",
    };
    for (const wchar_t* name : kCandidates) {
        const std::wstring path = WideJoinPath(directory, name);
        if (OcrModelRegistryPathExists(path)) {
            modelPath = path;
            return true;
        }
    }
    return false;
}

inline bool OcrModelRegistryFindDocLayoutModel(
    const OcrModelRegistryPlan& plan,
    std::wstring& modelPath)
{
    modelPath.clear();
    if (OcrModelRegistryPathExists(plan.explicitDocLayoutModelPath)) {
        modelPath = plan.explicitDocLayoutModelPath;
        return true;
    }

    const LayoutModelFamily preferredFamily = ParseLayoutModelFamily(plan.layoutModelFamily);
    if (OcrModelRegistryFindDocLayoutModelInDirectory(
            plan.docLayoutRoot, modelPath, preferredFamily)) {
        return true;
    }

    WIN32_FIND_DATAW findData = {};
    const std::wstring pattern = WideJoinPath(plan.docLayoutRoot, L"*");
    HANDLE find = FindFirstFileW(pattern.c_str(), &findData);
    if (find == INVALID_HANDLE_VALUE) return false;
    do {
        if (!(findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
            findData.cFileName[0] == L'.') {
            continue;
        }
        if (OcrModelRegistryFindDocLayoutModelInDirectory(
                WideJoinPath(plan.docLayoutRoot, findData.cFileName),
                modelPath,
                preferredFamily)) {
            FindClose(find);
            return true;
        }
    } while (FindNextFileW(find, &findData));
    FindClose(find);
    return false;
}

// Formats the expected PaddleOCR-VL model label for a newly queued/in-flight
// Dashboard job before the engine returns its exact executed engineModelLabel.
inline std::wstring OcrModelRegistryActivePaddleVlPendingLabel(
    const OcrSettings& settings,
    const std::wstring& processDir = OcrModelRegistryProcessDir())
{
    const OcrModelRegistryPlan plan = OcrModelRegistryBuildPlan(settings, processDir);
    const std::wstring base = OcrModelRegistryActivePaddleVlDisplayName(plan);
    if (settings.enableDocParsing) {
        std::wstring layoutPath;
        if (OcrModelRegistryFindDocLayoutModel(plan, layoutPath)) {
            const LayoutModelFamily family =
                ResolveLayoutModelFamily(plan.layoutModelFamily, layoutPath);
            switch (family) {
            case LayoutModelFamily::PPDocLayoutV4: return base + L" (V4)";
            case LayoutModelFamily::PPDocLayoutV3: return base + L" (V3)";
            case LayoutModelFamily::PPDocLayoutV2: return base + L" (V2)";
            default: break;
            }
        }
    }
    return base + L" Local";
}

inline std::wstring OcrModelRegistryActivePaddleVlPendingLabelFromSettings()
{
    return OcrModelRegistryActivePaddleVlPendingLabel(LoadOcrSettings());
}

inline bool OcrModelRegistryPPOcrV6Ready(const OcrModelRegistryPPOcrV6Paths& paths)
{
    return OcrModelRegistryPathExists(paths.modelDir) &&
        OcrModelRegistryPathExists(paths.detModelPath) &&
        OcrModelRegistryPathExists(paths.recModelPath) &&
        OcrModelRegistryPathExists(paths.dictPath);
}

struct OcrModelRegistryDryRunResult {
    OcrModelRegistryPlan plan;
    std::wstring paddleVlSelectedVersion = L"auto";
    std::wstring paddleVlResolvedVersion;
    std::wstring paddleVlServerPath;
    std::wstring paddleVlModelPath;
    std::wstring paddleVlMmprojPath;
    std::wstring docLayoutModelPath;
    std::wstring docLayoutFamilyResolved = L"unknown";
    bool paddleVlServerPresent = false;
    bool paddleVlModelPairPresent = false;
    bool docLayoutModelPresent = false;
    bool ppocrv6Ready = false;
};

inline OcrModelRegistryDryRunResult OcrModelRegistryDryRun(const OcrModelRegistryPlan& plan)
{
    OcrModelRegistryDryRunResult result;
    result.plan = plan;
    const OcrModelRegistryResolvedPaddleVl vl = OcrModelRegistryResolvePaddleVl(plan);
    result.paddleVlSelectedVersion = vl.requestedVersionId;
    result.paddleVlResolvedVersion = vl.resolvedVersionId;
    result.paddleVlServerPresent = vl.serverPresent;
    result.paddleVlServerPath = vl.serverPath;
    result.paddleVlModelPairPresent = vl.modelPairPresent;
    result.paddleVlModelPath = vl.modelPath;
    result.paddleVlMmprojPath = vl.mmprojPath;
    result.docLayoutModelPresent = OcrModelRegistryFindDocLayoutModel(
        plan, result.docLayoutModelPath);
    if (result.docLayoutModelPresent) {
        result.docLayoutFamilyResolved = LayoutModelFamilyName(
            ResolveLayoutModelFamily(plan.layoutModelFamily, result.docLayoutModelPath));
    }
    result.ppocrv6Ready = OcrModelRegistryPPOcrV6Ready(plan.ppocrv6);
    return result;
}

inline std::wstring OcrModelRegistryDryRunJson(const OcrModelRegistryDryRunResult& result)
{
    const auto jsonString = [](const std::wstring& value) {
        return L"\"" + WideEscapeJsonString(value) + L"\"";
    };
    const auto jsonBool = [](bool value) -> std::wstring {
        return value ? L"true" : L"false";
    };
    return L"{\n"
        L"  \"mode\": \"model-dry-run\",\n"
        L"  \"paddleVlRoot\": " + jsonString(result.plan.paddleVlRoot) + L",\n"
        L"  \"paddleVlSelectedVersion\": " + jsonString(result.paddleVlSelectedVersion) + L",\n"
        L"  \"paddleVlResolvedVersion\": " + jsonString(result.paddleVlResolvedVersion) + L",\n"
        L"  \"docLayoutRoot\": " + jsonString(result.plan.docLayoutRoot) + L",\n"
        L"  \"paddleVlServer\": {\"present\": " + jsonBool(result.paddleVlServerPresent) +
            L", \"path\": " + jsonString(result.paddleVlServerPath) + L"},\n"
        L"  \"paddleVlModelPair\": {\"present\": " + jsonBool(result.paddleVlModelPairPresent) +
            L", \"modelPath\": " + jsonString(result.paddleVlModelPath) +
            L", \"mmprojPath\": " + jsonString(result.paddleVlMmprojPath) + L"},\n"
        L"  \"docLayoutModel\": {\"present\": " + jsonBool(result.docLayoutModelPresent) +
            L", \"family\": " + jsonString(result.docLayoutFamilyResolved) +
            L", \"path\": " + jsonString(result.docLayoutModelPath) + L"},\n"
        L"  \"ppocrv6\": {\"ready\": " + jsonBool(result.ppocrv6Ready) +
            L", \"modelDir\": " + jsonString(result.plan.ppocrv6.modelDir) +
            L", \"detModelPath\": " + jsonString(result.plan.ppocrv6.detModelPath) +
            L", \"recModelPath\": " + jsonString(result.plan.ppocrv6.recModelPath) +
            L", \"dictPath\": " + jsonString(result.plan.ppocrv6.dictPath) + L"}\n"
        L"}\n";
}
