#pragma once
#include <windows.h>

// I18N: 语言变更广播。
//
// `S::SetLanguage()` 只更新运行时状态；实际发生语言变化的一方负责调用本函数，
// 由接收方各自刷新文案。主窗口是 `HWND_MESSAGE` 消息窗口，`EnumThreadWindows`
// 枚举不到它，因此必须单独登记目标并显式投递，不能只依赖线程窗口枚举。
namespace app {

// 由 composition root 在创建主窗口后登记；传 nullptr 取消登记。
void SetLanguageBroadcastTarget(HWND mainWindow);

// 必须在主 UI 线程调用：向已登记主窗口与同线程可见顶层窗口投递
// `WM_APP_LANGUAGE_CHANGED`。不使用 HWND_BROADCAST。
void BroadcastLanguageChanged();

}  // namespace app
