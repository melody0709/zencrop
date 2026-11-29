#include "ocr/TableLatexPreviewWindow.h"

#include "core/ClipboardUtils.h"
#include "core/Language.h"
#include "ocr/OcrMarkdownPreviewHost.h"
#include "ocr/QrCodeDetector.h"
#include "ocr/ScreenshotTableLatexService.h"

#include <algorithm>
#include <mutex>

namespace {

std::once_flag s_tableLatexClassReg;

constexpr int kBtnCopy1 = 5101;
constexpr int kBtnCopy2 = 5102;
constexpr int kBtnCopy3 = 5103;
constexpr int kBtnClose = 5104;

} // namespace

const wchar_t* TableLatexPreviewWindow::ClassName = L"ZenCrop.TableLatexPreviewWindow";

void TableLatexPreviewWindow::RegisterWindowClass() {
    WNDCLASSEXW wcex = { sizeof(wcex) };
    wcex.style = CS_HREDRAW | CS_VREDRAW;
    wcex.lpfnWndProc = WndProc;
    wcex.hInstance = GetModuleHandleW(nullptr);
    wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcex.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
    wcex.lpszClassName = ClassName;
    wcex.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCE(1));
    RegisterClassExW(&wcex);
}

TableLatexPreviewWindow::TableLatexPreviewWindow(
    ocr::VisionOcrTask task,
    ocr::VisionOcrResult result,
    RECT anchorRect)
    : m_task(task), m_result(std::move(result)) {
    std::call_once(s_tableLatexClassReg, []() { RegisterWindowClass(); });

    if (m_task == ocr::VisionOcrTask::LatexFormula) {
        const LatexFormatResult lf = FormatLatexResult(m_result.content);
        m_rawTex = lf.rawTex.empty() ? m_result.content : lf.rawTex;
        m_inlineDollar = lf.inlineDollar.empty() ? m_rawTex : lf.inlineDollar;
        m_blockDollar = lf.blockDollar.empty() ? m_rawTex : lf.blockDollar;
        m_previewMarkdown = lf.previewMarkdown.empty() ? m_rawTex : lf.previewMarkdown;
    } else {
        m_previewMarkdown = m_result.content;
    }

    HMONITOR hMon = MonitorFromRect(&anchorRect, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (GetMonitorInfoW(hMon, &mi)) work = mi.rcWork;

    UINT dpi = 96;
    HMODULE hShcore = GetModuleHandleW(L"Shcore.dll");
    if (!hShcore) hShcore = LoadLibraryW(L"Shcore.dll");
    if (hShcore) {
        using Fn = HRESULT(WINAPI*)(HMONITOR, int, UINT*, UINT*);
        if (auto pfn = reinterpret_cast<Fn>(GetProcAddress(hShcore, "GetDpiForMonitor"))) {
            UINT dx = 96, dy = 96;
            if (SUCCEEDED(pfn(hMon, 0, &dx, &dy)) && dx > 0) dpi = dx;
        }
    }

    const int w = (std::min)(MulDiv(640, static_cast<int>(dpi), 96), static_cast<int>(work.right - work.left - 32));
    const int h = (std::min)(MulDiv(440, static_cast<int>(dpi), 96), static_cast<int>(work.bottom - work.top - 32));
    int x = anchorRect.left;
    int y = anchorRect.bottom + 12;
    if (y + h > work.bottom) y = anchorRect.top - h - 12;
    x = (std::clamp)(x, static_cast<int>(work.left), (std::max)(static_cast<int>(work.left), static_cast<int>(work.right) - w));
    y = (std::clamp)(y, static_cast<int>(work.top), (std::max)(static_cast<int>(work.top), static_cast<int>(work.bottom) - h));

    const bool zh = S::IsChinese();
    const wchar_t* title = (m_task == ocr::VisionOcrTask::LatexFormula)
        ? (zh ? L"LaTeX \u516C\u5F0F\u8BC6\u522B\u9884\u89C8" : L"LaTeX Formula Preview")
        : (zh ? L"\u8868\u683C\u8BC6\u522B\u9884\u89C8" : L"Table Recognition Preview");

    m_hwnd = CreateWindowExW(
        WS_EX_TOPMOST,
        ClassName,
        title,
        WS_OVERLAPPEDWINDOW,
        x, y, w, h,
        nullptr, nullptr, GetModuleHandleW(nullptr), this);
    if (m_hwnd) {
        ShowWindow(m_hwnd, SW_SHOWNORMAL);
        UpdateWindow(m_hwnd);
    }
}

TableLatexPreviewWindow::~TableLatexPreviewWindow() {
    if (m_previewHost) {
        m_previewHost->Destroy();
        m_previewHost.reset();
    }
    if (m_hwnd && IsWindow(m_hwnd)) {
        DestroyWindow(m_hwnd);
    }
}

void TableLatexPreviewWindow::CopyPrimary(int buttonIndex) {
    const bool zh = S::IsChinese();
    bool ok = false;
    if (m_task == ocr::VisionOcrTask::TableMarkdown) {
        if (buttonIndex == 1) {
            ok = CopyTableToClipboard(m_hwnd, m_result.tsv.empty() ? m_result.content : m_result.tsv, m_result.html);
        } else if (buttonIndex == 2) {
            ok = CopyTextToClipboard(m_hwnd, m_result.content);
        } else {
            ok = CopyTextToClipboard(m_hwnd, m_result.html.empty() ? m_result.content : m_result.html);
        }
    } else {
        if (buttonIndex == 1) {
            ok = CopyTextToClipboard(m_hwnd, m_inlineDollar);
        } else if (buttonIndex == 2) {
            ok = CopyTextToClipboard(m_hwnd, m_blockDollar);
        } else {
            ok = CopyTextToClipboard(m_hwnd, m_rawTex);
        }
    }
    if (m_statusLabel && ok) {
        SetWindowTextW(m_statusLabel, zh ? L"\u5DF2\u590D\u5236\u5230\u526A\u8D34\u677F" : L"Copied to clipboard");
    }
}

void TableLatexPreviewWindow::LayoutControls() {
    if (!m_hwnd) return;
    RECT rc = {};
    GetClientRect(m_hwnd, &rc);
    const int cw = rc.right - rc.left;
    const int ch = rc.bottom - rc.top;
    const UINT dpi = (std::max)(96u, GetDpiForWindow(m_hwnd));
    auto Spx = [dpi](int v) { return MulDiv(v, static_cast<int>(dpi), 96); };

    const int pad = Spx(10);
    const int barH = Spx(34);
    const int previewH = (std::max)(Spx(100), ch - barH - pad * 3);
    const RECT previewRc = { pad, pad, (std::max)(pad + 10, cw - pad), pad + previewH };

    if (m_previewHost) {
        m_previewHost->SetBounds(previewRc);
    }
    if (m_fallbackEdit) {
        MoveWindow(m_fallbackEdit, previewRc.left, previewRc.top,
            previewRc.right - previewRc.left, previewRc.bottom - previewRc.top, TRUE);
    }

    const int btnY = ch - barH - pad;
    const int btnW1 = Spx(122);
    const int btnW2 = Spx(116);
    const int btnW3 = Spx(104);
    const int closeW = Spx(76);
    const int gap = Spx(8);

    int x = pad;
    if (m_btn1) { MoveWindow(m_btn1, x, btnY, btnW1, barH, TRUE); x += btnW1 + gap; }
    if (m_btn2) { MoveWindow(m_btn2, x, btnY, btnW2, barH, TRUE); x += btnW2 + gap; }
    if (m_btn3) { MoveWindow(m_btn3, x, btnY, btnW3, barH, TRUE); x += btnW3 + gap; }

    const int closeX = (std::max)(x, cw - pad - closeW);
    if (m_btnClose) MoveWindow(m_btnClose, closeX, btnY, closeW, barH, TRUE);
    if (m_statusLabel && closeX > x + gap) {
        MoveWindow(m_statusLabel, x, btnY + Spx(7), closeX - x - gap, Spx(20), TRUE);
    }
}

LRESULT CALLBACK TableLatexPreviewWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    TableLatexPreviewWindow* pThis = nullptr;
    if (msg == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        pThis = reinterpret_cast<TableLatexPreviewWindow*>(cs->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(pThis));
        pThis->m_hwnd = hwnd;
    } else {
        pThis = reinterpret_cast<TableLatexPreviewWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (pThis) return pThis->MessageHandler(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT TableLatexPreviewWindow::MessageHandler(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CREATE: {
        const bool zh = S::IsChinese();
        HFONT guiFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));

        const wchar_t* l1 = (m_task == ocr::VisionOcrTask::TableMarkdown)
            ? (zh ? L"\u590D\u5236 Excel/TSV" : L"Copy TSV (Excel)")
            : (zh ? L"\u590D\u5236 $...$" : L"Copy $...$");
        const wchar_t* l2 = (m_task == ocr::VisionOcrTask::TableMarkdown)
            ? (zh ? L"\u590D\u5236 Markdown" : L"Copy Markdown")
            : (zh ? L"\u590D\u5236 $$...$$" : L"Copy $$...$$");
        const wchar_t* l3 = (m_task == ocr::VisionOcrTask::TableMarkdown)
            ? (zh ? L"\u590D\u5236 HTML" : L"Copy HTML")
            : (zh ? L"\u590D\u5236\u7EAF TeX" : L"Copy Raw TeX");

        m_btn1 = CreateWindowW(L"BUTTON", l1, WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON, 0, 0, 100, 30, hwnd, reinterpret_cast<HMENU>(kBtnCopy1), nullptr, nullptr);
        m_btn2 = CreateWindowW(L"BUTTON", l2, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 100, 30, hwnd, reinterpret_cast<HMENU>(kBtnCopy2), nullptr, nullptr);
        m_btn3 = CreateWindowW(L"BUTTON", l3, WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 100, 30, hwnd, reinterpret_cast<HMENU>(kBtnCopy3), nullptr, nullptr);
        m_btnClose = CreateWindowW(L"BUTTON", zh ? L"\u5173\u95ED" : L"Close", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON, 0, 0, 80, 30, hwnd, reinterpret_cast<HMENU>(kBtnClose), nullptr, nullptr);
        m_statusLabel = CreateWindowW(L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, 0, 0, 100, 20, hwnd, nullptr, nullptr, nullptr);

        m_fallbackEdit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT",
            m_previewMarkdown.c_str(),
            WS_CHILD | ES_MULTILINE | ES_READONLY | WS_VSCROLL | WS_HSCROLL,
            0, 0, 100, 100, hwnd, nullptr, nullptr, nullptr);

        for (HWND child : { m_btn1, m_btn2, m_btn3, m_btnClose, m_statusLabel, m_fallbackEdit }) {
            if (child && guiFont) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(guiFont), TRUE);
        }

        m_previewHost = std::make_unique<OcrMarkdownPreviewHost>();
        OcrMarkdownPreviewHost::Callbacks cb;
        cb.onReady = [this]() {
            if (!m_previewHost) return;
            m_previewHost->SetLanguage(S::IsChinese());
            m_previewHost->Show(true);
            if (m_fallbackEdit) ShowWindow(m_fallbackEdit, SW_HIDE);
            m_previewHost->RenderMarkdown(1, m_previewMarkdown, true);
        };
        cb.onUnavailable = [this](const std::wstring&) {
            if (m_fallbackEdit) ShowWindow(m_fallbackEdit, SW_SHOW);
        };
        cb.onOpenExternal = [](const std::wstring& url) {
            if (IsSafeHttpUrl(url)) {
                ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
        };

        RECT rc = {};
        GetClientRect(hwnd, &rc);
        if (!m_previewHost->Create(hwnd, rc, std::move(cb))) {
            m_previewHost.reset();
            if (m_fallbackEdit) ShowWindow(m_fallbackEdit, SW_SHOW);
        }
        LayoutControls();
        return 0;
    }

    case WM_SIZE:
        LayoutControls();
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case kBtnCopy1: CopyPrimary(1); return 0;
        case kBtnCopy2: CopyPrimary(2); return 0;
        case kBtnCopy3: CopyPrimary(3); return 0;
        case kBtnClose: DestroyWindow(hwnd); return 0;
        }
        break;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) {
            DestroyWindow(hwnd);
            return 0;
        }
        if ((GetKeyState(VK_CONTROL) & 0x8000) != 0 && (wParam == 'C' || wParam == 'c')) {
            CopyPrimary(1);
            return 0;
        }
        break;

    case WM_NCDESTROY:
        if (m_previewHost) {
            m_previewHost->Destroy();
            m_previewHost.reset();
        }
        m_hwnd = nullptr;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
