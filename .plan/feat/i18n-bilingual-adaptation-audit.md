# 双语切换适配深度审查与优化方案

- 状态：三次定点复核的 4 项阻塞已在本次修订落地；**条件准入**——Phase 0 可开工，Phase 1–5 按 §9.3 逐段解锁
- 日期：2026-10-31（三次评审修订：2026-10-30）
- 证据基准：D 盘源码 `d:\GITHUB_melody0709\zencrop_ocr_pxipin`（当前 HEAD v3.3.1 / 53402de）。`G:\zencrop_ocr_pxipin` 仅为备份副本，不是实施或验证目标。
- 范围：ZenCrop 全部用户可见 UI 面（Win32 设置页、OCR 工作台、截图/长截图、翻译结果与设置、WebView2 Markdown 预览）
- 本轮交付：只修订方案，不修改生产源码
- 结论：`S::IsChinese()` 运行时开关本身可用，但适配是“逐处手写三元表达式”的分散模式，且多个界面完全未接入，导致英文模式下仍有中文、中文模式下大量英文并存。设置宿主已经是自定义 `TabCtrl + CreateDialogParamW`，六个页签已有双语；实施必须复用现有刷新与页面重建机制，禁止退回 PropertySheet 路线。

## 1. 结论摘要

1. 用户报告的“语言选 English，复制颜色还是中文”有**两个**硬编码点，不是一个：
   - `src/screenshot/HoverMagnifierWidget.cpp:555` 的 `L"C: \u590D\u5236\u989C\u8272\u503C"` 不读取 `S::IsChinese()`；
   - `src/screenshot/overlay/OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610` 用 `L"\x786e\x8ba4"` / `L"\x53d6\x6d88"`（确认/取消）自绘截图取色器对话框的 OK/Cancel，同样不读取 `S::IsChinese()`；入口是 `OverlayWindowScreenshot.ToolbarInteraction.cpp:706、740` 的 `ShowScreenshotColorPickerDialog`，该 TU 内 `S::IsChinese()` 出现 0 次。
2. 上一版“英文模式下仍显示中文的用户可见字符串只有一处”的结论**已被证伪**。扫描口径必须同时覆盖裸 CJK 字面量、`\uXXXX` 与 `\xXXXX` 两种转义形态，并核对实际 UI 写入调用（`DrawTextW` / `DrawString` / `SetWindowTextW` / `SetDlgItemTextW` / `CB_ADDSTRING` 等）；上一版只声明了前两种形态，这正是漏掉 609-610 的直接原因。CJK 编号样式仍属功能设计，不是缺陷。
3. 反向缺口远大于正向缺口：中文模式下仍显示英文的界面包括
   - 设置对话框 Screenshot / OCR 两页的大量控件，以及多个 OCR 子对话框；六个主页面页签已经双语，不在缺陷范围内；
   - 翻译 Providers / Prompts 两个管理页及其全部提示框，以及 Models 选择器整窗（`TranslationModelPickerDialog.cpp`）；
   - OCR 工作台 Pause/Continue、图片块 Copy、缩放条 Fit、空图提示、OCR 模式显示名；
   - PDF Options、Output Options、Manage OCR Models 三个对话框，以及 PDF 密码框（`DashboardPdfPasswordDialog.cpp`）；
   - 长截图工具条与全部确认框、旧截图编辑器、截图保存/复制/贴图提示与水印内容对话框；
   - WebView2 Markdown 预览的固定文案与编辑器辅助 UI（slash 命令名和分组名按 §10.6 保留英文）。
4. 语言切换没有全局通知机制：设置页改语言后，已打开的工作台、翻译结果窗口、托盘 tooltip 都不会刷新。`Auto` 已由 `PreviewChineseForLanguage` 正确重检测系统语言，且有草稿回滚；本轮只做回归，不再安排修复。
5. 结构性风险：同一组文案在多个文件中重复维护（工作台 tooltip 就存在两份），部分 `S::*` 文案函数已定义但从未使用；测试桩把 `IsChinese()` 固定为 false，中文分支实际上没有自动化覆盖。

### 1.1 目标定义（本次评审补充）

目标不是“修掉英文模式下的中文”，而是**双向完整覆盖**：

- 选择 English：所有 ZenCrop 自有用户可见文案均为英文；
- 选择 Chinese：所有 ZenCrop 自有用户可见文案均为中文，即完整汉化；
- 唯一允许两端使用同一字符串的是 §10 的定稿豁免：产品与技术标识、协议字段、文件扩展名、内部配置键、OCR 引擎原始返回、快捷键字母、用户数据、Markdown 命令名/分组名与图表 JSON 技术错误等。

因此实施验收必须以“每个界面元素都有 EN/ZH 两端”为单位，而不是以“是否还有中文”为单位。每个改动面都要留下 EN/ZH 对照清单。

### 1.2 双向覆盖基线（审查结论）

| 界面 | English 模式 | 中文模式 | 当前状态 |
| --- | --- | --- | --- |
| 托盘菜单 | 已有 | 已有 | OK；tooltip 不会随语言刷新 |
| 常规 / ZenCrop / 置顶设置页 | 已有 | 已有 | 六个页签及宿主按钮已有双语；广播后的整页同步刷新待补齐 |
| Screenshot 设置页 | 已有 | 缺失 | 整页未本地化 |
| OCR 设置页及子对话框 | 已有 | 缺失 | 整页未本地化 |
| 翻译主页面 | 已有 | 部分 | 下拉值、提示、标题缺失 |
| Providers / Prompts 管理页 | 已有 | 缺失 | 整页未本地化 |
| 工作台命令栏 / tooltip | 已有 | 已有 | Pause 被 Layout 覆盖；搜索 cue 不刷新 |
| 工作台图片 / 块 / 空态 | 已有 | 缺失 | Copy、Fit、No image、块标签 |
| 工作台 OCR 模式显示名 | 已有 | 缺失 | 中文模式仍显示 `OCR: Windows OCR` 等（`OcrDashboardWindow.cpp:218-232`） |
| PDF / Output / 模型下载对话框 | 已有 | 缺失 | 整页未本地化 |
| 长截图 / 截图编辑器 | 已有 | 缺失 | 整页未本地化 |
| 截图取色器对话框（自绘 OK/Cancel） | 缺失 | 已有 | 恒中文，英文模式显示“确认/取消” |
| 截图保存/复制/贴图提示 | 已有 | 缺失 | `ScreenshotSession.cpp` 整片未本地化 |
| 水印内容对话框 | 已有 | 缺失 | 标签与时间插入下拉全英文 |
| 翻译 Models 选择器 | 已有 | 缺失 | `TranslationModelPickerDialog.cpp` 零本地化 |
| PDF 密码框 | 已有 | 缺失 | `DashboardPdfPasswordDialog.cpp` 零本地化 |
| 取色器提示 / toast | toast 已有 | 提示缺失 | 双向各缺一处 |
| 翻译结果窗口 | 已有 | 已有 | 基本 OK；切换语言不刷新 |
| WebView Markdown 预览 | 已有 | 缺失 | 整页未本地化 |

## 2. 当前实现机制

### 2.1 语言状态

- 唯一运行时状态：`src/core/Strings.cpp:5` 的 `static bool g_chinese`。
- 启动初始化：`src/core/Strings.cpp:15-28` 的 `InitLanguage()`，读 `GeneralSettings::language`，`Auto` 时用 `GetUserDefaultUILanguage()` 判断。
- 运行时写入：`S::SetLanguage(bool)`，调用点：
  - `src/ocr/ui/SettingsSimplePages.cpp:691-710`（常规页语言下拉 `IDC_GEN_LANGUAGE`，经 `PreviewChineseForLanguage` 预览）与 `src/ocr/ui/SettingsDialog.cpp:78/85/712/745`（草稿应用/关闭回滚）；
  - `src/ocr/ui/dashboard/OcrDashboardWindow.StateAndHelpers.cpp:671`（工作台“中/EN”按钮）。
- 持久化字段：`src/core/Settings.h:15-23` 的 `AppLanguage`，序列化在 `src/core/Settings.cpp:992-1007`。

### 2.2 文案生产方式

当前没有一个统一字串表，存在四种并行方式：

1. `S::*` 集中函数：只覆盖托盘菜单、常规/置顶页、截图提示等少量全局文案（`src/core/Strings.h`）。
2. 调用点三元表达式：`S::IsChinese() ? L"中文" : L"English"`，分布在所有模块。
3. 带 `bool zh` 参数的纯格式化函数：`DashboardModels.h`、`DashboardSourceRailModel.cpp` 等。
4. 资源模板英文 + 局部重设：`src/resources.rc` 固定英文，部分页面在 `WM_INITDIALOG` 里用 `S::*` 覆盖。

第 1 种本应成为统一入口，但 `S::GeneralCaption()`、`S::AotCaption()`、`S::ZenCropCaption()` 当前无任何调用点。六个主页面页签并非取自 `resources.rc` 的 `CAPTION`，而是在 `src/ocr/ui/SettingsDialog.cpp:26-42` 的 `UpdateSettingsDialogStrings()` 中通过 `TabCtrl_SetItem` 设置为双语；可顺带收敛到既有 `S::*Caption()`，但不得把它当成“页签尚未汉化”重新施工。

### 2.3 刷新时机

- 工作台：`OcrDashboardWindow::RefreshAllTexts()`（`StateAndHelpers.cpp:674-775`）会重设命令栏按钮、tooltip、布局并重绘，但只由自身“中/EN”按钮、创建流程和少数导入流程调用。
- 设置对话框：语言下拉框经 `PreviewChineseForLanguage` 调用 `S::SetLanguage` 做实时语言预览（`Auto` 走 `S::IsSystemChinese()` 重检测），取消/关闭及提交失败会回滚草稿语言。现有 `UpdateSettingsDialogStrings()` 已刷新宿主按钮、六个页签和常规页部分控件，Apply 后还会按既有契约经 `RecreateSettingsPages()` 重建页面；Screenshot/OCR 等页面尚未形成统一的即时刷新入口。
- 设置宿主契约：主设置窗口不是 PropertySheet，而是自定义 `TabCtrl + CreateDialogParamW`；禁止引入 `PSP_USETITLE`、`PropSheet_*` 或依赖 `PROPSHEETPAGEW/PSN_APPLY`。
- 翻译结果窗口：文案在构造时一次性写入（`TranslationResultWindow.cpp:539-982`），之后无语言刷新路径。
- 托盘 tooltip：`main.cpp:508-516` 启动时 `NIM_ADD` 写入 `S::TrayTip()`，没有 `NIM_MODIFY` 更新路径。
- 没有 `WM_APP` 语言变更广播，也没有订阅机制。

## 3. 缺陷清单与证据

严重度定义：
- P0：直接影响用户报告或产生明显混排；
- P1：整页/整对话框缺失一种语言；
- P2：局部文案、错误提示或状态文案缺失；
- P3：结构性、重复维护、可测试性问题。

### 3.1 英文模式下仍显示中文（P0）

| 位置 | 证据 | 影响 |
| --- | --- | --- |
| 悬浮取色器快捷键提示 | `src/screenshot/HoverMagnifierWidget.cpp:555`：`DrawTextW(textDc, L"C: \u590D\u5236\u989C\u8272\u503C", ...)` | 英文模式下固定显示“C: 复制颜色值”，即用户报告的问题 |
| 截图取色器对话框 OK/Cancel | `src/screenshot/overlay/OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610`：`ScreenshotColorPickerDrawButton(hdc, l.ok, L"\x786e\x8ba4", ...)` / `l.cancel, L"\x53d6\x6d88"` | 英文模式下固定显示“确认/取消”；该 TU 无任何 `S::IsChinese()`，入口在 `ToolbarInteraction.cpp:706、740` |
| CJK 序号样式 | `src/screenshot/overlay/OverlayWindowScreenshot.ArrowGeometry.cpp:1484-1488` | 用户主动选择的“中文数字”编号样式，属于功能而非语言适配，不应修改 |

扫描方法（已修订）：对 `src/**`（排除 vendor）同时匹配**裸 CJK 字面量、`\uXXXX` 与 `\xXXXX` 转义**三类形态，再逐条确认该字面量是否进入实际 UI 写入调用并被 `S::IsChinese()` / `zh` / `StageText` 控制。除 `Strings.cpp`、`ScreenshotToolbarText.cpp` 这类集中映射文件外，已知“中文写死且面向用户”的点就是上表前两行，**两行都必须修**。上一版只声明裸 CJK 与 `\uXXXX`，因此漏掉 `\x786e\x8ba4` 这一类；Phase 5 的守卫脚本必须按本节口径实现。

### 3.2 中文模式下仍显示英文（P0/P1）

#### 3.2.1 设置对话框

主设置窗口当前是自定义 `TabCtrl` 宿主，不是 PropertySheet。`src/ocr/ui/SettingsDialog.cpp:26-42` 已为 General / ZenCrop / Always On Top / OCR / Screenshot / Translate 六个页签提供双语文本；`resources.rc` 中旧 `CAPTION` 和旧 `psp/PSP_USETITLE` 描述均不是本轮施工依据。真正缺口在页面本体与子对话框：

- Screenshot 页位于 `src/ocr/ui/SettingsSimplePages.cpp`：`Format:`、`Save Quality:`、`Quick Save:`、`Screenshot:`、`Include cursor`、`Enable color picker`、`LongShot start:`、`Auto crop on reverse scroll`，以及 `Wait for Start / Vertical auto-start / Horizontal auto-start / Show Start/Stop only` 和 `Select Quick Save Folder` 仍需双语。
- OCR 页位于 `src/ocr/ui/SettingsOcrPage.cpp`，资源模板仍是英文 fallback：
  - 页内标签 `Font Size:`、`OCR Mode:`、`Language:`、`Task:`、`API URL:`、`Token:`、`Timeout (s):`、`Model Dir:`、`Prompt:`、`Port:`、`Idle exit:`、`Alt Model:`；
  - 模式下拉、语言下拉和 OCR 任务等显示文本；产品名和技术标识按 §10 保留，检测尺寸策略 `Custom / Balanced...` 按 §10.2 保留英文；
  - `Test Connection`、`Start & Test Server`、连接/服务器 MessageBox 与 `Resolved: ...` 状态文本。
- 子对话框 `Document Options`、`PP-OCRv6 Options`、`Manage OCR Models` 的资源标题、标签和状态文本英文；实施时分别在现有 UI owner 中覆盖，不再引用旧单体 `SettingsDialog.cpp` 的行号。

页签既有双语不属于缺陷。`S::GeneralCaption()`、`S::AotCaption()`、`S::ZenCropCaption()` 未接线只是重复文案治理项，可在 `UpdateSettingsDialogStrings()` 内复用，不得改动宿主架构。

#### 3.2.2 翻译设置与管理页

Translate 主页面部分本地化（`TranslationSettingsPage.cpp:226-263`），但：

- 下拉框值全部英文写死：源/目标语言 `Auto`、`Chinese (Simplified)`、`Auto: Chinese <-> English`（`TranslationSettingsPage.cpp:289-300`）；OCR 路由 `Current OCR settings`、`Local PaddleOCR`、`Cloud PaddleOCR`（`301-305`）；提示词 `Accurate / Natural / Concise / Technical`（`320-323`、`408-411`）；
- 页面进入时 `custom endpoint` 回退文案（`TranslationProviderSettingsPage.cpp:1136-1149`，`dataHost` 为空时显示）英文；
- Providers 管理页（`resources.rc:229-295`）的 `Provider:`、`Add`、`Copy`、`Enable in Translate`、`Name:`、`Reset profile`、`Delete`、`Base URL:`、`API protocol:`、`Auth:`、`Model:`、`Test connection`、`Region:`、`Custom model`、`Remove`、`Models...`、`Fetch available models`、`Restore defaults`、`Reasoning:`、`Temp:`、`API key:`、`Show`、`Clear`、`Advanced JSON:` 全部英文；
- Providers 管理页运行时文案：
  - 认证模式 `Bearer API key / API key / No authentication`（`TranslationProviderSettingsPage.cpp:495-497`）；
  - 推理档位 `Provider default / Off / Minimal / High / XHigh`（`515-522`）；
  - Key 状态 `Not required / Clear pending / Replacement pending / Key visible temporarily / Stored securely / Not configured`（`646-659`）；
  - 测试按钮 `Test connection`、`Testing...`、`Connection succeeded/failed`（`881-889`、`992-993`）；
  - 删除/信息提示框正文与标题（`1185-1194`、`1354-1371`）。
- Prompts 管理页（`resources.rc:319-339`）全英文；
- 两个管理页的窗口标题在 `TranslationSettingsPage.cpp:478`、`483` 写死英文（`Translation Providers` / `Translation Prompts`）；
- **Models 选择器整窗零本地化（本轮新增归属）**：`IDD_TRANSLATION_MODEL_PICKER`（`resources.rc:301-317`）的 `Search:` 是 `-1` 静态标签（`rc:306`），按钮 `Set active / Add / Select all / Clear all`、列头 `Model / Display name`（`TranslationModelPickerDialog.cpp:305-308`）、来源列 `My list / Fetched / Built-in`（`:209-232`）、两处超额/替换警告框正文与标题（`:242-283`）全英文；该文件 `S::IsChinese()` 出现 0 次。

#### 3.2.3 OCR 工作台

| 位置 | 证据 | 说明 |
| --- | --- | --- |
| Pause/Continue 被覆盖为英文 | `OcrDashboardWindow.Batch.cpp:2059-2069` 先按 `zh` 写成“暂停队列/继续队列”，随后同函数 `2070` 调用 `LayoutControls()`；`OcrDashboardWindow.Layout.cpp:43-45` 无条件写入 `L"Continue" / L"Pause"` | 中文模式下最终必显示英文；这是刷新顺序缺陷，不只是漏翻 |
| 图片块 Copy 按钮 | `OcrDashboardWindow.Messages.cpp:1831`：`graphics.DrawString(L"Copy", ...)` | 中文模式恒英文 |
| 缩放条 Fit | `OcrDashboardWindow.ImagePreview.cpp:642`：`drawButton(4, L"Fit", ...)` | 中文模式恒英文 |
| 空图提示 | `OcrDashboardWindow.StateAndHelpers.cpp:1485`、`DashboardPdfOptionsDialog.cpp:122`：`L"No image"` | 中文模式恒英文 |
| 文件夹导入输出摘要 | `DashboardFolderImportOptionsDialog.cpp:131`：`Output: not selected` / `Output: ` | 该对话框其余部分已本地化，仅此摘要漏翻 |
| 块类型显示名 | `OcrDashboardWindow.Blocks.cpp:34-57`：`Title / Heading / Formula / Text line / Text` | 显示在画布/预览块标签，中文模式恒英文 |
| PDF Options 对话框 | `DashboardPdfOptionsDialog.cpp:122、278-281、315-323、343、368、692-1003、1269`；`DashboardPdfOptionsPreview.cpp:43-103` | 整个对话框（标题、标签、按钮、校验提示、预览状态）零本地化 |
| Output Options 对话框 | `DashboardOutputArtifactOptionsDialog.cpp:152-186、236-239、258-260、276-279、578-637、848` | 除工具栏摘要函数外，对话框本体全英文；`DashboardFormatOutputArtifactSummary` 的 ` · no cover`、` · auto`、` | assets ` 等固定英文 |
| Manage OCR Models | `OcrModelDownloadDialog.cpp:127、169-194、228-243、263-264、306-309、351-360`；`resources.rc:354-377` | 整个对话框零本地化；`OcrModelInstaller.cpp:639-692` 的 `userMessage` 也是英文 |
| 预览不可用提示 | `OcrDashboardWindow.ImagePreview.cpp:1128、1309、1313`：`Markdown preview failed...`、`Translation preview unavailable` | 中文模式下错误提示英文 |
| 残余状态/错误文案 | `OcrDashboardWindow.Batch.cpp:256、291、313、438、1052、3054、3471` 等 | 中文分支存在但个别错误字符串只有英文；需逐条归并 |
| OCR 模式显示名 | `OcrDashboardWindow.cpp:218-232`：`OCR: Windows OCR` / `OCR: PaddleOCR Cloud` / `OCR: PaddleOCR-VL 1.6 Local` / `OCR: PP-OCRv6 Local` | 中文模式恒英文；该 TU 无 `S::IsChinese()`，与 §10.7 已定稿的“部署修饰词汉化、产品名保留”冲突 |
| PDF 密码框 | `DashboardPdfPasswordDialog.cpp:125、138、144、260-261、286` | 整窗零本地化：prompt 文本、`OK`/`Cancel`、`PDF password` 标题、对话框打开失败提示 |

#### 3.2.4 截图与长截图

| 位置 | 证据 | 说明 |
| --- | --- | --- |
| 取色成功 toast | `src/screenshot/OverlayWindow.cpp:2527-2529`：`ShowToast(L"Color Copied")` | 中文模式英文；与 3.1 的取色器提示正好相反 |
| 长截图工具条 | `src/screenshot/longshot/LongShotSession.cpp:481-500`：`Move toolbar / Direction / Vertical / Auto scroll / Auto crop / Start / Stop / Edit / Save / Quick save / Close / Copy and close` | 完全没有中文映射 |
| 长截图确认框 | `LongShotSession.cpp:1083-1135`、保存路径 `1346-1533` | `Match failed`、`Super long screenshot`、`Maximum stitching length reached.` 等全英文（旧引用 `:1371-1372` 实为注释，真实保存失败/警告消息在 `1346-1533`） |
| 长截图编辑器 | `src/screenshot/ScreenshotEditorWindow.cpp:84、116-121、176-178、200-206、225-250、262-288` | 标题 `ZenCrop Screenshot`、按钮 `Copy / Save... / Quick Save / Pin / Copy OCR Text / Close`、全部 MessageBox 与文件对话框标题英文 |
| 截图取色器对话框 | `OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610`（`\x786e\x8ba4` / `\x53d6\x6d88`） | 恒中文，英文模式显示“确认/取消”；与 §3.1 第二行同一处，修在 Phase 0 |
| 截图保存/复制/贴图提示 | `ScreenshotSession.cpp:124、136、187-251`：`Failed to copy image.`、`Failed to create pinned image.`、`Save Screenshot`、透明度丢失确认、文件类型过滤器与文件对话框标题 | 中文模式整片英文 |
| 水印内容对话框 | `OverlayWindowScreenshot.ToolbarInteraction.cpp:100-127`：`Time:`、`Insert time`、`ISO 24h`、`Date`、`Time`、`Apply`、`Cancel` | 中文模式全英文；用户输入的水印文本不翻译 |

截图工具条本身走 `ScreenshotToolbarText.cpp` 映射，覆盖完整；经脚本比对，所有 `ScreenshotToolbarLiteralTextLocal(...)` 的英文 fallback 都有中文映射，且侧栏四项（`ToolbarRender.cpp:605-608`）经 `ScreenshotToolbarDisplayTextLocal`（`:629-630`）映射后再入命中表，未发现遗漏。

#### 3.2.5 WebView2 Markdown 预览

预览 UI 是纯前端固定英文，宿主没有任何语言消息：

- `webview_assets/ocr-preview/index.html:2` `<html lang="en">`；`:25` `No OCR record selected.`
- `preview.js:653-667` 浮动工具条 `Copy` / `Copy block content` / `Edit` / `Edit block`
- `preview.js:363、373、2101` 空态、渲染失败、超大文档限制提示
- `preview.js:1129、1605-1617` 表格编辑器、图片字段编辑器的 `aria-label` 与字段标签（Alt/Title/Caption 等）
- `rich-editor-ui.js:124、151、176、224、270、375、420-428` 表格尺寸选择器、slash 菜单、命令空态 `No matching command`、链接弹层
- `rich-editor.js:904-937` 命令面板分组与命令名：`Basic/Text`、`Headings/Heading 1`、`Lists/Bulleted list`、`Formatting/Bold/Italic/Strike/Inline code/Link` 等；这些按 §10.6 保留英文，不计入缺陷，只作为边界证据记录
- `markdown.js:482` `Rendering diagram...` 属于待本地化固定提示；图表 JSON 技术校验错误按 §10.6 保留英文，只有 ZenCrop 包装层错误提示需要双语

宿主侧 `OcrMarkdownPreviewHost.cpp`（位于 `src/ocr/`）只发送 `render`、`setPreviewFontSize` 等消息，没有 `setLanguage`；其创建/贴图失败消息（`:652、941、1035、1083-1222`）全是英文（旧引用 `:631、877、1017-1178` 中的 `:877` 实为注释，见 §12）。

产品口径（已定稿）：预览固定提示（空态、浮动工具条 Copy/Edit、状态、ZenCrop 包装层错误、`No matching command`、`Rendering diagram...`）纳入汉化；`rich-editor.js` 的命令名与分组名（Bold / Heading / Table 等）、Markdown 语法名和图表 JSON 技术错误保留英文。

#### 3.2.6 原生对话框的既定限制

文件选择器、颜色选择器、`MessageBox` 标准按钮、真正由系统/PropertySheet 提供的标准按钮跟随 Windows UI 语言，应用内语言无法改变。主设置窗口自己的 OK/Cancel/Apply 已在现有宿主中双语，不属于此例外。这些系统按钮不应算作 ZenCrop 漏翻，避免实施阶段误改。

### 3.3 语言切换传播缺陷（P1）

1. 设置页切换语言后只刷新部分宿主与常规页文案
   - 语言下拉（`src/ocr/ui/SettingsSimplePages.cpp:692-710`）会实时预览语言状态，现有 `UpdateSettingsDialogStrings()` 已覆盖宿主按钮、六个页签及常规页部分控件；Screenshot/OCR 等页面、下拉项和布局仍缺少统一刷新，新开的子对话框才会使用新语言。
2. 已打开的工作台不会收到变更
   - 工作台仅在自己的“中/EN”按钮里调用 `RefreshAllTexts()`（`OcrDashboardWindow.Messages.cpp:907`）。
   - 用户在托盘“设置”里改语言后，工作台标题、按钮、tooltip 仍是旧语言，直到重开窗口或按自身语言按钮。
3. 翻译结果窗口、OCR 进度窗、toast 不会刷新
   - `TranslationResultWindow.cpp` 在构造时写入全部文案，无刷新入口。
4. 托盘 tooltip 不会更新
   - `main.cpp:508` 启动时写一次 `szTip`，无 `NIM_MODIFY` 路径。
5. `Auto` 历史缺陷（**D 盘已修复，仅需回归**）
   - 旧树（G 盘备份）曾存在 `newLang == AppLanguage::Auto && S::IsChinese()` 缺陷（“自动”沿用当前运行时语言）；D 盘当前实现为 `src/ocr/ui/SettingsDialog.cpp:66-86` 的 `PreviewChineseForLanguage`：`Auto` 走 `S::IsSystemChinese()` 重新检测系统语言，且取消/关闭设置会回滚草稿语言。
   - 仅保留回归验证：中文系统上先经工作台按钮切 English，再在设置里选“自动”，应恢复中文。
6. 工作台搜索框 cue banner 仅创建时设置
   - `OcrDashboardWindow.Lifecycle.cpp:223`；`RefreshAllTexts()` 不更新 `EM_SETCUEBANNER`。

### 3.4 结构性与可测试性问题（P3）

1. 文案重复：
   - 工作台 tooltip 表在 `OcrDashboardWindow.Lifecycle.cpp:483-528` 和 `OcrDashboardWindow.StateAndHelpers.cpp:711-765` 各存一份，字段措辞还不完全一致（`Set output folder` vs `设置默认输出目录和派生产物`）。
   - 语言名称、OCR 路由名称在 Settings、TranslationSettingsPage、TranslationResultWindow 各自维护。
2. 已实现但未接线的集中文案：
   - `S::GeneralCaption()`、`S::AotCaption()`、`S::ZenCropCaption()` 无调用点。
3. 语言分支分散在调用点，无法静态检查；新增界面很容易漏。
4. 测试无中文覆盖：
   - `tests/dashboard_window_test_stubs.cpp:16-18`、`tests/dashboard_window_runtime_stubs.cpp:35-37`、`tests/support/dashboard_pdf_options_hermetic_stubs.cpp:12` 均把 `IsChinese()` 固定为 `false`。
   - 现有 `DashboardSourceRailBatchTaskStatusLabel(status, zh)` 等纯函数支持 `zh=true`，但没有用例。
5. `DashboardModels.h:1118-1121` 的 `BuildGlobalActivitySegments(..., bool zh = false)` 默认英文；当前调用点都显式传入 `S::IsChinese()`，但默认值给未来调用留下漏翻风险。
6. 清单式审查本身不可靠：上一版按“裸 CJK + `\uXXXX`”扫描，漏掉 `\xXXXX` 形态的取色器按钮，且漏掉 5 个整窗（Models 选择器、PDF 密码框、截图保存提示、水印对话框、OCR 模式显示名）。后续必须以“文件是否含 UI 写入调用（`DrawTextW`/`DrawString`/`SetWindowTextW`/`SetDlgItemTextW`/`SendMessageW(CB_ADDSTRING)`/`LVCOLUMNW`/`MessageBoxW`）但 `S::IsChinese()`/`zh` 计数为 0”做机械交叉核对，再补人工判读。

## 4. 优化方案

### 4.1 设计原则

1. 双向完整覆盖是验收目标：每个用户可见项必须同时具备 EN 与 ZH 文案，不存在“只写中文”或“只写英文”的用户可见项；允许两端同文的仅限 §10 的定稿豁免。
2. 保留 `S::IsChinese()` 作为唯一运行时权威，不引入第二套语言状态。
3. 不做大规模“全量替换三元表达式”的重构；按界面分批修复，优先用户可见与高复用模块。
4. 语言变更采用“显式广播 + 各窗口自刷新”：`S::SetLanguage` 只改运行时状态，由调用方在实际变化后广播 `WM_APP_LANGUAGE_CHANGED`，避免 `Strings.cpp` 反向依赖 UI 层；不增加无消费者的 language revision 状态。
5. 原生系统对话框（文件/颜色/MessageBox 标准按钮、真正由系统/PropertySheet 提供的标准按钮）跟随 Windows UI 语言，属于不可控例外；主设置窗口自己的按钮不在豁免内。本方案不为系统标准按钮新增自绘对话框。
6. 共享文案进 `Strings.h/cpp`；模块专属文案留在模块内（避免 `Strings.h` 变成巨型公共头），但同一文案只能有一个定义点。
7. Invariant 清单：产品名 PaddleOCR / PP-OCRv6 / ONNX / WebP / JSON / HTTP / API Key / Provider、协议字段、文件扩展名、OCR 引擎原始返回、快捷键字母（C、Esc）与用户数据（OCR 文本、选区内容）保持原样，不参与翻译。

### 4.2 Phase 0：修复用户报告与明显缺陷（独立交付切片）

本切片只处理已确定、无需新基础设施的 P0/P2 文案与刷新顺序，不夹带整页汉化、Fit/Prompt 命名或广播改造。

改动点：

1. `HoverMagnifierWidget.cpp:555`
   - 改为 `S::IsChinese() ? L"C: 复制颜色值" : L"C: Copy color value"`。
   - 该 TU **当前没有** `core/Strings.h`（现有 include 仅 `HoverMagnifierWidget.h`、`ScreenshotColorFormat.h`、`ScreenshotPixelUtils.h`、`ScreenshotUtils.h`、`core/WideFormatPrimitives.h`、`core/WideColorUtils.h`、`core/GdiHandles.h`），必须新增该 include，不依赖传递包含；L3 → L0 方向合法。
2. `OverlayWindow.cpp:2527-2529`
   - `ShowToast(S::IsChinese() ? L"已复制颜色值" : L"Color Copied")`。
3. `OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610`（本轮新增，P0）
   - 自绘 OK/Cancel 改为双语：`S::IsChinese() ? L"确认" : L"OK"`、`S::IsChinese() ? L"取消" : L"Cancel"`；该 TU 需新增 `core/Strings.h` include（当前无 `S::IsChinese()` 调用）。
   - 中文按钮文字更宽，必须同时核对按钮矩形与自绘文本的可用宽度（见 §7.1），必要时只放宽该按钮最小宽度，不改对话框整体布局。
4. `OcrDashboardWindow.Layout.cpp:43-45`
   - 删除无条件英文写入，统一由 `UpdateCloseCancelButtonText()`（`Batch.cpp:2058-2075`）负责；`LayoutControls()` 只负责测量。
   - **调用点基数为 11，不是 10**：`Batch.cpp:273、496、568、1873、1914、2032、2434、2748、2796、2913` 加 `src/ocr/ui/DashboardHistory.cpp:1366`（上一版漏计）。
   - Gate 口径改为**函数级最终刷新保证**，不再只数个数：对每个调用点，确认其所在函数的最后一次 UI 刷新必然经过 `UpdateCloseCancelButtonText()`（直接调用，或经 `Queue*File` → `Batch.cpp:580` 等既有路径到达）。
   - 已确认的缺口（必须在本切片内补齐）：`RetryFailedBatchJobs()`（`Batch.cpp:2902-3100`）全函数只有 `LayoutControls()` + `UpdateRetryFailedButton()`，没有 `UpdateCloseCancelButtonText()`；删除 Layout 的英文写入后，该路径会残留上一次的“暂停队列/继续队列”文案。补齐点在 `Batch.cpp:2921` 一带追加 `UpdateCloseCancelButtonText()`，不得恢复 `LayoutControls()` 的隐式写文案。
   - 其余调用点（273、496、2434、2748、2796 等）当前依赖后续 `Queue*File` 或 `UpdateActiveWorkUi` 路径到达刷新，实施时逐点走通并把结论写进提交说明，不得只核对行号。
   - 验证中文“暂停队列/继续队列”，英文 `Pause Queue/Resume Queue`。
5. 其余已确认的单点文案
   - `OcrDashboardWindow.Messages.cpp:1828`：Copy → 复制；
   - `OcrDashboardWindow.StateAndHelpers.cpp:1482`、`DashboardPdfOptionsDialog.cpp:119`：No image → 无图片；
   - `DashboardFolderImportOptionsDialog.cpp:132` 与 `DashboardPdfOptionsPreflight.cpp:210`：`Output: not selected` / `Output: ` 双语。
6. `Auto` 仅回归，不修改代码
   - D 盘已由 `PreviewChineseForLanguage + S::IsSystemChinese()` 正确实现；中文系统上先经工作台切 English，再在设置中选“自动”，`S::IsChinese()` 应恢复为 true，新打开的设置子页面显示中文。已打开窗口的全局同步留到 Phase 5 验收。

明确移出 Phase 0：`Fit`、OCR 模式显示名、PDF 密码框归 Phase 2；Translate 主页面语言/路由/Prompt 下拉值与 Models 选择器归 Phase 1；截图保存/水印对话框归 Phase 3；全局广播归 Phase 5。

验收：
- 英文模式取色器悬停提示、截图取色器对话框 OK/Cancel、toast 均为英文；中文模式分别为“C: 复制颜色值”“确认/取消”“已复制颜色值”；
- 中文模式下上述 Copy / No image / Output 文案全部中文，英文模式全部英文；
- Pause/Continue 的 11 个调用点按**函数级刷新保证**逐点核对（含 `RetryFailedBatchJobs` 的补齐），无旧文案残留；
- Auto 回归通过；
- Phase 0 单独构建、测试并交付后，再进入整页本地化。

### 4.3 Phase 1：设置与翻译管理界面完整本地化（P1）

1. 设置宿主与页签（复用现状，不改架构）
   - 六个页签已经双语，继续由 `SettingsDialog.cpp:26-42` 的 `UpdateSettingsDialogStrings()` 统一维护；本项只做重复文案收敛，不新增 `PSP_USETITLE`、`PropSheet_*` 或另一套页签刷新逻辑。
   - 页面仍是 `CreateDialogParamW + SettingsPageInit*`，需要整页重建时只能使用既有 `RecreateSettingsPages()`，并保持其焦点、控件 ID 与滚动位置恢复契约。
2. Screenshot 页
   - 在 `SettingsSimplePages.cpp` 对 §3.2.1 所列标签、LongShot 选项和文件夹选择标题做双语；资源模板保留英文 fallback。
3. OCR 页
   - 在 `SettingsOcrPage.cpp` 集中重设静态标签、模式下拉、语言和任务；检测尺寸策略与模型参数按 §10.2 保留英文，其余产品名保留、部署/功能描述按 §10.7 的定稿汉化。
   - `Test Connection` / `Start & Test Server`、全部 MessageBox 正文与标题、`Resolved: ...` 状态文本本地化。
4. OCR 子对话框
   - `Document Options`、`PP-OCRv6 Options`、`Manage OCR Models`：标题与所有标签/按钮/状态文本本地化。
   - `OcrModelDownloadDialog.cpp` 的状态、错误详情、按钮、确认框全部本地化；`OcrModelInstaller.cpp` 的 `userMessage` 不改后端模型，由 UI 层按 `OcrModelDownloadErrorCategory` 映射双语，`userMessage / technicalDetail` 保留为技术细节兜底。
5. Translate 主页面、Providers / Prompts 管理页、Models 选择器
   - `TranslationSettingsPage.cpp` 的语言名、OCR 路由和内置 Prompt 下拉显示文本本地化；值 ID 与持久化 token 保持英文不变。
   - Providers / Prompts 的资源静态标签在各自页面初始化与刷新入口中重设；组合项、状态文本、提示框和两个管理页标题（`TranslationSettingsPage.cpp:478、483`）本地化。
   - **Models 选择器（本轮新增）**：`TranslationModelPickerDialog.cpp` 的 `Search:` 标签、`Set active / Add / Select all / Clear all`、列头 `Model / Display name`、来源列 `My list / Fetched / Built-in`、两处警告框正文与标题全部双语；模型 ID、来源 token 与持久化值保持英文。
6. 资源模板静态控件补 ID（清单已按当前 `resources.rc` 重核）
   - `IDD_SETTINGS_OCR`（`rc:136-193`）：`(8-32)` 与 `OCR Mode:` **已有 ID**（`IDC_OCR_FONT_SIZE_RANGE`、`IDC_OCR_MODE_LABEL`）；上一版“为 `-1`”的说法作废，本项不再施工。
   - `IDD_SETTINGS_TRANSLATE_PROVIDERS`（`rc:229-295`）：仅 `Provider:`(234)、`Name:`(247)、`Base URL:`(252)、`API protocol:`(255)、`Auth:`(258) 为 `-1`。上一版的 `Endpoint:` / `API key:` 与现状不符：页面已是 `Base URL:` / `API protocol:`，且 `API key:` 已有 `IDC_PROVIDER_KEY_LABEL`。
   - `IDD_SETTINGS_TRANSLATE_PROMPT`（`rc:319-339`）：`Prompt:`(324)、`Name:`(330)、`Style instruction:`(333)、`Preview:`(337) 为 `-1`。
   - `IDD_TRANSLATION_MODEL_PICKER`（`rc:301-317`）：`Search:`(306) 为 `-1`。
   - `IDD_OCR_MODEL_DOWNLOAD`（`rc:411` 起）：`Bundle:`(416)、`Mirror:`(419)、`Location:`(422) 为 `-1`。
   - `IDD_OCR_PPOCRV6_OPTIONS`（`rc:375-409`）：`(0 = Auto)`(403) 为 `-1`。
   - 其余页面静态标签已有 ID；只补 ID，不改布局、控件类型与 tab 顺序。**General 页当前没有 `-1` 静态标签**（`rc:111-…` 全带 ID），旧的 `SetDlgItemTextW(hPage, -1, ...)` 说法在 HEAD 上已不成立，施工时不得为它新造 `-1`。

验收：
- 中文/英文分别关闭并重开设置后，从六个页签到每个子对话框均为当前语言（§10 豁免项除外）；
- Providers / Prompts 两个管理页标题与 Models 选择器整窗（含 `Search:`、列头、来源列、两处警告框）随语言切换；
- 下拉显示文本变化不影响值 ID、持久化 token 与已有配置；
- 补 ID 后逐项核对 `GetDlgItem` 命中、tab 顺序与布局，无 `-1` 新造项；
- 本阶段不提前承诺全局广播；打开窗口的即时同步由 Phase 5 统一验收。

### 4.4 Phase 2：OCR 工作台与 PDF/Output 对话框（P1）

1. 工作台：
   - `OcrDashboardWindow.ImagePreview.cpp:635-643` 的缩放条 `Fit` 按定稿改为中文“适应”；
   - `DashboardPdfOptionsDialog.cpp` 全量本地化（标题、标签、校验提示、按钮、预览状态）；`DashboardPdfOptionsPreview.cpp` 的 `Preview unavailable` 等。
   - `DashboardOutputArtifactOptionsDialog.cpp` 全量本地化（Profile 选择、封面/布局/资源项、摘要、按钮、标题）。
   - `DashboardFormatOutputArtifactSummary` 增加 `zh` 参数或提供双语版本，供对话框与工具栏共用。
   - 块显示名 `DashboardBlockDisplayLabel` 增加 `zh` 分支，与画布/预览传递的 `displayLabel` 一致。
   - **OCR 模式显示名（本轮新增）**：`OcrDashboardWindow.cpp:218-232` 按 §10.7 汉化部署修饰词（`本地（Windows OCR）` / `PaddleOCR 云端` / `PaddleOCR-VL 1.6 本地` / `PP-OCRv6 本地`），产品名与内部 mode token 不变；该 TU 目前没有 `S::IsChinese()`，需在本函数引入。
   - **PDF 密码框（本轮新增）**：`DashboardPdfPasswordDialog.cpp` 全量本地化（prompt 文本、`OK`/`Cancel`、`PDF password` 标题、对话框打开失败提示）；用户录入的密码本身属于用户数据，不翻译。
   - 逐条清理 `OcrDashboardWindow.Batch.cpp` 中只有英文的错误路径，统一走 `zh ? ... : ...`。
2. 重复文案合并：
   - 工作台 tooltip 表只保留一份（建议放在 `OcrDashboardWindow.StateAndHelpers.cpp` 或新增模块内小函数），创建流程与刷新流程共用同一数据。
3. 预览 fallback 错误（`ImagePreview.cpp`、`OcrMarkdownPreviewHost.cpp`）改为双语；宿主内部调试串不翻译。

验收：
- 中文模式下工作台按钮、空态、错误条、PDF/Output 对话框、OCR 模式显示名、PDF 密码框均为中文（§10 的技术标识与原始错误豁免除外）。
- 工作台内“中/EN”切换后，上述内容立即刷新。

### 4.5 Phase 3：截图与长截图（P1）

1. 长截图工具条：
   - 在 `LongShotSession.cpp:481-500` 的 `add(...)` 调用处按 `S::IsChinese()` 提供中英文标签。
   - 长截图确认框与状态消息（`1083-1135`、保存路径 `1346-1533`）全部双语；旧引用 `1371-1372` 是注释，不得作为修改锚点。
2. `ScreenshotEditorWindow`：
   - 该窗口仍由 `ScreenshotSession::OnLongShotEditRequested`（`ScreenshotSession.cpp:343-354`）用于长截图“编辑”，不能按废弃处理；标题、按钮、MessageBox、文件对话框标题全部双语。
3. 取色器 toast 与截图取色器对话框 OK/Cancel 已在 Phase 0 修复。
4. `ScreenshotSession.cpp`（本轮新增）
   - 复制/贴图失败提示（`124、136`）、保存对话框标题与文件类型过滤器（`187-201`）、透明度丢失确认（`220-221`）、保存失败提示（`239`）全部双语；文件类型名（`PNG/JPEG/BMP/WebP/AVIF`）按 §10.1 保留英文，仅其后的描述词随语言。
5. 水印内容对话框（本轮新增）
   - `OverlayWindowScreenshot.ToolbarInteraction.cpp:100-127` 的 `Time:` 标签、时间插入下拉四项（`Insert time / ISO 24h / Date / Time`）与 `Apply`/`Cancel` 按钮双语；用户输入的水印文本不翻译。
6. `PinnedImageWindow` 的标题 `ZenCrop Pin`（`PinnedImageWindow.cpp:89`）在标题栏可见时按定稿显示 `ZenCrop 贴图 / ZenCrop Pin`。

验收：
- 中文模式长截图全流程（工具条、开始/停止、匹配失败、超长提示、保存失败）无英文整句；
- 中文模式下截图复制/贴图/保存提示、保存对话框标题与过滤器描述、水印对话框全为中文；英文模式相反。

### 4.6 Phase 4：WebView2 预览本地化（P1）

方案：宿主显式下发语言，前端保留自己的字典，不把 C++ 字串拼进 JS。

1. C++ 侧：
   - `OcrMarkdownPreviewHost` 新增 `SetLanguage(bool zh)`，在创建完成与语言变更时 `PostWebMessageAsJson({"type":"setLanguage","language":"zh"/"en"})`。
   - `render` / `renderTransient` 消息可附带 `language` 字段作为兜底，避免时序丢失。
2. JS 侧：
   - `preview.js` 增加 `var uiLanguage = "en"` 与 `t(key)` 字典；处理 `setLanguage` 时更新 `document.documentElement.lang`、空态、工具条、编辑器字段标签与状态文本。
   - `rich-editor-ui.js` 的表格尺寸选择器、链接弹层和 `No matching command` 等固定辅助文案走同一字典。
   - `rich-editor.js` 的 slash 命令名与分组名（Bold / Heading / Table 等）按 §10.6 保留英文，不进入字典；只接入命令空态等已确定的固定提示。
   - `markdown.js` 的 `Rendering diagram...` 走字典；图表 JSON 技术错误按 §10.6 保留英文，ZenCrop 包装层错误提示双语。
   - `index.html` 的空态文本由 JS 初始化时写入，静态 HTML 只保留英文兜底。
3. 语言变更：
   - 工作台/翻译结果窗口切换语言时调用 `previewHost->SetLanguage(...)` 并触发一次重渲染或仅更新固定文案。

验收：
- 中文模式下预览空态、浮动工具条、块编辑器、表格/图片编辑器、链接弹层、`No matching command` 与 ZenCrop 包装层渲染提示全部中文；
- slash 命令名和分组名、Markdown 语法名、图表 JSON 技术错误保持英文，不作为漏翻；
- 英文模式下所有应本地化的固定文案均为英文；
- 扩展 `test_webview2_preview_contract`，至少断言初始语言兜底、`setLanguage` 后固定文案切换和上述 invariant，不只运行既有断言。

### 4.7 Phase 5：传播、合并与防回归（P2/P3）

1. 语言变更广播（定稿：预览即同步，回滚即同步）
   - `S::SetLanguage(bool)` 只更新运行时状态，不依赖 HWND，避免 core 反依赖 UI；本设计不引入 language revision。
   - 在 `src/core/AppMessages.h` 增加 `WM_APP_LANGUAGE_CHANGED = WM_APP + 10`；`+9` 已属于 `WM_APP_REREGISTER_HOTKEYS`，`+1…+8`、`+101/+102` 也已占用。
   - 在 `AppMessages.h` 声明、在 `main.cpp` composition root 实现一个无状态广播函数：必须在主 UI 线程调用，实现必须是**两条腿**：
     1. **显式** `PostMessageW(g_mainHwnd, WM_APP_LANGUAGE_CHANGED, 0, 0)`。`main.cpp:897` 的 `g_mainHwnd` 以 `HWND_MESSAGE` 创建，是消息窗口，**`EnumThreadWindows` 不会枚举它**；只做枚举则主窗口永远收不到消息，托盘 `NIM_MODIFY` 刷新路径根本不存在。
     2. `EnumThreadWindows(GetCurrentThreadId(), ...)` 补发其余可见顶层窗口（设置、工作台、翻译结果等），覆盖未来新增窗口。不使用 `HWND_BROADCAST`。
   - 主窗口收到消息后执行 `NIM_MODIFY` 更新 `szTip`，处理必须幂等（重复投递不重复创建图标、不漏 `NIM_DELETE`）。
   - 若未来出现非 UI 线程调用，先转投主窗口，不得枚举调用线程。
   - 设置页统一收口运行时切换：新增页内 `SetLanguagePreviewAndNotify(SettingsState*, bool)` 一类 helper，比较旧值后只调用 `S::SetLanguage` 和广播，由宿主消息 handler 统一刷新。`ApplyLanguagePreviewForDraft()`、`RestoreAppliedLanguagePreview()`、语言下拉、冲突重载、提交失败、IDCANCEL、WM_CLOSE 必须全部复用它；不得只在下拉分支广播。无实际语言变化时不广播。
   - 工作台 `ToggleLanguage()` 持久化后仅通过同一广播入口驱动刷新，由自身消息 handler 调用 `RefreshAllTexts()`，不再叠加一次直接刷新；启动 `InitLanguage()` 不广播。设置页 helper 也只负责状态与广播，宿主自身消息处理保持幂等，避免“直接刷新 + 自身广播”双刷。语言预览会使其他窗口同步更新，取消/失败回滚必须再次同步恢复。
   - 设置宿主收到消息后调用 `UpdateSettingsDialogStrings()` 并刷新各页面；需要重建时仅走 `RecreateSettingsPages()`。消息是 PostMessage 异步处理，可避免在组合框通知栈内直接销毁页面，但仍须回归焦点与滚动位置。
   - 工作台收到后调用 `RefreshAllTexts()` 并同步 preview host；翻译结果窗口新增 `RefreshLocalizedTexts()`；主窗口收到后用 `NIM_MODIFY` 更新托盘 `szTip`。
   - 设置、工作台、翻译结果和托盘必须即时刷新。正在进行的长截图/截图编辑等事务型会话允许在下次会话应用新语言，作为明确例外记录；不得为活动会话重建关键交互状态。
   - 不采用 `WM_ACTIVATE` 比较 revision 的降级路线，避免“激活后才更新”的不确定验收口径。
2. 单一文案来源
   - 不为减少三元表达式字符而新增公共 `S::Pick` API；新代码沿用现有 `S::IsChinese()` 或模块内 `zh` 纯函数，只有真实重复文案才收敛。
   - 把重复的语言名/OCR 路由名收敛为共享函数（例如 `S::LanguageName(id)`、`S::OcrRouteName(id)`），Settings、TranslationSettingsPage、TranslationResultWindow 共用。
3. 防回归
   - 在现有测试目标中扩展中文用例，不新建独立 test executable：
     - `test_dashboard_source_rail_model_contract`（已编译 `DashboardSourceRailModel.cpp`，包含 `src/ocr/ui`）：`DashboardSourceRailBatchTaskStatusLabel(status, true)` 全枚举断言；
     - `test_dashboard_source_rail_projection_contract`（已包含 `ocr/ui/DashboardModels.h`）：`BuildGlobalActivitySegments(..., true)` 的暂停、失败、排队分支；
     - 不要把 `test_dashboard_optimization_contract` 作为承载目标：它当前只包含 `src/core` 与 `src/ocr`，未包含 `src/ocr/ui`。
   - 增加一个轻量源码守卫脚本（可放 `scripts/`，由现有测试脚本调用或 CI 手动执行），**扫描口径按 §3.1 修订版**：同时匹配裸 CJK 字面量、`\uXXXX` 与 `\xXXXX` 转义（上一版只覆盖前两者，正是漏掉 `OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610` 的原因），且必须结合实际 UI 写入调用（`DrawTextW`/`DrawString`/`SetWindowTextW`/`SetDlgItemTextW`/`CB_ADDSTRING`/`LVCOLUMNW`/`MessageBoxW`）判断，避免把注释里的中文算作命中。
   - 脚本还必须做一项机械交叉核对：列出“含 UI 写入调用但 `IsChinese`/`zh` 计数为 0”的文件，人工逐条确认是走 `S::*` 还是真的漏翻（本轮据此发现 Models 选择器、PDF 密码框、截图保存提示、水印对话框、OCR 模式显示名五个整窗）。
   - 白名单只允许：`Strings.cpp`、`ScreenshotToolbarText.cpp`、CJK 序号数组、协议关键词匹配；Phase 4 落地后 `webview_assets/ocr-preview/*.js` 的 `t()` 双语字典会合法包含中文串，必须加入白名单（或把字典拆到独立语言表文件），否则守卫误报。
   - 脚本遵守 `scripts/*.ps1` 纯 ASCII 约定：中文匹配模式一律用 `\u` 转义字面量书写，不得在脚本里直接写中文字符。
   - 守卫必须能失败：至少用 `ColorPickerDialog.cpp:609-610` 的历史形态做一次反证（把该行临时改回硬编码中文，断言脚本报错），验证后还原。
   - 测试桩：纯函数用 `zh=true` 即可，不必给 `IsChinese()` 加全局测试开关；只有需要驱动 UI 文案的测试才需要可切换桩。

验收：
- 设置预览、Apply、Cancel、标题栏关闭、提交失败和冲突重载后，全局语言与所有要求即时刷新的窗口一致；
- 工作台切换、翻译结果、托盘 tooltip 与 WebView 固定文案同步更新；事务型会话例外有明确记录；
- 托盘 tooltip 刷新路径经 `g_mainHwnd` 显式投递验证（可临时断言消息到达），不得只依赖 `EnumThreadWindows`；
- `ctest` 中文分支用例通过；源码守卫脚本无新增告警，且反证用例（临时硬编码中文）能被脚本捕获。

## 5. 实施顺序与文件清单

建议顺序：Phase 0 → Phase 1 → Phase 2 → Phase 3 → Phase 4 → Phase 5。

Phase 0 触及文件：
- `src/screenshot/HoverMagnifierWidget.cpp`（含新增 `core/Strings.h` include）
- `src/screenshot/OverlayWindow.cpp`
- `src/screenshot/overlay/OverlayWindowScreenshot.ColorPickerDialog.cpp`（OK/Cancel 双语，含新增 `core/Strings.h` include）
- `src/ocr/ui/dashboard/OcrDashboardWindow.Layout.cpp`
- `src/ocr/ui/dashboard/OcrDashboardWindow.Batch.cpp`（`RetryFailedBatchJobs` 等 11 点函数级审计发现缺口时必改）
- `src/ocr/ui/DashboardHistory.cpp`（调用点 1366 的刷新保证核对，可能需要追加刷新）
- `src/ocr/ui/dashboard/OcrDashboardWindow.Messages.cpp`
- `src/ocr/ui/dashboard/OcrDashboardWindow.StateAndHelpers.cpp`
- `src/ocr/ui/dashboard/DashboardPdfOptionsDialog.cpp`（仅 `No image` 单点）
- `src/ocr/ui/dashboard/DashboardFolderImportOptionsDialog.cpp`
- `src/ocr/ui/dashboard/DashboardPdfOptionsPreflight.cpp`

Phase 0 不触及 `SettingsDialog.cpp`、`Strings.h/cpp`、`TranslationSettingsPage.cpp` 或 `ImagePreview.cpp`。Phase 1 触及 `SettingsSimplePages.cpp`、`SettingsOcrPage.cpp`、`resources.rc`、`TranslationSettingsPage.cpp`、`TranslationProviderSettingsPage.cpp`、`TranslationPromptSettingsPage.cpp`、`TranslationModelPickerDialog.cpp`、`OcrModelDownloadDialog.cpp` 与 OCR 子对话框 owner；Phase 2 触及工作台 dashboard 系列与 `OcrDashboardWindow.cpp`；Phase 3 触及 `LongShotSession.cpp`、`ScreenshotEditorWindow.cpp`、`ScreenshotSession.cpp`、`OverlayWindowScreenshot.ToolbarInteraction.cpp`、`PinnedImageWindow.cpp`；Phase 4 触及 `src/ocr/OcrMarkdownPreviewHost.*` 与 `src/ocr/ui/webview_assets/ocr-preview/*`；Phase 5 额外触及 `src/core/AppMessages.h`、`src/main.cpp`（显式 `g_mainHwnd` 投递）、现有测试目标与守卫脚本。

## 6. 验证方案

按仓库约定执行：

- 每个 Phase 完成后构建：`cmd.exe /d /c build.bat`；同一源码状态不重复构建。
- Phase 0 跑直接受影响的工作台/截图既有测试（含 `test_magnifier_geometry`，覆盖 `HoverMagnifierWidget` 改动；取色器对话框改动按截图侧既有测试回归）；Phase 2/5 扩展并运行 `cmd.exe /d /c tests\build_and_run.bat test_dashboard_source_rail_model_contract` 与 `test_dashboard_source_rail_projection_contract`（目标以仓库实际存在为准）。
- Phase 4 扩展并运行 `cmd.exe /d /c tests\build_and_run.bat test_webview2_preview_contract`，覆盖新增语言契约；反证前按 §7.10 删除本次测试生成的 `build/cmake/tests/webview_assets` 并核对安装副本。
- 本方案本身横跨设置、翻译、OCR、截图和 WebView，最终交付属于跨域高风险验收：除逐 Phase 的聚焦测试外，最终源码状态还应通过现有完整 hermetic/audit 入口；不得只用两个 source-rail 测试代表全案通过。
- 交付前：`git diff --check`。
- 不因额外“保险”重复运行已经通过的同状态门禁。

手工验收矩阵（必须在真实 Windows 桌面上完成）：

| 场景 | 操作 | 期望 |
| --- | --- | --- |
| 英文 + 取色器 | 截图后进入调整态，鼠标悬停取色 | 提示为 `C: Copy color value`；按 C 后 toast 为 `Color Copied` |
| 中文 + 取色器 | 同上 | 提示为 `C: 复制颜色值`；toast 为“已复制颜色值” |
| 截图取色器对话框 | 英文/中文各从截图工具条打开一次取色器对话框 | 英文为 `OK`/`Cancel`，中文为“确认/取消”；按钮无截断 |
| 设置页签 | 英文/中文各打开一次设置 | 6 个既有页签均为当前语言，无回归 |
| 设置 OCR 页 | 中英文分别打开，并在 Phase 5 后即时切换 | 标签、下拉项、测试提示均为当前语言 |
| Settings 实时预览 | 保持工作台、翻译结果和 WebView 打开，切换语言下拉但暂不 Apply | 所有要求即时刷新的窗口跟随预览语言 |
| Settings 回滚 | 预览另一语言后分别测试 Cancel、标题栏关闭、提交失败、冲突重载 | 全局语言与上述窗口全部恢复到最后已应用语言 |
| 工作台自身切换 | 点击“中/EN” | 工作台、设置、翻译结果、托盘 tooltip 和 WebView 固定文案同步 |
| 工作台队列 | 有活动批量时逐条覆盖 11 个暂停状态入口（含历史删除后的 `DashboardHistory.cpp:1366` 路径与 `RetryFailedBatchJobs` 重试路径） | 中文“暂停队列/继续队列”，英文 `Pause Queue/Resume Queue`，无旧文案 |
| PDF/Output 对话框 | 中英文各打开一次 | 全部文案当前语言 |
| PDF 密码框 | 对加密 PDF 各开一次 | prompt、`OK`/`Cancel`（中文“确定/取消”由系统按钮规则另行确认）、`PDF password` 标题为当前语言 |
| OCR 模式下拉 | 中英文各看一次工作台与设置页 | 产品名保留，部署修饰词当前语言 |
| 翻译 Models 选择器 | 中英文各打开一次（含 Select all/Clear all 与超额警告） | 按钮、`Search:`、列头、来源列与警告框为当前语言；模型 ID 不译 |
| 截图保存/复制/贴图提示 | 中英文各触发一次成功与失败分支 | 提示、保存对话框标题、过滤器描述为当前语言；格式名保留 |
| 水印内容对话框 | 中英文各打开一次 | `Time:` 标签、时间插入四项、`Apply`/`Cancel` 为当前语言 |
| 长截图 | 中英文各跑一次开始/停止/失败分支 | 工具条与确认框当前语言；活动会话不强制即时换语言 |
| Markdown 预览 | 中英文各查看空态、Copy/Edit、编辑器、slash 面板 | 固定提示当前语言；命令名/分组名及技术错误按 invariant 保留英文 |
| Auto | 中文系统，先切 English，再选“自动” | 回到中文 |

## 7. 风险与边界

1. 资源模板运行时重设会改变控件尺寸；需要在 `WM_INITDIALOG` 后重新 `LayoutControls`/`MapDialogRect`，否则中文文案可能截断。Phase 1 要为每个页面检查布局。
2. WebView2 的 `setLanguage` 若在文档 ready 前发送会丢失；必须保留 `render` 消息中的语言兜底。
3. 翻译 Providers 页的标签数量多，改资源模板 + 运行时覆盖容易遗漏；建议建立页面控件清单逐项核对。
4. 广播必须只在实际语言变化后触发，并覆盖预览、回滚、冲突重载与取消/关闭；遗漏任一回滚路径都会使全局状态与其他窗口不一致。
5. 不翻译引擎/协议原始错误：这些字符串可能包含 HTTP 状态、Win32 错误和远端返回；只翻译 ZenCrop 包装层。
6. 原生文件/颜色/MessageBox 标准按钮跟随系统 UI 语言，属于不可控面；本方案明确不为这些系统按钮新增自绘对话框。
7. 资源模板补 ID 会同时触及 `resources.rc` 与 `Settings.h`；当前 General 页没有 `-1` 静态标签，不得为它新造。补 ID 后必须人工核对 `GetDlgItem`、tab 顺序与布局。
8. Phase 0 删除 `LayoutControls()` 的按钮文案写入后，任何遗漏的暂停状态路径都会显示旧文案；必须按 Phase 0 的 **11 个**调用点逐一核对，并验证每个调用点所在函数最终到达 `UpdateCloseCancelButtonText()`（`RetryFailedBatchJobs` 已确认是真实缺口，必须补）。
9. 设置页签已有 `UpdateSettingsDialogStrings()` 即时刷新，不再引入 `TCM_SETITEMW` 新路径。若页面经 `RecreateSettingsPages()` 重建，必须验证组合框通知重入、焦点、控件 ID 与各页滚动位置；不得退化为 PropertySheet 或丢失现有状态恢复。
10. WebView 资产工程铁律（Phase 4 必读）：`webview_assets` 必须保持 **LF 行尾**——`OcrMarkdownPreviewHost` 静态契约按 `\n` 匹配 `preview.css`，本机 `core.autocrlf` 会在 `git checkout`/`stash` 后把资产转成 CRLF 并导致 `test_webview2_preview_contract` 失败（无 `.gitattributes`，勿改 git 配置，按 LF 写回）。改资产做门禁反证时必须先删 `build/cmake/tests/webview_assets` 强制重建并核对安装副本确实含有改动。Phase 4 验收必须跑 `cmd.exe /d /c tests\build_and_run.bat test_webview2_preview_contract`。
11. 广播接收者必须覆盖消息窗口（Phase 5 硬约束）：`main.cpp:897` 的 `g_mainHwnd` 是 `HWND_MESSAGE` 窗口，`EnumThreadWindows` 不会枚举它。只用枚举会让托盘 tooltip 刷新静默失效，且这类失效在自动化里看不出来，必须在实现里显式 `PostMessageW(g_mainHwnd, ...)` 并保留枚举作为补充。
12. 中文扫描口径必须覆盖 `\xXXXX`（Phase 5 硬约束）：本轮 P0 漏检正是 `L"\x786e\x8ba4"` 这类形态。守卫脚本若只匹配裸 CJK 与 `\uXXXX`，会再次放过同一缺陷；脚本还要避免把注释里的中文当作命中。

## 8. 建议的完成定义

- 双向完整覆盖：英文模式下所有 ZenCrop 自有用户可见文案为英文；中文模式下全部为中文（仅 §10 的定稿豁免除外）。
- 每个 UI 面都有一份 EN/ZH 对照清单，实施完成时逐项打勾；不允许“暂时英文/暂时中文”的遗留项。
- 语言预览、应用与回滚后，设置、工作台、翻译结果、WebView 固定文案和托盘 tooltip 均同步；活动长截图/截图编辑事务按 §4.7 的例外在下次会话应用，不宣称即时刷新。
- 六个设置页签沿用现有即时双语刷新，无 PropertySheet 回退。
- `Auto` 行为正确。
- 相关 hermetic 测试与手工矩阵通过，且新增中文分支断言。

## 9. 方案自审结论与实施前 Gate

### 9.1 评审演进与当前准入结论

**二次评审已收口（保留有效）**：

1. 设置宿主已按 D 盘现状改为 `TabCtrl + UpdateSettingsDialogStrings + RecreateSettingsPages`；六个既有双语页签退出缺陷范围，PropertySheet 施工路线全部删除。
2. Phase 0 收窄为可独立交付的单点修复，不再夹带 Fit、Prompt 或广播。
3. 广播明确为“预览即同步、回滚即同步”，覆盖下拉、Apply、Cancel、关闭、提交失败与冲突重载。
4. WebView 固定辅助文案与 slash 命令名/分组名的边界已统一，验收不再互相矛盾。
5. §10.7 的产品口径已定稿，不存在施工中途再决定显示文本的待定项。
6. 最终验证按跨域高风险处理，WebView 新增行为必须进入现有契约测试。

**三次定点复核判定为 No-Go，本版已修订的 4 项阻塞**：

1. P0 漏检：`OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610` 用 `\xXXXX` 恒写“确认/取消”，上一版“英文模式只剩一处中文”错误；扫描与守卫口径改为覆盖裸 CJK + `\uXXXX` + `\xXXXX` 并核对实际 UI 写入调用（§3.1、§4.7.3、§7.12），该点并入 Phase 0 修复（§4.2.3）。
2. 覆盖清单漏 5 个界面：Models 选择器（§3.2.2 → Phase 1）、PDF 密码框与 OCR 模式显示名（§3.2.3 → Phase 2）、截图保存/复制/贴图提示与水印内容对话框（§3.2.4 → Phase 3）；对应文件清单（§5）与手工矩阵（§6）同步补齐。
3. 广播接收缺陷：`main.cpp:897` 的 `g_mainHwnd` 是 `HWND_MESSAGE` 消息窗口，`EnumThreadWindows` 不枚举它；广播改为“显式投递 `g_mainHwnd` + 枚举补充”（§4.7.1、§7.11）。
4. Pause 清单与 Gate 不充分：调用点为 **11** 处（含 `DashboardHistory.cpp:1366`），且 `RetryFailedBatchJobs()`（`Batch.cpp:2902-3100`）缺刷新，删除 Layout 英文写入后会残留旧文案；Gate 改为函数级最终刷新保证（§4.2.4、§7.8）。

**当前准入**：Phase 0 可开工；Phase 1–5 按 §9.3 逐段解锁，且每段开工前必须复核本节 4 项修订未被回退。

### 9.2 产品口径（已定稿）

| 问题 | 决定 |
| --- | --- |
| 原生文件/颜色/MessageBox 标准按钮是否跟随应用语言 | 否，跟随系统 UI 语言；主设置窗口自己提供的 OK/Cancel/Apply 仍按应用语言 |
| 设置页签与页面是否即时刷新 | 是；复用现有自定义宿主，不允许 PropertySheet 或“重开才生效”降级 |
| 其他窗口是否跟随设置实时预览 | 是；取消、失败与冲突回滚也必须同步恢复 |
| 翻译结果窗口是否立即刷新 | 是，走 `WM_APP_LANGUAGE_CHANGED` |
| 活动长截图/截图编辑事务是否立即刷新 | 否，下次会话应用，避免重建活动状态 |
| OCR 引擎原始错误、协议字段是否翻译 | 否，只翻译 ZenCrop 包装层 |
| CJK 序号样式是否算漏翻 | 否，属于功能设计 |
| §10.7 的 Fit、块标签、Pin、OCR 任务/模式、内置 Prompt 名 | 按 §10.7 定稿汉化；技术标识保留 |

### 9.3 实施顺序 Gate

1. **先独立交付 Phase 0**：取色器悬停提示/toast、**截图取色器对话框 OK/Cancel**、Pause 覆盖、Copy/No image/Output 单点文案及 Auto 回归。Pause 的 **11 个**调用点必须按函数级最终刷新保证核清，且 `RetryFailedBatchJobs()` 缺口已补齐，否则不得进入下一切片。
2. 再做 Phase 1 的“补静态 ID + Screenshot/OCR 页”垂直切片，随后完成 Translate 主页面、Providers/Prompts 与 **Models 选择器**；不重做既有页签。
3. 依次工作台/PDF/Output（含 Fit、块标签、**OCR 模式显示名、PDF 密码框**）→ 长截图/编辑器/Pin/（**截图保存提示、水印对话框**）→ WebView → 广播与守卫。
4. Phase 5 开工前必须先落地“显式投递 `g_mainHwnd` + 枚举补充”的广播实现与托盘 `NIM_MODIFY`，再做其余订阅刷新与守卫脚本；守卫脚本必须先在 `ColorPickerDialog.cpp:609-610` 的历史形态上反证能失败。
5. 每完成一个切片，按 §6 构建、运行直接相关测试并更新对应 EN/ZH 对照清单；最终源码状态再跑跨域完整验收。
6. 任一源码事实与本方案冲突时停止该切片并按 D 盘当前 owner 重核，不得用 §12 的旧行号或 G 盘结构继续施工。

## 10. 不汉化清单与原先待定项（已定稿）

口径说明：这里的“不汉化”指中英两种模式都显示同一字符串，而不是只在中文模式保留英文。品牌名 `ZenCrop` 属于此项；窗口标题统一采用 `ZenCrop + 本地化后缀`（如 `ZenCrop 翻译`）。

### 10.1 品牌、产品名与协议名

- `ZenCrop`
- `PaddleOCR`、`PaddleOCR-VL 1.6`、`PP-OCRv6`、`Windows OCR`
- `ONNX`、`WebView2`、`Markdown`、`JSON`、`HTTP`、`API`、`API Key`、`URL`、`Token`、`Endpoint`、`Provider`
- Provider 名称（DeepSeek、OpenAI、Gemini、SiliconFlow 等）
- 文件格式：`PNG`、`JPEG`、`BMP`、`WebP`、`AVIF`、`PDF`

### 10.2 技术字段名与参数名（保留英文）

这些是高级配置字段，中文说明可放在 tooltip/提示中，字段名本身保持英文：

- Providers 页：`Base URL:`、`API protocol:`、`Auth:`、`Model:`、`Region:`、`Reasoning:`、`Temp:`、`Advanced JSON:`、`API key:`（以当前 `resources.rc` 的标签名为准，不再使用旧称 `Endpoint:`）
- OCR 页：`API URL:`、`Token:`、`Timeout (s):`、`Model Dir:`、`Prompt:`、`Port:`、`Idle exit:`、`Alt Model:`
- PDF/Output 页：`DPI`、`Max edge (px)`、`Max page size (MP)`、`Quality`、`Page format`
- 模型参数：`small`、`medium`、`Custom`、`Balanced (native res)`、`Quality (upscale small)`、`Fast (downscale large)`、`Official 3.7 (reference)`

动作按钮与状态（`Add / Delete / Reset / Show / Clear / Test connection / Stored securely / Not configured`）仍须汉化，不属于本豁免。

### 10.3 技术诊断与原始数据

- HTTP 状态、Win32 错误、Artifact ID
- OCR 引擎原始错误与 Provider 远端返回
- `OutputDebugString`、日志、性能计数
- manifest / JSON 字段键、缓存键、输出文件路径与文件名
- 用户数据：OCR 文本、选区内容、翻译结果、用户自定义 Prompt 内容

### 10.4 操作系统原生 UI

- 文件选择器、颜色选择器
- `MessageBox` 标准按钮（Yes/No/Cancel/OK）
- 真正由系统/PropertySheet 提供的标准按钮（OK/Cancel/Apply）；主设置窗口自己的按钮不属于本豁免，必须双语
- 系统菜单、输入法、窗口系统按钮

### 10.5 功能设计与格式

- CJK 序号样式（中文数字编号）
- 颜色值格式 `HEX / RGB / HSL / HSV`
- 快捷键字母 `C`、`Esc`
- 日期/时间与数字格式（跟随系统或现有格式化函数）

### 10.6 Markdown 编辑器（已定稿）

- slash 命令名与分组：`Bold`、`Italic`、`Heading 1`、`Table`、`Link` 等
- Markdown 语法名、图表 JSON 技术错误
- 预览中的固定提示（空态、Copy/Edit、状态、ZenCrop 包装层错误）仍按 Phase 4 汉化

### 10.7 原先可延后项的处理决定

按“完整汉化、技术标识保留”的目标定稿如下，不再保留待确认分支：

| 项目 | 定稿显示口径 |
| --- | --- |
| 工作台缩放条 `Fit` | 中文“适应”，英文 `Fit`；归 Phase 2 |
| 块类型标签 `Title / Heading / Formula / Text line / Text` | 中文“标题 / 段落标题 / 公式 / 文本行 / 文本”，英文保留原标签；只改显示名，不改布局模型 token |
| `PinnedImageWindow` 标题 `ZenCrop Pin` | 中文 `ZenCrop 贴图`，英文 `ZenCrop Pin` |
| OCR 任务下拉 | 功能描述汉化，例如 `OCR（纯文本）`、`表格识别（Markdown）`、`公式识别（LaTeX）`、`图表识别`、`印章识别`、`Spotting → 文字定位`；Markdown/LaTeX 和内部值 ID 保留 |
| OCR 模式下拉 | 产品名保留，部署修饰词汉化，例如 `本地（Windows OCR）`、`PaddleOCR 云端`；内部 mode token 不变 |
| 内置 Prompt 名称 | 中文“准确 / 自然 / 简洁 / 技术”，英文 `Accurate / Natural / Concise / Technical`；持久化 ID 不变 |
| 翻译目标语言 `Auto: Chinese <-> English` | 中文“自动（中英互译）”，英文保留原文 |

### 10.8 仍然必须汉化（不受本清单影响）

- 所有动作按钮、菜单项、确认框、ZenCrop 包装层错误提示、状态提示
- 设置页签标题与 Screenshot/OCR 页的通用标签
- Providers/Prompts 页的 Add/Delete/Reset/Show/Clear/测试状态
- 工作台 Pause/Resume、Copy、No image、预览失败提示
- 长截图工具条与确认框、截图编辑器按钮与消息
- WebView2 固定提示
- 语言名称（简体中文/繁体中文/日语/韩语）与 OCR 路由中的描述词

## 11. 实施状态

已实施（2026-10-31，v3.4.0）。Phase 0–4 全部落地，Phase 5 的广播、托盘、设置页、工作台、翻译结果窗口与 WebView 亦已接线；守卫脚本与中文用例见 §12.7。此前误在 G 盘备份副本（`G:\zencrop_ocr_pxipin`）实施过一轮，与本仓库无关，不作为任何依据。

**仍未签收**：多 DPI、双屏、负坐标屏与真实键鼠序列下的手工验收矩阵未执行——自动化通过不等于实机签收。

## 12. D 盘证据重核修正表（2026-10-31）

本方案最初在 G 盘分叉旧树上起草（该树设置代码还是单体 `src/core/SettingsDialog.cpp`，与 D 盘重构后的 `src/ocr/ui/` 分页布局不同）。以下为按 D 盘源码（v3.3.1 / 53402de）重核的修正记录。**§4、§9、§10 是唯一施工口径；本节只作历史修正索引。行号可能漂移，实施时按当前 owner 与字符串定位；若架构或既有行为与正文冲突，必须停止该切片重核，不得按旧树继续施工。**

### 12.1 路径修正

| 方案旧路径 | D 盘实际 |
| --- | --- |
| `src/core/SettingsDialog.cpp` | `src/ocr/ui/SettingsDialog.cpp`（宿主/路由）；页面分置 `SettingsSimplePages.cpp`（Screenshot 页、常规/语言下拉）、`SettingsOcrPage.cpp`（OCR 页）、`SettingsPages.cpp` |
| `src/window/OverlayWindow.cpp` | `src/screenshot/OverlayWindow.cpp` |
| `src/ocr/ui/OcrMarkdownPreviewHost.*` | `src/ocr/OcrMarkdownPreviewHost.*` |
| `src/AppMessages.h` | `src/core/AppMessages.h` |

### 12.2 陈旧结论修正

| 事项 | 旧结论 | D 盘现状 |
| --- | --- | --- |
| §3.3.5 `Auto` 语言缺陷 | 需实施修复 | 已由 `src/ocr/ui/SettingsDialog.cpp:66-86` `PreviewChineseForLanguage`（`Auto` 走 `S::IsSystemChinese()`）+ 草稿回滚解决，仅需回归 |
| §4.7.1 `WM_APP_LANGUAGE_CHANGED = WM_APP + 9` | 可用 | `+9` 已被 `WM_APP_REREGISTER_HOTKEYS` 占用（`src/core/AppMessages.h`），改用 `+10` |
| §3.2.2 `custom endpoint` 位置 | `TranslationSettingsPage.cpp:117` | `TranslationProviderSettingsPage.cpp:1136-1149`（`dataHost` 为空时回退） |
| §3.2.4 `LongShotSession.cpp:1371-1372` 保存失败 | 是消息 | 实为注释；真实保存失败/警告消息在 `1346-1533` |
| §3.2.5 `OcrMarkdownPreviewHost.cpp:631、877、1017-1178` | 失败消息 | `:877` 实为注释；失败消息在 `652、941、1035、1083-1222` |
| §3.2.5 `rich-editor-ui.js:124/151/176/224/270/375/420-428` | 文案位置 | 真实位置 `245/297/300/345/363/372/391` |
| §3.2.5 `rich-editor.js:904-937` | 命令面板定义 | 真实 `941-959`（`904-937` 是 tableAction/commandActive） |

### 12.3 行号修正（已核实）

| 方案旧 | D 盘实际 | 内容 |
| --- | --- | --- |
| `Settings.h:272-279` / `Settings.cpp:323-341` | `15-23` / `992-1007` | `AppLanguage` 枚举/序列化 |
| `StateAndHelpers.cpp:666` | `671` | 工作台“中/EN”切换 |
| `main.cpp:502-509` | `508-516` | 托盘 `NIM_ADD`（仍无 `NIM_MODIFY`） |
| `Batch.cpp:269…2909`（暂停调用） | `273、496、568、1873、1914、2032、2434、2748、2796、2913`（`Batch.cpp` 内 10 处）+ `DashboardHistory.cpp:1366`（第 11 处，三次复核补入） | `DashboardStateSetBatchPaused` |
| `Batch.cpp:2059-2069` | `2058-2075` | `UpdateCloseCancelButtonText` |
| `Messages.cpp:1831` | `1828` | 图片块 `Copy` |
| `StateAndHelpers.cpp:1485` | `1482` | `No image` |
| `DashboardFolderImportOptionsDialog.cpp:131` | `132` | `Output: not selected` |
| `DashboardPdfOptionsDialog.cpp:122` | `119` | `No image` |
| `ImagePreview.cpp:642` / `:1128、1309、1313` | `635-643` / `1121-1130、1308-1314` | `Fit` / 预览失败提示 |
| `Blocks.cpp:34-57` | `41-48` | 块类型显示名 |
| `DashboardModels.h:1118-1121` | `1124-1169` | `BuildGlobalActivitySegments`（`zh` 默认 false 仍在） |
| `LongShotSession.cpp:483-504` / `:1084-1183` | `481-500` / `1083-1135` | 工具条 / 确认框 |
| `PinnedImageWindow.cpp:88` | `89` | `ZenCrop Pin` |
| `ArrowGeometry.cpp:1483-1485` | `1484-1488` | CJK 序号 |
| `TranslationSettingsPage.cpp:289-300/301-305/320-323/408-411/448-453` | `274-285/285/309/416/483` | 语言/路由/Prompt 下拉值、管理页标题 |
| `TranslationProviderSettingsPage.cpp:495-497/515-522/881-889/992-993/1185-1194/1354-1371` | `906-920/923-955/1518-1527/1960-1987/2261-2286` | 认证/档位/测试/删除提示 |
| `preview.js:363/373/653-667/1129/1605-1617/2101` | `369-385/654-683/1121-1140/1607-1729/2102-2112` | 空态/工具条/表格/图片字段/超大文档 |
| 测试桩 `16-18/35-37/12` | `18/37/12` | `IsChinese()=false`（属实） |
| tooltip 双表 `Lifecycle.cpp:483-528` / `StateAndHelpers.cpp:711-765` | `488` 起 / `730` 起 | 重复表与措辞不一致属实 |

其余已核实无误：`HoverMagnifierWidget.cpp:555`、`Layout.cpp:43-45`、`Strings.cpp:5/15-28`、`index.html:2/25`、`markdown.js:482`、`ScreenshotToolbarText.cpp` 映射完整性、`S::*Caption` 无调用点、`OcrMarkdownPreviewHost` 无 `setLanguage`、`ScreenshotEditorWindow` 仍在使用、CJK 序号属功能设计。

### 12.4 新增遗漏点（原审查未列）

- `src/ocr/ui/dashboard/DashboardPdfOptionsPreflight.cpp:210` 也输出 `Output: not selected`，与 `DashboardFolderImportOptionsDialog.cpp:132` 同文案，已一并纳入 Phase 0 文件清单与验收。

### 12.5 二次评审修正

| 事项 | 修正后的唯一口径 |
| --- | --- |
| 设置宿主与页签 | 当前为 `TabCtrl + CreateDialogParamW`；`SettingsDialog.cpp:26-42` 已有六个双语页签。删除旧 `psp/PSP_USETITLE/PropSheet_*` 路线，复用 `UpdateSettingsDialogStrings()` 与 `RecreateSettingsPages()` |
| 设置自身刷新 | 宿主按钮、页签和常规页部分文案已有刷新；缺的是 Screenshot/OCR 等页面的统一刷新，不再描述为“页签不刷新” |
| 广播回滚 | 下拉预览、Apply、Cancel、WM_CLOSE、提交失败与冲突重载全部经过同一变更 helper；预览和回滚都按实际变化广播 |
| Phase 0 范围 | 仅取色器、Pause、Copy/No image/Output 与 Auto 回归；Fit 归 Phase 2，Translate 下拉归 Phase 1 |
| WebView 边界 | 固定辅助提示汉化；slash 命令名/分组名与图表 JSON 技术错误保留英文，新增契约断言 |
| 产品待定项 | Fit、块标签、Pin、OCR 任务/模式、Prompt 名均按 §10.7 定稿，不再有可选分支 |
| 最终门禁 | 本方案属于跨域高风险改动，最终状态运行完整 hermetic/audit；聚焦测试不能替代全案验收 |

### 12.6 三次定点复核修正（2026-10-30）

| 事项 | 上一版 | 修订后的唯一口径 |
| --- | --- | --- |
| 英文模式中文残留 | “只剩 `HoverMagnifierWidget.cpp:555` 一处” | 两处；新增 `OverlayWindowScreenshot.ColorPickerDialog.cpp:609-610`（`L"\x786e\x8ba4"`/`L"\x53d6\x6d88"`），并入 Phase 0 |
| 扫描口径 | 裸 CJK + `\uXXXX` | 裸 CJK + `\uXXXX` + `\xXXXX`，并核对实际 UI 写入调用；守卫脚本必须按同一口径且能反证失败 |
| 覆盖清单 | 缺 5 个整窗 | 补齐 Models 选择器（Phase 1）、PDF 密码框与 OCR 模式显示名（Phase 2）、截图保存/复制/贴图提示与水印内容对话框（Phase 3），文件清单与手工矩阵同步 |
| Pause 调用点 | 10 处 | 11 处（补 `DashboardHistory.cpp:1366`）；Gate 改为“每个调用点所在函数最终到达 `UpdateCloseCancelButtonText()`”，并明确 `RetryFailedBatchJobs()`（`Batch.cpp:2902-3100`）是必须补的真实缺口 |
| 广播接收 | 仅 `EnumThreadWindows` | 增加显式 `PostMessageW(g_mainHwnd, ...)`：`main.cpp:897` 的 `g_mainHwnd` 是 `HWND_MESSAGE` 消息窗口，枚举不到；枚举仅作补充 |
| `resources.rc` 补 ID | `IDD_SETTINGS_OCR` 两处为 `-1`；Providers 页为 `Endpoint:`/`API key:` | `IDD_SETTINGS_OCR` 两处已有 ID（不再施工）；Providers 页为 `Base URL:`/`API protocol:` 等 5 处 `-1`；新增 `Search:`(306) 与 `(0 = Auto)`(403) |
| General 页 `-1` 标签 | 存在且被 `SetDlgItemTextW(hPage, -1, ...)` 使用 | HEAD 上不存在该 `-1`，也不存在该调用；不得新造 |
| `HoverMagnifierWidget.cpp` include | “已显式包含 `core/Strings.h`” | 当前不含，需新增 include；`ColorPickerDialog.cpp` 同理 |
| 管理页标题行号 | `TranslationSettingsPage.cpp:448`、`453` | `478`、`483` |
| `ScreenshotToolbarText.cpp` 覆盖 | 声明完整 | 结论不变；补充侧栏四项经 `ScreenshotToolbarDisplayTextLocal`（`ToolbarRender.cpp:629-630`）映射，非直接硬编码 |

### 12.7 实施交付记录（2026-10-31，v3.4.0）

交付范围：§4.2–§4.7 全部 Phase。落地要点与实施中发现的追加缺口：

1. **Phase 0 追加两处同源缺陷**（原方案未列，属实现期实证）：`OverlayWindowScreenshot.ColorPickerDialog.cpp` 的对话框标题 `L"\x9009\x62e9\x989c\x8272"` 也是恒中文，已改 `S::IsChinese() ? 选择颜色 : Select Color`；`OverlayWindowScreenshot.ToolbarRender.cpp` 的配置面板 `填充`/`大小`/`全部清除` 三处恒中文，已改双语。三处均由 §4.7 的守卫脚本首次运行时暴露。
2. **设置页即时刷新**：收到 `WM_APP_LANGUAGE_CHANGED` 后先 `CollectGeneralPage`/`CollectZenCropPage`/`CollectAotPage`/`CollectOcrPage`/`CollectScreenshotPage` 与 `CollectTranslationPageDraft` 把未提交编辑收进草稿，再 `RecreateSettingsPages()`。翻译页收集失败时保留草稿旧值，不清空。
3. **翻译结果窗口**：新增 `RefreshLocalizedTexts()`，重设窗口标题与状态无关的静态按钮（Copy/复制、Cancel/取消、Save/保存、Recognize again/重新识别、Translate again/重新翻译、Source/原文、Minimize/最小化、Close/关闭）。进行中的阶段文案（`SetStage`）与复制成功态不改写。
4. **守卫脚本** `scripts/check_i18n_literals.ps1`（纯 ASCII）：同时匹配裸 CJK、`\uXXXX`、`\xXXXX`；命中需在同行或前后相邻行得到 `IsChinese`/`zh*`/`t(`/`StageText`/`*Local(` 判定，或构成“中文行 + 仅英文行”的显式对照对；`i18n-ignore` 标注用于 CJK 数字、持久化状态关键字等数据。白名单仅 `Strings.cpp`、`ScreenshotToolbarText.cpp`、`ArrowGeometry.cpp`、`PaddleCloudDocumentProtocol.cpp`、`PdfPageRenderer.cpp`。反证样例（`\u` 与 `\x` 各一条）确认脚本会失败并返回 1。
5. **中文用例**：`test_dashboard_source_rail_model_contract` 增加全部 `BatchOcrTaskStatus` 的 zh/en 非空且互异断言 + Pending/Completed 具体文案；`test_dashboard_source_rail_projection_contract` 增加 `BuildGlobalActivitySegments(..., zh)` 的取消分支与 zh≠en 断言。
6. **仍然例外**：活动中的长截图/截图编辑事务不即时换语言（会话级状态不改写）；系统文件/颜色/MessageBox 标准按钮跟随系统 UI 语言。
7. **未签收**：手工矩阵（多 DPI、双屏、负坐标屏、IME 跨屏、真实键鼠事件序列）未执行。`test_translation_contract` 的 `source visibility layout` 在未改动 HEAD 上同样失败，属既有环境性偶发；`test_screenshot_editor_state_contract` 在 ctest 工作目录下失败、以仓库根为 cwd 直接运行全 PASS，属既有 cwd 敏感问题。

### 12.8 独立审查后的修复（2026-11-01）

第三方审查提出 6 项功能问题 + 1 项守卫漏报，全部核实成立并修复：

| # | 问题 | 修复 |
| --- | --- | --- |
| 1 | 语言切换重建设置页时，Screenshot / Translate 页从磁盘重新播种，导致未 Apply 的修改在下次 Apply 时被回滚 | Screenshot 页改用 `SettingsStateForPage(hPage)->draft.pending.screenshot`；`SettingsPageInit` 新增 `translationPending`，翻译页 `InitializePage` 优先用它，缺省才读 `GetSharedSettings()` |
| 2 | `setLanguage` 用 `recordId < 0 \|\| !blocks` 判空，会清掉文档级渲染的正文 | 改为只按 DOM 状态刷新：`preview.querySelector(".empty-state")` 存在才重设空态，`".error-state"` 存在才重设错误文案；已渲染正文一律不动 |
| 3 | Fit 按钮绘制宽 58、命中矩形与后续按钮推进仍是 44，绘制/命中错位并压住“+” | 回退为 44，三处保持一致 |
| 4 | 工作台首开走 `RenderMarkdownBlocks`，从未下发语言；`SetLanguage` 在 webview 未建时丢弃 | 宿主记住 `languageChinese`，新增 `PostLanguage()`；`ready` 后与三个渲染入口（Markdown / Transient / Blocks）统一下发 |
| 5 | 下拉展开/模态禁用期跳过刷新后没有补刷，注释所称“切页会更新”不成立 | 新增 `LanguagePageRefresh{Applied,RetryLater,Skipped}` 与 250ms 重试定时器；仅在安全时机重建，校验失败则放弃以免反复弹提示 |
| 6 | 结果窗口的语言/OCR 路由菜单在创建时固化显示名，切语言后仍是旧语言 | 抽出 `RebuildLocalizedMenuModels()`，刷新时按 token 重建并恢复 `sourceLanguageIndex_/targetLanguageIndex_/ocrRouteIndex_` 与选中文本 |
| 7 | 守卫凭“同行两个宽字符串”放行，中文正文 + 英文标题的 MessageBox 漏报 | 删除数量规则，改为：强判定（IsChinese/StageText/t(/Local）或 `zh*` 变量或成对三元；MessageBox 只认强判定；表行支持 `{ control, L"zh", L"en" }` 跨行；新增 `-SelfTest`（7 例，含两个 MessageBox 反例，必须失败） |

同批修复守卫收紧后暴露的三处真实漏翻：截图工具栏内联取色面板的 `选择颜色` / `确认` / `取消`（`OverlayWindowScreenshot.ToolbarRender.cpp`）。引擎内的中文提示词不属于 UI 文案，按数据标注 `i18n-ignore`。

**回归覆盖**：`test_webview2_preview_contract` 新增“setLanguage 必须被脚本应用且不清空已渲染正文”的断言。该断言在旧实现下对当前渲染路径不会失败（宿主渲染总会带块元数据），因此 #2 仍需实机确认，不得据自动化通过宣称已签收。#1/#5/#6 无既有测试夹具可复用（仓库无设置页测试目标），列为手工验收项。

### 12.9 第二轮独立审查后的修复（2026-11-01）

| # | 问题 | 修复 |
| --- | --- | --- |
| 1 | 重建后打开管理窗再取消，会把未提交选择回滚到磁盘值 | `InitializePage` 仍用 `translationPending` 播种草稿，但 `managedProviderBaseline` / `managedPromptBaseline` 改从**已持久化**的 `GetSharedSettings().translation` 取；基线代表磁盘值，才能正确判断管理窗是否改过选择 |
| 2 | 正文里同名 CSS class 仍会触发整段清空 | 去掉 DOM class 探针，改为脚本自维护 `previewState`（content/empty/error）：`render`/`renderTransient` 置 content，`setEmpty`/`setError` 置 empty/error，`setLanguage` 只在 empty/error 时重设提示节点 |
| 3 | Source/Preview 按钮被无条件写成“原文” | 改为调用既有 `UpdateSourceModeButton()`，文案继续由 `sourceDisplayMode_` 决定（含可用性刷新） |
| 4 | 下载线程读语言标志与 UI 线程写构成数据竞争 | `Strings.cpp` 的 `g_chinese` 改为 `std::atomic<bool>`，`IsChinese()`/`tray` 等读路径走原子加载 |
| 5 | 守卫把 `std::` 的冒号当作三元 | `$ternary` 收紧为 `\?`；新增自检用例“`std::wstring text = L"…"; text += std::wstring(L…);` 无语言分支必须失败”（自检 8 例） |

同批把引擎内 5 行中文提示词标注 `i18n-ignore`（收紧三元后新暴露，属模型输入而非 UI）。

**测试夹具重要事实（踩坑记录）**：`test_webview2_preview_contract` 的 `webview_assets` 夹具只在**构建该测试目标**时刷新（`build.bat` 不构建测试目标）。只改 JS 后跑 `build.bat` 会继续使用 `build/cmake/tests/webview_assets` 的旧副本，导致反证/验证结果失真。改资产后必须先执行
`cmake --build build\cmake --config Release --target test_webview2_preview_contract`（必要时先删 `build/cmake/tests/webview_assets` 与 `webview_assets_fixture.stamp`），并核对副本内容后再跑测试。

**覆盖边界（更正上一版 §3.1）**：不需要新增 production test API。已用既有 `RenderMarkdown(-1, ...)`（负 recordId + 空 blocks）覆盖文档级路径；但“正文含 `class="empty-state"`”这一冲突场景在本轮 E2E 中无法让旧的 class 探针失败（即便把实现改回 `querySelector` 探针，测试仍通过），因此该分支只能算**按构造修复**，仍需源码级探针复核，不宣称已被自动化证明。
