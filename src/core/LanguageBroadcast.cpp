#include "core/LanguageBroadcast.h"

#include "core/AppMessages.h"

namespace {

HWND g_languageBroadcastTarget = nullptr;

BOOL CALLBACK PostLanguageChangedToWindow(HWND hwnd, LPARAM) {
    if (!IsWindow(hwnd)) return TRUE;
    PostMessageW(hwnd, WM_APP_LANGUAGE_CHANGED, 0, 0);
    return TRUE;
}

}  // namespace

namespace app {

void SetLanguageBroadcastTarget(HWND mainWindow) {
    g_languageBroadcastTarget = mainWindow;
}

void BroadcastLanguageChanged() {
    // 主窗口以 HWND_MESSAGE 创建，不属于 EnumThreadWindows 的枚举结果，
    // 必须显式投递，否则托盘 tooltip 等主窗口职责永远收不到通知。
    if (g_languageBroadcastTarget && IsWindow(g_languageBroadcastTarget)) {
        PostMessageW(g_languageBroadcastTarget, WM_APP_LANGUAGE_CHANGED, 0, 0);
    }
    EnumThreadWindows(GetCurrentThreadId(), PostLanguageChangedToWindow, 0);
}

}  // namespace app
