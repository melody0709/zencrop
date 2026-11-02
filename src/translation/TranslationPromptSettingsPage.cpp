#include "TranslationPromptSettingsPage.h"

#include "TranslationComboUtils.h"
#include "TranslationPromptComposer.h"
#include "TranslationSettingsCodec.h"
#include "TranslationTextUtils.h"
#include "core/AppMessages.h"
#include "core/Settings.h"
#include "core/Strings.h"
#include "core/Utils.h"

#include <algorithm>
#include <atomic>
#include <string>
#include <vector>

namespace translation {
namespace {

struct State {
    TranslationSettings baseline;
    TranslationSettings pending;
    // CBN_SELCHANGE is delivered after the combo selection has moved. Track
    // the profile whose controls are currently rendered so edits are saved
    // to the previous prompt before rendering the newly selected one.
    std::wstring renderedPromptId;
    std::vector<std::wstring*> ids;
};

std::wstring Read(HWND h, int id) {
HWND c = GetDlgItem(h, id);
if (!c) return {};
int n = GetWindowTextLengthW(c);
if (n <= 0) return {};
std::wstring s(static_cast<size_t>(n) + 1, L'\0');
const int copied = GetWindowTextW(c, s.data(), n + 1);
if (copied <= 0) return {};
s.resize(static_cast<size_t>(copied));
return s;
}

void Set(HWND h, int id, const std::wstring& s) { SetDlgItemTextW(h, id, s.c_str()); }

std::wstring NewId() {
    static std::atomic<unsigned long long> seq{1};
    return L"prompt." + std::to_wstring(GetTickCount64()) + L"." + std::to_wstring(seq++);
}

void Fill(HWND h, State& s) {
    HWND combo = GetDlgItem(h, IDC_PROMPT_PROFILE);
    for (auto* p : s.ids) delete p;
    s.ids.clear();
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    const bool zhBuiltin = S::IsChinese();
    const std::pair<const wchar_t*, const wchar_t*> builtins[] = {
        {zhBuiltin ? L"准确" : L"Accurate", L"builtin.accurate.v1"},
        {zhBuiltin ? L"自然" : L"Natural", L"builtin.natural.v1"},
        {zhBuiltin ? L"简洁" : L"Concise", L"builtin.concise.v1"},
        {zhBuiltin ? L"技术" : L"Technical", L"builtin.technical.v1"},
    };
    for (const auto& item : builtins) {
        int i = static_cast<int>(SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)item.first));
        auto* id = new std::wstring(item.second);
        SendMessageW(combo, CB_SETITEMDATA, i, (LPARAM)id); s.ids.push_back(id);
    }
    for (const auto& item : s.pending.customPromptProfiles) {
        int i = static_cast<int>(SendMessageW(combo, CB_ADDSTRING, 0, (LPARAM)item.name.c_str()));
        auto* id = new std::wstring(item.id);
        SendMessageW(combo, CB_SETITEMDATA, i, (LPARAM)id); s.ids.push_back(id);
    }
    bool selected = false;
    for (int i = 0, n = static_cast<int>(SendMessageW(combo, CB_GETCOUNT, 0, 0)); i < n; ++i) {
        auto* id = reinterpret_cast<std::wstring*>(SendMessageW(combo, CB_GETITEMDATA, i, 0));
        if (id && *id == s.pending.activePromptId) {
            SendMessageW(combo, CB_SETCURSEL, i, 0);
            selected = true;
            break;
        }
    }
    if (!selected && SendMessageW(combo, CB_GETCOUNT, 0, 0) > 0) {
        SendMessageW(combo, CB_SETCURSEL, 0, 0);
    }
}

// Keep the combo caption in step with the name field. The provider page does
// the same for profiles; without it a renamed prompt kept its old caption until
// the page was reopened. Insert before deleting so a failed insert cannot lose
// the entry (the id pointer stays owned by State::ids either way).
void UpdateComboLabel(HWND h, const std::wstring& id, const std::wstring& name) {
    HWND combo = GetDlgItem(h, IDC_PROMPT_PROFILE);
    if (!combo || id.empty()) return;
    const LRESULT count = SendMessageW(combo, CB_GETCOUNT, 0, 0);
    for (LRESULT index = 0; index < count; ++index) {
        auto* value = reinterpret_cast<std::wstring*>(
            SendMessageW(combo, CB_GETITEMDATA, index, 0));
        if (!value || *value != id) continue;
        ReplaceComboItemLabel(combo, static_cast<int>(index), name, value);
        return;
    }
}

std::wstring Selected(HWND h) {
    LRESULT i = SendMessageW(GetDlgItem(h, IDC_PROMPT_PROFILE), CB_GETCURSEL, 0, 0);
    if (i == CB_ERR) return {};
    auto* id = reinterpret_cast<std::wstring*>(SendMessageW(
        GetDlgItem(h, IDC_PROMPT_PROFILE), CB_GETITEMDATA, i, 0));
    return id ? *id : std::wstring();
}

void Render(HWND h, State& s) {
    s.pending.activePromptId = Selected(h);
    if (s.pending.activePromptId.empty()) {
        s.pending.activePromptId = kDefaultTranslationPromptId;
    }
    s.renderedPromptId = s.pending.activePromptId;
    const auto* custom = FindCustomPromptProfile(s.pending);
    // Custom prompts carry their own name; only the built-in ids resolve to a
    // catalog name. Resolving unconditionally showed "Accurate" (the catalog
    // fallback for unknown ids) for every custom prompt, and the next read --
    // any Style edit or Apply -- wrote that name back over the user's.
    Set(h, IDC_PROMPT_NAME, custom ? custom->name
                                   : BuiltInPromptName(s.pending.activePromptId));
    Set(h, IDC_PROMPT_STYLE, custom ? custom->styleInstruction :
        BuiltInPromptStyle(s.pending.activePromptId));
    Set(h, IDC_PROMPT_PREVIEW, RenderPromptPreview(s.pending));
    const bool editable = custom != nullptr;
    EnableWindow(GetDlgItem(h, IDC_PROMPT_NAME), editable);
    EnableWindow(GetDlgItem(h, IDC_PROMPT_STYLE), editable);
    EnableWindow(GetDlgItem(h, IDC_PROMPT_DELETE), editable);
    EnableWindow(GetDlgItem(h, IDC_PROMPT_RESET), editable);
}

void ReadCustomForId(HWND h, State& s, const std::wstring& id) {
    auto it = std::find_if(s.pending.customPromptProfiles.begin(),
        s.pending.customPromptProfiles.end(), [&](const auto& p) {
            return p.id == id;
        });
    if (it == s.pending.customPromptProfiles.end()) return;
    // Truncate by code unit *without* splitting surrogate pairs: the codec
    // converts names and styles with WC_ERR_INVALID_CHARS, so a lone high
    // surrogate would serialize as an empty string and the prompt could never be
    // saved.
    it->name = Read(h, IDC_PROMPT_NAME);
    TruncateUtf16Safe(it->name, 64);
    it->styleInstruction = Read(h, IDC_PROMPT_STYLE);
    TruncateUtf16Safe(it->styleInstruction, 4096);
}

void ReadCustom(HWND h, State& s) {
    const std::wstring id = s.renderedPromptId.empty()
        ? Selected(h) : s.renderedPromptId;
    ReadCustomForId(h, s, id);
}

} // namespace

INT_PTR CALLBACK TranslationPromptSettingsPageProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    auto* s = reinterpret_cast<State*>(GetWindowLongPtrW(h, GWLP_USERDATA));
    if (msg == WM_INITDIALOG) {
        s = new State(); s->pending = LoadTranslationSettings();
        if (!s->pending.schemaSupported || s->pending.providerProfiles.empty()) {
            s->pending = GetSharedSettings().translation;
        }
        s->baseline = s->pending;
        // I18N: 动作按钮与静态标签（字段名 Prompt/Name/Style instruction/Preview 保留英文）。
        const bool zhPage = S::IsChinese();
        SetDlgItemTextW(h, IDC_PROMPT_ADD, zhPage ? L"添加" : L"Add");
        SetDlgItemTextW(h, IDC_PROMPT_COPY, zhPage ? L"复制" : L"Copy");
        SetDlgItemTextW(h, IDC_PROMPT_DELETE, zhPage ? L"删除" : L"Delete");
        SetDlgItemTextW(h, IDC_PROMPT_RESET, zhPage ? L"重置" : L"Reset");
        SetWindowLongPtrW(h, GWLP_USERDATA, (LONG_PTR)s); Fill(h, *s); Render(h, *s);
        PostMessageW(h, WM_APP_SETTINGS_SHEET_INIT_LAYOUT, 0, 0);
        return TRUE;
    }
    if (!s) return FALSE;
    if (msg == WM_APP_SETTINGS_SHEET_INIT_LAYOUT) {
        HWND hSheet = GetParent(h);
        if (hSheet) {
            PositionWindowNearAnchor(hSheet, nullptr);
        }
        return TRUE;
    }
    if (msg == WM_CTLCOLORSTATIC) {
        HWND hCtrl = reinterpret_cast<HWND>(l);
        if (GetPropW(hCtrl, L"ZenCropHint")) {
            HDC hdc = reinterpret_cast<HDC>(w);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(110, 110, 110));
            return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_BTNFACE));
        }
    }
    if (msg == WM_COMMAND) {
        int id = LOWORD(w), code = HIWORD(w);
        if (id == IDC_PROMPT_PROFILE && code == CBN_SELCHANGE) {
            ReadCustomForId(h, *s, s->renderedPromptId);
            s->pending.activePromptId = Selected(h);
            Render(h, *s);
            PropSheet_Changed(GetParent(h), h);
        }
        else if (id == IDC_PROMPT_ADD && code == BN_CLICKED) {
            TranslationPromptProfile p{
                NewId(),
                S::IsChinese() ? L"自定义提示词" : L"Custom prompt",
                S::IsChinese() ? L"优先忠实、流畅的翻译。" : L"Prefer faithful, fluent translation."};
            s->pending.customPromptProfiles.push_back(p); s->pending.activePromptId = p.id;
            Fill(h, *s); Render(h, *s); PropSheet_Changed(GetParent(h), h);
        } else if (id == IDC_PROMPT_COPY && code == BN_CLICKED) {
            ReadCustom(h, *s); TranslationPromptProfile p;
            p.id = NewId();
            // The persisted name is limited to 64 characters, and " Copy" has to
            // fit inside that budget: copying a 64-character name used to build
            // a 69-character one, which Apply could never save.
            std::wstring copyBase = Read(h, IDC_PROMPT_NAME);
            TruncateUtf16Safe(copyBase, 64 - 5);
            p.name = copyBase + L" Copy";
            p.styleInstruction = Read(h, IDC_PROMPT_STYLE);
            TruncateUtf16Safe(p.styleInstruction, 4096);
            s->pending.customPromptProfiles.push_back(p); s->pending.activePromptId = p.id;
            Fill(h, *s); Render(h, *s); PropSheet_Changed(GetParent(h), h);
        } else if (id == IDC_PROMPT_DELETE && code == BN_CLICKED) {
            const auto idv = s->pending.activePromptId;
            s->pending.customPromptProfiles.erase(std::remove_if(s->pending.customPromptProfiles.begin(), s->pending.customPromptProfiles.end(), [&](const auto& p){ return p.id == idv; }), s->pending.customPromptProfiles.end());
            s->pending.activePromptId = kDefaultTranslationPromptId; Fill(h, *s); Render(h, *s); PropSheet_Changed(GetParent(h), h);
        } else if (id == IDC_PROMPT_RESET && code == BN_CLICKED) {
            auto it = std::find_if(s->pending.customPromptProfiles.begin(), s->pending.customPromptProfiles.end(),
                [&](const auto& p) { return p.id == s->pending.activePromptId; });
            if (it != s->pending.customPromptProfiles.end()) {
                // Reset means "discard my edits to this prompt", not "install
                // the Accurate wording": the old behaviour overwrote any
                // prompt's style with the default prompt's text.
                const auto saved = std::find_if(
                    s->baseline.customPromptProfiles.begin(),
                    s->baseline.customPromptProfiles.end(),
                    [&](const auto& p) { return p.id == it->id; });
                if (saved != s->baseline.customPromptProfiles.end()) {
                    it->name = saved->name;
                    it->styleInstruction = saved->styleInstruction;
                } else {
                    it->name = S::IsChinese() ? L"自定义提示词" : L"Custom prompt";
                    it->styleInstruction = S::IsChinese()
                        ? L"优先忠实、流畅的翻译。"
                        : L"Prefer faithful, fluent translation.";
                }
                Fill(h, *s); Render(h, *s); PropSheet_Changed(GetParent(h), h);
            }
        } else if ((id == IDC_PROMPT_NAME || id == IDC_PROMPT_STYLE) && code == EN_CHANGE) {
            ReadCustom(h, *s); Set(h, IDC_PROMPT_PREVIEW, RenderPromptPreview(s->pending));
            if (id == IDC_PROMPT_NAME) {
                UpdateComboLabel(h, s->renderedPromptId, Read(h, IDC_PROMPT_NAME));
            }
            PropSheet_Changed(GetParent(h), h);
        }
        return TRUE;
    }
    if (msg == WM_NOTIFY && reinterpret_cast<NMHDR*>(l)->code == PSN_APPLY) {
        ReadCustom(h, *s); std::wstring error;
        // Validate the fields here so the message names the rule. The codec
        // reports one generic "identity or length is invalid" for all three.
        for (const auto& prompt : s->pending.customPromptProfiles) {
            const wchar_t* problem = nullptr;
            if (prompt.name.empty()) {
                problem = S::IsChinese() ? L"\u8bf7\u4e3a\u6bcf\u4e2a\u81ea\u5b9a\u4e49\u63d0\u793a\u8bcd\u586b\u5199\u540d\u79f0\u3002"
                                         : L"Enter a name for every custom prompt.";
            } else if (prompt.name.size() > 64) {
                problem = S::IsChinese() ? L"\u63d0\u793a\u8bcd\u540d\u79f0\u6700\u957f 64 \u4e2a\u5b57\u7b26\u3002"
                                         : L"Prompt names are limited to 64 characters.";
            } else if (prompt.styleInstruction.size() > 4096) {
                problem = S::IsChinese() ? L"\u63d0\u793a\u8bcd\u98ce\u683c\u6700\u957f 4096 \u4e2a\u5b57\u7b26\u3002"
                                         : L"Prompt style instructions are limited to 4096 characters.";
            }
            if (problem) {
                MessageBoxW(h, problem, S::IsChinese() ? L"提示词" : L"Prompt",
                    MB_OK | MB_ICONWARNING);
                SetWindowLongPtrW(h, DWLP_MSGRESULT, PSNRET_INVALID_NOCHANGEPAGE);
                return TRUE;
            }
        }
        TranslationSettings merged;
        if (!CommitTranslationManagedSettings(s->baseline, s->pending,
                TranslationManagedArea::Prompts, &merged, &error)) {
            MessageBoxW(h, error.c_str(), S::IsChinese() ? L"提示词" : L"Prompt",
                MB_OK | MB_ICONERROR);
            SetWindowLongPtrW(h, DWLP_MSGRESULT, PSNRET_INVALID_NOCHANGEPAGE);
            return TRUE;
        }
        GetSharedSettings().translation = merged;
        s->baseline = merged;
        s->pending = merged;
        // Persistence may have normalized what it stored; re-render so the
        // controls and the combo captions match the saved state.
        Fill(h, *s);
        Render(h, *s);
        SetWindowLongPtrW(h, DWLP_MSGRESULT, PSNRET_NOERROR);
        return TRUE;
    }
    if (msg == WM_DESTROY) { for (auto* p : s->ids) delete p; delete s; SetWindowLongPtrW(h, GWLP_USERDATA, 0); return TRUE; }
    return FALSE;
}

} // namespace translation
