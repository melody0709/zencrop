# 快速 OCR 结果弹窗（Shift+X / Shift+Alt+X）统一架构与按需 WebView2 升级方案

> **v3.6.0 已实施 Phase 1 和 Phase 2**。快速 OCR 复用截图 OCR+翻译窗的外观与顶栏，默认显示原文单卡，用户主动翻译后展开译文卡，WebView2 按需创建。实机矩阵见 §4.2。

---

## 0. 已拍板产品决策与架构边界

### 0.1 已确认设计决策

1. **视觉与顶栏样式**。
   - 采用与 `TranslationResultWindow` 完全一致的现代暗色无边框圆角样式（`RGB(29,29,32)` 外壳、`RGB(9,9,10)` 内容卡片、DWM 圆角与暗色细框、`DarkMode_Explorer` 暗色滚动条）。
   - 顶部紧凑控制栏参考现有高度（144 DPI 基准 `30px`）。
     - 翻译区包含 `[Provider ▾]` `[Model ▾]` `[Auto ▾] → [CN ↔ EN ▾]`，`Model` 复用现有服务商能力显隐。
     - OCR 区包含 `[OCR 引擎 ▾]` `[↻ 重新识别]`。
     - 窗口区包含 `[📌 置顶]` `[— 最小化]` `[× 关闭]`。
   - **默认显示原文单卡**。
     - 首次翻译通过预检前始终显示 OCR 原文单卡，隐藏 `[✓ Source]` 与译文卡。144 DPI 基准最小宽约 `880–900px`、最小高约 `170px`，以控件可用和工作区内完整可见为准。
     - 卡片底栏右侧放置蓝色主按钮 `[翻译]`。预检通过后展开译文卡片并显示 `[✓ Source]`，沿用现有自动尺寸和动画。
2. **字号对齐 `144 DPI`（裁决 `ISSUE-OCRFONT-DPI-SEMANTICS`）**。
   - 新 OCR 结果弹窗采用 `144 DPI` 设计基准（`ScaleForDpi(ocrFontSize, dpi) = MulDiv(ocrFontSize, dpi, 144)`），与 `TranslationResultWindow` 及 `OcrDashboardWindow` 一致。
3. **缩放持久化与双击编辑**。
   - 预览缩放与原生编辑字号分别保存，均支持 `Ctrl+滚轮` 和 `Ctrl+加号/减号/0`。持久化与复位规则见 §2.1。
   - 双击沿用 `OcrMarkdownPreviewHost` 现有编辑模式。可序列化的文档进入富文本编辑，公式、图片或合并表格等无法安全序列化的文档进入源码编辑。保存后同步更新原文、`Copy` 与后续翻译输入。
4. **复制公式、代码与表格**。
   - `ocr-preview` 无 `blocks` 的只读渲染通过悬浮角标复制当前内容块。快速 OCR 与翻译窗共用此能力，复制格式见 §2.4。
5. **保留既有入口与多开**。
   - `OcrDashboardWindow` 打开时，首轮 OCR 结果直接进入工作台。`Shift+C` 静默复制继续使用 `OcrCopyToastWindow`。
   - 成功且有正文的首轮 OCR 和重识都会尝试自动复制完整原文（含 Markdown/LaTeX 与已物化的图片链接），并各追加一条 OCR 历史。复制失败照常展示和落历史，状态如实显示。
   - 继续由 `g_ocrResults` 管理多个互相独立的结果窗口。新窗初始置顶读取 `OcrSettings::resultOnTop`，图钉写回同一项。外观采用本方案的无边框窗口。

### 0.2 明确非目标（Out of Scope）

- `OcrProgressWindow` 的布局与字号不在本期范围。
- WebView2 按窗口创建和回收，本期无需跨窗口保活池。
- 弹窗内的正文编辑只影响当前窗口的正文、复制和后续送译。历史在每轮识别完成时追加，窗口编辑不写回历史，也不接入工作台区块级保存事务。

---

## 1. 架构与工程守卫约束

1. **依赖与职责**。
   - L0 `zencrop_core` 管理持久化及字段更新。L2 `zencrop_ocr` 管理 OCR 显示策略与图片物化，纯策略放在 `src/ocr/` 现有目录。
   - L3 `zencrop_translate` 管理 `OcrReview` 原文、请求代次、翻译、重识工作流和结果窗。L4 `OcrResultWindow` 保留多开会话的生命周期及 `IsValid()` / `GetHwnd()` 接口。
   - L5 `main.cpp` 接收完成消息，完成剪贴板和工作台历史衔接。工作台历史对象与 API 留在 L4/L5。L3 禁止包含 `src/ocr/ui/` 头或写工作台历史，`zencrop_ui` 与 `zencrop_translate` 之间沿用 [现有单向链接](../../CMakeLists.txt#L502-L509)。
2. **高频头的直接包含数**。
   - `Strings.h` 直接包含者已达 `hubHeaderDirectIncluders` 的 `39` 上限。基线见 [architecture-baseline.json](../refactor/architecture-baseline.json#L51)。
   - 新增 `.cpp` 禁止直接包含 `Strings.h` 或 `WideFormatNumbers.h`。文案复用既有包含 `Strings.h` 的翻译单元，纯策略只引用轻量头。
3. **双语门禁与运行时广播**。
   - 原生 UI 按 `scripts/check_i18n_literals.ps1` 规则提供双语，WebView 文案沿用现有语言更新机制。
   - 弹窗必须响应 `WM_APP_LANGUAGE_CHANGED`，动态刷新顶部按钮、底栏提示、下拉选项并给已创建的预览调用 `SetLanguage(S::IsChinese())`。语言刷新沿用控件的选中值与当前编辑态。
4. **C++23 与资源安全**。
   - 新增 GDI 资源使用 `zencrop::Scoped*`（不增加 `gdiManualReleases`），不引入 `.inl` 与 `/std:c++23` 字面量。

---

## 2. 详细技术设计

### 2.1 持久化配置扩展（`src/core/Settings.h` & `src/core/Settings.cpp`）

两个运行期字段由弹窗内的缩放操作设置。

```cpp
// Settings.h (struct OcrSettings)
double resultPreviewZoomFactor = 1.0; // 0.25 ~ 5.0
int resultEditFontSize = 0;           // 0 = 跟随 ocrFontSize；否则 8 ~ 32
```

- 两个字段进入 [Settings.cpp](../../src/core/Settings.cpp#L1329-L1334) 的 `kOcrTable.external`，继续共用字段表读写。用 `TransformField` 表达各自规则。缩放接受有限 JSON 数字并夹到 `0.25..5.0`，缺失或非法取 `1.0`。字号的 `0` 原样保留，正整数夹到 `8..32`，缺失、负数或非法取 `0`。序列化与读取都保留 `0`。
- 缩放写回由 L0 在既有 `SettingsWriteMutex()` 下读最新配置、更新本次变动的一个字段并保存。设置页 `CommitSettingsPatch` 和工作台既有整段 `SaveOcrSettings` 都须保留磁盘上这两个运行期字段。置顶沿用 OCR 的 `resultOnTop`，图钉同样只更新该字段。
- 用户实际改变值或按 `Ctrl+0` 时即时写回。加载、建 Host、切 DPI、重排和语言广播只应用当前值。原生编辑字号与原文 WebView 预览缩放各自独立，译文预览继续使用现有译文缩放首选项。

---

### 2.2 分流策略单元（`src/ocr/OcrResultDisplayPolicy.h/.cpp`）

> 接入 L2 `zencrop_ocr`，供首轮和重识共用。输入为实际引擎路线、只读正文和有效嵌入图标记，独立于 HWND、WebView2 和工作台。策略只决定原文的初始显示方式。

1. **WebView2 按需启用判定**：
   ```cpp
   enum class OcrResultInitialView {
       SourceEdit,      // 暗色原生 EDIT，无需创建 WebView2
       MarkdownPreview, // 按需启用：OcrMarkdownPreviewHost (compactLayout = true)
   };

   struct OcrResultLaunchSignals {
       std::wstring_view engineRoute; // 实际路线与历史归一化模式分别传递
       std::wstring_view text;
       bool hasEmbeddedAssets = false;
   };

   OcrResultInitialView ResolveOcrResultInitialView(const OcrResultLaunchSignals& signals);
   bool ContainsRichMarkdownOrMathSignals(std::wstring_view text);
   ```
   - **路线直达**：`engineRoute` 为 `paddle_local_doc`、`paddle_local`、`paddle_cloud` 或 `hasEmbeddedAssets == true` 时，直接判定 `MarkdownPreview`；
   - **内容启发式兜底**（针对 `local` / `ppocrv6_onnx` 识别出富文本的场景）：扫描 `text`，满足任一强特征即判定 `MarkdownPreview`：
     - 块/行内数学定界符：`$$...$$`、`\[...\]`、`\(...\)`；
     - 非货币单 `$` 公式：同行内配对 `$...$` 且内容含 `[\\_^{}=<>+\-*/]|[a-zA-Z]`（与 [markdown.js](../../src/ocr/ui/webview_assets/ocr-preview/markdown.js#L227-L242) 一致，排除 `$100` 等价格文本）；
     - 围栏代码块（行首 ```` ``` ```` / `~~~`）、Markdown 表格（含分隔行 `:?-+:?`）或 HTML `<table\b`；
     - 图片标记 `![...](...)` / `<img\b`、ATX 标题（行首 `#{1,6} `）或标准 Markdown 链接 `[label](https://...)`；
    - **纯文本快识**：其余情况返回 `SourceEdit`。`$100`、`#123`、未闭合或转义的数学定界符应保留原生显示。使用有界扫描识别上述信号，完整语法仍由既有 Markdown 渲染器处理。

---

### 2.3 在 `TranslationResultWindow` 与 `TranslationCoordinator` 中新增 `OcrReview` 模式

`OcrReview` 复用 `TranslationResultWindow` 的顶栏、菜单、自动尺寸和动画。L4 `OcrResultWindow` 持有各自会话并调用 L3 协调器。

#### A. `TranslationLaunchContext` 与 `TranslationSourceMode` 扩展（L3）
```cpp
enum class TranslationSourceMode {
    OcrImage,
    SelectedText,
    OcrReview, // Shift+X / Shift+Alt+X 快速 OCR 弹窗：默认不翻译、单卡起步、按需 WebView2
};
```
`OpenOcrReview` 输入携带捕获矩形、当前原文、实际引擎路线、已落盘的底图路径、嵌入图引用、OCR 耗时和自动复制结果。窗口使用既有 `TranslationLaunchContext` 传入模式和锚点，按需补充初始显示偏好。重识底图与每次识别的资产归协调器工作流管理，窗口只接收展示需要的数据。实际引擎标识独立于历史 `engineMode`，本地文档与普通图像模式的回显必须可区分。

#### B. `TranslationResultWindow` 在 `OcrReview` 下的状态与布局改造
1. **单卡未翻译态（`!hasTranslationStarted_`）vs 展开双卡态（`hasTranslationStarted_`）**：
   - **Header 紧凑行**。复用现有控件、Owner-Draw、收缩顺序与 Model Tooltip。窄屏按现有布局回退，顶部按钮及翻译入口始终可达。首轮原文不受翻译 `showSourceText` 偏好影响，第一次展开双卡时原文可见，随后复选框可切换。
   - **Body 单卡态（`!hasTranslationStarted_`）**：
     - 隐藏 `translationCardRect_`、`translationEdit_`、`translationPreview_`、`sourceSplitterRect_`、`translationCountLabel_`、`copyTranslationButton_`；
     - `sourceCardRect_` 占满正文区域；
     - **单卡最小高度收紧**。自动尺寸、`LayoutControls` 与 `WM_GETMINMAXINFO` 使用同一单卡判断和对应最小尺寸。单行短文本紧凑显示，长文按内容度量增长并受工作区限制。
   - **Footer 底栏（`sourceCardRect_` 底部，`!hasTranslationStarted_` 时）**：
     - 左侧：`[Copy]` | `[原文/预览]` | `Characters: N` | 真实复制结果与 OCR 耗时（窄时可省略耗时等辅助信息，预检错误仍要可见）。首次翻译展开双卡时立即隐藏单卡的复制状态；
     - 右侧放蓝色主按钮 `[翻译]` 或忙碌时的 `[取消]`。首译预检通过后设置 `hasTranslationStarted_`，将主按钮移至译文卡底栏并改为 `[重新翻译]`。
2. **WebView2 按需懒创建（核心性能保障）**：
   - `OcrReview` 构造时：
     - `translationPreview_` 延迟到首译通过预检后创建。
     - 首轮仅在初始显示策略要求预览时创建 `sourcePreview_`。纯文本 `SourceEdit` 态下只显示 `sourceEdit_`，使用暗色滚动条和 `ScaleForDpi` 换算后的字体。
     - 当用户点击 `[预览 / 原文]` 切向预览、或切 OCR 引擎点 `↻` 后结果命中富文本时，通过 `EnsureSourcePreviewHost()` 按需懒创建 `sourcePreview_`。
   - **预览就绪条件**。先显示可读写的暗色 `sourceEdit_`。Host 可用、首个有效度量属于当前正文，且用户仍要求预览时才切换。用户已切回原文、正在编辑或已换到新一轮结果时，迟到的回调不得抢焦点或覆盖正文。Host 不可用时保留原生编辑、复制和翻译入口。`OcrImage` / `SelectedText` 保留其现有预览生命周期。
3. **144 DPI 字号 & 缩放持久化接线**：
   - `OcrReview` 模式下：
     - 读取 `LoadOcrSettings()` 初始化 `sourceFontSize_`（`ocrFontSize`）、`sourceEditFontSize_`（`resultEditFontSize > 0 ? resultEditFontSize : ocrFontSize`）、`sourcePreviewZoomFactor_`（`resultPreviewZoomFactor`）；
     - WebView2 `Ctrl+滚轮` / `Ctrl+/-/0` 应用原文预览倍率，`Ctrl+0` 写 `1.0`。
     - 原生 `EDIT` 的 `Ctrl+滚轮` / `Ctrl+/-/0` 调整设计基准字号，`Ctrl+0` 写 `0`，立即应用共享 `ocrFontSize`。两条路径遵守 §2.1 字段写回规则。
4. **键盘、`Esc` 与语言广播**：
   - `Esc` 保留输入法处理机会。忙碌时取消当前 OCR/翻译，其次退出活动编辑器，最后关闭当前窗口。`Ctrl+W` 关闭当前窗口，遵守既有编辑器退出语义。
   - `WM_APP_LANGUAGE_CHANGED`：刷新全部控件文案、`sourceLanguages_` / `targetLanguages_` / `ocrRoutes_` 显示标签、以及已创建的 `sourcePreview_->SetLanguage()` / `translationPreview_->SetLanguage()`。

#### C. `TranslationCoordinator` 支持多实例独立弹窗与延迟启动
1. **异步投递与关窗**。
   - 每窗持有独立 `TranslationCoordinator`，新会话使用进程内不复用的 ID。`OcrReview` 的重识、翻译及其异步错误经稳定的主窗口投递，完成载荷携带会话 ID、请求代次和结果。复用现有 `g_ocrResults` 查找会话。截图翻译与划词沿用各自的现有消息。
   - L5 收到消息即接管载荷所有权，只交给当前有效会话的对应代次。重复、取消后和关闭后的结果直接释放。取消或关窗先使当前代次失效，再关闭投递闸并请求取消。投递失败由发送方释放载荷，仍有效的窗口走现有错误/超时路径退出忙碌态。应用退出时先关闭所有会话投递，再仅回收本功能消息。
   - Worker 不持有结果窗裸指针。`OcrReview` 禁止经结果窗 HWND 排队投递带所有权的载荷，也禁止通过按消息 ID 清扫整个线程队列来关闭单窗。适配现有 `kAsyncErrorMessage` 清理，确保关闭 OCR 窗时其他翻译窗的待处理错误也能送达。完成、取消、超时只能有一个结果进入当前代次的 UI 和历史处理。
2. **单卡启动与按需翻译**。
   - `OpenOcrReview` 只填充现有 OCR 结果并显示单卡，保存底图路径。翻译开关关闭、服务商缺失或 API Key 缺失均允许打开。切换菜单、编辑或切预览不触发首轮翻译。
   - 点击 `[翻译]` 后复用预检和发送流程。按当前窗口显示的服务商、模型和语言构建请求，并校验它们仍存在且可用。保留顶栏现有的首选项保存行为，其他窗口改变全局默认值时，本窗不得静默改用另一个服务商或模型。缺 Key、无可译内容或语言无效时提示原因并保留当前单卡和正文。
   - 预检和送译使用当前已保存正文派生出的副本，在分段前剥离本轮 OCR 的本地图片引用。旧 `StripOcrEmbeddedAssetMarkup` 只识别原始占位符，首次打开时占位符已替换为物化地址。保留本轮资产对应关系，并按实际存在的占位符、物化的本机 URL 及预览映射地址处理已知引用。普通链接保留。首译、重译和重识后自动重译走同一入口。
   - `sourceMarkdownText_`、源编辑控件、历史与复制保持完整原文。送译副本只进入分段和请求。现有 `StartTranslationForSource` 会调用 `SetSourceText`，接入时须保住这一行为边界。去除本地图片引用后为空的正文不发送请求，也不在首译时展开译文区。
3. **重识别**。
   - 从原截图路径重新加载底图，沿用有明确所有权的位图和现有引擎选择、取消与超时。文件缺失、解码失败、引擎不可用、空结果或取消时保留上次可用结果并提示，不写新历史或覆盖剪贴板。
   - L5 在会话和代次核验后执行 §2.3D 的发布流程。成功后用实际路线和新正文评估原文视图，并更新徽章和耗时。首译尚未启动时只更新单卡。已启动过翻译时用新正文清理旧译文，并用本窗配置重新预检和自动重译。自动重译失败仍保留新 OCR 原文。

#### D. `OcrResultWindow`、`main.cpp` 与历史（L4 + L5）

- `OcrResultWindow` 持有会话 ID 和协调器，沿用 `IsValid()` / `GetHwnd()`。`StartCrop(CropMode::Ocr)` 从 `SelectOcrEngineForRoute` 透传实际解析出的引擎路线。原始路由选项、实际路线和历史归一化 `engineMode` 各有用途。现有菜单没有单列 `paddle_local` 时，在引擎徽章准确显示实际模式，菜单保留用于重识的合法选项。
- 首轮 `WM_APP_OCR_RESULT` 和成功重识共用 L5 的快速 OCR 完成处理。先物化嵌入图，再尝试复制完整正文并追加历史，最后展示或更新结果窗。工作台已打开时沿用其现有入口同步模型及历史。首次 OCR 在工作台打开时依旧直达工作台。已经打开的快速 OCR 弹窗重识后仍更新该弹窗。
- 每轮物化使用唯一的资产命名前缀，避免同一截图再次识别时覆盖历史图片。沿用 [现有资产物化事务](../../src/ocr/batch/BatchOcrImageLinks.cpp#L606)，记录只拥有本轮生成的嵌入图。底图可以由多条历史共享，沿用现有缓存引用检查。物化失败保留此前结果与资产，经现有错误路径反馈，且本轮无自动复制和历史追加。

---

### 2.4 前端增强：无 `blocks` 模式下的公式 / 代码 / 表格悬浮复制角标

> 位于 `src/ocr/ui/webview_assets/ocr-preview/`，快速 OCR 弹窗和翻译窗都将同步受益。

1. **DOM 隔离**。将单一复用的原生 `button` 放在 `#preview-shell` 下，与 `#preview-scrollbar` 同级。保持 `#preview` 中原有节点和属性，避免影响 `canSerialize(preview)` 和选区序列化。仅在无 `blocks`、无活动编辑器的只读渲染中启用。
2. **复制内容**。
   - 块级公式取 `.math-display[data-tex]` 中的 LaTeX，复制为 `$$\n` + `tex` + `\n$$`。
   - 代码取 `pre > code` 的 `textContent`，仅去掉渲染器附加的一次末尾换行。
   - 表格复用支持表格的现有序列化入口。`editorMarkdown.serialize` 接收正文容器，若沿用它，应传包含 `table` 的 `.table-scroll`，直接传 `table` 会逐个序列化其子节点。合并单元格或无法安全序列化时，用按行分行、按单元格制表的纯文本作为回退。
3. **交互和反馈**。角标靠目标右上角布置，目标与角标共用悬停区域。指针从内容移向角标时保持原目标。滚动、缩放或重渲染后按帧重定位，离开可见区域时隐藏，边缘抖动按仓库浮层规则使用迟滞。正文拖选期间冻结，手势结束或窗口失焦后重算。按钮可见时支持键盘聚焦与触发，提供双语 `aria-label` 和可见焦点，保留原文和选区的键盘复制路径。
4. **剪贴板结果**。沿用现有写入机制并获得成功/失败结果。`clipboardWriteText` 目前吞掉 Promise 失败，且旧回退未检查 `execCommand` 返回值。成功时显示 `✓`，失败显示双语提示且允许重试。迟到反馈只作用于发起点击时的目标和渲染代次。
5. **资产验证**。`ocr-preview` 文件保持 LF。用 [CMake 测试资产依赖](../../tests/CMakeLists.txt#L495-L521) 刷新 `test_webview2_preview_contract` 的安装夹具，核对副本包含本次变更。若做反证实验，按仓库规则先清理对应夹具并确认 CMake 重新刷新印记和副本。

---

## 3. 分阶段实施路线与验证门禁

### Phase 1 — 单卡、按需翻译与重识别

1. 先落实 §2.1 字段写回、§2.2 纯策略和 §2.3C/D 的会话投递及历史资产归属，再接入新的单卡 UI。旧快速 OCR 入口在新模式能完整接管后切换。
2. 扩展 `test_startup_registration_contract`，覆盖缺省和非法值、区间边界、`Ctrl+0` 的持久值、两个窗口分别更新一个字段、设置页 Apply 及旧 `SaveOcrSettings` 对运行期字段的保留。
3. 扩展既有 `test_translation_contract`，用现有假 OCR 和翻译引擎验证实际入口与回调。
   - 纯文本和富文本策略覆盖 §2.2 的强信号与反例。单卡在无 Key、翻译开关关闭或全局原文隐藏的情况下可读写和复制。纯文本启动没有原文或译文 Host。菜单操作维持零翻译请求，预检通过后才展开并启动翻译。
   - 覆盖生产使用的会话分发与回收路径。两窗同时工作，关闭 A 后 B 仍能完成。取消或超时后，同窗新代次仍准确完成。过期 OCR 不更新正文、剪贴板和历史。关闭 OCR 窗口后，其他翻译窗口已排队的错误依旧可达。
   - 抓取假引擎实际请求，验证两窗服务商和模型各自匹配所见选项。覆盖初始物化正文、编辑后重译、重识后重译。三条路径都保留预览和复制中的完整正文，同时从请求剥离本地资产引用。只含资产的正文不触发请求。
   - 覆盖原生与预览互切、WebView2 初始化失败、预览回调迟到时已经切换或编辑正文。缺失底图和物化失败保留上次结果，无新历史。
4. 复用 `test_dashboard_history_cache_contract` 验证删除一条记录后共享底图和另一条记录的资产仍可用。实际物化回归接入既有可执行测试目标，验证同一底图两轮物化后，旧记录的链接与图片内容仍然有效。保留既有截图 OCR+翻译、划词翻译、工作台直达和静默 OCR 路径相应回归。
5. 执行 `cmd.exe /d /c build.bat`（含架构守卫），单独运行 `pwsh -NoProfile -File scripts/check_i18n_literals.ps1`。用 `cmd.exe /d /c tests\build_and_run.bat <测试目标>` 运行上述直接相关的既有目标，核对实际执行结果。CTest 的 `inventory` 占位项会标记 `SKIP`，不能用来签收实际行为。

### Phase 2 — 无 blocks 预览的悬浮复制角标

1. 按 §2.4 更新 `ocr-preview` 资产。此阶段沿用 Phase 1 已验证的窗口、正文和历史流程。
2. 扩展 `test_webview2_preview_contract` 默认门。覆盖当前安装夹具、角标位于 `#preview` 之外、可序列化文档仍进入富文本编辑、混合公式/图片仍走源码编辑、选区复制无角标文本、三类块复制内容及合并表格回退、成功与失败反馈、双语切换、指针能移到按钮、切换正文后清理旧目标。
3. 执行 `cmd.exe /d /c build.bat`，按 Phase 1 的测试入口运行 `test_webview2_preview_contract` 和 `test_translation_contract`。如有新增原生文案同时运行双语守卫。

---

## 4. 风险清单与实机验收矩阵

### 4.1 关键风险与缓解

| 风险 | 影响 | 缓解措施 |
| :--- | :--- | :--- |
| 新 TU 增加高频头直接包含数 | 架构守卫失败 | 按 §1 复用既有文案 TU，纯策略只引用轻量头 |
| 关窗或取消时异步结果仍在队列 | 串窗、资源泄漏或旧结果覆盖新结果 | 按 §2.3C 由主窗口接管载荷并按会话与代次分发 |
| 同一截图重识时复用嵌入图路径 | 历史图片被覆盖 | 按 §2.3D 为每轮资产使用独立名称 |
| 送译误带本地资产地址或使用其他窗口的服务商 | 请求外发内容与当前界面不符 | 按 §2.3C 使用当前窗口选项和独立送译副本 |
| 窄屏或高 DPI 下顶栏拥挤 | 按钮不可达或窗口超出工作区 | 复用现有布局回退，用 144 DPI 设计值统一三处尺寸约束 |
| 前端角标进入正文或伪报复制成功 | 编辑或选区复制回归，用户拿不到预期内容 | 按 §2.4 隔离 DOM 并根据真实结果反馈 |
| 设置页 Apply、工作台或其他结果窗覆盖缩放 | 用户偏好丢失 | 按 §2.1 在同一写锁下合并单字段 |

### 4.2 实机手工验收矩阵（交付前必跑）

- [ ] **`Shift+X` 纯文本短句**。分别用 Windows OCR 和 PP-OCRv6。首屏为暗色可编辑单卡，有真实复制状态和 `[翻译]`，不创建 WebView2。用同一截图记录冷、热启动从收到 OCR 结果到首屏可编辑的实测耗时，并和改动前对照。调节字号、关窗重开、按 `Ctrl+0`，核对持久化和跟随设置。
- [ ] **`Shift+Alt+X` 文档解析**。覆核渲染公式、表格、代码和嵌入图。包含公式或图片的文档可进源码编辑，可序列化文档仍可进富文本编辑。保存后原文、复制与送译反映修改。验证预览缩放、重开和 `Ctrl+0`，以及 WebView2 不可用时回退原生编辑。
- [ ] **原地换引擎重识**。同一截图从纯文本引擎切到 PaddleOCR-VL 文档路线并切回。核对真实引擎徽章、原文视图、耗时、剪贴板与两轮图片历史。翻译前重识保持单卡，翻译后重识更新译文。缺失底图、失败或取消时旧结果仍可用。
- [ ] **按需翻译展开**。显式点击、配置有效时才展开双卡。缺 Key、无可译内容时在单卡提示原因。用非敏感样本检查预览含本地图而 Provider 请求排除了本地资产引用。
- [ ] **多开与原入口**。两个窗口同时重识或翻译，关掉在途的 A，B 正常完成。核对快速 OCR 的置顶偏好和缩放持久化。工作台已开时首轮直达工作台，截图 OCR+翻译、划词翻译和 `Shift+C` 静默复制路径可正常使用。
- [ ] **复制角标**。鼠标能从块移到按钮，拖选、滚动、切换渲染和编辑时行为稳定。核对成功与失败状态、公式/代码/表格文本及键盘焦点。
- [ ] **DPI 与双语**。96/144/192 DPI，覆盖混合缩放、负坐标副屏、窄工作区及不同任务栏边。检查最小窗口可达、展开位置、字体、拖动和置顶等操作。运行期切换 EN/ZH 时，已有控件、角标、菜单和状态更新，编辑与选中项仍可用。

### 4.3 实施交付与复审材料

- v3.6.0 复审补齐单卡复制状态的退出、双语刷新时实际引擎名与字符数，以及重新显示原文时的预览尺寸。翻译契约覆盖双卡展开、语言切换和原文再次显示。
- 自动化验证通过 `build.bat`、双语守卫、`test_translation_contract`、`test_startup_registration_contract`、`test_ocr_transient_asset_rounds_contract`、`test_dashboard_history_cache_contract` 和 `test_webview2_preview_contract`。开发运行目录中的可执行文件与运行清单均已核对为 v3.6.0。
- 交付改动范围、关键源码位置、真实执行的命令与通过/失败结果。会话关闭、旧资产保留、送译剥离和字段合并各给出对应测试证据。
- 实机矩阵逐项标明设备、缩放、结果及未测原因，记录冷、热首屏耗时。自动化通过只签收它覆盖的行为，实机项按实际结果标注。
