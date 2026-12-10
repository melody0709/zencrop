#include "core/Settings.h"
#include "core/WidePathUtils.h"

#include <windows.h>

#include <iostream>
#include <string>

static int g_fail = 0;
static void Expect(bool cond, const char* name) {
    if (!cond) { std::cerr << "FAIL " << name << "\n"; ++g_fail; }
    else { std::cout << "PASS " << name << "\n"; }
}

static std::wstring MakeTempDir() {
    wchar_t tmp[MAX_PATH] = {};
    wchar_t dir[MAX_PATH] = {};
    if (!GetTempPathW(MAX_PATH, tmp) || !GetTempFileNameW(tmp, L"zcs", 0, dir)) return L"";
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
    const std::wstring dataDir = MakeTempDir();
    Expect(!dataDir.empty(), "create temp ZENCROP_DATA_DIR");
    if (dataDir.empty()) return 1;
    SetEnvironmentVariableW(L"ZENCROP_DATA_DIR", dataDir.c_str());

    const std::wstring settingsPath = GetSettingsFilePath();
    Expect(settingsPath == WideJoinPath(dataDir, L"settings.json"), "settings path uses ZENCROP_DATA_DIR");

    // 1. Legacy v3.7.x settings.json (no paddleVlVersion, no docUseLayoutDeform)
    {
        const std::wstring legacyJson =
            L"{\n"
            L"  \"ocr\": {\n"
            L"    \"mode\": \"paddle_local\",\n"
            L"    \"paddleLocalModelDir\": \"D:\\\\models\",\n"
            L"    \"docLayoutModelPath\": \"D:\\\\models\\\\shared\\\\PP-DocLayoutV3.onnx\",\n"
            L"    \"layoutModelFamily\": \"pp_doclayout_v3\"\n"
            L"  }\n"
            L"}\n";
        Expect(WriteStringToFile(settingsPath, legacyJson), "write legacy settings.json");
        const OcrSettings loaded = LoadOcrSettings();
        Expect(loaded.paddleVlVersion == L"auto", "legacy settings default paddleVlVersion to auto");
        Expect(!loaded.docUseLayoutDeform, "legacy settings default docUseLayoutDeform to false");
        Expect(loaded.layoutModelFamily == L"pp_doclayout_v3", "legacy layoutModelFamily V3 preserved");
    }

    // 2. New v3.8 settings serialize & round-trip cleanly via SaveOcrSettings / LoadOcrSettings.
    {
        OcrSettings s;
        s.paddleVlVersion = L"paddleocr-vl-1.8";
        s.layoutModelFamily = L"pp_doclayout_v4";
        s.docUseLayoutDeform = true;
        SaveOcrSettings(s);

        const std::wstring diskJson = ReadFileToString(settingsPath);
        Expect(diskJson.find(L"\"paddleVlVersion\": \"paddleocr-vl-1.8\"") != std::wstring::npos,
            "serialize paddleVlVersion 1.8");
        Expect(diskJson.find(L"\"layoutModelFamily\": \"pp_doclayout_v4\"") != std::wstring::npos,
            "serialize layoutModelFamily V4");
        Expect(diskJson.find(L"\"docUseLayoutDeform\": true") != std::wstring::npos,
            "serialize docUseLayoutDeform true");

        const OcrSettings roundTripped = LoadOcrSettings();
        Expect(roundTripped.paddleVlVersion == L"paddleocr-vl-1.8", "round-trip paddleVlVersion 1.8");
        Expect(roundTripped.layoutModelFamily == L"pp_doclayout_v4", "round-trip layoutModelFamily V4");
        Expect(roundTripped.docUseLayoutDeform, "round-trip docUseLayoutDeform true");
    }

    // 3. Aliases and garbage values normalize safely.
    {
        const std::wstring aliasJson =
            L"{\n"
            L"  \"ocr\": {\n"
            L"    \"paddleVlVersion\": \"vl-1.6\",\n"
            L"    \"layoutModelFamily\": \"v4\"\n"
            L"  }\n"
            L"}\n";
        Expect(WriteStringToFile(settingsPath, aliasJson), "write alias settings.json");
        const OcrSettings loaded = LoadOcrSettings();
        Expect(loaded.paddleVlVersion == L"paddleocr-vl-1.6", "alias vl-1.6 normalizes to canonical id");
        Expect(loaded.layoutModelFamily == L"pp_doclayout_v4", "alias v4 normalizes to pp_doclayout_v4");

        const std::wstring badJson =
            L"{\n"
            L"  \"ocr\": {\n"
            L"    \"paddleVlVersion\": \"bogus-99\",\n"
            L"    \"layoutModelFamily\": \"bogus-v99\"\n"
            L"  }\n"
            L"}\n";
        Expect(WriteStringToFile(settingsPath, badJson), "write invalid settings.json");
        const OcrSettings badLoaded = LoadOcrSettings();
        Expect(badLoaded.paddleVlVersion == L"auto", "invalid paddleVlVersion falls back to auto");
        Expect(badLoaded.layoutModelFamily == L"auto", "invalid layoutModelFamily falls back to auto");
    }

    RemoveTree(dataDir);
    if (g_fail) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
