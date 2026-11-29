#define WIN32_LEAN_AND_MEAN
#include "core/Language.h"

#include <mutex>
#include <string>
#include <vector>
#include <windows.h>

namespace {

static const wchar_t* kWatermarkContentDialogClass = L"ZenCrop.WatermarkContentDialog";
static std::once_flag s_watermarkContentDialogClassReg;

struct WatermarkContentDialogState {
    std::wstring text;
    bool accepted = false;
    int dpi = 96;
    HWND edit = nullptr;
    HWND combo = nullptr;
    HFONT font = nullptr;
};

int WatermarkDialogScale(int value, int dpi) {
    return MulDiv(value, dpi, 96);
}

void WatermarkDialogSetFont(HWND hwnd, HFONT font) {
    if (hwnd && font) {
        SendMessageW(hwnd, WM_SETFONT, (WPARAM)font, TRUE);
    }
}

LRESULT CALLBACK WatermarkContentDialogProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    constexpr int kEditId = 4301;
    constexpr int kComboId = 4302;

    auto* state = (WatermarkContentDialogState*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    switch (msg) {
    case WM_NCCREATE: {
        auto* cs = (CREATESTRUCTW*)lParam;
        state = (WatermarkContentDialogState*)cs->lpCreateParams;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)state);
        return TRUE;
    }
    case WM_CREATE: {
        if (!state) return -1;
        RECT client = {};
        GetClientRect(hwnd, &client);
        int s = state->dpi;
        int margin = WatermarkDialogScale(16, s);
        int editH = WatermarkDialogScale(116, s);
        int rowY = margin + editH + WatermarkDialogScale(18, s);
        int buttonW = WatermarkDialogScale(92, s);
        int buttonH = WatermarkDialogScale(32, s);
        int comboW = WatermarkDialogScale(132, s);
        int labelW = WatermarkDialogScale(48, s);

        state->font = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
        state->edit = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", state->text.c_str(),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WS_VSCROLL |
            ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN,
            margin, margin, client.right - client.left - margin * 2, editH,
            hwnd, (HMENU)(INT_PTR)kEditId, GetModuleHandleW(nullptr), nullptr);
        SendMessageW(state->edit, EM_SETLIMITTEXT, 4096, 0);
        WatermarkDialogSetFont(state->edit, state->font);

        const bool zh = S::IsChinese();
        HWND label = CreateWindowExW(0, L"STATIC", zh ? L"\u65F6\u95F4\uFF1A" : L"Time:",
            WS_CHILD | WS_VISIBLE,
            margin, rowY + WatermarkDialogScale(6, s), labelW, buttonH,
            hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
        WatermarkDialogSetFont(label, state->font);

        state->combo = CreateWindowExW(0, L"COMBOBOX", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST,
            margin + labelW + WatermarkDialogScale(8, s), rowY,
            comboW, WatermarkDialogScale(160, s),
            hwnd, (HMENU)(INT_PTR)kComboId, GetModuleHandleW(nullptr), nullptr);
        WatermarkDialogSetFont(state->combo, state->font);
        SendMessageW(state->combo, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u63D2\u5165\u65F6\u95F4" : L"Insert time"));
        SendMessageW(state->combo, CB_ADDSTRING, 0, (LPARAM)L"ISO 24h");
        SendMessageW(state->combo, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u65E5\u671F" : L"Date"));
        SendMessageW(state->combo, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u65F6\u95F4" : L"Time"));
        SendMessageW(state->combo, CB_SETCURSEL, 0, 0);

        int cancelX = client.right - margin - buttonW;
        int applyX = cancelX - WatermarkDialogScale(10, s) - buttonW;
        HWND apply = CreateWindowExW(0, L"BUTTON", zh ? L"\u5E94\u7528" : L"Apply",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
            applyX, rowY, buttonW, buttonH,
            hwnd, (HMENU)(INT_PTR)IDOK, GetModuleHandleW(nullptr), nullptr);
        HWND cancel = CreateWindowExW(0, L"BUTTON", zh ? L"\u53D6\u6D88" : L"Cancel",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP,
            cancelX, rowY, buttonW, buttonH,
            hwnd, (HMENU)(INT_PTR)IDCANCEL, GetModuleHandleW(nullptr), nullptr);
        WatermarkDialogSetFont(apply, state->font);
        WatermarkDialogSetFont(cancel, state->font);

        SetFocus(state->edit);
        SendMessageW(state->edit, EM_SETSEL, 0, -1);
        return 0;
    }
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        int notify = HIWORD(wParam);
        if (id == IDOK) {
            int len = GetWindowTextLengthW(state ? state->edit : nullptr);
            std::vector<wchar_t> buffer((size_t)len + 1);
            if (state && state->edit) {
                GetWindowTextW(state->edit, buffer.data(), (int)buffer.size());
                state->text.assign(buffer.data());
                state->accepted = true;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == IDCANCEL) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == kComboId && notify == CBN_SELCHANGE && state && state->combo && state->edit) {
            int sel = (int)SendMessageW(state->combo, CB_GETCURSEL, 0, 0);
            const wchar_t* token = nullptr;
            if (sel == 1) token = L"$yyyy-$MM-$dd $HH:$mm";
            else if (sel == 2) token = L"$yyyy-$MM-$dd";
            else if (sel == 3) token = L"$HH:$mm:$ss";
            if (token) {
                SendMessageW(state->edit, EM_REPLACESEL, TRUE, (LPARAM)token);
                SendMessageW(state->combo, CB_SETCURSEL, 0, 0);
                SetFocus(state->edit);
            }
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

bool ShowWatermarkContentDialog(HWND owner, POINT anchor, std::wstring& text) {
    std::call_once(s_watermarkContentDialogClassReg, []() {
        WNDCLASSEXW wcex = { sizeof(wcex) };
        wcex.style = CS_HREDRAW | CS_VREDRAW;
        wcex.hInstance = GetModuleHandleW(nullptr);
        wcex.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wcex.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
        wcex.lpszClassName = kWatermarkContentDialogClass;
        wcex.lpfnWndProc = WatermarkContentDialogProc;
        RegisterClassExW(&wcex);
    });

    WatermarkContentDialogState state;
    state.text = text;
    state.dpi = owner ? (int)GetDpiForWindow(owner) : 96;
    int w = WatermarkDialogScale(520, state.dpi);
    int h = WatermarkDialogScale(226, state.dpi);

    HMONITOR monitor = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfoW(monitor, &mi);
    int x = anchor.x - WatermarkDialogScale(80, state.dpi);
    int y = anchor.y + WatermarkDialogScale(24, state.dpi);
    if (x + w > mi.rcWork.right) x = mi.rcWork.right - w;
    if (x < mi.rcWork.left) x = mi.rcWork.left;
    if (y + h > mi.rcWork.bottom) y = anchor.y - h - WatermarkDialogScale(24, state.dpi);
    if (y < mi.rcWork.top) y = mi.rcWork.top;

    HWND dialog = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
        kWatermarkContentDialogClass, L"Input watermark",
        WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, w, h,
        owner, nullptr, GetModuleHandleW(nullptr), &state);
    if (!dialog) return false;

    if (owner) EnableWindow(owner, FALSE);
    ShowWindow(dialog, SW_SHOW);
    UpdateWindow(dialog);

    MSG msg;
    while (IsWindow(dialog) && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (!IsDialogMessageW(dialog, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner && IsWindow(owner)) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    if (state.accepted) {
        text = state.text;
    }
    return state.accepted;
}
