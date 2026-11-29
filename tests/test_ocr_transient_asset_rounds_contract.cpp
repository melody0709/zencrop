// Transient OCR asset rounds contract.
//
// The quick OCR window can recognize the same screenshot more than once. Every
// round materializes its embedded images under a stem of its own, so the images
// an earlier history record references are never overwritten: their URLs keep
// pointing at the same, still-readable bytes.

#include "ocr/OcrUtils.h"
#include "ocr/batch/BatchOcrImageLinks.h"
#include "image/BitmapCodec.h"

#include <windows.h>
#include <gdiplus.h>

#include <cstdio>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool condition, const char* name) {
    if (condition) {
        std::cout << "PASS " << name << "\n";
    } else {
        std::cerr << "FAIL " << name << "\n";
        ++g_failures;
    }
}

struct GdiplusSession {
    ULONG_PTR token = 0;
    GdiplusSession() {
        Gdiplus::GdiplusStartupInput input;
        Gdiplus::GdiplusStartup(&token, &input, nullptr);
    }
    ~GdiplusSession() {
        if (token) Gdiplus::GdiplusShutdown(token);
    }
};

std::wstring JoinPath(const std::wstring& left, const std::wstring& right) {
    if (left.empty()) return right;
    return left + (left.back() == L'\\' ? L"" : L"\\") + right;
}

std::wstring TempDirectory() {
    wchar_t temp[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, temp);
    const std::wstring root = std::wstring(temp) + L"zencrop_asset_rounds_" +
        std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(root.c_str(), nullptr);
    return root;
}

bool FileExists(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

std::string ReadBytes(const std::wstring& path) {
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.c_str(), L"rb") != 0 || !file) return {};
    std::string bytes;
    char buffer[4096];
    size_t read = 0;
    while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0) {
        bytes.append(buffer, read);
    }
    fclose(file);
    return bytes;
}

// The URL a transient materialization writes into the Markdown:
// http://127.0.0.1:<port>/?path=<percent-encoded absolute path>.
std::wstring DecodeUrlPath(const std::wstring& url) {
    const size_t param = url.find(L"?path=");
    if (param == std::wstring::npos) return {};
    const std::wstring encoded = url.substr(param + 6);
    std::wstring decoded;
    for (size_t index = 0; index < encoded.size(); ++index) {
        if (encoded[index] == L'%' && index + 2 < encoded.size()) {
            const auto hex = [](wchar_t ch) -> int {
                if (ch >= L'0' && ch <= L'9') return ch - L'0';
                if (ch >= L'a' && ch <= L'f') return ch - L'a' + 10;
                if (ch >= L'A' && ch <= L'F') return ch - L'A' + 10;
                return -1;
            };
            const int high = hex(encoded[index + 1]);
            const int low = hex(encoded[index + 2]);
            if (high >= 0 && low >= 0) {
                decoded.push_back(static_cast<wchar_t>(high * 16 + low));
                index += 2;
                continue;
            }
        }
        decoded.push_back(encoded[index]);
    }
    return decoded;
}

// The materialized Markdown carries the loopback URL in whichever image form
// the document used; take the URL itself.
std::wstring MarkdownImageTarget(const std::wstring& markdown) {
    const size_t open = markdown.find(L"http://127.0.0.1:");
    if (open == std::wstring::npos) return {};
    size_t end = open;
    while (end < markdown.size()) {
        const wchar_t ch = markdown[end];
        if (ch == L'"' || ch == L'\'' || ch == L'>' || ch == L')' || ch == L' ' ||
            ch == L'\r' || ch == L'\n' || ch == L'\t') {
            break;
        }
        ++end;
    }
    return markdown.substr(open, end - open);
}

} // namespace

int main() {
    GdiplusSession gdiplus;
    const std::wstring root = TempDirectory();
    if (root.empty()) {
        std::cerr << "FAIL could not create a temp directory\n";
        return 1;
    }
    const std::wstring dataDir = JoinPath(root, L"appdata");
    CreateDirectoryW(dataDir.c_str(), nullptr);
    SetEnvironmentVariableW(L"ZENCROP_DATA_DIR", dataDir.c_str());

    // A real screenshot: 8x8 red/blue halves, so the crops differ.
    const std::wstring screenshotPath = JoinPath(root, L"capture_rounds.png");
    bool screenshotSaved = false;
    {
        BITMAPINFO info = {};
        info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        info.bmiHeader.biWidth = 8;
        info.bmiHeader.biHeight = -8;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        info.bmiHeader.biCompression = BI_RGB;
        void* pixels = nullptr;
        HBITMAP bitmap = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
        if (bitmap && pixels) {
            auto* rgba = static_cast<unsigned char*>(pixels);
            for (int y = 0; y < 8; ++y) {
                for (int x = 0; x < 8; ++x) {
                    unsigned char* pixel = rgba + (y * 8 + x) * 4;
                    const bool left = x < 4;
                    pixel[0] = left ? 30 : 220;   // B
                    pixel[1] = 40;                // G
                    pixel[2] = left ? 200 : 40;   // R
                    pixel[3] = 255;               // A
                }
            }
            screenshotSaved = ImageCodec::SaveHBitmapToFile(
                bitmap, screenshotPath, ImageCodec::ImageFileFormat::Png, {}, nullptr);
        }
        if (bitmap) DeleteObject(bitmap);
    }
    Expect(screenshotSaved, "the screenshot fixture is written");
    if (!screenshotSaved) return 1;

    OcrEmbeddedAssetSpec spec;
    spec.id = L"page_1:image_1";
    spec.sourceKind = OcrEmbeddedAssetSourceKind::CanonicalCrop;
    spec.cropRect = {0, 0, 4, 8};
    spec.localOrder = 1;
    spec.placeholderUri = L"zencrop-asset://page-local/asset_1";
    const std::wstring markdown =
        L"Intro\n\n<div style=\"text-align: center;\"><img src=\"" +
        spec.placeholderUri + L"\" /></div>\n\nOutro";

    const BatchOcrImageLinkRewriteResult first = MaterializeTransientOcrEmbeddedAssets(
        markdown, screenshotPath, {spec}, L"capture_rounds_r1");
    Expect(first.error.empty(), "round 1 materializes without an error");
    Expect(first.ownedFiles.size() == 1, "round 1 owns its embedded image");
    const std::wstring firstTarget = MarkdownImageTarget(first.markdown);
    const std::wstring firstPath = DecodeUrlPath(firstTarget);
    Expect(firstTarget.find(L"http://127.0.0.1:") == 0,
        "round 1 writes a loopback image URL");
    Expect(!firstPath.empty() && FileExists(firstPath),
        "round 1's image file exists");
    const std::string firstBytes = ReadBytes(firstPath);
    Expect(!firstBytes.empty(), "round 1's image file is readable");

    // The same screenshot recognized again: a new stem, new files.
    const BatchOcrImageLinkRewriteResult second = MaterializeTransientOcrEmbeddedAssets(
        markdown, screenshotPath, {spec}, L"capture_rounds_r2");
    Expect(second.error.empty(), "round 2 materializes without an error");
    const std::wstring secondTarget = MarkdownImageTarget(second.markdown);
    const std::wstring secondPath = DecodeUrlPath(secondTarget);
    Expect(!secondPath.empty() && FileExists(secondPath),
        "round 2's image file exists");
    Expect(firstPath != secondPath,
        "a second round never reuses the first round's asset name");
    Expect(FileExists(firstPath), "round 1's image survives round 2");
    Expect(ReadBytes(firstPath) == firstBytes,
        "round 1's image bytes are unchanged by round 2");

    // Without the override the stem follows the screenshot name; that is the
    // collision this contract exists to prevent, so only the naming rule is
    // asserted here (round 1 already used a distinct stem).
    Expect(firstPath.find(L"capture_rounds_r1") != std::wstring::npos,
        "the round stem prefixes the materialized asset name");
    Expect(secondPath.find(L"capture_rounds_r2") != std::wstring::npos,
        "the second round stem prefixes its own asset name");

    for (const std::wstring& owned : first.ownedFiles) DeleteFileW(owned.c_str());
    for (const std::wstring& owned : second.ownedFiles) DeleteFileW(owned.c_str());
    DeleteFileW(screenshotPath.c_str());
    DeleteFileW(JoinPath(dataDir, L"settings.json").c_str());
    RemoveDirectoryW(dataDir.c_str());
    RemoveDirectoryW(root.c_str());

    if (g_failures != 0) return 1;
    std::cout << "ALL PASSED\n";
    return 0;
}
