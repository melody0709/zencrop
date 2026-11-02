#pragma once
#include <windows.h>
#include <string_view>
#include "core/Language.h"

namespace S {

const wchar_t* AppName();
const wchar_t* TrayTip();
const wchar_t* AlreadyRunning();

const wchar_t* MenuShowTitlebar();
const wchar_t* MenuSettings();
const wchar_t* MenuOpenRelease();
const wchar_t* MenuExit();

const wchar_t* SettingsTitle();
const wchar_t* GeneralCaption();
const wchar_t* ZenCropCaption();
const wchar_t* AotCaption();

const wchar_t* LanguageLabel();
const wchar_t* LangAuto();
const wchar_t* LangEnglish();
const wchar_t* LangChinese();
const wchar_t* StartWithWindows();
const wchar_t* StartupRegistrationErrorTitle();
const wchar_t* StartupRegistrationErrorMessage();
const wchar_t* CompanionLabel();
const wchar_t* CompanionOpenFolder();
const wchar_t* CompanionRegister();
const wchar_t* CompanionRegistrationSucceeded();
const wchar_t* CompanionHint();
const wchar_t* CompanionStatusFormat();
const wchar_t* CompanionHostStateNotRegistered();
const wchar_t* CompanionHostStateReady();
const wchar_t* CompanionHostStatePathMismatch();
const wchar_t* CompanionHostStateTargetMissing();
const wchar_t* CompanionPairingFormat();
const wchar_t* CompanionStateNotPaired();
const wchar_t* CompanionStatePaired();
const wchar_t* CompanionStateConnected();
const wchar_t* CompanionUnpair();
const wchar_t* CompanionUnpairSucceeded();
const wchar_t* CompanionUnpairUnavailable();

const wchar_t* ColorLabel();
const wchar_t* ChooseButton();
const wchar_t* ThicknessLabel();
const wchar_t* CropOnTop();
const wchar_t* ReparentLabel();
const wchar_t* ThumbnailLabel();
const wchar_t* ViewportLabel();
const wchar_t* CloseAllLabel();
const wchar_t* HotkeyLabel();

const wchar_t* AotShowBorder();
const wchar_t* AotCustomColor();
const wchar_t* OpacityLabel();
const wchar_t* AotRounded();
const wchar_t* InsetLabel();

const wchar_t* HotkeyNone();
const wchar_t* HotkeyPrompt();
const wchar_t* KeySpace();
const wchar_t* KeyEnter();
const wchar_t* KeyBackspace();
const wchar_t* KeyPageUp();
const wchar_t* KeyPageDown();
const wchar_t* KeyLeft();
const wchar_t* KeyUp();
const wchar_t* KeyRight();
const wchar_t* KeyDown();

const wchar_t* HotkeyConflictMsg();
const wchar_t* HotkeyConflictTitle();

const wchar_t* CropLabelFormat();
const wchar_t* OverlayHoverHint();
const wchar_t* OverlayBrowserFallbackHint();
const wchar_t* OverlayAdjustHint();
const wchar_t* OverlayOcrAdjustHint();

const wchar_t* ThumbnailTitle();

// I18N: 翻译语言与 OCR 路由的显示名（值 token 保持英文，显示文本随语言）。
// 设置页、翻译结果窗口与 Provider 页共用同一份定义，避免多份文案漂移。
const wchar_t* LanguageName(std::wstring_view id);
const wchar_t* TargetLanguageName(std::wstring_view id);
const wchar_t* OcrRouteName(std::wstring_view id);

}
