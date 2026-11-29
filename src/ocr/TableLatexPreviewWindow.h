#pragma once

#include "ocr/IVisionOcrPort.h"
#include <windows.h>
#include <memory>
#include <string>

class OcrMarkdownPreviewHost;

class TableLatexPreviewWindow {
public:
    TableLatexPreviewWindow(
        ocr::VisionOcrTask task,
        ocr::VisionOcrResult result,
        RECT anchorRect);
    ~TableLatexPreviewWindow();

    bool IsValid() const { return m_hwnd && IsWindow(m_hwnd); }
    HWND GetHwnd() const { return m_hwnd; }

private:
    HWND m_hwnd = nullptr;
    ocr::VisionOcrTask m_task = ocr::VisionOcrTask::TableMarkdown;
    ocr::VisionOcrResult m_result;
    std::wstring m_previewMarkdown;
    std::wstring m_rawTex;
    std::wstring m_inlineDollar;
    std::wstring m_blockDollar;

    std::unique_ptr<OcrMarkdownPreviewHost> m_previewHost;
    HWND m_fallbackEdit = nullptr;
    HWND m_btn1 = nullptr;
    HWND m_btn2 = nullptr;
    HWND m_btn3 = nullptr;
    HWND m_btnClose = nullptr;
    HWND m_statusLabel = nullptr;

    static const wchar_t* ClassName;
    static void RegisterWindowClass();
    static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    void LayoutControls();
    void CopyPrimary(int buttonIndex);
};
