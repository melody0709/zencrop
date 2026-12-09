#include "SettingsDialogInternal.h"
#include "SettingsPageLayout.h"
#include "StartupRegistration.h"
#include "core/BrowserCompanionRegistration.h"
#include "core/LanguageBroadcast.h"
#include "net/BrowserCompanionBridge.h"
#include "JsonUtils.h"
#include "core/WideFormatNumbers.h"
#include "core/WideFormatLabels.h"
#include "core/WideColorUtils.h"
#include "core/WidePathUtils.h"
#include "HotkeyEdit.h"
#include "Strings.h"
#include "core/AppMessages.h"
#include "core/ResourceIds.h"
#include "core/Utils.h"
#include "window/ScreenRecording.h"

#include <shellapi.h>
#include <shobjidl.h>
#include <commctrl.h>
#include <algorithm>
#include <initializer_list>
#include <string>
#include <wrl/client.h>

namespace settings_ui {
void UpdateAotControls(HWND hPage) {
    bool showBorder = IsDlgButtonChecked(hPage, IDC_AOT_SHOW_BORDER) == BST_CHECKED;
    bool customColor = IsDlgButtonChecked(hPage, IDC_AOT_COLOR_MODE) == BST_CHECKED;
    EnableWindow(GetDlgItem(hPage, IDC_AOT_COLOR_MODE), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_COLOR_PREVIEW), showBorder && customColor);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_CHOOSE_COLOR), showBorder && customColor);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_OPACITY_SLIDER), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_OPACITY_LABEL), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_THICK_SLIDER), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_THICK_LABEL), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_ROUNDED), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_INSET_SLIDER), showBorder);
    EnableWindow(GetDlgItem(hPage, IDC_AOT_INSET_VALUE), showBorder);
    InvalidateRect(GetDlgItem(hPage, IDC_AOT_COLOR_PREVIEW), nullptr, TRUE);
}

void UpdateAotSliderLabels(HWND hPage) {
    int opacity = (int)SendDlgItemMessageW(hPage, IDC_AOT_OPACITY_SLIDER, TBM_GETPOS, 0, 0);
    int thickness = (int)SendDlgItemMessageW(hPage, IDC_AOT_THICK_SLIDER, TBM_GETPOS, 0, 0);
    int inset = (int)SendDlgItemMessageW(hPage, IDC_AOT_INSET_SLIDER, TBM_GETPOS, 0, 0);
    SetDlgItemTextW(hPage, IDC_AOT_OPACITY_LABEL, WideFormatPercentLabel(opacity).c_str());
    SetDlgItemTextW(hPage, IDC_AOT_THICK_LABEL, WideFormatPxLabel(thickness).c_str());
    SetDlgItemTextW(hPage, IDC_AOT_INSET_VALUE, WideFormatPxLabel(inset).c_str());
}

void UpdateZcSliderLabels(HWND hPage) {
    int thickness = (int)SendDlgItemMessageW(hPage, IDC_ZC_THICK_SLIDER, TBM_GETPOS, 0, 0);
    SetDlgItemTextW(hPage, IDC_ZC_THICK_LABEL, WideFormatIntLabel(thickness).c_str());
}

void UpdateScreenshotControls(HWND hPage) {
    int formatSel = (int)SendDlgItemMessageW(hPage, IDC_SS_FORMAT, CB_GETCURSEL, 0, 0);
    bool usesQuality = (formatSel == 1 || formatSel == 3 || formatSel == 4);
    EnableWindow(GetDlgItem(hPage, IDC_SS_QUALITY), usesQuality);
    EnableWindow(GetDlgItem(hPage, IDC_SS_QUALITY_VALUE), usesQuality);

    int quality = (int)SendDlgItemMessageW(hPage, IDC_SS_QUALITY, TBM_GETPOS, 0, 0);
    wchar_t buf[16] = {};
    wcscpy_s(buf, WideFormatPercentLabel(quality).c_str());
    SetDlgItemTextW(hPage, IDC_SS_QUALITY_VALUE, buf);
}

UINT GetPageDpi(HWND hwnd) {
    UINT dpi = 96;
    HMODULE hUser32 = GetModuleHandleW(L"user32.dll");
    auto pfnGetDpiForWindow = (UINT(WINAPI*)(HWND))GetProcAddress(hUser32, "GetDpiForWindow");
    if (pfnGetDpiForWindow && hwnd) {
        dpi = pfnGetDpiForWindow(hwnd);
    }
    if (dpi == 0) dpi = 96;
    return dpi;
}

void UpdateGeneralCompanionStatus(HWND hPage) {
    HWND hStatus = GetDlgItem(hPage, IDC_GEN_COMPANION_STATUS);
    if (!hStatus) return;

    const auto hostStateText = [](zencrop::BrowserCompanionHostState host) {
        switch (host) {
        case zencrop::BrowserCompanionHostState::Ready: return S::CompanionHostStateReady();
        case zencrop::BrowserCompanionHostState::PathMismatch: return S::CompanionHostStatePathMismatch();
        case zencrop::BrowserCompanionHostState::TargetMissing: return S::CompanionHostStateTargetMissing();
        case zencrop::BrowserCompanionHostState::NotRegistered:
        default: return S::CompanionHostStateNotRegistered();
        }
    };

    const auto info = zencrop::QueryBrowserCompanionBridge();
    const std::wstring text = WideFormatCompanionStatus(
        S::CompanionStatusFormat(), hostStateText(info.chrome), hostStateText(info.edge));
    SetWindowTextW(hStatus, text.c_str());
    EnableWindow(GetDlgItem(hPage, IDC_GEN_COMPANION_REGISTER),
        info.chrome != zencrop::BrowserCompanionHostState::Ready ||
        info.edge != zencrop::BrowserCompanionHostState::Ready);

    // Pairing and a live authenticated connection are separate facts from
    // registration, so they get their own line and never share a state string. The
    // status is read once: it consults the credential store.
    HWND hPairStatus = GetDlgItem(hPage, IDC_GEN_COMPANION_PAIR_STATUS);
    HWND hUnpair = GetDlgItem(hPage, IDC_GEN_COMPANION_UNPAIR);
    if (hPairStatus || hUnpair) {
        const auto connection = browser_companion::Bridge::Instance().QueryStatus();
        if (hPairStatus) {
            const auto pairedText = [](size_t paired, size_t ready) {
                if (ready > 0)
                    return S::CompanionStateConnected();
                return paired > 0 ? S::CompanionStatePaired() : S::CompanionStateNotPaired();
            };
            std::wstring pairing = WideFormatCompanionStatus(S::CompanionPairingFormat(),
                pairedText(connection.pairedChrome, connection.readyChrome),
                pairedText(connection.pairedEdge, connection.readyEdge));
            if (!connection.error.empty())
                pairing += L"  [" + connection.error + L"]";
            SetWindowTextW(hPairStatus, pairing.c_str());
        }
        // A damaged credential store has nothing to count, and explicit revocation is
        // the only way out of it: the action stays available exactly when it is needed.
        if (hUnpair)
            EnableWindow(hUnpair, connection.pairedChrome + connection.pairedEdge > 0 ||
                                          !connection.storeError.empty());
    }
}

void RelayoutGeneralPage(HWND hPage, UINT dpi) {
    if (!hPage) return;
    SettingsPageLayout layout(hPage, dpi);
    layout.AddRow(IDC_GEN_LANGUAGE_LABEL, IDC_GEN_LANGUAGE);
    layout.AddCheckbox(IDC_GEN_START_WITH_WINDOWS);
    layout.AddSpace(16);

    HWND hLabel = GetDlgItem(hPage, IDC_GEN_COMPANION_LABEL);
    HWND hFolderBtn = GetDlgItem(hPage, IDC_GEN_COMPANION_OPEN_FOLDER);
    HWND hRegisterBtn = GetDlgItem(hPage, IDC_GEN_COMPANION_REGISTER);
    HWND hUnpairBtn = GetDlgItem(hPage, IDC_GEN_COMPANION_UNPAIR);
    HWND hStatus = GetDlgItem(hPage, IDC_GEN_COMPANION_STATUS);
    HWND hPairStatus = GetDlgItem(hPage, IDC_GEN_COMPANION_PAIR_STATUS);
    HWND hHint = GetDlgItem(hPage, IDC_GEN_COMPANION_HINT);

    int labelW = layout.LabelW() + layout.Scale(20);
    int folderBtnW = layout.Scale(160);
    if (hLabel) MoveWindow(hLabel, layout.PadX(), layout.CurrentY() + layout.Scale(2), labelW, layout.RowH(), TRUE);
    if (hFolderBtn) MoveWindow(hFolderBtn, layout.PadX() + labelW + layout.Scale(16), layout.CurrentY(), folderBtnW, layout.RowH(), TRUE);
    if (hRegisterBtn) MoveWindow(hRegisterBtn, layout.PadX() + labelW + layout.Scale(24) + folderBtnW,
        layout.CurrentY(), layout.Scale(112), layout.RowH(), TRUE);
    layout.AdvanceRow();

    // Unpair sits in the register button's column on its own row, so revoking access
    // is reachable without scrolling and cannot be confused with registering it.
    if (hUnpairBtn) MoveWindow(hUnpairBtn, layout.PadX() + labelW + layout.Scale(24) + folderBtnW,
        layout.CurrentY(), layout.Scale(112), layout.RowH(), TRUE);
    layout.AdvanceRow();

    auto* state = SettingsStateForPage(hPage);

    // Status, pairing and hint are single-line LTEXTs. 18 design px provides clean line
    // headroom without bottom clipping. AddSpace() takes DESIGN pixels and scales
    // internally.
    constexpr int kCompanionTextRowDesignH = 18;
    constexpr int kCompanionRowGapDesign = 8;
    const int companionTextRowH = layout.Scale(kCompanionTextRowDesignH);

    if (hStatus) {
        SetPropW(hStatus, L"ZenCropHint", reinterpret_cast<HANDLE>(1));
        if (state && state->hPageFont.get()) {
            SendMessageW(hStatus, WM_SETFONT, reinterpret_cast<WPARAM>(state->hPageFont.get()), TRUE);
        }
        MoveWindow(hStatus, layout.PadX(), layout.CurrentY() + layout.Scale(2),
            layout.UsableWidth(), companionTextRowH, TRUE);
        layout.AddSpace(kCompanionTextRowDesignH + kCompanionRowGapDesign);
    }

    if (hPairStatus) {
        SetPropW(hPairStatus, L"ZenCropHint", reinterpret_cast<HANDLE>(1));
        if (state && state->hPageFont.get()) {
            SendMessageW(hPairStatus, WM_SETFONT, reinterpret_cast<WPARAM>(state->hPageFont.get()), TRUE);
        }
        MoveWindow(hPairStatus, layout.PadX(), layout.CurrentY() + layout.Scale(2),
            layout.UsableWidth(), companionTextRowH, TRUE);
        layout.AddSpace(kCompanionTextRowDesignH + kCompanionRowGapDesign);
    }

    if (hHint) {
        SetPropW(hHint, L"ZenCropHint", reinterpret_cast<HANDLE>(1));
        if (state && state->hPageFont.get()) {
            SendMessageW(hHint, WM_SETFONT, reinterpret_cast<WPARAM>(state->hPageFont.get()), TRUE);
        }
        MoveWindow(hHint, layout.PadX(), layout.CurrentY(),
            layout.UsableWidth(), companionTextRowH, TRUE);
        layout.AddSpace(kCompanionTextRowDesignH + kCompanionRowGapDesign);
    }
    layout.Finish();
}

void RelayoutZenCropPage(HWND hPage, UINT dpi) {
    if (!hPage) return;
    SettingsPageLayout layout(hPage, dpi);
    layout.AddColorRow(IDC_ZC_COLOR_LABEL, IDC_ZC_COLOR_PREVIEW, IDC_ZC_CHOOSE_COLOR);
    layout.AddSliderRow(IDC_ZC_THICK_LABEL2, IDC_ZC_THICK_SLIDER, IDC_ZC_THICK_LABEL);
    layout.AddCheckbox(IDC_ZC_CROP_ON_TOP);
    layout.AddHotkeyRow(IDC_ZC_REPARENT_LABEL, IDC_HK_REPARENT_EDIT, IDC_HK_REPARENT_CLEAR);
    layout.AddHotkeyRow(IDC_ZC_THUMBNAIL_LABEL, IDC_HK_THUMBNAIL_EDIT, IDC_HK_THUMBNAIL_CLEAR);
    layout.AddHotkeyRow(IDC_ZC_VIEWPORT_LABEL, IDC_HK_VIEWPORT_EDIT, IDC_HK_VIEWPORT_CLEAR);
    layout.AddHotkeyRow(IDC_ZC_CLOSE_LABEL, IDC_HK_CLOSE_EDIT, IDC_HK_CLOSE_CLEAR);
    layout.Finish();
}

void RelayoutAotPage(HWND hPage, UINT dpi) {
    if (!hPage) return;
    SettingsPageLayout layout(hPage, dpi);
    layout.AddCheckbox(IDC_AOT_SHOW_BORDER);
    layout.AddCheckbox(IDC_AOT_COLOR_MODE);
    layout.AddColorRow(IDC_AOT_COLOR_LABEL, IDC_AOT_COLOR_PREVIEW, IDC_AOT_CHOOSE_COLOR);
    layout.AddSliderRow(IDC_AOT_OPACITY_LABEL2, IDC_AOT_OPACITY_SLIDER, IDC_AOT_OPACITY_LABEL);
    layout.AddSliderRow(IDC_AOT_THICK_LABEL2, IDC_AOT_THICK_SLIDER, IDC_AOT_THICK_LABEL);
    layout.AddCheckbox(IDC_AOT_ROUNDED);
    layout.AddSliderRow(IDC_AOT_INSET_LABEL, IDC_AOT_INSET_SLIDER, IDC_AOT_INSET_VALUE);
    layout.AddHotkeyRow(IDC_AOT_HOTKEY_LABEL, IDC_HK_AOT_EDIT, IDC_HK_AOT_CLEAR);
    layout.Finish();
}

void RelayoutScreenshotPage(HWND hPage, UINT dpi) {
    if (!hPage) return;
    SettingsPageLayout layout(hPage, dpi);
    layout.AddRow(IDC_SS_FORMAT_LABEL, IDC_SS_FORMAT);
    layout.AddSliderRow(IDC_SS_QUALITY_LABEL, IDC_SS_QUALITY, IDC_SS_QUALITY_VALUE);
    layout.AddRowWithButton(IDC_SS_QUICK_SAVE_LABEL, IDC_SS_QUICK_SAVE_DIR, IDC_SS_QUICK_SAVE_BROWSE, 32);
    layout.AddCheckboxPair(IDC_SS_INCLUDE_CURSOR, IDC_SS_ENABLE_COLOR_PICKER);
    layout.AddRow(IDC_SS_DBLCLICK_LABEL, IDC_SS_DBLCLICK_COMBO);
    layout.AddRow(IDC_SS_DELAY_LABEL, IDC_SS_DELAY_COMBO);
    layout.AddCheckbox(IDC_SS_EXCLUDE_PINS);
    layout.AddRow(IDC_SS_PIN_DBLCLICK_LABEL, IDC_SS_PIN_DBLCLICK_COMBO);
    layout.AddRow(IDC_SS_PIN_MIDCLICK_LABEL, IDC_SS_PIN_MIDCLICK_COMBO);
    layout.AddCheckbox(IDC_SS_PIN_KEEP_ANNOTATIONS);
    layout.AddCheckboxPair(IDC_SS_SYNC_TOOL_COLORS, IDC_SS_SHOW_GUIDES);
    layout.AddRow(IDC_SS_LONGSHOT_INIT_LABEL, IDC_SS_LONGSHOT_INIT);
    layout.AddCheckbox(IDC_SS_LONGSHOT_AUTOCROP);
    layout.AddHotkeyRow(IDC_SS_HOTKEY_LABEL, IDC_HK_SCREENSHOT_EDIT, IDC_HK_SCREENSHOT_CLEAR);
    layout.AddHotkeyRow(IDC_SS_FOCUSED_HOTKEY_LABEL, IDC_HK_SS_FOCUSED_EDIT, IDC_HK_SS_FOCUSED_CLEAR);
    layout.AddHotkeyRow(IDC_SS_FULLSCREEN_HOTKEY_LABEL, IDC_HK_SS_FULLSCREEN_EDIT, IDC_HK_SS_FULLSCREEN_CLEAR);
    layout.AddHotkeyRow(IDC_SS_DELAY_HOTKEY_LABEL, IDC_HK_SS_DELAY_EDIT, IDC_HK_SS_DELAY_CLEAR);
    layout.AddHotkeyRow(IDC_SS_PIN_CLIPBOARD_HOTKEY_LABEL, IDC_HK_SS_PIN_CLIPBOARD_EDIT, IDC_HK_SS_PIN_CLIPBOARD_CLEAR);
    layout.AddHotkeyRow(IDC_SS_PIN_CLICKTHROUGH_HOTKEY_LABEL, IDC_HK_SS_PIN_CLICKTHROUGH_EDIT, IDC_HK_SS_PIN_CLICKTHROUGH_CLEAR);
    layout.Finish();
}

void RelayoutTranslatePage(HWND hPage, UINT dpi) {
    if (!hPage) return;
    SettingsPageLayout layout(hPage, dpi);
    // The feature gate has to be reachable from the window that owns it; the
    // coordinator refuses to translate with "enable screenshot translation in
    // settings" while this page had no such control.
    layout.AddCheckbox(IDC_TRANSLATE_ENABLED);
    layout.AddHotkeyRow(IDC_TRANSLATE_SELECTION_HOTKEY_LABEL, IDC_TRANSLATE_SELECTION_HOTKEY_EDIT, IDC_TRANSLATE_SELECTION_HOTKEY_CLEAR);
    layout.AddCheckboxWithHint(IDC_TRANSLATE_SELECTION_COPY_FALLBACK, IDC_TRANSLATE_SELECTION_COPY_HINT, 16);
    layout.AddRow(IDC_TRANSLATE_SOURCE_LABEL, IDC_TRANSLATE_SOURCE);
    layout.AddRow(IDC_TRANSLATE_TARGET_LABEL, IDC_TRANSLATE_TARGET);
    layout.AddRow(IDC_TRANSLATE_OCR_ROUTE_LABEL, IDC_TRANSLATE_OCR_ROUTE);
    layout.AddRowWithButton(IDC_TRANSLATE_BACKEND_LABEL, IDC_TRANSLATE_PROVIDER, IDC_TRANSLATE_PROVIDER_MANAGE, 72);
    layout.AddRowWithButton(IDC_TRANSLATE_MODEL_LABEL, IDC_TRANSLATE_PROMPT, IDC_TRANSLATE_PROMPT_MANAGE, 72);
    layout.AddCheckboxPair(IDC_TRANSLATE_SHOW_SOURCE, IDC_TRANSLATE_PARAGRAPHS);
    layout.AddCheckboxPair(IDC_TRANSLATE_ON_TOP, IDC_TRANSLATE_WINDOW_BORDER);

    HWND hFsLabel = GetDlgItem(hPage, IDC_TRANSLATE_SOURCE_FONT_SIZE_LABEL);
    HWND hFsEdit = GetDlgItem(hPage, IDC_TRANSLATE_SOURCE_FONT_SIZE);
    HWND hFsUnit = GetDlgItem(hPage, IDC_TRANSLATE_SOURCE_FONT_SIZE_UNIT);
    if (hFsLabel) MoveWindow(hFsLabel, layout.PadX(), layout.CurrentY() + layout.Scale(2), layout.LabelW(), layout.RowH(), TRUE);
    if (hFsEdit) MoveWindow(hFsEdit, layout.CtrlX(), layout.CurrentY(), layout.Scale(44), layout.RowH(), TRUE);
    if (hFsUnit) MoveWindow(hFsUnit, layout.CtrlX() + layout.Scale(50), layout.CurrentY() + layout.Scale(2), layout.Scale(24), layout.RowH(), TRUE);
    layout.AdvanceRow();
    layout.AddCheckboxPair(IDC_TRANSLATE_STREAMING, IDC_TRANSLATE_NAMING_CHIPS);
    layout.AddCheckboxPair(IDC_TRANSLATE_MINIMAL_OVERLAY, IDC_TRANSLATE_MINIMAL_AUTOHIDE);
    layout.AddCheckboxPair(IDC_TRANSLATE_PREPROCESS_NEWLINES, IDC_TRANSLATE_PREPROCESS_IDENTIFIERS);
    layout.AddCheckboxPair(IDC_TRANSLATE_PREPROCESS_COMMENTS, IDC_TRANSLATE_PREPROCESS_MARKDOWN);
    layout.AddCheckbox(IDC_TRANSLATE_OFFLINE_DICT_QUICK);
    layout.AddHotkeyRow(IDC_TRANSLATE_MINIMAL_HOTKEY_LABEL, IDC_TRANSLATE_MINIMAL_HOTKEY_EDIT, IDC_TRANSLATE_MINIMAL_HOTKEY_CLEAR);
    layout.Finish();
}

INT_PTR CALLBACK ZenCropPageProc(HWND hPage, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_INITDIALOG: {
        SettingsHotkeyDraft* hotkeyDraft = AttachHotkeyDraft(hPage, lParam);
        const HotkeySettings& hotkeys = DraftHotkeysOrShared(hotkeyDraft);
        SetDlgItemTextW(hPage, IDC_ZC_COLOR_LABEL, S::ColorLabel());
        SetDlgItemTextW(hPage, IDC_ZC_CHOOSE_COLOR, S::ChooseButton());
        SetDlgItemTextW(hPage, IDC_ZC_THICK_LABEL2, S::ThicknessLabel());
        SetDlgItemTextW(hPage, IDC_ZC_CROP_ON_TOP, S::CropOnTop());
        SetDlgItemTextW(hPage, IDC_ZC_REPARENT_LABEL, S::ReparentLabel());
        SetDlgItemTextW(hPage, IDC_ZC_THUMBNAIL_LABEL, S::ThumbnailLabel());
        SetDlgItemTextW(hPage, IDC_ZC_VIEWPORT_LABEL, S::ViewportLabel());
        SetDlgItemTextW(hPage, IDC_ZC_CLOSE_LABEL, S::CloseAllLabel());

        SettingsState* state = SettingsStateForPage(hPage);
        CheckDlgButton(hPage, IDC_ZC_CROP_ON_TOP,
            state ? (state->draft.pending.overlay.cropOnTop ? BST_CHECKED : BST_UNCHECKED)
                  : (GetSharedSettings().overlay.cropOnTop ? BST_CHECKED : BST_UNCHECKED));
        SendDlgItemMessageW(hPage, IDC_ZC_THICK_SLIDER, TBM_SETRANGE, TRUE, MAKELPARAM(1, 10));
        SendDlgItemMessageW(hPage, IDC_ZC_THICK_SLIDER, TBM_SETPOS, TRUE,
            state ? state->draft.pending.overlay.thickness : GetSharedSettings().overlay.thickness);
        UpdateZcSliderLabels(hPage);

        CreateHotkeyEdit(hPage, IDC_HK_REPARENT_EDIT, hotkeys.reparent);
        CreateHotkeyEdit(hPage, IDC_HK_THUMBNAIL_EDIT, hotkeys.thumbnail);
        CreateHotkeyEdit(hPage, IDC_HK_VIEWPORT_EDIT, hotkeys.viewport);
        CreateHotkeyEdit(hPage, IDC_HK_CLOSE_EDIT, hotkeys.closeReparent);

        RelayoutZenCropPage(hPage, GetPageDpi(hPage));
        return TRUE;
    }

    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* dis = (DRAWITEMSTRUCT*)lParam;
        if (dis->CtlID == IDC_ZC_COLOR_PREVIEW && dis->CtlType == ODT_STATIC) {
            SettingsState* state = SettingsStateForPage(hPage);
            COLORREF c = state ? state->draft.pending.overlay.color : GetSharedSettings().overlay.color;
            zencrop::ScopedHBRUSH brush(CreateSolidBrush(c));
            FillRect(dis->hDC, &dis->rcItem, brush.get());
            return TRUE;
        }
        return FALSE;
    }

    case WM_COMMAND: {
        if (HIWORD(wParam) == EN_CHANGE) {
            SettingsHotkeyDraft* draft = HotkeyDraftForPage(hPage);
            switch (LOWORD(wParam)) {
            case IDC_HK_REPARENT_EDIT:
                UpdateSettingsHotkeyDraft(draft,
                    &HotkeySettings::reparent,
                    GetHotkeyFromEdit(hPage, IDC_HK_REPARENT_EDIT));
                return TRUE;
            case IDC_HK_THUMBNAIL_EDIT:
                UpdateSettingsHotkeyDraft(draft,
                    &HotkeySettings::thumbnail,
                    GetHotkeyFromEdit(hPage, IDC_HK_THUMBNAIL_EDIT));
                return TRUE;
            case IDC_HK_VIEWPORT_EDIT:
                UpdateSettingsHotkeyDraft(draft,
                    &HotkeySettings::viewport,
                    GetHotkeyFromEdit(hPage, IDC_HK_VIEWPORT_EDIT));
                return TRUE;
            case IDC_HK_CLOSE_EDIT:
                UpdateSettingsHotkeyDraft(draft,
                    &HotkeySettings::closeReparent,
                    GetHotkeyFromEdit(hPage, IDC_HK_CLOSE_EDIT));
                return TRUE;
            }
        }
        if (LOWORD(wParam) == IDC_ZC_CHOOSE_COLOR) {
            SettingsState* state = SettingsStateForPage(hPage);
            COLORREF initColor = state ? state->draft.pending.overlay.color : GetSharedSettings().overlay.color;
            static COLORREF customColors[16] = {};
            CHOOSECOLORW cc = { sizeof(cc) };
            cc.hwndOwner = hPage;
            cc.rgbResult = initColor;
            cc.lpCustColors = customColors;
            cc.Flags = CC_FULLOPEN | CC_RGBINIT;
            if (ChooseColorW(&cc)) {
                if (state) state->draft.pending.overlay.color = cc.rgbResult;
                InvalidateRect(GetDlgItem(hPage, IDC_ZC_COLOR_PREVIEW), nullptr, TRUE);
                PropSheet_Changed(GetParent(hPage), hPage);
            }
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_ZC_CROP_ON_TOP) {
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        }
        switch (LOWORD(wParam)) {
        case IDC_HK_REPARENT_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_REPARENT_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::reparent, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_THUMBNAIL_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_THUMBNAIL_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::thumbnail, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_VIEWPORT_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_VIEWPORT_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::viewport, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_CLOSE_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_CLOSE_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::closeReparent, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        }
        break;
    }

    case WM_HSCROLL: {
        HWND slider = (HWND)lParam;
        if (slider == GetDlgItem(hPage, IDC_ZC_THICK_SLIDER)) {
            UpdateZcSliderLabels(hPage);
            PropSheet_Changed(GetParent(hPage), hPage);
        }
        return TRUE;
    }
    }
    return FALSE;
}

INT_PTR CALLBACK AotPageProc(HWND hPage, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_INITDIALOG: {
        SettingsHotkeyDraft* hotkeyDraft = AttachHotkeyDraft(hPage, lParam);
        const HotkeySettings& hotkeys = DraftHotkeysOrShared(hotkeyDraft);
        SetDlgItemTextW(hPage, IDC_AOT_SHOW_BORDER, S::AotShowBorder());
        SetDlgItemTextW(hPage, IDC_AOT_COLOR_MODE, S::AotCustomColor());
        SetDlgItemTextW(hPage, IDC_AOT_COLOR_LABEL, S::ColorLabel());
        SetDlgItemTextW(hPage, IDC_AOT_CHOOSE_COLOR, S::ChooseButton());
        SetDlgItemTextW(hPage, IDC_AOT_OPACITY_LABEL2, S::OpacityLabel());
        SetDlgItemTextW(hPage, IDC_AOT_THICK_LABEL2, S::ThicknessLabel());
        SetDlgItemTextW(hPage, IDC_AOT_ROUNDED, S::AotRounded());
        SetDlgItemTextW(hPage, IDC_AOT_INSET_LABEL, S::InsetLabel());
        SetDlgItemTextW(hPage, IDC_AOT_HOTKEY_LABEL, S::HotkeyLabel());

        SettingsState* state = SettingsStateForPage(hPage);
        CheckDlgButton(hPage, IDC_AOT_SHOW_BORDER,
            state ? (state->draft.pending.aot.showBorder ? BST_CHECKED : BST_UNCHECKED)
                  : (GetSharedSettings().aot.showBorder ? BST_CHECKED : BST_UNCHECKED));
        CheckDlgButton(hPage, IDC_AOT_COLOR_MODE,
            state ? (state->draft.pending.aot.customColor ? BST_CHECKED : BST_UNCHECKED)
                  : (GetSharedSettings().aot.customColor ? BST_CHECKED : BST_UNCHECKED));
        CheckDlgButton(hPage, IDC_AOT_ROUNDED,
            state ? (state->draft.pending.aot.roundedCorners ? BST_CHECKED : BST_UNCHECKED)
                  : (GetSharedSettings().aot.roundedCorners ? BST_CHECKED : BST_UNCHECKED));
        SendDlgItemMessageW(hPage, IDC_AOT_OPACITY_SLIDER, TBM_SETRANGE, TRUE, MAKELPARAM(1, 100));
        SendDlgItemMessageW(hPage, IDC_AOT_OPACITY_SLIDER, TBM_SETPOS, TRUE,
            state ? state->draft.pending.aot.opacity : GetSharedSettings().aot.opacity);
        SendDlgItemMessageW(hPage, IDC_AOT_THICK_SLIDER, TBM_SETRANGE, TRUE, MAKELPARAM(1, 20));
        SendDlgItemMessageW(hPage, IDC_AOT_THICK_SLIDER, TBM_SETPOS, TRUE,
            state ? state->draft.pending.aot.thickness : GetSharedSettings().aot.thickness);
        SendDlgItemMessageW(hPage, IDC_AOT_INSET_SLIDER, TBM_SETRANGE, TRUE, MAKELPARAM(0, 20));
        SendDlgItemMessageW(hPage, IDC_AOT_INSET_SLIDER, TBM_SETPOS, TRUE,
            state ? state->draft.pending.aot.inset : GetSharedSettings().aot.inset);
        UpdateAotSliderLabels(hPage);
        UpdateAotControls(hPage);

        CreateHotkeyEdit(hPage, IDC_HK_AOT_EDIT, hotkeys.alwaysOnTop);
        RelayoutAotPage(hPage, GetPageDpi(hPage));
        return TRUE;
    }

    case WM_DRAWITEM: {
        DRAWITEMSTRUCT* dis = (DRAWITEMSTRUCT*)lParam;
        if (dis->CtlID == IDC_AOT_COLOR_PREVIEW && dis->CtlType == ODT_STATIC) {
            SettingsState* state = SettingsStateForPage(hPage);
            bool customColor = IsDlgButtonChecked(hPage, IDC_AOT_COLOR_MODE) == BST_CHECKED;
            COLORREF c = customColor
                ? (state ? state->draft.pending.aot.color : GetSharedSettings().aot.color)
                : GetSystemAccentColor();
            int opacity = (int)SendDlgItemMessageW(hPage, IDC_AOT_OPACITY_SLIDER, TBM_GETPOS, 0, 0);
            BYTE alpha = (BYTE)(opacity * 255 / 100);
            BYTE r = WideUnpackR(static_cast<unsigned int>(c)), g = WideUnpackG(static_cast<unsigned int>(c)), b = WideUnpackB(static_cast<unsigned int>(c));
            BYTE blendR = (BYTE)((r * alpha + 255 * (255 - alpha)) / 255);
            BYTE blendG = (BYTE)((g * alpha + 255 * (255 - alpha)) / 255);
            BYTE blendB = (BYTE)((b * alpha + 255 * (255 - alpha)) / 255);
            zencrop::ScopedHBRUSH brush(CreateSolidBrush(RGB(blendR, blendG, blendB)));
            FillRect(dis->hDC, &dis->rcItem, brush.get());
            return TRUE;
        }
        return FALSE;
    }

    case WM_COMMAND: {
        if (LOWORD(wParam) == IDC_HK_AOT_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::alwaysOnTop,
                GetHotkeyFromEdit(hPage, IDC_HK_AOT_EDIT));
            return TRUE;
        }
        switch (LOWORD(wParam)) {
        case IDC_AOT_SHOW_BORDER:
        case IDC_AOT_COLOR_MODE:
        case IDC_AOT_ROUNDED:
            UpdateAotControls(hPage);
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;

        case IDC_AOT_CHOOSE_COLOR: {
            SettingsState* state = SettingsStateForPage(hPage);
            COLORREF initColor = state ? state->draft.pending.aot.color : GetSharedSettings().aot.color;
            static COLORREF customColors[16] = {};
            CHOOSECOLORW cc = { sizeof(cc) };
            cc.hwndOwner = hPage;
            cc.rgbResult = initColor;
            cc.lpCustColors = customColors;
            cc.Flags = CC_FULLOPEN | CC_RGBINIT;
            if (ChooseColorW(&cc)) {
                if (state) state->draft.pending.aot.color = cc.rgbResult;
                InvalidateRect(GetDlgItem(hPage, IDC_AOT_COLOR_PREVIEW), nullptr, TRUE);
                PropSheet_Changed(GetParent(hPage), hPage);
            }
            return TRUE;
        }
        case IDC_HK_AOT_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_AOT_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::alwaysOnTop, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        }
        break;
    }

    case WM_HSCROLL: {
        HWND slider = (HWND)lParam;
        if (slider == GetDlgItem(hPage, IDC_AOT_OPACITY_SLIDER) ||
            slider == GetDlgItem(hPage, IDC_AOT_THICK_SLIDER) ||
            slider == GetDlgItem(hPage, IDC_AOT_INSET_SLIDER)) {
            UpdateAotSliderLabels(hPage);
            InvalidateRect(GetDlgItem(hPage, IDC_AOT_COLOR_PREVIEW), nullptr, TRUE);
            PropSheet_Changed(GetParent(hPage), hPage);
        }
        return TRUE;
    }
    }
    return FALSE;
}

INT_PTR CALLBACK ScreenshotPageProc(HWND hPage, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_INITDIALOG: {
        SettingsHotkeyDraft* hotkeyDraft = AttachHotkeyDraft(hPage, lParam);
        const HotkeySettings& hotkeys = DraftHotkeysOrShared(hotkeyDraft);
        const bool zh = S::IsChinese();
        SetDlgItemTextW(hPage, IDC_SS_FORMAT_LABEL, zh ? L"\u683C\u5F0F\uFF1A" : L"Format:");
        SetDlgItemTextW(hPage, IDC_SS_QUALITY_LABEL, zh ? L"\u4FDD\u5B58\u8D28\u91CF\uFF1A" : L"Save Quality:");
        SetDlgItemTextW(hPage, IDC_SS_QUICK_SAVE_LABEL, zh ? L"\u5FEB\u901F\u4FDD\u5B58\uFF1A" : L"Quick Save:");
        SetDlgItemTextW(hPage, IDC_SS_HOTKEY_LABEL, zh ? L"\u622A\u56FE\uFF1A" : L"Screenshot:");
        SetDlgItemTextW(hPage, IDC_SS_INCLUDE_CURSOR, zh ? L"\u5305\u542B\u5149\u6807" : L"Include cursor");
        SetDlgItemTextW(hPage, IDC_SS_ENABLE_COLOR_PICKER, zh ? L"\u542F\u7528\u53D6\u8272\u5668" : L"Enable color picker");
        SetDlgItemTextW(hPage, IDC_SS_DBLCLICK_LABEL, zh ? L"\u53CC\u51FB\u786E\u8BA4\u52A8\u4F5C\uFF1A" : L"Double-click:");
        SetDlgItemTextW(hPage, IDC_SS_DELAY_LABEL, zh ? L"\u5EF6\u65F6\u622A\u56FE\uFF1A" : L"Capture delay:");
        SetDlgItemTextW(hPage, IDC_SS_EXCLUDE_PINS, zh ? L"\u622A\u56FE\u65F6\u6682\u65F6\u9690\u85CF\u684C\u9762\u8D34\u56FE" : L"Hide pinned images during capture");
        SetDlgItemTextW(hPage, IDC_SS_PIN_DBLCLICK_LABEL, zh ? L"\u8D34\u56FE\u53CC\u51FB\uFF1A" : L"Pin double-click:");
        SetDlgItemTextW(hPage, IDC_SS_PIN_MIDCLICK_LABEL, zh ? L"\u8D34\u56FE\u4E2D\u952E\uFF1A" : L"Pin middle-click:");
        SetDlgItemTextW(hPage, IDC_SS_PIN_KEEP_ANNOTATIONS, zh ? L"\u8D34\u56FE\u4FDD\u7559\u53EF\u7F16\u8F91\u77E2\u91CF\u6807\u6CE8" : L"Keep editable vector annotations on pins");
        SetDlgItemTextW(hPage, IDC_SS_SYNC_TOOL_COLORS, zh ? L"\u540C\u6B65\u6807\u6CE8\u5DE5\u5177\u989C\u8272" : L"Sync tool colors");
        SetDlgItemTextW(hPage, IDC_SS_SHOW_GUIDES, zh ? L"\u663E\u793A\u5341\u5B57/\u4E09\u7B49\u5206\u8F85\u52A9\u7EBF" : L"Show crop guides");
        SetDlgItemTextW(hPage, IDC_SS_FOCUSED_HOTKEY_LABEL, zh ? L"\u76F4\u622A\u805A\u7126\u7A97\u53E3\uFF1A" : L"Focused window:");
        SetDlgItemTextW(hPage, IDC_SS_FULLSCREEN_HOTKEY_LABEL, zh ? L"\u76F4\u622A\u5F53\u524D\u5168\u5C4F\uFF1A" : L"Current fullscreen:");
        SetDlgItemTextW(hPage, IDC_SS_DELAY_HOTKEY_LABEL, zh ? L"\u5EF6\u65F6\u622A\u56FE\u70ED\u952E\uFF1A" : L"Delayed capture:");
        SetDlgItemTextW(hPage, IDC_SS_PIN_CLIPBOARD_HOTKEY_LABEL, zh ? L"\u8D34\u5165\u526A\u8D34\u677F\uFF1A" : L"Pin clipboard:");
        SetDlgItemTextW(hPage, IDC_SS_PIN_CLICKTHROUGH_HOTKEY_LABEL, zh ? L"\u5207\u6362\u8D34\u56FE\u7A7F\u900F\uFF1A" : L"Toggle pin click-through:");
        SetDlgItemTextW(hPage, IDC_SS_LONGSHOT_INIT_LABEL, zh ? L"\u957F\u622A\u56FE\u542F\u52A8\uFF1A" : L"LongShot start:");
        SetDlgItemTextW(hPage, IDC_SS_LONGSHOT_AUTOCROP, zh ? L"\u53CD\u5411\u6EDA\u52A8\u65F6\u81EA\u52A8\u88C1\u526A"
            : L"Auto crop on reverse scroll");

        HWND hFormat = GetDlgItem(hPage, IDC_SS_FORMAT);
        SendMessageW(hFormat, CB_ADDSTRING, 0, (LPARAM)L"PNG");
        SendMessageW(hFormat, CB_ADDSTRING, 0, (LPARAM)L"JPEG");
        SendMessageW(hFormat, CB_ADDSTRING, 0, (LPARAM)L"BMP");
        SendMessageW(hFormat, CB_ADDSTRING, 0, (LPARAM)L"WebP");
        SendMessageW(hFormat, CB_ADDSTRING, 0, (LPARAM)L"AVIF");
        // I18N：页面重建时必须读草稿，而不是磁盘上的已应用值；否则切换语言会把
        // 用户刚改、尚未 Apply 的选择重置回旧值，并在下次 Apply 时写回旧值。
        SettingsState* pageState = SettingsStateForPage(hPage);
        const ScreenshotSettings& ss = pageState
            ? pageState->draft.pending.screenshot
            : GetSharedSettings().screenshot;
        int formatSel = 0;
        if (ss.format == ScreenshotFormat::Jpeg) formatSel = 1;
        else if (ss.format == ScreenshotFormat::Bmp) formatSel = 2;
        else if (ss.format == ScreenshotFormat::WebP) formatSel = 3;
        else if (ss.format == ScreenshotFormat::Avif) formatSel = 4;
        SendMessageW(hFormat, CB_SETCURSEL, formatSel, 0);

        SendDlgItemMessageW(hPage, IDC_SS_QUALITY, TBM_SETRANGE, TRUE, MAKELPARAM(1, 100));
        SendDlgItemMessageW(hPage, IDC_SS_QUALITY, TBM_SETPOS, TRUE, ss.jpegQuality);
        SetDlgItemTextW(hPage, IDC_SS_QUICK_SAVE_DIR, ss.quickSaveDir.c_str());
        CheckDlgButton(hPage, IDC_SS_INCLUDE_CURSOR,
            ss.includeCursor ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hPage, IDC_SS_ENABLE_COLOR_PICKER,
            ss.hoverMagnifierEnabled ? BST_CHECKED : BST_UNCHECKED);
        HWND hDblClick = GetDlgItem(hPage, IDC_SS_DBLCLICK_COMBO);
        SendMessageW(hDblClick, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u65E0\u52A8\u4F5C" : L"None"));
        SendMessageW(hDblClick, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u590D\u5236\u5E76\u5B8C\u6210" : L"Copy and finish"));
        SendMessageW(hDblClick, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u8D34\u56FE\u5230\u5C4F\u5E55" : L"Pin to screen"));
        SendMessageW(hDblClick, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u8BC6\u522B\u6587\u5B57\u5E76\u590D\u5236" : L"OCR and copy"));
        SendMessageW(hDblClick, CB_SETCURSEL, (std::clamp)(ss.doubleClickAction, 0, 3), 0);

        HWND hDelay = GetDlgItem(hPage, IDC_SS_DELAY_COMBO);
        SendMessageW(hDelay, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u65E0\u5EF6\u65F6 (0 \u79D2)" : L"No delay (0s)"));
        SendMessageW(hDelay, CB_ADDSTRING, 0, (LPARAM)(zh ? L"3 \u79D2 (\u5BF9\u6240\u6709\u622A\u56FE\u70ED\u952E\u751F\u6548)" : L"3s (all capture hotkeys)"));
        SendMessageW(hDelay, CB_ADDSTRING, 0, (LPARAM)(zh ? L"5 \u79D2 (\u5BF9\u6240\u6709\u622A\u56FE\u70ED\u952E\u751F\u6548)" : L"5s (all capture hotkeys)"));
        int delaySel = 0;
        if (ss.captureDelayMs >= 4500) delaySel = 2;
        else if (ss.captureDelayMs >= 1500) delaySel = 1;
        SendMessageW(hDelay, CB_SETCURSEL, delaySel, 0);
        CheckDlgButton(hPage, IDC_SS_EXCLUDE_PINS,
            ss.excludePinsDuringCapture ? BST_CHECKED : BST_UNCHECKED);

        HWND hPinDbl = GetDlgItem(hPage, IDC_SS_PIN_DBLCLICK_COMBO);
        SendMessageW(hPinDbl, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u5173\u95ED\u8D34\u56FE" : L"Close pin"));
        SendMessageW(hPinDbl, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u8FDB\u5165\u6807\u6CE8\u7F16\u8F91" : L"Edit annotations"));
        SendMessageW(hPinDbl, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u91CD\u7F6E\u7F29\u653E 100%" : L"Reset zoom 100%"));
        SendMessageW(hPinDbl, CB_SETCURSEL, (std::clamp)(ss.pinDoubleClickAction, 0, 2), 0);

        HWND hPinMid = GetDlgItem(hPage, IDC_SS_PIN_MIDCLICK_COMBO);
        SendMessageW(hPinMid, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u5207\u6362\u7F29\u7565\u56FE" : L"Toggle thumbnail"));
        SendMessageW(hPinMid, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u5173\u95ED\u8D34\u56FE" : L"Close pin"));
        SendMessageW(hPinMid, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u8FDB\u5165\u6807\u6CE8\u7F16\u8F91" : L"Edit annotations"));
        SendMessageW(hPinMid, CB_SETCURSEL, (std::clamp)(ss.pinMiddleClickAction, 0, 2), 0);

        CheckDlgButton(hPage, IDC_SS_PIN_KEEP_ANNOTATIONS,
            ss.pinKeepEditableAnnotations ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hPage, IDC_SS_SYNC_TOOL_COLORS,
            ss.screenshotSyncToolColors ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(hPage, IDC_SS_SHOW_GUIDES,
            ss.screenshotShowCropGuides ? BST_CHECKED : BST_UNCHECKED);

        HWND hLsInit = GetDlgItem(hPage, IDC_SS_LONGSHOT_INIT);
        SendMessageW(hLsInit, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u7B49\u5F85\u5F00\u59CB" : L"Wait for Start"));
        SendMessageW(hLsInit, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u5782\u76F4\u81EA\u52A8\u5F00\u59CB" : L"Vertical auto-start"));
        SendMessageW(hLsInit, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u6C34\u5E73\u81EA\u52A8\u5F00\u59CB" : L"Horizontal auto-start"));
        SendMessageW(hLsInit, CB_ADDSTRING, 0, (LPARAM)(zh ? L"\u4EC5\u663E\u793A\u5F00\u59CB/\u505C\u6B62" : L"Show Start/Stop only"));
        int lsInit = ss.longShotAfterInitAction;
        if (lsInit < 0 || lsInit > 3) lsInit = 0;
        SendMessageW(hLsInit, CB_SETCURSEL, lsInit, 0);
        CheckDlgButton(hPage, IDC_SS_LONGSHOT_AUTOCROP,
            ss.longShotAutoCrop ? BST_CHECKED : BST_UNCHECKED);

        CreateHotkeyEdit(hPage, IDC_HK_SCREENSHOT_EDIT, hotkeys.screenshot);
        CreateHotkeyEdit(hPage, IDC_HK_SS_FOCUSED_EDIT, hotkeys.screenshotFocusedWindow);
        CreateHotkeyEdit(hPage, IDC_HK_SS_FULLSCREEN_EDIT, hotkeys.screenshotFullscreen);
        CreateHotkeyEdit(hPage, IDC_HK_SS_DELAY_EDIT, hotkeys.screenshotDelay);
        CreateHotkeyEdit(hPage, IDC_HK_SS_PIN_CLIPBOARD_EDIT, hotkeys.pinClipboard);
        CreateHotkeyEdit(hPage, IDC_HK_SS_PIN_CLICKTHROUGH_EDIT, hotkeys.toggleAllPinsClickThrough);
        UpdateScreenshotControls(hPage);
        RelayoutScreenshotPage(hPage, GetPageDpi(hPage));
        return TRUE;
    }

    case WM_COMMAND: {
        if (LOWORD(wParam) == IDC_HK_SCREENSHOT_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshot,
                GetHotkeyFromEdit(hPage, IDC_HK_SCREENSHOT_EDIT));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_HK_SS_FOCUSED_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshotFocusedWindow,
                GetHotkeyFromEdit(hPage, IDC_HK_SS_FOCUSED_EDIT));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_HK_SS_FULLSCREEN_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshotFullscreen,
                GetHotkeyFromEdit(hPage, IDC_HK_SS_FULLSCREEN_EDIT));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_HK_SS_DELAY_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshotDelay,
                GetHotkeyFromEdit(hPage, IDC_HK_SS_DELAY_EDIT));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_HK_SS_PIN_CLIPBOARD_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::pinClipboard,
                GetHotkeyFromEdit(hPage, IDC_HK_SS_PIN_CLIPBOARD_EDIT));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_HK_SS_PIN_CLICKTHROUGH_EDIT &&
            HIWORD(wParam) == EN_CHANGE) {
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::toggleAllPinsClickThrough,
                GetHotkeyFromEdit(hPage, IDC_HK_SS_PIN_CLICKTHROUGH_EDIT));
            return TRUE;
        }
        switch (LOWORD(wParam)) {
        case IDC_SS_FORMAT:
            if (HIWORD(wParam) == CBN_SELCHANGE) {
                UpdateScreenshotControls(hPage);
                PropSheet_Changed(GetParent(hPage), hPage);
            }
            return TRUE;
        case IDC_SS_LONGSHOT_INIT:
        case IDC_SS_DBLCLICK_COMBO:
        case IDC_SS_DELAY_COMBO:
        case IDC_SS_PIN_DBLCLICK_COMBO:
        case IDC_SS_PIN_MIDCLICK_COMBO:
            if (HIWORD(wParam) == CBN_SELCHANGE) {
                PropSheet_Changed(GetParent(hPage), hPage);
            }
            return TRUE;
        case IDC_SS_QUICK_SAVE_DIR:
            if (HIWORD(wParam) == EN_CHANGE) {
                PropSheet_Changed(GetParent(hPage), hPage);
            }
            return TRUE;
        case IDC_SS_QUICK_SAVE_BROWSE: {
            wchar_t current[MAX_PATH] = {};
            GetDlgItemTextW(hPage, IDC_SS_QUICK_SAVE_DIR, current, MAX_PATH);
            std::wstring picked;
            if (BrowseFolderForSettings(hPage, current,
                S::IsChinese() ? L"\u9009\u62E9\u5FEB\u901F\u4FDD\u5B58\u6587\u4EF6\u5939" : L"Select Quick Save Folder",
                picked)) {
                SetDlgItemTextW(hPage, IDC_SS_QUICK_SAVE_DIR, picked.c_str());
                PropSheet_Changed(GetParent(hPage), hPage);
            }
            return TRUE;
        }
        case IDC_SS_INCLUDE_CURSOR:
        case IDC_SS_ENABLE_COLOR_PICKER:
        case IDC_SS_LONGSHOT_AUTOCROP:
        case IDC_SS_EXCLUDE_PINS:
        case IDC_SS_PIN_KEEP_ANNOTATIONS:
        case IDC_SS_SYNC_TOOL_COLORS:
        case IDC_SS_SHOW_GUIDES:
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_SCREENSHOT_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_SCREENSHOT_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshot, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_SS_FOCUSED_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_SS_FOCUSED_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshotFocusedWindow, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_SS_FULLSCREEN_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_SS_FULLSCREEN_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshotFullscreen, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_SS_DELAY_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_SS_DELAY_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::screenshotDelay, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_SS_PIN_CLIPBOARD_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_SS_PIN_CLIPBOARD_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::pinClipboard, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        case IDC_HK_SS_PIN_CLICKTHROUGH_CLEAR:
            ClearHotkeyEdit(hPage, IDC_HK_SS_PIN_CLICKTHROUGH_EDIT);
            UpdateSettingsHotkeyDraft(HotkeyDraftForPage(hPage),
                &HotkeySettings::toggleAllPinsClickThrough, {});
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        }
        break;
    }

    case WM_HSCROLL: {
        HWND slider = (HWND)lParam;
        if (slider == GetDlgItem(hPage, IDC_SS_QUALITY)) {
            UpdateScreenshotControls(hPage);
            PropSheet_Changed(GetParent(hPage), hPage);
        }
        return TRUE;
    }
    }
    return FALSE;
}

INT_PTR CALLBACK GeneralPageProc(HWND hPage, UINT uMsg, WPARAM wParam, LPARAM lParam) {
    switch (uMsg) {
    case WM_INITDIALOG: {
        HWND hCombo = GetDlgItem(hPage, IDC_GEN_LANGUAGE);
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)S::LangAuto());
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)S::LangEnglish());
        SendMessageW(hCombo, CB_ADDSTRING, 0, (LPARAM)S::LangChinese());

        auto* state = SettingsStateForPage(hPage);
        auto currentLang = state ? state->draft.pending.general.language.value : GetSharedSettings().general.language.value;
        int sel = 0;
        switch (currentLang) {
        case AppLanguage::English: sel = 1; break;
        case AppLanguage::Chinese: sel = 2; break;
        default: sel = 0; break;
        }
        SendMessageW(hCombo, CB_SETCURSEL, sel, 0);

        SetDlgItemTextW(hPage, IDC_GEN_LANGUAGE_LABEL, S::LanguageLabel());
        SetDlgItemTextW(hPage, IDC_GEN_START_WITH_WINDOWS, S::StartWithWindows());
        SetDlgItemTextW(hPage, IDC_GEN_COMPANION_LABEL, S::CompanionLabel());
        SetDlgItemTextW(hPage, IDC_GEN_COMPANION_HINT, S::CompanionHint());
        SetDlgItemTextW(hPage, IDC_GEN_COMPANION_OPEN_FOLDER, S::CompanionOpenFolder());
        SetDlgItemTextW(hPage, IDC_GEN_COMPANION_REGISTER, S::CompanionRegister());
        SetDlgItemTextW(hPage, IDC_GEN_COMPANION_UNPAIR, S::CompanionUnpair());
        UpdateGeneralCompanionStatus(hPage);
        CheckDlgButton(hPage, IDC_GEN_START_WITH_WINDOWS,
            state ? (state->draft.startupPending ? BST_CHECKED : BST_UNCHECKED)
                  : (QueryZenCropStartupRegistration().registered ? BST_CHECKED : BST_UNCHECKED));
        RelayoutGeneralPage(hPage, GetPageDpi(hPage));
        return TRUE;
    }
    case WM_COMMAND:
        if (LOWORD(wParam) == IDC_GEN_COMPANION_REGISTER && HIWORD(wParam) == BN_CLICKED) {
            const auto result = zencrop::RegisterBrowserCompanionBridge(zencrop::GetBrowserCompanionManifestPath());
            UpdateGeneralCompanionStatus(hPage);
            MessageBoxW(hPage, result ? S::CompanionRegistrationSucceeded() : result.error().c_str(),
                S::CompanionLabel(), MB_OK | (result ? MB_ICONINFORMATION : MB_ICONERROR));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_GEN_COMPANION_UNPAIR && HIWORD(wParam) == BN_CLICKED) {
            // Revocation touches the DPAPI store and closes sockets, so it runs here
            // rather than on a path the 100 ms selection budget depends on. A failure is
            // reported as a failure: nothing is half-revoked behind a success dialog.
            const auto revoked = browser_companion::Bridge::Instance().RevokePairings();
            UpdateGeneralCompanionStatus(hPage);
            MessageBoxW(hPage, revoked ? S::CompanionUnpairSucceeded() : revoked.error().c_str(),
                revoked ? S::CompanionLabel() : S::CompanionUnpairUnavailable(),
                MB_OK | (revoked ? MB_ICONINFORMATION : MB_ICONERROR));
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_GEN_COMPANION_OPEN_FOLDER &&
            HIWORD(wParam) == BN_CLICKED) {
            wchar_t exePath[MAX_PATH] = {};
            if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
                std::wstring exeDir = WideExeDirFromModulePath(exePath);
                std::wstring companionDir = WideJoinPath(exeDir, L"extensions\\browser-companion");
                DWORD attrs = GetFileAttributesW(companionDir.c_str());
                const wchar_t* target = (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY))
                    ? companionDir.c_str()
                    : exeDir.c_str();
                ShellExecuteW(hPage, L"open", target, nullptr, nullptr, SW_SHOWNORMAL);
            }
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_GEN_LANGUAGE && HIWORD(wParam) == CBN_SELCHANGE) {
            int sel = (int)SendDlgItemMessageW(hPage, IDC_GEN_LANGUAGE, CB_GETCURSEL, 0, 0);
            AppLanguage::Value newLang = AppLanguage::Auto;
            if (sel == 1) newLang = AppLanguage::English;
            else if (sel == 2) newLang = AppLanguage::Chinese;

            auto* state = SettingsStateForPage(hPage);
            if (state) {
                state->draft.pending.general.language.value = newLang;
            }

            const bool chinesePreview = PreviewChineseForLanguage(newLang);
            const bool languageChanged = S::IsChinese() != chinesePreview;
            S::SetLanguage(chinesePreview);
            if (languageChanged) app::BroadcastLanguageChanged();

            if (state) {
                UpdateSettingsDialogStrings(state);
            }

            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        }
        if (LOWORD(wParam) == IDC_GEN_START_WITH_WINDOWS &&
            HIWORD(wParam) == BN_CLICKED) {
            PropSheet_Changed(GetParent(hPage), hPage);
            return TRUE;
        }
        return TRUE;
    case WM_SHOWWINDOW:
        if (wParam) UpdateGeneralCompanionStatus(hPage);
        return FALSE;
    }
    return FALSE;
}

void CollectGeneralPage(HWND page, SettingsDraft& draft) {
    int langSel = static_cast<int>(SendDlgItemMessageW(page, IDC_GEN_LANGUAGE, CB_GETCURSEL, 0, 0));
    draft.pending.general.language.value = langSel == 1 ? AppLanguage::English
        : langSel == 2 ? AppLanguage::Chinese : AppLanguage::Auto;
    draft.startupPending =
        IsDlgButtonChecked(page, IDC_GEN_START_WITH_WINDOWS) == BST_CHECKED;
}

void CollectZenCropPage(HWND page, SettingsDraft& draft) {
    draft.pending.overlay.thickness =
        static_cast<int>(SendDlgItemMessageW(page, IDC_ZC_THICK_SLIDER, TBM_GETPOS, 0, 0));
    draft.pending.overlay.cropOnTop =
        IsDlgButtonChecked(page, IDC_ZC_CROP_ON_TOP) == BST_CHECKED;
    draft.pending.hotkeys.reparent = GetHotkeyFromEdit(page, IDC_HK_REPARENT_EDIT);
    draft.pending.hotkeys.thumbnail = GetHotkeyFromEdit(page, IDC_HK_THUMBNAIL_EDIT);
    draft.pending.hotkeys.viewport = GetHotkeyFromEdit(page, IDC_HK_VIEWPORT_EDIT);
    draft.pending.hotkeys.closeReparent = GetHotkeyFromEdit(page, IDC_HK_CLOSE_EDIT);
}

void CollectAotPage(HWND page, SettingsDraft& draft) {
    draft.pending.aot.showBorder = IsDlgButtonChecked(page, IDC_AOT_SHOW_BORDER) == BST_CHECKED;
    draft.pending.aot.customColor = IsDlgButtonChecked(page, IDC_AOT_COLOR_MODE) == BST_CHECKED;
    draft.pending.aot.roundedCorners = IsDlgButtonChecked(page, IDC_AOT_ROUNDED) == BST_CHECKED;
    draft.pending.aot.opacity =
        static_cast<int>(SendDlgItemMessageW(page, IDC_AOT_OPACITY_SLIDER, TBM_GETPOS, 0, 0));
    draft.pending.aot.thickness =
        static_cast<int>(SendDlgItemMessageW(page, IDC_AOT_THICK_SLIDER, TBM_GETPOS, 0, 0));
    draft.pending.aot.inset =
        static_cast<int>(SendDlgItemMessageW(page, IDC_AOT_INSET_SLIDER, TBM_GETPOS, 0, 0));
    draft.pending.hotkeys.alwaysOnTop = GetHotkeyFromEdit(page, IDC_HK_AOT_EDIT);
}

void CollectScreenshotPage(HWND page, SettingsDraft& draft) {
    const int formatSel = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_FORMAT, CB_GETCURSEL, 0, 0));
    if (formatSel == 1) draft.pending.screenshot.format = ScreenshotFormat::Jpeg;
    else if (formatSel == 2) draft.pending.screenshot.format = ScreenshotFormat::Bmp;
    else if (formatSel == 3) draft.pending.screenshot.format = ScreenshotFormat::WebP;
    else if (formatSel == 4) draft.pending.screenshot.format = ScreenshotFormat::Avif;
    else draft.pending.screenshot.format = ScreenshotFormat::Png;
    const int quality = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_QUALITY, TBM_GETPOS, 0, 0));
    draft.pending.screenshot.jpegQuality = (std::clamp)(quality, 1, 100);
    draft.pending.screenshot.includeCursor =
        IsDlgButtonChecked(page, IDC_SS_INCLUDE_CURSOR) == BST_CHECKED;
    draft.pending.screenshot.hoverMagnifierEnabled =
        IsDlgButtonChecked(page, IDC_SS_ENABLE_COLOR_PICKER) == BST_CHECKED;
    const int dblSel = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_DBLCLICK_COMBO, CB_GETCURSEL, 0, 0));
    draft.pending.screenshot.doubleClickAction = (std::clamp)(dblSel, 0, 3);
    const int delaySel = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_DELAY_COMBO, CB_GETCURSEL, 0, 0));
    draft.pending.screenshot.captureDelayMs = delaySel == 2 ? 5000 : (delaySel == 1 ? 3000 : 0);
    draft.pending.screenshot.excludePinsDuringCapture =
        IsDlgButtonChecked(page, IDC_SS_EXCLUDE_PINS) == BST_CHECKED;
    const int pinDblSel = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_PIN_DBLCLICK_COMBO, CB_GETCURSEL, 0, 0));
    draft.pending.screenshot.pinDoubleClickAction = (std::clamp)(pinDblSel, 0, 2);
    const int pinMidSel = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_PIN_MIDCLICK_COMBO, CB_GETCURSEL, 0, 0));
    draft.pending.screenshot.pinMiddleClickAction = (std::clamp)(pinMidSel, 0, 2);
    draft.pending.screenshot.pinKeepEditableAnnotations =
        IsDlgButtonChecked(page, IDC_SS_PIN_KEEP_ANNOTATIONS) == BST_CHECKED;
    draft.pending.screenshot.screenshotSyncToolColors =
        IsDlgButtonChecked(page, IDC_SS_SYNC_TOOL_COLORS) == BST_CHECKED;
    draft.pending.screenshot.screenshotShowCropGuides =
        IsDlgButtonChecked(page, IDC_SS_SHOW_GUIDES) == BST_CHECKED;
    const int lsInit = static_cast<int>(SendDlgItemMessageW(page, IDC_SS_LONGSHOT_INIT, CB_GETCURSEL, 0, 0));
    draft.pending.screenshot.longShotAfterInitAction = (std::clamp)(lsInit, 0, 3);
    draft.pending.screenshot.longShotAutoCrop =
        IsDlgButtonChecked(page, IDC_SS_LONGSHOT_AUTOCROP) == BST_CHECKED;
    wchar_t quickDir[MAX_PATH] = {};
    GetDlgItemTextW(page, IDC_SS_QUICK_SAVE_DIR, quickDir, MAX_PATH);
    draft.pending.screenshot.quickSaveDir = TrimString(quickDir);
    draft.pending.hotkeys.screenshot = GetHotkeyFromEdit(page, IDC_HK_SCREENSHOT_EDIT);
    draft.pending.hotkeys.screenshotFocusedWindow = GetHotkeyFromEdit(page, IDC_HK_SS_FOCUSED_EDIT);
    draft.pending.hotkeys.screenshotFullscreen = GetHotkeyFromEdit(page, IDC_HK_SS_FULLSCREEN_EDIT);
    draft.pending.hotkeys.screenshotDelay = GetHotkeyFromEdit(page, IDC_HK_SS_DELAY_EDIT);
    draft.pending.hotkeys.pinClipboard = GetHotkeyFromEdit(page, IDC_HK_SS_PIN_CLIPBOARD_EDIT);
    draft.pending.hotkeys.toggleAllPinsClickThrough = GetHotkeyFromEdit(page, IDC_HK_SS_PIN_CLICKTHROUGH_EDIT);
}

} // namespace settings_ui

namespace {

struct RecordingSettingsDialogState {
    HWND outline;
    RECT lastOutline{};
    RECT lastDialog{};
    SettingsDraft draft;
};

constexpr UINT_PTR kRecordingPlacementTimer = 1;

void FollowRecordingOutline(HWND dialog, RecordingSettingsDialogState& state) {
    RECT anchor{}, window{};
    if (!GetWindowRect(state.outline, &anchor) || !GetWindowRect(dialog, &window)) return;
    if (EqualRect(&anchor, &state.lastOutline) && EqualRect(&window, &state.lastDialog)) return;
    PositionWindowOutsideAnchor(dialog, state.outline);
    state.lastOutline = anchor;
    GetWindowRect(dialog, &state.lastDialog);
}

int ReadRecordingChoice(HWND dialog, int id, int fallback) {
    const auto index = SendDlgItemMessageW(dialog, id, CB_GETCURSEL, 0, 0);
    if (index == CB_ERR) return fallback;
    const auto choice = SendDlgItemMessageW(dialog, id, CB_GETITEMDATA, index, 0);
    return choice == CB_ERR ? fallback : static_cast<int>(choice);
}

void UpdateRecordingCodecNote(HWND dialog) {
    using Codec = zencrop::capture::ScreenRecordingCodec;
    const auto codec = static_cast<Codec>(ReadRecordingChoice(dialog, IDC_RECORDING_CODEC, 0));
    const bool zh = S::IsChinese();
    const wchar_t* text = zh ? L"\u53ef\u7528\u65f6\u4f18\u5148\u4f7f\u7528\u786c\u4ef6\u7f16\u7801\u3002"
                             : L"Uses hardware encoding when available.";
    if (codec == Codec::Hevc) {
        text = zh ? L"\u5f00\u5f55\u65f6\u68c0\u67e5 Windows \u7f16\u7801\u5668\u3002" : L"Windows encoder checked at start.";
    } else if (codec == Codec::Av1) {
        text = zh ? L"\u65e0\u539f\u751f AV1 \u65f6\uff0c\u7531 FFmpeg \u5728\u505c\u6b62\u540e\u8f6c\u7801\u3002"
                  : L"Without a native encoder, FFmpeg exports after stop.";
    }
    SetDlgItemTextW(dialog, IDC_RECORDING_CODEC_NOTE, text);
}

void UpdateRecordingQualityLabel(HWND dialog) {
    const auto value = SendDlgItemMessageW(dialog, IDC_RECORDING_VIDEO_QUALITY, TBM_GETPOS, 0, 0);
    const auto text = std::to_wstring(value) + L"%";
    SetDlgItemTextW(dialog, IDC_RECORDING_QUALITY_VALUE, text.c_str());
}

INT_PTR CALLBACK RecordingSettingsProc(HWND dialog, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<RecordingSettingsDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (msg == WM_INITDIALOG) {
        state = reinterpret_cast<RecordingSettingsDialogState*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        const auto& settings = state->draft.baseline.screenshot;
        const auto populate = [&](int id, std::initializer_list<int> values, int current, const wchar_t* suffix) {
            const auto insert = [&](int value) {
                const auto text = std::to_wstring(value) + suffix;
                const auto index = SendDlgItemMessageW(dialog, id, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
                if (index < 0) return;
                SendDlgItemMessageW(dialog, id, CB_SETITEMDATA, index, value);
                if (value == current) SendDlgItemMessageW(dialog, id, CB_SETCURSEL, index, 0);
            };
            for (int value : values) insert(value);
            if (std::ranges::find(values, current) == values.end()) insert(current);
        };
        populate(IDC_RECORDING_VIDEO_HEIGHT, {480, 720, 1080}, settings.recordingVideoHeight, L"p");
        populate(IDC_RECORDING_VIDEO_FPS, {24, 30, 60}, settings.recordingVideoFps, L" fps");
        SendDlgItemMessageW(dialog, IDC_RECORDING_VIDEO_QUALITY, TBM_SETRANGE, TRUE, MAKELPARAM(20, 100));
        SendDlgItemMessageW(dialog, IDC_RECORDING_VIDEO_QUALITY, TBM_SETPAGESIZE, 0, 10);
        SendDlgItemMessageW(dialog, IDC_RECORDING_VIDEO_QUALITY, TBM_SETPOS, TRUE, settings.recordingVideoQuality);
        UpdateRecordingQualityLabel(dialog);
        const wchar_t* codecs[]{L"H.264 (AVC)", L"H.265 (HEVC)", L"AV1"};
        for (size_t i = 0; i < std::size(codecs); ++i) {
            const auto index = SendDlgItemMessageW(dialog, IDC_RECORDING_CODEC, CB_ADDSTRING, 0,
                reinterpret_cast<LPARAM>(codecs[i]));
            if (index < 0) continue;
            SendDlgItemMessageW(dialog, IDC_RECORDING_CODEC, CB_SETITEMDATA, index, i);
            if (static_cast<int>(i) == settings.recordingVideoCodec) {
                SendDlgItemMessageW(dialog, IDC_RECORDING_CODEC, CB_SETCURSEL, index, 0);
            }
        }
        populate(IDC_RECORDING_GIF_HEIGHT, {360, 540, 720}, settings.recordingGifHeight, L"p");
        populate(IDC_RECORDING_GIF_FPS, {5, 10, 15}, settings.recordingGifFps, L" fps");
        CheckDlgButton(dialog, IDC_RECORDING_GIF_LOOP, settings.recordingGifLoop ? BST_CHECKED : BST_UNCHECKED);
        CheckDlgButton(dialog, IDC_RECORDING_NOTIFY_ON_SAVE, settings.recordingNotifyOnSave ? BST_CHECKED : BST_UNCHECKED);
        if (S::IsChinese()) {
            SetWindowTextW(dialog, L"\u5c4f\u5e55\u5f55\u5236\u8bbe\u7f6e");
            SetDlgItemTextW(dialog, IDC_RECORDING_VIDEO_SIZE_LABEL, L"\u5206\u8fa8\u7387\u4e0a\u9650");
            SetDlgItemTextW(dialog, IDC_RECORDING_GIF_SIZE_LABEL, L"\u5206\u8fa8\u7387\u4e0a\u9650");
            SetDlgItemTextW(dialog, IDC_RECORDING_VIDEO_FPS_LABEL, L"\u5e27\u7387");
            SetDlgItemTextW(dialog, IDC_RECORDING_GIF_FPS_LABEL, L"\u5e27\u7387");
            SetDlgItemTextW(dialog, IDC_RECORDING_QUALITY_LABEL, L"\u89c6\u9891\u753b\u8d28");
            SetDlgItemTextW(dialog, IDC_RECORDING_CODEC_LABEL, L"\u89c6\u9891\u7f16\u7801");
            SetDlgItemTextW(dialog, IDC_RECORDING_GIF_LOOP, L"\u5faa\u73af\u64ad\u653e");
            SetDlgItemTextW(dialog, IDOK, L"\u5b8c\u6210");
            SetDlgItemTextW(dialog, IDCANCEL, L"\u53d6\u6d88");
            SetDlgItemTextW(dialog, IDC_RECORDING_GIF_LABEL, L"\u52a8\u56fe (GIF / APNG / WebP)");
        }
        if (S::IsChinese()) {
            SetDlgItemTextW(dialog, IDC_RECORDING_ANIMATION_NOTE, L"\u6700\u591a 60 \u79d2\uff0c\u65e0\u97f3\u8f68");
            SetDlgItemTextW(dialog, IDC_RECORDING_NOTIFY_ON_SAVE, L"\u4fdd\u5b58\u540e\u663e\u793a\u63d0\u793a");
        }
        UpdateRecordingCodecNote(dialog);
        FollowRecordingOutline(dialog, *state);
        SetTimer(dialog, kRecordingPlacementTimer, 33, nullptr);
        return TRUE;
    }
    if (!state) return FALSE;
    if (msg == WM_HSCROLL && reinterpret_cast<HWND>(lParam) == GetDlgItem(dialog, IDC_RECORDING_VIDEO_QUALITY)) {
        UpdateRecordingQualityLabel(dialog);
        return TRUE;
    }
    if (msg == WM_TIMER && wParam == kRecordingPlacementTimer) {
        if (!IsWindow(state->outline)) EndDialog(dialog, IDCANCEL);
        else FollowRecordingOutline(dialog, *state);
        return TRUE;
    }
    if (msg == WM_DISPLAYCHANGE || msg == WM_SETTINGCHANGE) {
        state->lastOutline = {};
        return FALSE;
    }
    if (msg != WM_COMMAND) return FALSE;
    if (LOWORD(wParam) == IDC_RECORDING_CODEC && HIWORD(wParam) == CBN_SELCHANGE) {
        UpdateRecordingCodecNote(dialog);
        return TRUE;
    }
    if (LOWORD(wParam) == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wParam) != IDOK) return FALSE;

    auto& draft = state->draft;
    auto& settings = draft.pending.screenshot;
    const auto selected = [&](int id, int& value) {
        value = ReadRecordingChoice(dialog, id, value);
    };
    selected(IDC_RECORDING_VIDEO_HEIGHT, settings.recordingVideoHeight);
    selected(IDC_RECORDING_VIDEO_FPS, settings.recordingVideoFps);
    settings.recordingVideoQuality = static_cast<int>(
        SendDlgItemMessageW(dialog, IDC_RECORDING_VIDEO_QUALITY, TBM_GETPOS, 0, 0));
    selected(IDC_RECORDING_CODEC, settings.recordingVideoCodec);
    selected(IDC_RECORDING_GIF_HEIGHT, settings.recordingGifHeight);
    selected(IDC_RECORDING_GIF_FPS, settings.recordingGifFps);
    settings.recordingGifLoop = IsDlgButtonChecked(dialog, IDC_RECORDING_GIF_LOOP) == BST_CHECKED;
    settings.recordingNotifyOnSave = IsDlgButtonChecked(dialog, IDC_RECORDING_NOTIFY_ON_SAVE) == BST_CHECKED;
    const auto result = CommitSettingsPatch(draft);
    if (result.status == SettingsCommitStatus::Success) {
        EndDialog(dialog, IDOK);
    } else {
        MessageBoxW(dialog, S::IsChinese() ? L"\u65e0\u6cd5\u4fdd\u5b58\u5f55\u5236\u8bbe\u7f6e\u3002"
            : L"Could not save the recording settings.", L"ZenCrop", MB_OK | MB_ICONERROR);
    }
    return TRUE;
}

HRESULT PickRecordingDirectory(HWND owner, const wchar_t* initialDirectory) {
    using Microsoft::WRL::ComPtr;
    ComPtr<IFileOpenDialog> dialog;
    HRESULT hr = CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog));
    if (FAILED(hr)) return hr;
    DWORD flags = 0;
    if (FAILED(hr = dialog->GetOptions(&flags)) ||
        FAILED(hr = dialog->SetOptions(flags | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR))) return hr;
    dialog->SetTitle(S::IsChinese() ? L"\u9009\u62e9\u5f55\u50cf\u6587\u4ef6\u5939" : L"Choose recording folder");
    ComPtr<IShellItem> initial;
    if (*initialDirectory && SUCCEEDED(SHCreateItemFromParsingName(initialDirectory, nullptr, IID_PPV_ARGS(&initial)))) {
        dialog->SetFolder(initial.Get());
    }
    SettingsDraft draft;
    draft.baseline.screenshot = LoadScreenshotSettings();
    draft.pending = draft.baseline;
    if (FAILED(hr = dialog->Show(owner))) return hr;
    ComPtr<IShellItem> selected;
    PWSTR path = nullptr;
    if (FAILED(hr = dialog->GetResult(&selected)) || FAILED(hr = selected->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        return hr;
    }
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> owned(path, CoTaskMemFree);
    draft.pending.screenshot.recordingDirectory = owned.get();
    return CommitSettingsPatch(draft).status == SettingsCommitStatus::Success ? S_OK : E_FAIL;
}

} // namespace

void ShowRecordingSettingsDialog(HWND parent, HWND outline) {
    RecordingSettingsDialogState state{outline};
    state.draft.baseline.screenshot = LoadScreenshotSettings();
    state.draft.pending = state.draft.baseline;
    DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_RECORDING_SETTINGS), parent,
        RecordingSettingsProc, reinterpret_cast<LPARAM>(&state));
}

void ShowRecordingFolderDialog(HWND parent, const wchar_t* initialDirectory) {
    const HRESULT hr = PickRecordingDirectory(parent, initialDirectory);
    if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_CANCELLED) && IsWindow(parent)) {
        MessageBoxW(parent, S::IsChinese() ? L"\u65e0\u6cd5\u4fdd\u5b58\u5f55\u50cf\u6587\u4ef6\u5939\u3002"
            : L"Could not save the recording folder.", L"ZenCrop", MB_OK | MB_ICONERROR);
    }
}
