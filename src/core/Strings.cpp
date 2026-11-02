#include "Strings.h"
#include "Settings.h"
#include <atomic>
#include <windows.h>

// 语言标志会被工作线程（如模型下载）读取，而 UI 线程会在运行时写入；
// 必须是原子量，否则构成 C++ 数据竞争。
static std::atomic<bool> g_chinese{ false };

static bool DetectChineseSystem() {
    LANGID langId = GetUserDefaultUILanguage();
    WORD priLang = (langId & 0xFF);
    return (priLang == LANG_CHINESE);
}

namespace S {

void InitLanguage() {
    GeneralSettings gs = LoadGeneralSettings();
    switch (gs.language.value) {
    case AppLanguage::English:
        g_chinese = false;
        break;
    case AppLanguage::Chinese:
        g_chinese = true;
        break;
    default:
        g_chinese = DetectChineseSystem();
        break;
    }
}

void SetLanguage(bool chinese) {
    g_chinese = chinese;
}

bool IsChinese() {
    return g_chinese;
}

bool IsSystemChinese() {
    return DetectChineseSystem();
}

const wchar_t* AppName() { return L"ZenCrop"; }
const wchar_t* TrayTip() { return g_chinese ? L"ZenCrop（右键退出）" : L"ZenCrop (Right click to exit)"; }
const wchar_t* AlreadyRunning() { return g_chinese ? L"ZenCrop 已在运行。" : L"ZenCrop is already running."; }

const wchar_t* MenuShowTitlebar() { return g_chinese ? L"显示标题栏" : L"Show Titlebar"; }
const wchar_t* MenuSettings() { return g_chinese ? L"设置" : L"Settings"; }
const wchar_t* MenuOpenRelease() { return g_chinese ? L"打开发布页" : L"Open Release Page"; }
const wchar_t* MenuExit() { return g_chinese ? L"退出 ZenCrop" : L"Exit ZenCrop"; }

const wchar_t* SettingsTitle() { return g_chinese ? L"设置" : L"Settings"; }
const wchar_t* GeneralCaption() { return g_chinese ? L"常规" : L"General"; }
const wchar_t* ZenCropCaption() { return L"ZenCrop"; }
const wchar_t* AotCaption() { return g_chinese ? L"置顶" : L"Always On Top"; }

const wchar_t* LanguageLabel() { return g_chinese ? L"语言：" : L"Language:"; }
const wchar_t* LangAuto() { return g_chinese ? L"自动（跟随系统）" : L"Auto (Follow System)"; }
const wchar_t* LangEnglish() { return L"English"; }
const wchar_t* LangChinese() { return L"\x4E2D\x6587"; }
const wchar_t* StartWithWindows() { return g_chinese ? L"\u767b\u5f55 Windows \u65f6\u542f\u52a8 ZenCrop" : L"Start ZenCrop when I sign in"; }
const wchar_t* StartupRegistrationErrorTitle() { return g_chinese ? L"ZenCrop - \u5f00\u673a\u81ea\u542f" : L"ZenCrop - Startup"; }
const wchar_t* StartupRegistrationErrorMessage() { return g_chinese ? L"\u65e0\u6cd5\u66f4\u65b0\u5f00\u673a\u81ea\u542f\u8bbe\u7f6e\u3002\u9519\u8bef\u4ee3\u7801\uff1a" : L"Windows could not update the startup setting. Error code: "; }
const wchar_t* CompanionLabel() { return g_chinese ? L"浏览器选框扩展：" : L"Browser Companion:"; }
const wchar_t* CompanionOpenFolder() { return g_chinese ? L"打开扩展目录..." : L"Open Extension Folder..."; }
const wchar_t* CompanionRegister() { return g_chinese ? L"一键注册" : L"Register Bridge"; }
const wchar_t* CompanionRegistrationSucceeded() {
    return g_chinese
        ? L"已为当前用户注册 Chrome / Edge 桥接。\n请在浏览器中重新加载扩展，或点击扩展图标重新连接。\n移动程序目录后，请再次注册。"
        : L"Chrome/Edge bridge registered for the current user.\nReload the browser extension or click its icon to reconnect.\nRegister again after moving the program directory.";
}
const wchar_t* CompanionHint() {
    return g_chinese
        ? L"用于 Chrome / Edge 元素吸附（未加载时选择整窗）。"
        : L"Enables Chrome/Edge element snapping (full-window fallback).";
}
// "{}" = Chrome state, "{}" = Edge state. Both hosts are reported separately.
const wchar_t* CompanionStatusFormat() {
    return g_chinese ? L"桥接：Chrome {} · Edge {}" : L"Bridge: Chrome {} / Edge {}";
}
const wchar_t* CompanionHostStateNotRegistered() { return g_chinese ? L"未注册" : L"not registered"; }
const wchar_t* CompanionHostStateReady() { return g_chinese ? L"已注册" : L"registered"; }
const wchar_t* CompanionHostStatePathMismatch() { return g_chinese ? L"其他路径" : L"other path"; }
const wchar_t* CompanionHostStateTargetMissing() { return g_chinese ? L"清单缺失" : L"manifest missing"; }
// "{}" = Chrome pairing state, "{}" = Edge pairing state. Registration, pairing and a
// live authenticated connection are three different facts and are never merged.
const wchar_t* CompanionPairingFormat() {
    return g_chinese ? L"配对：Chrome {} · Edge {}" : L"Pairing: Chrome {} / Edge {}";
}
const wchar_t* CompanionStateNotPaired() { return g_chinese ? L"未配对" : L"not paired"; }
const wchar_t* CompanionStatePaired() { return g_chinese ? L"已配对，未连接" : L"paired, offline"; }
const wchar_t* CompanionStateConnected() { return g_chinese ? L"已连接" : L"connected"; }
const wchar_t* CompanionUnpair() { return g_chinese ? L"取消全部配对" : L"Unpair all"; }
const wchar_t* CompanionUnpairSucceeded() {
    return g_chinese
        ? L"已撤销全部浏览器配对并断开直连。\n请在每个浏览器配置的扩展页面重新配对。\n此操作不影响旧版浏览器桥接。"
        : L"All browser pairings were revoked and direct connections were closed.\nPair each browser profile again from its extension page.\nLegacy browser bridge registrations are untouched.";
}
const wchar_t* CompanionUnpairUnavailable() { return g_chinese ? L"撤销失败" : L"Revocation failed"; }

const wchar_t* ColorLabel() { return g_chinese ? L"颜色：" : L"Color:"; }
const wchar_t* ChooseButton() { return g_chinese ? L"选择..." : L"Choose..."; }
const wchar_t* ThicknessLabel() { return g_chinese ? L"粗细 (px)：" : L"Thickness (px):"; }
const wchar_t* CropOnTop() { return g_chinese ? L"裁剪窗口置顶" : L"Enable crop on top"; }
const wchar_t* ReparentLabel() { return g_chinese ? L"Reparent：" : L"Reparent:"; }
const wchar_t* ThumbnailLabel() { return g_chinese ? L"Thumbnail：" : L"Thumbnail:"; }
const wchar_t* ViewportLabel() { return g_chinese ? L"Viewport：" : L"Viewport:"; }
const wchar_t* CloseAllLabel() { return g_chinese ? L"全部关闭：" : L"Close All:"; }
const wchar_t* HotkeyLabel() { return g_chinese ? L"快捷键：" : L"Hotkey:"; }

const wchar_t* AotShowBorder() { return g_chinese ? L"在置顶窗口周围显示边框" : L"Show a border around the pinned window"; }
const wchar_t* AotCustomColor() { return g_chinese ? L"自定义颜色" : L"Custom color"; }
const wchar_t* OpacityLabel() { return g_chinese ? L"不透明度 (%)：" : L"Opacity (%):"; }
const wchar_t* AotRounded() { return g_chinese ? L"启用圆角" : L"Enable rounded corners"; }
const wchar_t* InsetLabel() { return g_chinese ? L"内收 (px)：" : L"Inset (px):"; }

const wchar_t* HotkeyNone() { return g_chinese ? L"(无)" : L"(None)"; }
const wchar_t* HotkeyPrompt() { return g_chinese ? L"请按下快捷键..." : L"Press shortcut..."; }
const wchar_t* KeySpace() { return g_chinese ? L"空格" : L"Space"; }
const wchar_t* KeyEnter() { return g_chinese ? L"回车" : L"Enter"; }
const wchar_t* KeyBackspace() { return g_chinese ? L"退格" : L"Backspace"; }
const wchar_t* KeyPageUp() { return g_chinese ? L"上页" : L"Page Up"; }
const wchar_t* KeyPageDown() { return g_chinese ? L"下页" : L"Page Down"; }
const wchar_t* KeyLeft() { return g_chinese ? L"左" : L"Left"; }
const wchar_t* KeyUp() { return g_chinese ? L"上" : L"Up"; }
const wchar_t* KeyRight() { return g_chinese ? L"右" : L"Right"; }
const wchar_t* KeyDown() { return g_chinese ? L"下" : L"Down"; }

const wchar_t* HotkeyConflictMsg() { return g_chinese ? L"检测到重复快捷键！部分快捷键可能无法正常工作。" : L"Duplicate hotkeys detected! Some shortcuts may not work correctly."; }
const wchar_t* HotkeyConflictTitle() { return g_chinese ? L"ZenCrop - 快捷键冲突" : L"ZenCrop - Hotkey Conflict"; }

const wchar_t* CropLabelFormat() { return g_chinese ? L"%d, %d \x00B7 %d x %d 像素" : L"%d, %d \x00B7 %d x %d px"; }
const wchar_t* OverlayHoverHint() { return g_chinese ? L"点击选择窗口 \x00B7 拖拽选择区域 \x00B7 ESC 取消" : L"Click to select \x00B7 Drag to select area \x00B7 ESC to cancel"; }
const wchar_t* OverlayBrowserFallbackHint() { return g_chinese ? L"网页选框不可用：点击选择窗口，或拖拽框选 · ESC 取消" : L"Webpage selection unavailable: click for window, or drag an area · ESC to cancel"; }
const wchar_t* OverlayAdjustHint() { return g_chinese ? L"双击或按 Enter 确认 \x00B7 ESC 取消 \x00B7 方向键微调 \x00B7 滚轮缩放" : L"Double-click or Enter to confirm \x00B7 ESC to cancel \x00B7 Arrow keys adjust \x00B7 Wheel resizes"; }
const wchar_t* OverlayOcrAdjustHint() { return g_chinese ? L"双击/Enter 确认 \x00B7 Shift+C 复制结果 \x00B7 ESC 取消 \x00B7 方向键微调 \x00B7 滚轮缩放" : L"Double-click/Enter to confirm \x00B7 Shift+C copy result \x00B7 ESC to cancel \x00B7 Arrow keys adjust \x00B7 Wheel resizes"; }

const wchar_t* ThumbnailTitle() { return g_chinese ? L"缩略图" : L"Thumbnail"; }

const wchar_t* LanguageName(std::wstring_view id) {
    if (id == L"zh-Hans") return g_chinese ? L"简体中文" : L"Chinese (Simplified)";
    if (id == L"en") return g_chinese ? L"英语" : L"English";
    if (id == L"zh-Hant") return g_chinese ? L"繁体中文" : L"Chinese (Traditional)";
    if (id == L"ja") return g_chinese ? L"日语" : L"Japanese";
    if (id == L"ko") return g_chinese ? L"韩语" : L"Korean";
    return g_chinese ? L"自动" : L"Auto";
}

const wchar_t* TargetLanguageName(std::wstring_view id) {
    if (id == L"zh-Hans") return g_chinese ? L"简体中文" : L"Simplified Chinese";
    if (id == L"en") return g_chinese ? L"英语" : L"English";
    if (id == L"zh-Hant") return g_chinese ? L"繁体中文" : L"Traditional Chinese";
    if (id == L"ja") return g_chinese ? L"日语" : L"Japanese";
    if (id == L"ko") return g_chinese ? L"韩语" : L"Korean";
    return g_chinese ? L"自动（中英互译）" : L"Auto: Chinese <-> English";
}

const wchar_t* OcrRouteName(std::wstring_view id) {
    if (id == L"local") return g_chinese ? L"本地（Windows OCR）" : L"Local (Windows OCR)";
    if (id == L"paddle_local") return g_chinese ? L"本地 PaddleOCR" : L"Local PaddleOCR";
    if (id == L"paddle_local_doc") return g_chinese ? L"本地 PaddleOCR（文档解析）" : L"Local PaddleOCR (Document)";
    if (id == L"ppocrv6_onnx") return g_chinese ? L"PP-OCRv6 本地" : L"PP-OCRv6 Local";
    if (id == L"paddle_cloud") return g_chinese ? L"PaddleOCR 云端" : L"Cloud PaddleOCR";
    return g_chinese ? L"当前 OCR 设置" : L"Current OCR settings";
}

}
