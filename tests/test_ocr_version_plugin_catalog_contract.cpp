#include "core/OcrLayoutModelCatalog.h"
#include "core/OcrModelRegistry.h"
#include "core/OcrVlModelVersionCatalog.h"
#include "ocr/layout/PaddleDocLayoutPluginRegistry.h"

#include <windows.h>

#include <iostream>
#include <string>
#include <vector>

static int g_fail = 0;
static void Expect(bool cond, const char* name) {
    if (!cond) { std::cerr << "FAIL " << name << "\n"; ++g_fail; }
    else { std::cout << "PASS " << name << "\n"; }
}

static bool CreateEmptyFile(const std::wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    CloseHandle(f);
    return true;
}

static std::wstring MakeTempDir() {
    wchar_t tmp[MAX_PATH] = {};
    wchar_t dir[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tmp) || !GetTempFileNameW(tmp, L"zcv", 0, dir)) return L"";
    DeleteFileW(dir);
    if (!CreateDirectoryW(dir, nullptr)) return L"";
    return dir;
}

static void RemoveTree(const std::wstring& dir) {
    WIN32_FIND_DATAW fd = {};
    HANDLE h = FindFirstFileW(WideJoinPath(dir, L"*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.cFileName[0] == L'.' &&
                (fd.cFileName[1] == L'\0' || (fd.cFileName[1] == L'.' && fd.cFileName[2] == L'\0'))) {
                continue;
            }
            const std::wstring child = WideJoinPath(dir, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTree(child);
            else DeleteFileW(child.c_str());
        } while (FindNextFileW(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryW(dir.c_str());
}

static void TestCatalogAndAliases() {
    Expect(OcrVlVersionCatalog().size() >= 2, "VL catalog has >= 2 versions");
    Expect(NormalizeOcrVlVersionId(L"1.6") == L"paddleocr-vl-1.6", "normalize 1.6 alias");
    Expect(NormalizeOcrVlVersionId(L"VL-1.8") == L"paddleocr-vl-1.8", "normalize VL-1.8 alias");
    Expect(NormalizeOcrVlVersionId(L"unknown-9.9") == L"auto", "unknown VL falls back to auto");

    const auto* det16 = DetectOcrVlVersionFromFilename(L"PaddleOCR-VL-1.6.gguf");
    const auto* det18 = DetectOcrVlVersionFromFilename(L"PaddleOCR-VL-1.8-GGUF.gguf");
    Expect(det16 && std::wstring(det16->id) == L"paddleocr-vl-1.6", "detect 1.6 non-GGUF filename");
    Expect(det18 && std::wstring(det18->id) == L"paddleocr-vl-1.8", "detect 1.8 GGUF filename");
    Expect(det16 && det16->recommendedCtxSize == 32768 && det16->recommendedParallelSlots == 3,
        "1.6 recommended ctx/slots tuned for 3 concurrent slots");
    Expect(det18 && det18->recommendedCtxSize == 32768 && det18->recommendedParallelSlots == 3,
        "1.8 recommended ctx/slots tuned for 3 concurrent slots");

    Expect(ParseLayoutModelFamily(L"v4") == LayoutModelFamily::PPDocLayoutV4, "parse v4 alias");
    Expect(DetectLayoutModelFamilyFromPath(L"D:\\models\\shared\\PP-DocLayoutV4.onnx") ==
        LayoutModelFamily::PPDocLayoutV4, "detect V4 from path");
    Expect(ResolveLayoutModelFamily(L"auto", L"D:\\m\\PP-DocLayoutV3.onnx") ==
        LayoutModelFamily::PPDocLayoutV3, "auto resolves V3");
    Expect(ResolveLayoutModelFamily(L"pp_doclayout_v4", L"D:\\m\\custom.onnx") ==
        LayoutModelFamily::PPDocLayoutV4, "explicit family overrides filename");
    const auto* v4Desc = FindOcrLayoutVersionByFamily(LayoutModelFamily::PPDocLayoutV4);
    const auto* v3Desc = FindOcrLayoutVersionByFamily(LayoutModelFamily::PPDocLayoutV3);
    Expect(v4Desc && v4Desc->supportsLayoutDeform && v4Desc->supportsQuadGeometry && v4Desc->supportsD2Ro,
        "V4 descriptor capabilities");
    Expect(v3Desc && !v3Desc->supportsLayoutDeform && v3Desc->supportsPolygonMask,
        "V3 descriptor capabilities");
}

static void TestFetchName2PluginIsolation() {
    // V3 session meta: fetch_name_2 is INT32 [300, 200, 200] masks
    LayoutSessionIoMeta v3Meta;
    v3Meta.inputNames = { "im_shape", "image", "scale_factor" };
    v3Meta.outputs = {
        { "fetch_name_0", LayoutTensorElementType::Float, { -1, 7 } },
        { "fetch_name_1", LayoutTensorElementType::Int32, { -1 } },
        { "fetch_name_2", LayoutTensorElementType::Int32, { -1, 200, 200 } },
    };

    // V4 session meta: fetch_name_2 is INT64 [1, 300] qi
    LayoutSessionIoMeta v4Meta;
    v4Meta.inputNames = { "im_shape", "image", "scale_factor" };
    v4Meta.outputs = {
        { "fetch_name_0", LayoutTensorElementType::Float, { -1, 10 } },
        { "fetch_name_1", LayoutTensorElementType::Int32, { -1 } },
        { "fetch_name_2", LayoutTensorElementType::Int64, { -1, 300 } },
        { "fetch_name_3", LayoutTensorElementType::Float, { -1, 300, 300 } },
        { "fetch_name_4", LayoutTensorElementType::Float, { -1, 300, 300 } },
        { "fetch_name_5", LayoutTensorElementType::Float, { -1, 5 } },
    };

    LayoutTensorBinding binding;
    std::string error;
    Expect(ResolvePaddleDocLayoutPlugin(LayoutModelFamily::PPDocLayoutV3)
        .BindAndValidateSession(v3Meta, binding, error) && binding.masksIndex == 2,
        "V3 plugin accepts V3 meta");
    Expect(!ResolvePaddleDocLayoutPlugin(LayoutModelFamily::PPDocLayoutV3)
        .BindAndValidateSession(v4Meta, binding, error),
        "V3 plugin rejects V4 meta");
    Expect(ResolvePaddleDocLayoutPlugin(LayoutModelFamily::PPDocLayoutV4)
        .BindAndValidateSession(v4Meta, binding, error) &&
        binding.qiIndex == 2 && binding.relLogitsIndex == 3 &&
        binding.roorLogitsIndex == 4 && binding.warpParamsIndex == 5,
        "V4 plugin accepts V4 meta");
    Expect(!ResolvePaddleDocLayoutPlugin(LayoutModelFamily::PPDocLayoutV4)
        .BindAndValidateSession(v3Meta, binding, error),
        "V4 plugin rejects V3 meta");
}

static void TestStrictVlVersionIsolation() {
    const std::wstring root = MakeTempDir();
    Expect(!root.empty(), "create temp root");
    if (root.empty()) return;

    const std::wstring v16Dir = WideJoinPath(root, L"paddleocr-vl-1.6");
    const std::wstring v16ModelDir = WideJoinPath(v16Dir, L"model");
    const std::wstring v16LlamaDir = WideJoinPath(v16Dir, L"llama");
    CreateDirectoryW(v16Dir.c_str(), nullptr);
    CreateDirectoryW(v16ModelDir.c_str(), nullptr);
    CreateDirectoryW(v16LlamaDir.c_str(), nullptr);
    CreateEmptyFile(WideJoinPath(v16ModelDir, L"PaddleOCR-VL-1.6.gguf"));
    CreateEmptyFile(WideJoinPath(v16ModelDir, L"PaddleOCR-VL-1.6-mmproj.gguf"));
    CreateEmptyFile(WideJoinPath(v16LlamaDir, L"llama-server.exe"));

    // Explicit 1.8 when only 1.6 exists MUST NOT silently fall back to 1.6!
    OcrSettings s18;
    s18.paddleLocalModelDir = root;
    s18.paddleVlVersion = L"paddleocr-vl-1.8";
    const auto res18Missing = OcrModelRegistryResolvePaddleVl(
        OcrModelRegistryBuildPlan(s18, L"D:\\app"));
    Expect(!res18Missing.modelPairPresent, "explicit 1.8 does not fallback to 1.6");
    Expect(res18Missing.serverPresent, "1.8 can reuse same-runtime sibling llama-server");

    // Auto when only 1.6 exists resolves 1.6 cleanly.
    OcrSettings sAuto;
    sAuto.paddleLocalModelDir = root;
    sAuto.paddleVlVersion = L"auto";
    const auto resAuto16 = OcrModelRegistryResolvePaddleVl(
        OcrModelRegistryBuildPlan(sAuto, L"D:\\app"));
    Expect(resAuto16.modelPairPresent && resAuto16.resolvedVersionId == L"paddleocr-vl-1.6",
        "auto selects 1.6 when only 1.6 installed");
    Expect(OcrModelRegistryActivePaddleVlDisplayName(sAuto, L"D:\\app") == L"PaddleOCR-VL 1.6",
        "active display name resolves 1.6 when only 1.6 installed");

    // Install 1.8 alongside 1.6 -> auto selects 1.8, explicit 1.6 selects 1.6!
    const std::wstring v18Dir = WideJoinPath(root, L"paddleocr-vl-1.8");
    const std::wstring v18ModelDir = WideJoinPath(v18Dir, L"model");
    CreateDirectoryW(v18Dir.c_str(), nullptr);
    CreateDirectoryW(v18ModelDir.c_str(), nullptr);
    CreateEmptyFile(WideJoinPath(v18ModelDir, L"PaddleOCR-VL-1.8-GGUF.gguf"));
    CreateEmptyFile(WideJoinPath(v18ModelDir, L"PaddleOCR-VL-1.8-GGUF-mmproj.gguf"));

    const auto resAutoBoth = OcrModelRegistryResolvePaddleVl(
        OcrModelRegistryBuildPlan(sAuto, L"D:\\app"));
    Expect(resAutoBoth.modelPairPresent && resAutoBoth.resolvedVersionId == L"paddleocr-vl-1.8",
        "auto prefers 1.8 when both 1.6 and 1.8 installed");
    Expect(OcrModelRegistryActivePaddleVlDisplayName(sAuto, L"D:\\app") == L"PaddleOCR-VL 1.8",
        "active display name resolves 1.8 when both installed");

    OcrSettings s16;
    s16.paddleLocalModelDir = root;
    s16.paddleVlVersion = L"paddleocr-vl-1.6";
    const auto res16 = OcrModelRegistryResolvePaddleVl(
        OcrModelRegistryBuildPlan(s16, L"D:\\app"));
    Expect(res16.modelPairPresent && res16.resolvedVersionId == L"paddleocr-vl-1.6",
        "explicit 1.6 stays on 1.6 even when 1.8 exists");
    Expect(OcrModelRegistryActivePaddleVlDisplayName(s16, L"D:\\app") == L"PaddleOCR-VL 1.6",
        "active display name follows explicit 1.6");

    // Uninstalled empty dir with auto falls back to generic PaddleOCR-VL.
    const std::wstring emptyDir = WideJoinPath(root, L"empty_models");
    CreateDirectoryW(emptyDir.c_str(), nullptr);
    OcrSettings sEmpty;
    sEmpty.paddleLocalModelDir = emptyDir;
    sEmpty.paddleVlVersion = L"auto";
    Expect(OcrModelRegistryActivePaddleVlDisplayName(sEmpty, L"D:\\nonexistent_app") == L"PaddleOCR-VL",
        "active display name falls back to PaddleOCR-VL when none installed");

    // Executed model label formatter covers V4, V3, and Local-only.
    const auto* d18 = FindOcrVlVersionById(L"paddleocr-vl-1.8");
    const auto* d16 = FindOcrVlVersionById(L"paddleocr-vl-1.6");
    Expect(d18 && FormatPaddleVlEngineModelLabel(*d18, LayoutModelFamily::PPDocLayoutV4) == L"PaddleOCR-VL 1.8 (V4)",
        "format 1.8 + V4");
    Expect(d18 && FormatPaddleVlEngineModelLabel(*d18, LayoutModelFamily::PPDocLayoutV3) == L"PaddleOCR-VL 1.8 (V3)",
        "format 1.8 + V3");
    Expect(d16 && FormatPaddleVlEngineModelLabel(*d16, LayoutModelFamily::PPDocLayoutV3) == L"PaddleOCR-VL 1.6 (V3)",
        "format 1.6 + V3");
    Expect(d18 && FormatPaddleVlEngineModelLabel(*d18, LayoutModelFamily::Unknown) == L"PaddleOCR-VL 1.8 Local",
        "format 1.8 Local");

    // Reject cross-version mixing in a single flat folder (1.6 model + 1.8 mmproj).
    const std::wstring mixDir = WideJoinPath(root, L"mixed");
    CreateDirectoryW(mixDir.c_str(), nullptr);
    CreateEmptyFile(WideJoinPath(mixDir, L"PaddleOCR-VL-1.6-GGUF.gguf"));
    CreateEmptyFile(WideJoinPath(mixDir, L"PaddleOCR-VL-1.8-GGUF-mmproj.gguf"));
    std::wstring m, p;
    Expect(!OcrModelRegistryFindPaddleVlModelPairInDirectory(mixDir, m, p),
        "reject cross-version model+mmproj mixing");

    RemoveTree(root);
}

int main() {
    TestCatalogAndAliases();
    TestFetchName2PluginIsolation();
    TestStrictVlVersionIsolation();
    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
