#include "OcrModelDownloadDialog.h"
#include "core/ResourceIds.h"
#include "core/WideFormatNumbers.h"
#include "core/GdiHandles.h"
#include "core/Language.h"
#include "core/Utils.h"

#include "ocr/model_download/OcrModelDownloadCatalog.h"
#include "ocr/model_download/OcrModelDownloadService.h"
#include "ocr/model_download/OcrModelInstaller.h"

#include <windows.h>
#include <commctrl.h>
#include <shellapi.h>
#include <shobjidl.h>

#include <algorithm>
#include <cwchar>
#include <string>

namespace {

constexpr UINT_PTR kRefreshTimer = 1;

struct ModelDialogArgs {
    OcrModelBundleId initialBundle = OcrModelBundleId::PpOcrV6Small;
    std::wstring initialRoot;
    OcrModelInstallResult* output = nullptr;
};

struct ModelDialogState {
    OcrModelDownloadService service;
    OcrModelInstallResult accumulatedResult;
    OcrModelInstallResult* output = nullptr;
    bool hasResult = false;
    bool completionCaptured = false;
    bool closeWhenStopped = false;
    zencrop::ScopedHFONT hHintFont;
};

ModelDialogState* State(HWND dialog)
{
    return reinterpret_cast<ModelDialogState*>(GetWindowLongPtrW(dialog, DWLP_USER));
}

void CompleteDialog(HWND dialog, ModelDialogState* state)
{
    if (state && state->hasResult && state->output) {
        *state->output = state->accumulatedResult;
    }
    EndDialog(dialog, state && state->hasResult ? IDOK : IDCANCEL);
}

std::wstring ControlText(HWND dialog, int id)
{
    const int length = GetWindowTextLengthW(GetDlgItem(dialog, id));
    std::wstring value(static_cast<size_t>((std::max)(length, 0)) + 1, L'\0');
    GetDlgItemTextW(dialog, id, value.data(), static_cast<int>(value.size()));
    value.resize(std::wcslen(value.c_str()));
    return value;
}

std::wstring FormatBytes(std::uint64_t bytes)
{
    if (bytes >= 1024ULL * 1024ULL * 1024ULL) {
        return std::format(L"{:.2f} GB", bytes / (1024.0 * 1024.0 * 1024.0));
    } else if (bytes >= 1024ULL * 1024ULL) {
        return std::format(L"{:.1f} MB", bytes / (1024.0 * 1024.0));
    } else if (bytes >= 1024ULL) {
        return std::format(L"{:.1f} KB", bytes / 1024.0);
    } else {
        return std::format(L"{} B", bytes);
    }
}

OcrModelBundleId SelectedBundle(HWND dialog)
{
    const LRESULT selected = SendDlgItemMessageW(
        dialog, IDC_MODEL_DOWNLOAD_BUNDLE, CB_GETCURSEL, 0, 0);
    if (selected == CB_ERR) return OcrModelBundleId::PpOcrV6Small;
    const LRESULT data = SendDlgItemMessageW(
        dialog, IDC_MODEL_DOWNLOAD_BUNDLE, CB_GETITEMDATA,
        static_cast<WPARAM>(selected), 0);
    return data == CB_ERR
        ? OcrModelBundleId::PpOcrV6Small
        : static_cast<OcrModelBundleId>(data);
}

OcrModelMirrorPreference SelectedMirror(HWND dialog)
{
    const LRESULT selected = SendDlgItemMessageW(
        dialog, IDC_MODEL_DOWNLOAD_MIRROR, CB_GETCURSEL, 0, 0);
    return selected == 1
        ? OcrModelMirrorPreference::ModelScopeFirst
        : OcrModelMirrorPreference::Auto;
}

void MergeInstallResult(
    OcrModelInstallResult& target,
    const OcrModelInstallResult& source)
{
    target.modelRoot = source.modelRoot;
    target.bundle = source.bundle;
    if (!source.paddleLocalModelDir.empty()) {
        target.paddleLocalModelDir = source.paddleLocalModelDir;
    }
    if (!source.paddleVlVersion.empty()) {
        target.paddleVlVersion = source.paddleVlVersion;
    }
    if (!source.ppocrv6ModelDir.empty()) {
        target.ppocrv6ModelDir = source.ppocrv6ModelDir;
    }
    if (!source.ppocrv6Variant.empty()) {
        target.ppocrv6Variant = source.ppocrv6Variant;
    }
    if (!source.docLayoutModelPath.empty()) {
        target.docLayoutModelPath = source.docLayoutModelPath;
    }
    if (!source.layoutModelFamily.empty()) {
        target.layoutModelFamily = source.layoutModelFamily;
    }
}

bool BrowseForFolder(HWND dialog, const std::wstring& initial, std::wstring& picked)
{
    picked.clear();
    IFileOpenDialog* picker = nullptr;
    HRESULT hr = CoCreateInstance(
        CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
        IID_PPV_ARGS(&picker));
    if (FAILED(hr)) return false;
    DWORD options = 0;
    picker->GetOptions(&options);
    picker->SetOptions(options | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
    picker->SetTitle(S::IsChinese() ? L"选择模型下载文件夹" : L"Select Model Download Folder");
    if (!initial.empty()) {
        IShellItem* folder = nullptr;
        if (SUCCEEDED(SHCreateItemFromParsingName(
                initial.c_str(), nullptr, IID_PPV_ARGS(&folder)))) {
            picker->SetDefaultFolder(folder);
            folder->Release();
        }
    }
    hr = picker->Show(dialog);
    if (SUCCEEDED(hr)) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(picker->GetResult(&item))) {
            PWSTR path = nullptr;
            if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
                picked = path;
                CoTaskMemFree(path);
            }
            item->Release();
        }
    }
    picker->Release();
    return !picked.empty();
}

void SetControlsForActive(HWND dialog, bool active)
{
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_DOWNLOAD_BUNDLE), !active);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_DOWNLOAD_LOCATION), !active);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_DOWNLOAD_BROWSE), !active);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_DOWNLOAD_START), !active);
    EnableWindow(GetDlgItem(dialog, IDC_MODEL_DOWNLOAD_CANCEL), active);
}

void UpdateSelectionStatus(HWND dialog)
{
    ModelDialogState* state = State(dialog);
    if (!state) return;
    const OcrModelBundleSpec* bundle = OcrModelDownloadFindBundle(SelectedBundle(dialog));
    if (!bundle) return;
    const bool zh = S::IsChinese();
    SetDlgItemTextW(
        dialog, IDC_MODEL_DOWNLOAD_SIZE,
        ((zh ? L"下载大小：" : L"Download: ") + FormatBytes(OcrModelDownloadBundleBytes(*bundle)) +
         (zh ? L"  |  许可证：" : L"  |  License: ") + bundle->upstreamLicense).c_str());
    const std::wstring root = ControlText(dialog, IDC_MODEL_DOWNLOAD_LOCATION);
    const bool installed = !root.empty() && state->service.BundleInstalled(bundle->id, root);
    SetDlgItemTextW(
        dialog, IDC_MODEL_DOWNLOAD_INSTALLED,
        installed ? (zh ? L"状态：已安装" : L"Status: Installed")
                  : (zh ? L"状态：未安装或需要修复" : L"Status: Not installed or repair required"));
    SetDlgItemTextW(
        dialog, IDC_MODEL_DOWNLOAD_START,
        installed ? (zh ? L"校验 / 修复" : L"Verify / Repair") : (zh ? L"下载" : L"Download"));
}

std::wstring ErrorDetails(const OcrModelDownloadError& error)
{
    // 状态行只显示按 category 映射的双语摘要，安装器给的 userMessage 放在详情里
    // 作为技术兜底，避免这条具体信息在本地化后被整体丢弃。
    std::wstring details = error.userMessage;
    if (!error.technicalDetail.empty()) {
        if (!details.empty()) details += L"\r\n";
        details += error.technicalDetail;
    }
    if (error.httpStatus != 0) {
        if (!details.empty()) details += L"\r\n";
        details += L"HTTP status: " + std::to_wstring(error.httpStatus);
    }
    if (error.win32Error != 0) {
        if (!details.empty()) details += L"\r\n";
        details += L"Win32 error: " + std::to_wstring(error.win32Error);
    }
    if (!error.artifactId.empty()) {
        if (!details.empty()) details += L"\r\n";
        details += L"Artifact: " + error.artifactId;
    }
    return details;
}

std::wstring ModelDownloadFailureText(OcrModelDownloadErrorCategory category)
{
    const bool zh = S::IsChinese();
    switch (category) {
    case OcrModelDownloadErrorCategory::InvalidCatalog:
        return zh ? L"模型目录配置无效，无法开始下载。" : L"The model catalogue is invalid, so the download cannot start.";
    case OcrModelDownloadErrorCategory::TargetUnavailable:
        return zh ? L"目标目录不可用，请检查路径与权限。" : L"The target folder is unavailable. Check the path and permissions.";
    case OcrModelDownloadErrorCategory::DiskSpace:
        return zh ? L"磁盘空间不足，无法完成下载。" : L"Not enough disk space to complete the download.";
    case OcrModelDownloadErrorCategory::Network:
        return zh ? L"网络错误，下载未能完成；可稍后重试。" : L"A network error stopped the download. Try again later.";
    case OcrModelDownloadErrorCategory::HttpStatus:
        return zh ? L"下载源返回了失败状态；详情见下方诊断。" : L"The download source returned a failure status. See the diagnostics below.";
    case OcrModelDownloadErrorCategory::RedirectRejected:
        return zh ? L"下载源要求跳转到不受信任的地址，已拒绝。" : L"The download source redirected to an untrusted host, so the request was rejected.";
    case OcrModelDownloadErrorCategory::RangeRejected:
        return zh ? L"下载源不支持断点续传，已停止。" : L"The download source rejected the resume range request.";
    case OcrModelDownloadErrorCategory::TruncatedResponse:
        return zh ? L"下载数据不完整，已停止。" : L"The response ended early, so the download is incomplete.";
    case OcrModelDownloadErrorCategory::Integrity:
        return zh ? L"文件校验失败，请重试或更换下载镜像。" : L"File verification failed. Retry or switch the mirror.";
    case OcrModelDownloadErrorCategory::Archive:
        return zh ? L"模型压缩包无法解压。" : L"The model archive could not be extracted.";
    case OcrModelDownloadErrorCategory::Publish:
        return zh ? L"无法写入模型目录，请检查权限。" : L"The model folder could not be written. Check permissions.";
    case OcrModelDownloadErrorCategory::ModelInUse:
        return zh ? L"模型正在被运行中的服务占用，请先停止服务。" : L"The model is in use by a running server. Stop the server first.";
    case OcrModelDownloadErrorCategory::Cancelled:
        return zh ? L"下载已取消。" : L"The download was cancelled.";
    case OcrModelDownloadErrorCategory::InternalError:
        return zh ? L"发生内部错误，详情见下方诊断。" : L"An internal error occurred. See the diagnostics below.";
    default:
        return zh ? L"下载失败。" : L"The download failed.";
    }
}

void RefreshProgress(HWND dialog)
{
    ModelDialogState* state = State(dialog);
    if (!state) return;
    const OcrModelDownloadSnapshot snapshot = state->service.Snapshot();
    const bool active = OcrModelDownloadStateIsActive(snapshot.state);
    SetControlsForActive(dialog, active);

    int progress = 0;
    if (snapshot.totalBytes > 0) {
        progress = static_cast<int>((std::min<std::uint64_t>)(
            10000ULL, snapshot.completedBytes * 10000ULL / snapshot.totalBytes));
    }
    SendDlgItemMessageW(dialog, IDC_MODEL_DOWNLOAD_PROGRESS, PBM_SETPOS, progress, 0);

    std::wstring status = snapshot.statusText;
    if (active && snapshot.totalBytes > 0) {
        status += L"  " + FormatBytes(snapshot.completedBytes) + L" / " +
            FormatBytes(snapshot.totalBytes);
        if (snapshot.bytesPerSecond > 0) {
            status += L"  (" + FormatBytes(snapshot.bytesPerSecond) + L"/s)";
        }
    }
    SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_STATUS, status.c_str());

    const bool zhProgress = S::IsChinese();
    if (snapshot.state == OcrModelDownloadState::Failed) {
        const std::wstring failure = ModelDownloadFailureText(snapshot.error.category);
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_STATUS, failure.c_str());
        SetDlgItemTextW(
            dialog, IDC_MODEL_DOWNLOAD_DETAILS,
            ErrorDetails(snapshot.error).c_str());
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_START, zhProgress ? L"重试" : L"Retry");
    } else if (snapshot.state == OcrModelDownloadState::Completed) {
        if (!state->completionCaptured) {
            MergeInstallResult(state->accumulatedResult, snapshot.installResult);
            state->hasResult = true;
            state->completionCaptured = true;
        }
        SetDlgItemTextW(
            dialog, IDC_MODEL_DOWNLOAD_DETAILS,
            zhProgress
                ? L"模型包已就绪。你可以安装其他模型包，或关闭此对话框。"
                : L"The bundle is ready. You can install another bundle or close this dialog.");
        UpdateSelectionStatus(dialog);
    } else if (snapshot.state == OcrModelDownloadState::Cancelled) {
        SetDlgItemTextW(
            dialog, IDC_MODEL_DOWNLOAD_DETAILS,
            zhProgress
                ? L"已保留部分数据，下次将继续下载。"
                : L"Partial data is preserved and will be resumed next time.");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_START, zhProgress ? L"继续" : L"Resume");
    }

    if (!active && state->closeWhenStopped) {
        CompleteDialog(dialog, state);
        return;
    }
}

void RequestClose(HWND dialog)
{
    ModelDialogState* state = State(dialog);
    if (!state) {
        EndDialog(dialog, IDCANCEL);
        return;
    }
    const OcrModelDownloadSnapshot snapshot = state->service.Snapshot();
    if (OcrModelDownloadStateIsActive(snapshot.state)) {
        const bool zhClose = S::IsChinese();
        if (MessageBoxW(
                dialog,
                zhClose
                    ? L"暂停当前下载并关闭？已下载的部分数据会保留，便于下次继续。"
                    : L"Pause the current download and close? Partial data will be kept for resume.",
                zhClose ? L"管理 OCR 模型" : L"Manage OCR Models",
                MB_YESNO | MB_ICONQUESTION) != IDYES) {
            return;
        }
        state->closeWhenStopped = true;
        state->service.Cancel();
        return;
    }
    CompleteDialog(dialog, state);
}

INT_PTR CALLBACK ModelDownloadDialogProc(
    HWND dialog,
    UINT message,
    WPARAM wParam,
    LPARAM lParam)
{
    switch (message) {
    case WM_INITDIALOG: {
        PositionWindowNearAnchor(dialog, GetParent(dialog));
        auto* args = reinterpret_cast<ModelDialogArgs*>(lParam);
        auto* state = new ModelDialogState();
        state->output = args ? args->output : nullptr;
        SetWindowLongPtrW(dialog, DWLP_USER, reinterpret_cast<LONG_PTR>(state));

        const UINT dpi = GetDpiForWindow(dialog);
        state->hHintFont.reset(CreateFontW(-MulDiv(8, dpi, 72), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI"));
        if (state->hHintFont) {
            SendDlgItemMessageW(dialog, IDC_MODEL_DOWNLOAD_SIZE, WM_SETFONT, reinterpret_cast<WPARAM>(state->hHintFont.get()), TRUE);
            SendDlgItemMessageW(dialog, IDC_MODEL_DOWNLOAD_INSTALLED, WM_SETFONT, reinterpret_cast<WPARAM>(state->hHintFont.get()), TRUE);
            SendDlgItemMessageW(dialog, IDC_MODEL_DOWNLOAD_STATUS, WM_SETFONT, reinterpret_cast<WPARAM>(state->hHintFont.get()), TRUE);
            SendDlgItemMessageW(dialog, IDC_MODEL_DOWNLOAD_DETAILS, WM_SETFONT, reinterpret_cast<WPARAM>(state->hHintFont.get()), TRUE);
        }

        SendDlgItemMessageW(dialog, IDC_MODEL_DOWNLOAD_PROGRESS, PBM_SETRANGE32, 0, 10000);

        int initialIndex = 0;
        int index = 0;
        for (const auto& bundle : OcrModelDownloadCatalog()) {
            if (!bundle.userVisible) continue;
            const LRESULT item = SendDlgItemMessageW(
                dialog, IDC_MODEL_DOWNLOAD_BUNDLE, CB_ADDSTRING, 0,
                reinterpret_cast<LPARAM>(bundle.displayName.c_str()));
            SendDlgItemMessageW(
                dialog, IDC_MODEL_DOWNLOAD_BUNDLE, CB_SETITEMDATA,
                static_cast<WPARAM>(item), static_cast<LPARAM>(bundle.id));
            if (args && bundle.id == args->initialBundle) initialIndex = index;
            ++index;
        }
        SendDlgItemMessageW(
            dialog, IDC_MODEL_DOWNLOAD_BUNDLE, CB_SETCURSEL, initialIndex, 0);

        SendDlgItemMessageW(
            dialog, IDC_MODEL_DOWNLOAD_MIRROR, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(L"HuggingFace (ModelScope fallback)"));
        SendDlgItemMessageW(
            dialog, IDC_MODEL_DOWNLOAD_MIRROR, CB_ADDSTRING, 0,
            reinterpret_cast<LPARAM>(L"ModelScope (HuggingFace fallback)"));
        SendDlgItemMessageW(
            dialog, IDC_MODEL_DOWNLOAD_MIRROR, CB_SETCURSEL, 0, 0);

        const std::wstring root = args && !args->initialRoot.empty()
            ? args->initialRoot
            : OcrModelDefaultDownloadRoot();
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_LOCATION, root.c_str());
        EnableWindow(GetDlgItem(dialog, IDC_MODEL_DOWNLOAD_CANCEL), FALSE);

        // I18N: 标题、静态标签与动作按钮。
        const bool zhInit = S::IsChinese();
        SetWindowTextW(dialog, zhInit ? L"管理 OCR 模型" : L"Manage OCR Models");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_BUNDLE_LABEL, zhInit ? L"模型包：" : L"Bundle:");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_MIRROR_LABEL, zhInit ? L"下载镜像：" : L"Mirror:");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_LOCATION_LABEL, zhInit ? L"安装位置：" : L"Location:");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_OPEN, zhInit ? L"打开文件夹" : L"Open Folder");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_CANCEL, zhInit ? L"取消下载" : L"Cancel Download");
        SetDlgItemTextW(dialog, IDCANCEL, zhInit ? L"关闭" : L"Close");
        SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_STATUS, zhInit ? L"就绪" : L"Ready");

        UpdateSelectionStatus(dialog);
        SetTimer(dialog, kRefreshTimer, 100, nullptr);
        return TRUE;
    }

    case WM_TIMER:
        if (wParam == kRefreshTimer) RefreshProgress(dialog);
        return TRUE;

    case WM_COMMAND:
        switch (LOWORD(wParam)) {
        case IDC_MODEL_DOWNLOAD_BUNDLE:
            if (HIWORD(wParam) == CBN_SELCHANGE) UpdateSelectionStatus(dialog);
            return TRUE;
        case IDC_MODEL_DOWNLOAD_LOCATION:
            if (HIWORD(wParam) == EN_KILLFOCUS) UpdateSelectionStatus(dialog);
            return TRUE;
        case IDC_MODEL_DOWNLOAD_BROWSE: {
            std::wstring picked;
            if (BrowseForFolder(
                    dialog,
                    ControlText(dialog, IDC_MODEL_DOWNLOAD_LOCATION),
                    picked)) {
                SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_LOCATION, picked.c_str());
                UpdateSelectionStatus(dialog);
            }
            return TRUE;
        }
        case IDC_MODEL_DOWNLOAD_START: {
            ModelDialogState* state = State(dialog);
            const std::wstring root = ControlText(dialog, IDC_MODEL_DOWNLOAD_LOCATION);
            const bool zhStart = S::IsChinese();
            if (!state || root.empty()) {
                MessageBoxW(
                    dialog,
                    zhStart ? L"请先选择模型下载文件夹。"
                            : L"Select a model download folder first.",
                    zhStart ? L"管理 OCR 模型" : L"Manage OCR Models", MB_OK | MB_ICONWARNING);
                return TRUE;
            }
            SetDlgItemTextW(dialog, IDC_MODEL_DOWNLOAD_DETAILS, L"");
            if (!state->service.Start(
                    SelectedBundle(dialog), root, SelectedMirror(dialog))) {
                MessageBoxW(
                    dialog,
                    zhStart ? L"已有一个模型下载任务在进行中。"
                            : L"Another model download is already active.",
                    zhStart ? L"管理 OCR 模型" : L"Manage OCR Models", MB_OK | MB_ICONWARNING);
            } else {
                state->completionCaptured = false;
            }
            RefreshProgress(dialog);
            return TRUE;
        }
        case IDC_MODEL_DOWNLOAD_CANCEL:
            if (ModelDialogState* state = State(dialog)) state->service.Cancel();
            return TRUE;
        case IDC_MODEL_DOWNLOAD_OPEN: {
            const std::wstring root = ControlText(dialog, IDC_MODEL_DOWNLOAD_LOCATION);
            if (!root.empty()) {
                ShellExecuteW(dialog, L"open", root.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return TRUE;
        }
        case IDOK:
        case IDCANCEL:
            RequestClose(dialog);
            return TRUE;
        }
        break;

    case WM_CTLCOLORSTATIC: {
        HWND hCtrl = reinterpret_cast<HWND>(lParam);
        const int id = GetDlgCtrlID(hCtrl);
        if (id == IDC_MODEL_DOWNLOAD_SIZE || id == IDC_MODEL_DOWNLOAD_INSTALLED || id == IDC_MODEL_DOWNLOAD_STATUS) {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, TRANSPARENT);
            SetTextColor(hdc, RGB(110, 110, 110));
            return reinterpret_cast<INT_PTR>(GetSysColorBrush(COLOR_BTNFACE));
        }
        break;
    }

    case WM_CLOSE:
        RequestClose(dialog);
        return TRUE;

    case WM_NCDESTROY: {
        KillTimer(dialog, kRefreshTimer);
        ModelDialogState* state = State(dialog);
        SetWindowLongPtrW(dialog, DWLP_USER, 0);
        delete state;
        return TRUE;
    }
    }
    return FALSE;
}

} // namespace

bool ShowOcrModelDownloadDialog(
    HWND owner,
    OcrModelBundleId initialBundle,
    const std::wstring& initialRoot,
    OcrModelInstallResult& installResult)
{
    installResult = {};
    ModelDialogArgs args;
    args.initialBundle = initialBundle;
    args.initialRoot = initialRoot.empty() ? OcrModelDefaultDownloadRoot() : initialRoot;
    args.output = &installResult;
    const INT_PTR result = DialogBoxParamW(
        GetModuleHandleW(nullptr),
        MAKEINTRESOURCEW(IDD_OCR_MODEL_DOWNLOAD),
        owner,
        ModelDownloadDialogProc,
        reinterpret_cast<LPARAM>(&args));
    return result == IDOK;
}
