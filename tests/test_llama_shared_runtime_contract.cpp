#include "core/OcrLlamaRuntimeCatalog.h"
#include "core/OcrModelRegistry.h"
#include "ocr/model_download/OcrModelDownloadCatalog.h"
#include "ocr/model_download/OcrModelInstaller.h"

#include <windows.h>

#include <array>
#include <iostream>
#include <string>

static int g_fail = 0;
static void Expect(bool cond, const char* name) {
    if (!cond) { std::cerr << "FAIL " << name << "\n"; ++g_fail; }
    else { std::cout << "PASS " << name << "\n"; }
}

static bool WriteAsciiFile(const std::wstring& path, const std::string& content) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const BOOL ok = content.empty() ||
        (WriteFile(f, content.data(), static_cast<DWORD>(content.size()), &written, nullptr) &&
         written == content.size());
    CloseHandle(f);
    return ok != FALSE;
}

static std::wstring MakeTempDir() {
    wchar_t tmp[MAX_PATH] = {};
    wchar_t dir[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tmp) || !GetTempFileNameW(tmp, L"zcl", 0, dir)) return L"";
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

int main() {
    const auto* rt = FindOcrLlamaRuntimeById(DefaultOcrLlamaRuntimeId());
    Expect(rt != nullptr && std::wstring(rt->slotDir) == L"b11000", "default llama runtime catalog entry");

    std::wstring err;
    Expect(OcrModelDownloadValidateCatalog(err), "download catalog validates cleanly");

    const auto* vl16 = OcrModelDownloadFindBundle(OcrModelBundleId::PaddleOcrVl16);
    const auto* vl18 = OcrModelDownloadFindBundle(OcrModelBundleId::PaddleOcrVl18);
    const auto* llama = OcrModelDownloadFindBundle(OcrModelBundleId::LlamaRuntimeB11000);
    const auto* v4 = OcrModelDownloadFindBundle(OcrModelBundleId::DocLayoutV4);
    Expect(vl16 && vl18 && llama && v4, "all new bundles present in catalog");
    Expect(llama && !llama->userVisible, "shared llama runtime bundle is hidden from top-level UI");

    const auto chain18 = OcrModelDownloadResolveBundleChain(OcrModelBundleId::PaddleOcrVl18);
    Expect(chain18.size() == 2 &&
        chain18[0]->id == OcrModelBundleId::LlamaRuntimeB11000 &&
        chain18[1]->id == OcrModelBundleId::PaddleOcrVl18,
        "bundle dependency chain runs llama runtime before VL-1.8");

    Expect(vl18 && OcrModelDownloadBundleOwnBytes(*vl18) == 935768736ULL + 881770560ULL,
        "VL-1.8 own bytes match pinned GGUF sizes");
    Expect(vl18 && OcrModelDownloadBundleBytes(*vl18) == 935768736ULL + 881770560ULL + 18434702ULL,
        "VL-1.8 total bytes include shared b11000 runtime");

    // Seed shared\llama\b11000 from legacy paddleocr-vl-1.6\llama with 0 network traffic!
    const std::wstring root = MakeTempDir();
    Expect(!root.empty(), "create temp root");
    if (!root.empty() && llama) {
        const std::wstring legacyDir = WideJoinPath(WideJoinPath(root, L"paddleocr-vl-1.6"), L"llama");
        CreateDirectoryW(WideJoinPath(root, L"paddleocr-vl-1.6").c_str(), nullptr);
        CreateDirectoryW(legacyDir.c_str(), nullptr);

        static const std::array<const wchar_t*, 23> kRuntimeFiles = {
            L"ggml-base.dll", L"ggml-cpu-alderlake.dll", L"ggml-cpu-cannonlake.dll",
            L"ggml-cpu-cascadelake.dll", L"ggml-cpu-cooperlake.dll", L"ggml-cpu-haswell.dll",
            L"ggml-cpu-icelake.dll", L"ggml-cpu-ivybridge.dll", L"ggml-cpu-piledriver.dll",
            L"ggml-cpu-sandybridge.dll", L"ggml-cpu-sapphirerapids.dll", L"ggml-cpu-skylakex.dll",
            L"ggml-cpu-sse42.dll", L"ggml-cpu-x64.dll", L"ggml-cpu-zen4.dll", L"ggml-rpc.dll",
            L"ggml.dll", L"libomp.dll", L"llama-common.dll", L"llama.dll",
            L"llama-server-impl.dll", L"mtmd.dll", L"llama-server.exe",
        };
        for (const wchar_t* name : kRuntimeFiles) {
            WriteAsciiFile(WideJoinPath(legacyDir, name), "stub");
        }
        const auto& llamaArt = llama->artifacts[0];
        std::string shaAscii;
        shaAscii.reserve(llamaArt.sha256.size());
        for (wchar_t ch : llamaArt.sha256) shaAscii.push_back(static_cast<char>(ch));
        WriteAsciiFile(WideJoinPath(legacyDir, rt->receiptFileName), shaAscii + "\n");

        OcrModelInstaller installer(L"");
        // Non-verify UI check recognizes legacy runtime; strict verify requires shared slot first.
        Expect(installer.ArtifactInstalled(root, llamaArt, false),
            "UI status check recognizes legacy 1.6 llama runtime");
        Expect(!installer.ArtifactInstalled(root, llamaArt, true),
            "strict check detects shared slot not yet seeded");

        OcrModelDownloadError seedErr;
        Expect(installer.TrySeedSharedLlamaFromLegacy(root, llamaArt, seedErr),
            "TrySeedSharedLlamaFromLegacy copies legacy b11000 to shared slot");
        Expect(installer.ArtifactInstalled(root, llamaArt, true),
            "shared\\llama\\b11000 passes strict check after seeding");
        Expect(OcrModelRegistryPathExists(WideJoinPath(legacyDir, L"llama-server.exe")),
            "seeding preserves legacy 1.6 llama directory untouched");

        // Verify server lookup prefers shared\llama\b11000 over legacy paddleocr-vl-1.6\llama!
        OcrSettings s;
        s.paddleLocalModelDir = root;
        s.paddleVlVersion = L"paddleocr-vl-1.8";
        std::wstring foundExe;
        Expect(OcrModelRegistryFindPaddleVlServer(
            OcrModelRegistryBuildPlan(s, L"D:\\app"), foundExe),
            "server lookup finds seeded shared llama-server");
        Expect(foundExe == WideJoinPath(WideJoinPath(root, L"shared\\llama\\b11000"), L"llama-server.exe"),
            "shared\\llama\\b11000 takes precedence over legacy directory");

        RemoveTree(root);
    }

    // A previous-release b9128 install must (a) keep resolving via the fallback slot,
    // and (b) never be accepted as a valid b11000 install (receipt sha differs).
    const std::wstring root2 = MakeTempDir();
    Expect(!root2.empty(), "create second temp root");
    if (!root2.empty() && llama) {
        const std::wstring oldSlot = WideJoinPath(root2, L"shared\\llama\\b9128");
        CreateDirectoryW(WideJoinPath(root2, L"shared").c_str(), nullptr);
        CreateDirectoryW(WideJoinPath(root2, L"shared\\llama").c_str(), nullptr);
        CreateDirectoryW(oldSlot.c_str(), nullptr);
        WriteAsciiFile(WideJoinPath(oldSlot, L"llama-server.exe"), "stub");
        WriteAsciiFile(WideJoinPath(oldSlot, L".zencrop-llama-b9128.receipt"),
            "75bf3dbeb83733b413c18216ad21e51afe4bd6ff8d3d516137f0b48353dccca5\n");

        OcrModelInstaller installer(L"");
        Expect(!installer.ArtifactInstalled(root2, llama->artifacts[0], false),
            "b9128 install is not reported as an installed b11000 runtime");

        OcrSettings s;
        s.paddleLocalModelDir = root2;
        s.paddleVlVersion = L"paddleocr-vl-1.8";
        std::wstring foundExe;
        Expect(OcrModelRegistryFindPaddleVlServer(
            OcrModelRegistryBuildPlan(s, L"D:\\app"), foundExe) &&
            foundExe == WideJoinPath(oldSlot, L"llama-server.exe"),
            "server lookup falls back to the previous b9128 shared slot");
        RemoveTree(root2);
    }

    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
