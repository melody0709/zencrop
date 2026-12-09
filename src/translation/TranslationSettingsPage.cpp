#include "TranslationSettingsPage.h"

#include "TranslationProviderCatalog.h"
#include "TranslationProviderSettingsPage.h"
#include "TranslationPromptSettingsPage.h"
#include "TranslationPromptComposer.h"
#include "TranslationCredentialStore.h"
#include "TranslationTypes.h"

#include "core/Settings.h"
#include "core/SettingsHotkeyDraft.h"
#include "core/HotkeyEdit.h"
#include "core/AppMessages.h"
#include "core/SettingsPageInit.h"
#include "core/Strings.h"
#include "core/Utils.h"

#include <commctrl.h>

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

namespace translation {
namespace {

struct PageState {
    // Main-page controls are a draft until the host applies them. Management dialogs may
    // update provider/prompt collections in shared settings, but must not
    // overwrite the other unsaved controls in this draft.
    TranslationSettings draft;
    std::wstring managedProviderBaseline;
    std::wstring managedPromptBaseline;
    SettingsHotkeyDraft* hotkeyDraft = nullptr;
    std::vector<std::wstring*> sourceIds;
    std::vector<std::wstring*> targetIds;
    std::vector<std::wstring*> ocrRouteIds;
    std::vector<std::wstring*> providerIds;
    std::vector<std::wstring*> promptIds;
};

std::wstring ReadControl(HWND page, int id) {
    const HWND control = GetDlgItem(page, id);
    if (!control) return {};
    const int length = GetWindowTextLengthW(control);
    if (length <= 0) return {};
    std::wstring value(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(control, value.data(), length + 1);
    if (copied <= 0) return {};
    value.resize(static_cast<size_t>(copied));
    return value;
}

int ReadIntegerClamped(HWND page, int id, int fallback, int minValue, int maxValue) {
    BOOL translated = FALSE;
    int value = static_cast<int>(GetDlgItemInt(page, id, &translated, FALSE));
    if (!translated) value = fallback;
    return (std::clamp)(value, minValue, maxValue);
}

void FreeValues(std::vector<std::wstring*>& values) {
    for (auto* value : values) delete value;
    values.clear();
}

void AddValue(HWND combo, const std::wstring& text,
              const std::wstring& value, std::vector<std::wstring*>& owned) {
    const int index = static_cast<int>(SendMessageW(
        combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str())));
    auto* stored = new std::wstring(value);
    SendMessageW(combo, CB_SETITEMDATA, index, reinterpret_cast<LPARAM>(stored));
    owned.push_back(stored);
}

std::wstring ComboValue(HWND combo) {
    if (!combo) return {};
    const LRESULT index = SendMessageW(combo, CB_GETCURSEL, 0, 0);
    if (index == CB_ERR) return {};
    auto* value = reinterpret_cast<std::wstring*>(
        SendMessageW(combo, CB_GETITEMDATA, index, 0));
    return value ? *value : std::wstring();
}

void SelectComboValue(HWND combo, const std::wstring& value) {
    const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
    for (LRESULT index = 0; index < count; ++index) {
        auto* item = reinterpret_cast<std::wstring*>(
            SendMessageW(combo, CB_GETITEMDATA, index, 0));
        if (item && *item == value) {
            SendMessageW(combo, CB_SETCURSEL, index, 0);
            return;
        }
    }
    if (count > 0) SendMessageW(combo, CB_SETCURSEL, 0, 0);
}

void SetText(HWND page, int id, const std::wstring& text) {
    if (GetDlgItem(page, id)) SetDlgItemTextW(page, id, text.c_str());
}

void UpdateDataRoute(HWND page, const TranslationSettings& settings) {
    const auto* profile = FindActiveTranslationProvider(settings);
    const bool usesPromptProfile = profile &&
        GetCapabilities(*profile).usesPromptProfile;
    SetText(page, IDC_TRANSLATE_MODEL_LABEL,
        S::IsChinese() ? L"\u63d0\u793a\u8bcd\uff1a" : L"Prompt:");
    for (const int id : {IDC_TRANSLATE_MODEL_LABEL, IDC_TRANSLATE_PROMPT,
                         IDC_TRANSLATE_PROMPT_MANAGE}) {
        EnableWindow(GetDlgItem(page, id), usesPromptProfile);
    }

}

TranslationSettings ReadPage(HWND page, PageState& state) {
    // Provider management is a nested editor with its own Apply/Cancel
    // lifecycle. The outer Translate page must never carry an older copy of
    // providerProfiles back into that editor when the user clicks Manage
    // again. Keep this page's unsaved language/display draft, but always use
    // the latest shared provider/prompt collections.
    TranslationSettings settings = state.draft;
    const TranslationSettings& shared = GetSharedSettings().translation;
    settings.providerProfiles = shared.providerProfiles;
    settings.customPromptProfiles = shared.customPromptProfiles;
    settings.schemaVersion = shared.schemaVersion;
    settings.schemaSupported = shared.schemaSupported;
    // The window owns this flag (Settings.cpp patches it in the translation
    // section). It used to be copied from shared settings and never written, so
    // a section that arrived with enabled=false -- a newer schema build, or a
    // hand edit -- left the coordinator asking the user to "enable screenshot
    // translation in settings" while the settings window had no such switch.
    settings.enabled = IsDlgButtonChecked(
        page, IDC_TRANSLATE_ENABLED) == BST_CHECKED;
    settings.selectionCopyFallbackEnabled = IsDlgButtonChecked(
        page, IDC_TRANSLATE_SELECTION_COPY_FALLBACK) == BST_CHECKED;
    UpdateSelectionCopyFallbackDraft(
        state.hotkeyDraft, settings.selectionCopyFallbackEnabled);
    const auto keepIfSelected = [](const std::wstring& selected,
                                   const std::wstring& fallback) {
        return selected.empty() ? fallback : selected;
    };
    settings.ocrRoute = NormalizeOcrRoute(keepIfSelected(
        ComboValue(GetDlgItem(page, IDC_TRANSLATE_OCR_ROUTE)), settings.ocrRoute));
    settings.sourceLanguage = NormalizeLanguageCode(keepIfSelected(
        ComboValue(GetDlgItem(page, IDC_TRANSLATE_SOURCE)), settings.sourceLanguage), true);
    settings.targetLanguage = NormalizeLanguageCode(keepIfSelected(
        ComboValue(GetDlgItem(page, IDC_TRANSLATE_TARGET)), settings.targetLanguage), false);
    settings.activeProviderId = keepIfSelected(
        ComboValue(GetDlgItem(page, IDC_TRANSLATE_PROVIDER)), settings.activeProviderId);
    settings.activePromptId = keepIfSelected(
        ComboValue(GetDlgItem(page, IDC_TRANSLATE_PROMPT)), settings.activePromptId);
    settings.showSourceText =
        IsDlgButtonChecked(page, IDC_TRANSLATE_SHOW_SOURCE) == BST_CHECKED;
    settings.preserveParagraphs =
        IsDlgButtonChecked(page, IDC_TRANSLATE_PARAGRAPHS) == BST_CHECKED;
    settings.resultOnTop =
        IsDlgButtonChecked(page, IDC_TRANSLATE_ON_TOP) == BST_CHECKED;
    settings.showWindowBorder =
        IsDlgButtonChecked(page, IDC_TRANSLATE_WINDOW_BORDER) == BST_CHECKED;
    settings.streamingEnabled =
        IsDlgButtonChecked(page, IDC_TRANSLATE_STREAMING) == BST_CHECKED;
    settings.showNamingChips =
        IsDlgButtonChecked(page, IDC_TRANSLATE_NAMING_CHIPS) == BST_CHECKED;
    settings.minimalOverlayMode =
        IsDlgButtonChecked(page, IDC_TRANSLATE_MINIMAL_OVERLAY) == BST_CHECKED;
    settings.minimalOverlayAutoHideOnBlur =
        IsDlgButtonChecked(page, IDC_TRANSLATE_MINIMAL_AUTOHIDE) == BST_CHECKED;
    settings.preprocessFlattenNewlines =
        IsDlgButtonChecked(page, IDC_TRANSLATE_PREPROCESS_NEWLINES) == BST_CHECKED;
    settings.preprocessSplitIdentifiers =
        IsDlgButtonChecked(page, IDC_TRANSLATE_PREPROCESS_IDENTIFIERS) == BST_CHECKED;
    settings.preprocessStripCodeComments =
        IsDlgButtonChecked(page, IDC_TRANSLATE_PREPROCESS_COMMENTS) == BST_CHECKED;
    settings.preprocessStripMarkdown =
        IsDlgButtonChecked(page, IDC_TRANSLATE_PREPROCESS_MARKDOWN) == BST_CHECKED;
    settings.offlineDictionaryQuickLookup =
        IsDlgButtonChecked(page, IDC_TRANSLATE_OFFLINE_DICT_QUICK) == BST_CHECKED;
    settings.sourceFontSize = ReadIntegerClamped(page,
        IDC_TRANSLATE_SOURCE_FONT_SIZE, settings.sourceFontSize,
        kTranslationSourceFontSizeMin, kTranslationSourceFontSizeMax);
    state.draft = settings;
    return settings;
}

bool ValidatePage(HWND page, const TranslationSettings& settings) {
    if (!settings.schemaSupported) {
        MessageBoxW(page,
            S::IsChinese() ? L"当前版本无法修改较新架构的翻译设置。" :
                L"This version cannot modify a newer translation settings schema.",
            S::IsChinese() ? L"设置" : L"Settings",
            MB_OK | MB_ICONWARNING);
        return false;
    }
    const auto* profile = FindActiveTranslationProvider(settings);
    std::wstring providerError;
    // A disabled feature must remain disable-able even if an old Provider
    // profile is incomplete or has since been disabled. The coordinator will
    // perform the strict active-provider check when the feature is started.
    if (!settings.enabled) return true;
    if (!profile || !profile->enabled ||
        !IsSupportedProviderProfile(*profile, &providerError)) {
        const std::wstring message =
            std::wstring(S::IsChinese() ? L"当前 Provider 配置无效：" :
                L"Active provider is invalid: ") +
            (providerError.empty()
                ? (S::IsChinese() ? L"请选择其他 Provider。" : L"select another provider.")
                : providerError);
        MessageBoxW(page, message.c_str(),
            S::IsChinese() ? L"设置" : L"Settings",
            MB_OK | MB_ICONWARNING);
        return false;
    }
    if (settings.enabled &&
        TranslationAuthUsesCredential(profile->authMode) &&
        !TranslationCredentialStore::HasKeyAtTarget(profile->credentialRef)) {
        MessageBoxW(page,
            S::IsChinese() ? L"请先在 LLM Providers 页面配置当前 Provider 的 API Key。" :
                L"Configure the active provider API key in LLM Providers first.",
            S::IsChinese() ? L"设置" : L"Settings",
            MB_OK | MB_ICONWARNING);
        return false;
    }
    if (settings.sourceLanguage != L"auto" &&
        settings.targetLanguage != L"auto" &&
        settings.sourceLanguage == settings.targetLanguage) {
        MessageBoxW(page,
            S::IsChinese() ? L"源语言和目标语言不能相同。" :
                L"Source and target languages must be different.",
            S::IsChinese() ? L"设置" : L"Settings",
            MB_OK | MB_ICONWARNING);
        return false;
    }
    return true;
}

void InitializePage(HWND page, PageState& state, const TranslationSettings* pending) {
    // 页面重建（语言切换）必须回到外层草稿；读磁盘会丢弃用户未 Apply 的修改。
    // 但管理窗基线必须代表“已持久化”的值：它用于判断管理窗是否改过选择，
    // 若拿未提交草稿当基线，关闭管理窗时会把用户的 B 误判成管理窗改动并回滚到 A。
    const TranslationSettings persisted = GetSharedSettings().translation;
    state.draft = pending ? *pending : persisted;
    state.managedProviderBaseline = persisted.activeProviderId;
    state.managedPromptBaseline = persisted.activePromptId;
    if (state.hotkeyDraft) {
        state.draft.selectionCopyFallbackEnabled =
            state.hotkeyDraft->selectionCopyFallbackEnabled;
    }
    const TranslationSettings settings = state.draft;
    SetText(page, IDC_TRANSLATE_ENABLED,
        S::IsChinese() ? L"启用截图翻译" : L"Enable screenshot translation");
    SetText(page, IDC_TRANSLATE_SELECTION_HOTKEY_LABEL,
        S::IsChinese() ? L"划词翻译快捷键：" : L"Selection hotkey:");
    SetText(page, IDC_TRANSLATE_SELECTION_COPY_FALLBACK,
        S::IsChinese() ? L"允许通过复制保留选区格式" :
            L"Allow copy to preserve selection formatting");
    SetText(page, IDC_TRANSLATE_SELECTION_COPY_HINT,
        S::IsChinese()
            ? L"使用 Ctrl+C 保留格式；读取后尽力恢复剪贴板。"
            : L"Uses Ctrl+C to preserve rich formatting; restores prior clipboard.");
    SetText(page, IDC_TRANSLATE_SOURCE_LABEL,
        S::IsChinese() ? L"源语言：" : L"Source:");
    SetText(page, IDC_TRANSLATE_TARGET_LABEL,
        S::IsChinese() ? L"目标语言：" : L"Target:");
    SetText(page, IDC_TRANSLATE_OCR_ROUTE_LABEL,
        S::IsChinese() ? L"OCR 路由：" : L"OCR route:");
    SetText(page, IDC_TRANSLATE_BACKEND_LABEL,
        S::IsChinese() ? L"Provider：" : L"Provider:");
    SetText(page, IDC_TRANSLATE_MODEL_LABEL,
        S::IsChinese() ? L"提示词：" : L"Prompt:");
    SetText(page, IDC_TRANSLATE_PROVIDER_MANAGE,
        S::IsChinese() ? L"管理..." : L"Manage...");
    SetText(page, IDC_TRANSLATE_PROMPT_MANAGE,
        S::IsChinese() ? L"管理..." : L"Manage...");
    SetText(page, IDC_TRANSLATE_SHOW_SOURCE,
        S::IsChinese() ? L"显示原文" : L"Show source text");
    SetText(page, IDC_TRANSLATE_PARAGRAPHS,
        S::IsChinese() ? L"保留段落换行" : L"Preserve paragraphs");
    SetText(page, IDC_TRANSLATE_ON_TOP,
        S::IsChinese() ? L"结果窗口置顶" : L"Keep result window on top");
    SetText(page, IDC_TRANSLATE_WINDOW_BORDER,
        S::IsChinese() ? L"显示结果窗口边框" : L"Show result window border");
    SetText(page, IDC_TRANSLATE_SOURCE_FONT_SIZE_LABEL,
        S::IsChinese() ? L"原文字体大小：" : L"Source font size:");
    SetText(page, IDC_TRANSLATE_STREAMING,
        S::IsChinese() ? L"流式实时显示译文" : L"Stream translation output");
    SetText(page, IDC_TRANSLATE_NAMING_CHIPS,
        S::IsChinese() ? L"英文编程命名快捷复制" : L"Developer naming chips");
    SetText(page, IDC_TRANSLATE_MINIMAL_OVERLAY,
        S::IsChinese() ? L"划词使用简约纯译文浮窗" : L"Minimal floating overlay");
    SetText(page, IDC_TRANSLATE_MINIMAL_AUTOHIDE,
        S::IsChinese() ? L"简约浮窗失焦自动隐藏" : L"Auto-hide minimal overlay");
    SetText(page, IDC_TRANSLATE_PREPROCESS_NEWLINES,
        S::IsChinese() ? L"自动合并 PDF/OCR 断行" : L"Merge PDF/OCR line breaks");
    SetText(page, IDC_TRANSLATE_PREPROCESS_IDENTIFIERS,
        S::IsChinese() ? L"自动拆分驼峰/下划线" : L"Split code identifiers");
    SetText(page, IDC_TRANSLATE_PREPROCESS_COMMENTS,
        S::IsChinese() ? L"剥离代码注释符号" : L"Strip code comments");
    SetText(page, IDC_TRANSLATE_PREPROCESS_MARKDOWN,
        S::IsChinese() ? L"剥离 Markdown 符号" : L"Strip Markdown syntax");
    SetText(page, IDC_TRANSLATE_OFFLINE_DICT_QUICK,
        S::IsChinese() ? L"单英文词优先使用离线词典秒查" : L"Offline dictionary quick lookup for single words");
    SetText(page, IDC_TRANSLATE_MINIMAL_HOTKEY_LABEL,
        S::IsChinese() ? L"简约模式热键：" : L"Minimal hotkey:");

    const HotkeySettings& hotkeys = state.hotkeyDraft
        ? state.hotkeyDraft->hotkeys : GetSharedSettings().hotkeys;
    HWND selHkEdit = CreateHotkeyEdit(page, IDC_TRANSLATE_SELECTION_HOTKEY_EDIT,
        hotkeys.selectionTranslate);
    HWND minHkEdit = CreateHotkeyEdit(page, IDC_TRANSLATE_MINIMAL_HOTKEY_EDIT,
        hotkeys.toggleMinimalTranslation);
    if (selHkEdit) {
        if (HWND lbl = GetDlgItem(page, IDC_TRANSLATE_SELECTION_HOTKEY_LABEL)) {
            SetWindowPos(selHkEdit, lbl, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    if (minHkEdit) {
        if (HWND lbl = GetDlgItem(page, IDC_TRANSLATE_MINIMAL_HOTKEY_LABEL)) {
            SetWindowPos(minHkEdit, lbl, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
    HFONT pageFont = reinterpret_cast<HFONT>(
        SendMessageW(page, WM_GETFONT, 0, 0));
    SendDlgItemMessageW(page, IDC_TRANSLATE_SELECTION_HOTKEY_EDIT,
        WM_SETFONT, reinterpret_cast<WPARAM>(pageFont), 0);
    SendDlgItemMessageW(page, IDC_TRANSLATE_MINIMAL_HOTKEY_EDIT,
        WM_SETFONT, reinterpret_cast<WPARAM>(pageFont), 0);

    HWND source = GetDlgItem(page, IDC_TRANSLATE_SOURCE);
    HWND target = GetDlgItem(page, IDC_TRANSLATE_TARGET);
    HWND route = GetDlgItem(page, IDC_TRANSLATE_OCR_ROUTE);
    const wchar_t* kSourceIds[] = { L"auto", L"zh-Hans", L"en", L"zh-Hant", L"ja", L"ko" };
    for (const wchar_t* id : kSourceIds) {
        AddValue(source, S::LanguageName(id), id, state.sourceIds);
    }
    const wchar_t* kTargetIds[] = { L"auto", L"zh-Hans", L"en", L"zh-Hant", L"ja", L"ko" };
    for (const wchar_t* id : kTargetIds) {
        AddValue(target, S::TargetLanguageName(id), id, state.targetIds);
    }
    AddValue(route, S::OcrRouteName(L"current"), L"current", state.ocrRouteIds);
    // "local" (Windows OCR) is a route the result window writes and the core
    // settings layer accepts. It was missing here, and SelectComboValue falls
    // back to index 0 -- so opening this page with `local` stored showed
    // "Current OCR settings" and pressing OK silently replaced the user's choice.
    AddValue(route, S::OcrRouteName(L"local"), L"local", state.ocrRouteIds);
    AddValue(route, S::OcrRouteName(L"paddle_local"), L"paddle_local", state.ocrRouteIds);
    AddValue(route, S::OcrRouteName(L"paddle_local_doc"), L"paddle_local_doc", state.ocrRouteIds);
    AddValue(route, S::OcrRouteName(L"ppocrv6_onnx"), L"ppocrv6_onnx", state.ocrRouteIds);
    AddValue(route, S::OcrRouteName(L"paddle_cloud"), L"paddle_cloud", state.ocrRouteIds);
    SelectComboValue(source, settings.sourceLanguage);
    SelectComboValue(target, settings.targetLanguage);
    SelectComboValue(route, settings.ocrRoute);

    HWND provider = GetDlgItem(page, IDC_TRANSLATE_PROVIDER);
    for (const auto& profile : settings.providerProfiles) {
        if (!profile.enabled) continue;
        AddValue(provider, profile.displayName, profile.id, state.providerIds);
    }
    SelectComboValue(provider, settings.activeProviderId);
    const std::wstring selectedProvider = ComboValue(provider);
    if (!selectedProvider.empty()) state.draft.activeProviderId = selectedProvider;

    HWND prompt = GetDlgItem(page, IDC_TRANSLATE_PROMPT);
    const bool zhPrompt = S::IsChinese();
    AddValue(prompt, zhPrompt ? L"准确" : L"Accurate", L"builtin.accurate.v1", state.promptIds);
    AddValue(prompt, zhPrompt ? L"自然" : L"Natural", L"builtin.natural.v1", state.promptIds);
    AddValue(prompt, zhPrompt ? L"简洁" : L"Concise", L"builtin.concise.v1", state.promptIds);
    AddValue(prompt, zhPrompt ? L"技术" : L"Technical", L"builtin.technical.v1", state.promptIds);
    for (const auto& item : settings.customPromptProfiles) {
        AddValue(prompt, item.name, item.id, state.promptIds);
    }
    SelectComboValue(prompt, settings.activePromptId);

    CheckDlgButton(page, IDC_TRANSLATE_ENABLED,
        settings.enabled ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_SELECTION_COPY_FALLBACK,
        settings.selectionCopyFallbackEnabled ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_SHOW_SOURCE,
        settings.showSourceText ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_PARAGRAPHS,
        settings.preserveParagraphs ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_ON_TOP,
        settings.resultOnTop ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_WINDOW_BORDER,
        settings.showWindowBorder ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_STREAMING,
        settings.streamingEnabled ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_NAMING_CHIPS,
        settings.showNamingChips ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_MINIMAL_OVERLAY,
        settings.minimalOverlayMode ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_MINIMAL_AUTOHIDE,
        settings.minimalOverlayAutoHideOnBlur ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_PREPROCESS_NEWLINES,
        settings.preprocessFlattenNewlines ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_PREPROCESS_IDENTIFIERS,
        settings.preprocessSplitIdentifiers ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_PREPROCESS_COMMENTS,
        settings.preprocessStripCodeComments ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_PREPROCESS_MARKDOWN,
        settings.preprocessStripMarkdown ? BST_CHECKED : BST_UNCHECKED);
    CheckDlgButton(page, IDC_TRANSLATE_OFFLINE_DICT_QUICK,
        settings.offlineDictionaryQuickLookup ? BST_CHECKED : BST_UNCHECKED);
    SendDlgItemMessageW(page, IDC_TRANSLATE_SOURCE_FONT_SIZE,
        EM_SETLIMITTEXT, 2, 0);
    SetDlgItemInt(page, IDC_TRANSLATE_SOURCE_FONT_SIZE,
        settings.sourceFontSize, FALSE);

    const int obsoleteControls[] = {
        IDC_TRANSLATE_MODEL, IDC_TRANSLATE_KEY, IDC_TRANSLATE_KEY_STATUS,
        IDC_TRANSLATE_KEY_REPLACE, IDC_TRANSLATE_KEY_CLEAR, IDC_TRANSLATE_TEST,
        // BACKEND_LABEL and MODEL_LABEL are the live Provider/Prompt labels in
        // the compact Translate page; hiding them would remove both captions.
        IDC_TRANSLATE_KEY_LABEL,
    };
    for (const int id : obsoleteControls) {
        if (const HWND control = GetDlgItem(page, id)) ShowWindow(control, SW_HIDE);
    }
    UpdateDataRoute(page, state.draft);
}

void RefreshManagedCombos(HWND page, PageState& state) {
    FreeValues(state.providerIds);
    FreeValues(state.promptIds);
    SendMessageW(GetDlgItem(page, IDC_TRANSLATE_PROVIDER), CB_RESETCONTENT, 0, 0);
    SendMessageW(GetDlgItem(page, IDC_TRANSLATE_PROMPT), CB_RESETCONTENT, 0, 0);

    TranslationSettings managed = LoadTranslationSettings();
    if (!managed.schemaSupported || managed.providerProfiles.empty()) {
        managed = GetSharedSettings().translation;
    }
    const auto hasProvider = [](const TranslationSettings& settings,
                                const std::wstring& id) {
        return std::any_of(settings.providerProfiles.begin(),
            settings.providerProfiles.end(),
            [&](const TranslationProviderProfile& profile) {
                return profile.enabled && profile.id == id;
            });
    };
    const auto hasPrompt = [](const TranslationSettings& settings,
                              const std::wstring& id) {
        if (id == L"builtin.accurate.v1" || id == L"builtin.natural.v1" ||
            id == L"builtin.concise.v1" || id == L"builtin.technical.v1") {
            return true;
        }
        return std::any_of(settings.customPromptProfiles.begin(),
            settings.customPromptProfiles.end(),
            [&](const TranslationPromptProfile& prompt) { return prompt.id == id; });
    };
    const std::wstring preferredProvider = state.draft.activeProviderId;
    const std::wstring preferredPrompt = state.draft.activePromptId;
    // The manager is a separate editor that has already persisted its result.
    // When it changed the active provider/prompt, that is the most recent user
    // decision and has to win over this page's unsaved selection: keeping the
    // stale draft made the outer Apply conflict with the file the manager had
    // just written ("settings were modified by another program").
    const bool managerChangedProvider =
        managed.activeProviderId != state.managedProviderBaseline;
    const bool managerChangedPrompt =
        managed.activePromptId != state.managedPromptBaseline;
    state.draft.providerProfiles = managed.providerProfiles;
    state.draft.activeProviderId = managerChangedProvider &&
            hasProvider(managed, managed.activeProviderId)
        ? managed.activeProviderId
        : (hasProvider(state.draft, preferredProvider) &&
                   preferredProvider != state.managedProviderBaseline
               ? preferredProvider
               : (hasProvider(state.draft, managed.activeProviderId)
                      ? managed.activeProviderId : std::wstring()));
    state.draft.customPromptProfiles = managed.customPromptProfiles;
    state.draft.activePromptId = managerChangedPrompt &&
            hasPrompt(managed, managed.activePromptId)
        ? managed.activePromptId
        : (hasPrompt(state.draft, preferredPrompt) &&
                   preferredPrompt != state.managedPromptBaseline
               ? preferredPrompt : managed.activePromptId);
    state.managedProviderBaseline = managed.activeProviderId;
    state.managedPromptBaseline = managed.activePromptId;
    const TranslationSettings& settings = state.draft;
    HWND provider = GetDlgItem(page, IDC_TRANSLATE_PROVIDER);
    for (const auto& profile : settings.providerProfiles) {
        if (!profile.enabled) continue;
        AddValue(provider, profile.displayName, profile.id, state.providerIds);
    }
    SelectComboValue(provider, settings.activeProviderId);
    const std::wstring selectedProvider = ComboValue(provider);
    if (!selectedProvider.empty()) state.draft.activeProviderId = selectedProvider;

    HWND prompt = GetDlgItem(page, IDC_TRANSLATE_PROMPT);
    const bool zhPrompt = S::IsChinese();
    AddValue(prompt, zhPrompt ? L"准确" : L"Accurate", L"builtin.accurate.v1", state.promptIds);
    AddValue(prompt, zhPrompt ? L"自然" : L"Natural", L"builtin.natural.v1", state.promptIds);
    AddValue(prompt, zhPrompt ? L"简洁" : L"Concise", L"builtin.concise.v1", state.promptIds);
    AddValue(prompt, zhPrompt ? L"技术" : L"Technical", L"builtin.technical.v1", state.promptIds);
    for (const auto& item : settings.customPromptProfiles) {
        AddValue(prompt, item.name, item.id, state.promptIds);
    }
    SelectComboValue(prompt, settings.activePromptId);
    UpdateDataRoute(page, settings);
}

LRESULT CALLBACK ManagementSheetSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
                                            UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    if (msg == WM_SHOWWINDOW && wParam == TRUE) {
        HWND owner = reinterpret_cast<HWND>(dwRefData);
        PositionWindowNearAnchor(hwnd, owner);
        PostMessageW(hwnd, WM_APP_SETTINGS_SHEET_SHOW_WINDOW, 0, dwRefData);
    } else if (msg == WM_APP_SETTINGS_SHEET_SHOW_WINDOW) {
        HWND owner = reinterpret_cast<HWND>(lParam);
        PositionWindowNearAnchor(hwnd, owner);
        return 0;
    } else if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ManagementSheetSubclassProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

int CALLBACK ManagementSheetCallback(HWND hwnd, UINT uMsg, LPARAM lParam) {
    if (uMsg == PSCB_INITIALIZED && hwnd) {
        HWND owner = GetWindow(hwnd, GW_OWNER);
        SetWindowSubclass(hwnd, ManagementSheetSubclassProc, 1, reinterpret_cast<DWORD_PTR>(owner));
        PositionWindowNearAnchor(hwnd, owner);
    }
    return 0;
}

void ShowManagementPage(HWND owner, int resourceId, DLGPROC dialogProc,
                        const wchar_t* title) {
    PROPSHEETPAGEW page = {};
    page.dwSize = sizeof(page);
    page.dwFlags = PSP_USETITLE;
    page.hInstance = GetModuleHandleW(nullptr);
    page.pszTitle = title;
    page.pszTemplate = MAKEINTRESOURCEW(resourceId);
    page.pfnDlgProc = dialogProc;

    PROPSHEETHEADERW sheet = {};
    sheet.dwSize = sizeof(sheet);
    sheet.dwFlags = PSH_PROPSHEETPAGE | PSH_NOCONTEXTHELP | PSH_USECALLBACK;
    sheet.hwndParent = owner;
    sheet.hInstance = GetModuleHandleW(nullptr);
    sheet.pszCaption = title;
    sheet.nPages = 1;
    sheet.ppsp = &page;
    sheet.pfnCallback = ManagementSheetCallback;
    PropertySheetW(&sheet);
}

} // namespace

void ShowTranslationProviderSettings(HWND owner) {
    ShowManagementPage(owner, IDD_SETTINGS_TRANSLATE_PROVIDERS,
        TranslationProviderSettingsPageProc,
        S::IsChinese() ? L"翻译 Provider" : L"Translation Providers");
}

void ShowTranslationPromptSettings(HWND owner) {
    ShowManagementPage(owner, IDD_SETTINGS_TRANSLATE_PROMPT,
        TranslationPromptSettingsPageProc,
        S::IsChinese() ? L"翻译提示词" : L"Translation Prompts");
}

INT_PTR CALLBACK TranslationSettingsPageProc(
    HWND page, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<PageState*>(
        GetWindowLongPtrW(page, GWLP_USERDATA));
    if (message == WM_INITDIALOG) {
        state = new PageState();
        const auto* pageInit = reinterpret_cast<const SettingsPageInit*>(lParam);
        state->hotkeyDraft = pageInit ? pageInit->hotkeyDraft : nullptr;
        SetWindowLongPtrW(page, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(state));
        InitializePage(page, *state, pageInit ? pageInit->translationPending : nullptr);
        return TRUE;
    }
    if (!state) return FALSE;
    if (message == WM_CTLCOLORSTATIC) {
        HWND hCtrl = reinterpret_cast<HWND>(lParam);
        int id = GetDlgCtrlID(hCtrl);
        if (id == IDC_TRANSLATE_SELECTION_COPY_HINT || GetPropW(hCtrl, L"ZenCropHint")) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(110, 110, 110));
            return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_BTNFACE));
        }
    }
    if (message == WM_COMMAND) {
        const int control = LOWORD(wParam);
        const int notification = HIWORD(wParam);
        if (control == IDC_TRANSLATE_SELECTION_HOTKEY_EDIT &&
            notification == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(state->hotkeyDraft,
                &HotkeySettings::selectionTranslate,
                GetHotkeyFromEdit(
                    page, IDC_TRANSLATE_SELECTION_HOTKEY_EDIT));
            return TRUE;
        }
        if (control == IDC_TRANSLATE_SELECTION_HOTKEY_CLEAR &&
            notification == BN_CLICKED) {
            ClearHotkeyEdit(page, IDC_TRANSLATE_SELECTION_HOTKEY_EDIT);
            UpdateSettingsHotkeyDraft(state->hotkeyDraft,
                &HotkeySettings::selectionTranslate, {});
            PropSheet_Changed(GetParent(page), page);
            return TRUE;
        }
        if (control == IDC_TRANSLATE_MINIMAL_HOTKEY_EDIT &&
            notification == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(state->hotkeyDraft,
                &HotkeySettings::toggleMinimalTranslation,
                GetHotkeyFromEdit(
                    page, IDC_TRANSLATE_MINIMAL_HOTKEY_EDIT));
            return TRUE;
        }
        if (control == IDC_TRANSLATE_MINIMAL_HOTKEY_CLEAR &&
            notification == BN_CLICKED) {
            ClearHotkeyEdit(page, IDC_TRANSLATE_MINIMAL_HOTKEY_EDIT);
            UpdateSettingsHotkeyDraft(state->hotkeyDraft,
                &HotkeySettings::toggleMinimalTranslation, {});
            PropSheet_Changed(GetParent(page), page);
            return TRUE;
        }
        if (control == IDC_TRANSLATE_PROVIDER_MANAGE && notification == BN_CLICKED) {
            ReadPage(page, *state);
            ShowTranslationProviderSettings(GetParent(page));
            RefreshManagedCombos(page, *state);
            return TRUE;
        }
        if (control == IDC_TRANSLATE_PROMPT_MANAGE && notification == BN_CLICKED) {
            ReadPage(page, *state);
            ShowTranslationPromptSettings(GetParent(page));
            RefreshManagedCombos(page, *state);
            return TRUE;
        }
        if (notification == CBN_SELCHANGE &&
            (control == IDC_TRANSLATE_PROVIDER || control == IDC_TRANSLATE_PROMPT)) {
            const TranslationSettings preview = ReadPage(page, *state);
            UpdateDataRoute(page, preview);
        }
        if (notification == CBN_SELCHANGE || notification == BN_CLICKED ||
            (control == IDC_TRANSLATE_SOURCE_FONT_SIZE && notification == EN_CHANGE)) {
            ReadPage(page, *state);
            PropSheet_Changed(GetParent(page), page);
        }
        return TRUE;
    }
    if (message == WM_DESTROY) {
        FreeValues(state->sourceIds);
        FreeValues(state->targetIds);
        FreeValues(state->ocrRouteIds);
        FreeValues(state->providerIds);
        FreeValues(state->promptIds);
        delete state;
        SetWindowLongPtrW(page, GWLP_USERDATA, 0);
        return TRUE;
    }
    return FALSE;
}

const TranslationSettings* CollectTranslationPageDraft(HWND page) {
    if (!page) return nullptr;
    auto* state = reinterpret_cast<PageState*>(GetWindowLongPtrW(page, GWLP_USERDATA));
    if (!state) return nullptr;
    const TranslationSettings settings = ReadPage(page, *state);
    // ValidatePage reports the reason itself; the caller only needs to abort.
    if (!ValidatePage(page, settings)) return nullptr;
    // The Provider manager is a separate persistence surface. Reload the latest
    // on-disk translation section so applying this outer page can never overwrite
    // provider model/reasoning/temperature changes with the Translate page's
    // older draft.
    TranslationSettings merged = LoadTranslationSettings();
    if (!merged.schemaSupported || merged.providerProfiles.empty()) {
        merged = GetSharedSettings().translation;
    }
    merged.enabled = settings.enabled;
    merged.selectionCopyFallbackEnabled = settings.selectionCopyFallbackEnabled;
    merged.ocrRoute = settings.ocrRoute;
    merged.sourceLanguage = settings.sourceLanguage;
    merged.targetLanguage = settings.targetLanguage;
    merged.showSourceText = settings.showSourceText;
    merged.preserveParagraphs = settings.preserveParagraphs;
    merged.resultOnTop = settings.resultOnTop;
    merged.showWindowBorder = settings.showWindowBorder;
    merged.streamingEnabled = settings.streamingEnabled;
    merged.showNamingChips = settings.showNamingChips;
    merged.minimalOverlayMode = settings.minimalOverlayMode;
    merged.minimalOverlayAutoHideOnBlur = settings.minimalOverlayAutoHideOnBlur;
    merged.preprocessFlattenNewlines = settings.preprocessFlattenNewlines;
    merged.preprocessSplitIdentifiers = settings.preprocessSplitIdentifiers;
    merged.preprocessStripCodeComments = settings.preprocessStripCodeComments;
    merged.preprocessStripMarkdown = settings.preprocessStripMarkdown;
    merged.offlineDictionaryQuickLookup = settings.offlineDictionaryQuickLookup;
    merged.sourceFontSize = settings.sourceFontSize;
    merged.sourcePreviewZoomFactor = settings.sourcePreviewZoomFactor;
    merged.translationPreviewZoomFactor = settings.translationPreviewZoomFactor;
    merged.activeProviderId = settings.activeProviderId;
    merged.activePromptId = settings.activePromptId;
    // The page draft is in memory only; disk persistence and shared-settings
    // updates are handled by the outer settings window through CommitSettingsPatch.
    state->draft = merged;
    return &state->draft;
}

void AcceptTranslationPageCommit(HWND page, const TranslationSettings& committed) {
    if (!page) return;
    auto* state = reinterpret_cast<PageState*>(GetWindowLongPtrW(page, GWLP_USERDATA));
    if (!state) return;
    state->draft = committed;
    state->managedProviderBaseline = committed.activeProviderId;
    state->managedPromptBaseline = committed.activePromptId;
    CheckDlgButton(page, IDC_TRANSLATE_MINIMAL_OVERLAY,
        committed.minimalOverlayMode ? BST_CHECKED : BST_UNCHECKED);
}


} // namespace translation
