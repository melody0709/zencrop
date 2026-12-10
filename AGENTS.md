# ZenCrop 日常维护规则

架构重构 Stage 0–4、R5 及 C++23 稳定化重构（P0–P6）已于 2026-09-23 全部完成并交付 **v3.0.0**；设置界面现代化重构（UI-A…UI-F）已于 2026-09-25 落地并提交，版本为 **v3.1.0**，但其**实机 UI 验收（多 DPI／双屏／任务栏边／负坐标屏／IME 跨屏）尚未完成**——代码可维护，不得据此宣称 UI-F 已签收；设置在 **v3.1.1** 完成读取路径字段表化（见下）；**v3.1.2** 落地设置界面快捷键焦点感知挂起（录制期系统层注销热键、`WM_KILLFOCUS` 用 `wParam` 判定新焦点、AOT 排除设置窗类名、移除热键重注册路径上的 AOT 冗余刷新），其焦点挂起行为仍待按方案 TC-01…TC-07 实机验收；**v3.1.3** 修复划词翻译冷启动首发窗口贴靠错位（冷态 UIA 在既有 850ms 预算内重试直到行矩形可用——冷态分两阶段：先无 TextPattern、后有文本但行矩形为空；**Worker 生命周期改动已全部回退**），已用冷态 Edge 按**锚点级别**实测验证，详见 `.plan/fix/selection-cold-start-window-placement-plan.md`，但**用户真实页面上的复测尚未完成**。**v3.1.4** 修复"勾选 Custom model 就丢厂商思考方言"这一类缺陷（不止 OpenRouter）：`customModel` 从此只降级模型级参数，厂商方言按 provider 恢复（`ApplyProviderReasoningDialect`，覆盖 OpenRouter / Xiaomi MiMo / DeepSeek / SiliconFlow —— 四家均有本机 key 实测，如 SiliconFlow `Qwen/Qwen3.5-9B` 无 `enable_thinking:false` 时 118.6s / 2605 reasoning tokens → 4.5s / 0）；OpenRouter 另新增 `src/translation/OpenRouterReasoningCatalog.*`（由 `scripts/generate_openrouter_reasoning_table.ps1` 从 `GET /api/v1/models` 生成的 111 个强制推理端点表），能关的默认发 `enabled:false`（347/458）、关不掉的统一默认 `effort=low`（111/458），陈旧档位在读取、设置页与引擎三处统一夹取，非 2xx 失败文案带上 provider 的 `error.message`；未实测的 volcengine / minimax / alibaba-cloud / moonshotai / ollama / gemini / openai / grok 的逐条评估见方案 §10（**扩展需先有实测证据**）；同批修复设置页 Provider 面板两处既有缺陷（§11）：Test connection 改为测试页面**选中**的 profile（此前测的是激活 provider，端点与 key 都取自激活项），内置 profile 的"Custom model"勾选不再被 `NormalizeBuiltInProfileForDisplay` 立刻撤销；方案与实测见 `.plan/feat/openrouter-reasoning-default-off-plan.md`，能力表见 `.plan/feat/openrouter-reasoning-model-table.md`，其**实机 A/B 与用户真实页面复测仍待确认**。**v3.1.5** 落地翻译窗口顶部栏空间优化与独立模型选择（Plan A）：紧凑单行模式下源语言与目标语言标签按需精简为 Auto / CN ↔ EN（弹窗与悬浮提示保留完整文本）；解绑下拉框强制等宽（移除 sharedComboWidth，各下拉框基于文字量与安全外边距独立自适应并优化缺口回退级联）；紧凑 OCR 最小窗口宽度由 940 轻微放宽至 980；新增独立 Model 下拉框（紧随 Provider 之后，LLM 厂商动态显隐、支持在翻译窗口直接切换模型、更新 Tooltip、即刻持久化并重置引擎实例以供下次翻译立即应用）。**v3.1.6** 落地全 Provider 多自定义模型保存与快捷管理（方案 A）：`TranslationProviderProfile` 新增 `customModels` 集合并实现前后兼容编解码；设置页 Model 下拉框自动汇集预设推荐与已存自定义模型池、输入新模型自动记忆收纳；新增 `IDC_PROVIDER_REMOVE_MODEL` 快捷移除按钮并带安全回退；翻译结果窗口 Model 下拉菜单直接拉取并支持多自定义模型秒级切换与即时持久化；同批把 `customModel` 与请求形态解耦——目录内模型一律走模型级策略（判定 `IsListedProviderModel`），标记只作为设置页记忆位、Apply 后不再被反向撤销，模型选择与池维护统一为 `ApplyTranslationModelChoice` / `RememberCustomModel` 供设置页、编解码器与翻译窗口共用，其高 DPI、Remove 按钮几何与真实键鼠事件序列仍待实机确认。**v3.1.7** 落地服务商面板 API 协议与 Base URL 自动拼装、旧端点兼容迁移、动态模型目录抓取（Fetch models）与独立选择器、展示种子与策略目录解耦、显示名侧表、目录外模型思考开关（已验证厂商方言）与多项实机缺陷修复（抓取代际互斥、围栏 JSON 容错、两面协议归一与字符自愈）；修复主设置窗口任务栏无图标问题（`WS_EX_APPWINDOW` 与全仓标准 `LoadIconW` 贯通，杜绝 GDI 句柄泄露）；缩减服务商设置面板高度（276 DLU → 256 DLU，Region 控件与 Model 控件同层复用消除底部死区空白，保留 26 DLU 状态栏诊断契约，清理平移残余逻辑）。**v3.1.8** 落地翻译引擎契约统一（移除 DeepSeek 特化副本归并至 OpenAICompatibleTranslationEngine、全 provider 统一网络 HTTP 0 与余额 402 错误分类、批次重试配额与轮次汇总稳定）；落地 WinHTTP 原生异步生命周期与响应式取消（取消线程与工作线程解耦，消除同步句柄关闭竞态，提前注册 context 安全排空，保证取消与窗口关闭在 250ms 内响应并安全析构）；落地字素感知分块与超大结构化叶节点安全分割（DOM 提取端基于浏览器原生 Intl.Segmenter 精准保护国旗/键帽/ZWJ/多语言复杂组合符，原生协调器动态加载系统 icu.dll 实现 UBRK_CHARACTER 分割与整批 12000 上限预检拦截，极端序列受控失败回退纯文本，绝不丢字或破坏 UTF-16）。**v3.1.9** 修复划词翻译 Source 区选区工具栏遮挡原文（该处与 OCR dashboard **共用同一套** `ocr-preview` 资产，并非两套实现）：根因是 `clampFloating` 把方向当硬指令——`opensUp = below === false || …` 短路后恒为向上，而 Source 卡视口仅约 97 CSS px、正文 `padding-top` 14px，首行选区算得负偏移后被夹到顶部边距压住第一行；现改为方向仲裁（先偏好侧后另一侧，只接受在视口内且不与锚点矩形相交的候选），两侧都放不下时降级为编辑区顶部静态常驻行（`.is-docked`，仅文档编辑器生效，块级编辑器保持原夹取定位），并补上滚动/缩放跟随（按帧合并、命令集未变只重定位不重建）与零面积选区直接关闭；**追修**：仲裁每次从零重算会导致拖动选区时工具栏在浮动与常驻行之间反复翻转（短视口里增长中的选区并集矩形横扫放置边界），故 `pointerdown` 期间已打开的工具栏原地不动、仅 `pointerup` 落定一次，且 dock→浮动需 `kDockReleaseMargin = 12px` 真实余量才切换（迟滞，防滚动/缩放逐帧抖动）——**浮层放置类改动必须同时考虑迟滞与手势期冻结，否则高频 `selectionchange` 会把任何无状态仲裁变成抖动源**；回归测试放在 `test_webview2_preview_contract` **默认门**（可选扩展矩阵 `ZENCROP_PREVIEW_EXTENDED_CONTRACTS=1` 的 "Markdown typing rules" 断言在未改动 HEAD 上同样失败，属既有问题未处理）。同批修复中文输入法下斜杠菜单不弹（`updateSlash()` 唯一入口是 `input` 监听器，而该监听器对 `composing`/`event.isComposing` 直接 return，IME 把 `/` 作为合成文本提交时菜单永不出现；`compositionend` 延迟回调内在块规则之后补 `updateSlash()`，且 `compositionstart` 不再关闭斜杠菜单——合成期间已提交文本与光标不变，锚点本有效，旧行为只会每键闪烁并重置高亮行；选区工具栏仍关闭）。**已知输入法层限制**：中文模式下 `/` 之后字母被拼音吸收、不落 DOM，逐字母筛选仍需切英文模式，勿承诺可解。**浮层放置类铁律**（两次返工换来的）：① 放置判定必须对**撤销该表面自身流内占位后**的坐标进行（`undockedView` + `dockShift()`，位移实测自正文顶边，不假设等于 `offsetHeight`），否则常驻行推下正文会让 release 判定自我实现，形成"必然 release → 必然 dock"的自反循环，且 release 时会把工具栏摆回它本该避开的文本；间距用 `padding` 还是 `margin` **不限**，只要位移可测——若改成假设 `offsetHeight`，flex `gap` 与 host `margin` 会让该缺陷原样复发。② 任何高频事件（`selectionchange`、逐帧 `scroll`）上的放置都必须是**无状态仲裁 + 迟滞 + 手势期冻结**三件套；自身位移已被 `undockedView` 精确扣除，迟滞阈值**只需覆盖外部抖动**（当前 `kDockReleaseMargin = 12`），不要按位移量级放大否则 dock 变粘滞；冻结用 `pointerdown`/`pointerup` 配对，鼠标拖到窗口外释放靠 `window blur` 兜底，`pointercancel`/`lostpointercapture` 只对触摸与笔有效。③ 复用节点以避免逐帧重建时，必须同步重算依赖状态（如 `is-active`），否则重建免费提供的刷新会丢失。④ 测试样例不得只选首行这类**恰好落在稳定窗口**的输入；断言"结果恒定且不遮挡"而非钉死实现选中的形态。另注意本仓 webview 资产**必须保持 LF 行尾**：`OcrMarkdownPreviewHost` 的静态契约按 `\n` 匹配 `preview.css`，而本机 `core.autocrlf` 会在 `git checkout`/`stash` 后把它转成 CRLF 并导致该门失败（无 `.gitattributes`，勿改 git 配置，按 LF 写回即可）。**v3.2.0** 落地浏览器自动选框配套扩展（Manifest V3，版本 1.0.4）与本地命名管道（`\\.\pipe\ZenCropBrowserDomCompanion`）直连，彻底消除 Chromium 无障碍树遍历引发的性能衰退（Speedometer 3.0 与日常浏览待机 0% 负载）；识别浏览器走扩展 DOM 几何、授权 iframe 与 Shadow DOM，非浏览器保留 Win32/MSAA 基础路径；支持同位置窗口前台消歧、多屏混合 DPI 显示器原点换算、25%–500% 页面缩放、会话级租约维持与 3D iframe 优雅降级；修复普通滚轮父级在重叠兄弟元素上的选区锁定与整页框切回小元素机制，详细边界与矩阵验证见 `doc/browser-companion-validation.md`（实体双屏/负坐标/持续性能对照仍待签收）。**v3.3.0** 把配套扩展升级为 2.0.0 并改为 **WebSocket 直连**（方案 `.plan/feat/browser-companion-websocket-direct-connection-plan.md`）：日常选框不再经 Native Messaging 常驻 host 转发，浏览器打开时 ZenCrop 自身只保留一个常驻进程；新增 `src/net/BrowserCompanionWebSocket.*`（`websocket.dll` 封装，仅 loopback、`SO_EXCLUSIVEADDRUSE` 独占 19227、内核 TCP 表 + 同镜像 Chromium 根进程上溯对端身份、每连接一个事件驱动 I/O 线程、收发队列各 ≤ 8、握手 2 s、认证共 3 s、65 s 空闲断开）与 `src/core/BrowserCompanionPairing.*`（DPAPI + owner-only ACL + 安装路径哈希文件名，损坏即闭锁失败，仅显式撤销可恢复）；协议层已拆分为纯分帧（`ReadFrameBytes`/`WriteFrameBytes`）与 v1 语义校验（`ParseMessage` 行为不变），v2 控制面（配对引导与 challenge/auth_start/auth_server/auth_client/auth_ok/ping/pong）走独立严格 schema（闭合字段集、重复键拒绝、整数/布尔/hex 类型与范围校验），凭据从不过线；**连接存活以凭据快照为准**——每条直连记住自己认证时用的那个 secret，每次收帧（含心跳）与每次候选校验都要求该 secret 仍是该 profile/browser 的当前值，"重配单个 profile"只作废该 profile 的连接、"取消全部配对"作废全部，且失效连接会被**关闭**而不是仅被排除（避免心跳照答造成假在线）；扩展侧每次连接尝试拥有独立上下文（socket/connectionId/串行链/会话/全部计时器），所有异步回调在 await 后复核上下文仍有效，未配对或未完成认证前不发送窗口清单也不读取页面，20 s 心跳兼作 MV3 保活（manifest 钉 `minimum_chrome_version: 116`），启动/重连/alarm 永不拉起 host；1.x 管道桥接路径与协议完整保留（旧扩展仍可用，回滚即重载旧扩展），设置页常规页新增配对状态与"取消全部配对"；架构守卫新增第 16 条规则 `ARC-COMPANIONWS`（断言上述接线与扩展内唯一 `connectNative` 调用点，自检 16/16）。**未签收项**：进程数/内存对照、Edge、多 profile、真实多屏/负坐标、MSI 升级矩阵与实机直连选框回归均待实机验证，不得以自动化通过替代（`doc/browser-companion-validation.md` 已分列"离线已覆盖"与"仍需实机"）。**v3.3.1** 把划词翻译对已识别浏览器的取词从 Windows UIA 改到配套扩展 **2.1.0** 的 DOM 路径（`selection_text_v1` capability，只在认证 direct peer 声明后才发送，缺字段即旧版）：Chromium 的 `platform_ax_mode_` 一旦被激活就造成持久性能衰退，故浏览器入口**不再调用** `AcquireByUiAutomation` 与 MSAA，扩展不可用或受限页按原设置降级为模拟复制，剪贴板事务与恢复规则不变；content script 读当前 DOM 范围文本与 `<input>`/`<textarea>` 的 `selectionStart/End` 切片，排除隐藏文本并保留段落换行，预检 4096 节点 / 100000 单元（单容器快路径），几何取 `getClientRects` 但上限 64 个矩形，`password` 字段返回 `secure_field`、内部页返回 `restricted_page`、超 64 KiB UTF-8 返回 `payload_too_large`（不截断、不放宽全局帧限）；文本请求走独立有界槽位，不覆盖选框租约，每次采集带独立取消与 generation，`expected` 身份在最终读取前对 tab/top/leaf document 与焦点链复核一次，复制成功后只在 plainText 与 DOM text 做 CRLF/CR→LF 归一后完全相等时才采用 DOM 锚点；原生应用仍走 UIA，但焦点查询限定在捕获的窗口子树内、坐标命中也用有界子树查询，避免切前台时触及浏览器。**未签收**：Speedometer 3.0 重复划词 0% 衰退、真实网页锚点与 `chrome://` 降级、多屏混合 DPI 均待实机，自动化通过不等于签收。方案 `.plan/fix/browser-selection-translation-performance-plan.md`，边界见 `doc/browser-companion-validation.md`。**v3.4.0** 落地双语适配全量补齐（方案 `.plan/feat/i18n-bilingual-adaptation-audit.md`）：设置（Screenshot / OCR 页面与四个 OCR 子对话框）、翻译（主页面、Providers / Prompts、Models 选择器）、OCR 工作台（Fit、块标签、OCR 模式显示名、PDF 密码框、PDF / Output 对话框）、截图（长截图工具条与确认框、编辑器、保存/复制/贴图提示、水印对话框、取色器对话框标题与 OK/Cancel）与 WebView2 预览固定提示全部具备 EN/ZH 两端；修复英文模式下两处写死中文（取色器 `C: 复制颜色值`、截图取色器“确认/取消”）与中文模式下被 `LayoutControls()` 覆盖成 `Pause/Continue` 的队列按钮及 `RetryFailedBatchJobs()` 刷新缺口；新增 `WM_APP_LANGUAGE_CHANGED` 与 `app::BroadcastLanguageChanged()`（主窗口是 `HWND_MESSAGE`，必须显式投递 + 枚举补充），托盘 tooltip、设置宿主与页面、工作台、翻译结果窗口、WebView 固定文案随预览/Apply/回滚同步；设置页重建前先收集未提交编辑。新增守卫 `scripts/check_i18n_literals.ps1`（同时识别裸 CJK、`\uXXXX`、`\xXXXX`，要求语言判定上下文，支持 `i18n-ignore` 数据豁免）与中文分支用例。**未签收**：多 DPI、双屏、负坐标屏与真实键鼠序列的手工矩阵未执行。**v3.5.0** 落地截图快捷提示面板（`.plan/feat/screenshot-shortcut-hint-panel-plan.md`）与核心捕获/贴图/原位 OCR/标注升级专项（`.plan/feat/core-capture-pin-ocr-annotation-upgrade-plan.md`，Phase 1–5）：`ScreenshotShortcutHints.*` 提供双语分阶段胶囊面板、纯前景 `PixelFormat32bppPARGB` 预乘 Sprite 缓存与 **`BottomLeft → TopLeft → BottomRight → TopRight`** 四角自动让位（含 `12px` 缩放恢复迟滞与按住刷新隐藏放大镜）；Phase 1 在 `OverlayWindow` 接入 `Ctrl+Z/Y/Shift+Z`、`R` 复现上次选区、双击尺寸标签调框、`doubleClickAction`（默认 `1`）、延时截图、聚焦/全屏/延时可选全局热键、`excludePinsDuringCapture` 会话入口集中隐藏贴图 + 1 次 `DwmFlush()` 闭环，以及结束 Overlay/LongShot 确定性释放像素缓冲；Phase 2 把 `PinnedImageWindow` 从 `HTCAPTION` 改造为边缘 8px + 客户区 `HTCLIENT` 工作台（滚轮锚点缩放 `10%–500%`、透明度 `10%–100%`、旋转/翻转、56 DIP 缩略图、5px 顶部工作区贴边收起、锁定、点击穿透及托盘/热键恢复、剪贴板/拖入异步 `std::jthread` 解码 `.avif`/`.webp`，并补齐外部窗口管理器如 AltSnap `MoveTrans`/`SetLayeredWindowAttributes` 或剥离 `WS_EX_LAYERED` 导致 `UpdateLayeredWindow` `ERROR_INVALID_PARAMETER` 黑屏时的 `EnsureUlwLayeredMode` / `ResetLayeredExStyle` / `WM_PAINT` GDI 回退与 `WM_STYLECHANGED`/`WM_EXITSIZEMOVE` → `WM_APP_PIN_RECOVER_LAYERED` 异步自愈），抽离 `AnnotationEditController` 并通过独立 Owned `PinnedAnnotationToolbarWindow`（自适应上方翻折与紧凑屏防裁剪）延续矢量标注；Phase 3 恢复 `CanonicalizeLocalRaster` `LocalRasterInfo` 多引擎原图逆缩放对齐，新增 `InPlaceOcrOverlay` 原位划词选字（经 `TranslationCoordinator` 直达划词翻译），新增 L2 `IVisionOcrPort` + L5 注入 `VisionOcrPortAdapter` 解耦启用 `OcrTable`/`LatexRecognition` 与 `TableLatexPreviewWindow`（含行列聚类表格兜底与 KaTeX 预览），并用 OpenCV `objdetect` + `std::stop_token` / `selectionGeneration` 实现 150ms 防抖后台二维码识别与安全跳转确认；Phase 4 新增 `AutoRedactDetector`（PII 正则 + OpenCV 视觉区域识别 + 整行遮盖兜底）、`ToolMeasure`/`ToolSpeechBubble`、工具颜色同步与可选辅助线；Phase 5 在 L1 `zencrop_platform` 接入 `d3d11`/`dxgi`/`windowsapp` 与 `/await`，落地 `DisplayHdrCaptureBackend`（`QueryDisplayConfig` Active HDR 精准判定 + 并行 `std::jthread` WGC 抓帧 + 64KB LUT Tonemap + `150ms` GDI 回退与混合 DPI/负坐标拼接，保持 `smoke_zencrop_platform` 独立可链接）。**未签收**：多 DPI、双屏混合缩放、负坐标屏、Active HDR + SDR 混拼、OBS/会议共享排除贴图、贴图/原位 OCR、桌面 AltSnap 实机拉伸与浏览器的实机手工矩阵均待实机验收。

**v3.6.0** 落地快速 OCR 结果窗统一与按需 WebView2（`.plan/feat/ocr-result-window-webview-modernization-plan.md`）。`OcrResultWindow` 每窗持有独立协调器，`TranslationResultWindow` 的 `OcrReview` 模式默认显示原文单卡，首译预检通过才展开译文并隐藏自动复制状态。主窗口按会话 ID 和请求代次分发异步结果。首轮与重识共用物化、复制和入历史流程，嵌入图按轮次保存，送译前剥离本地图片引用。原生编辑字号与预览缩放按字段保存。无 `blocks` 的只读预览支持公式、代码与表格复制角标。**未签收**：方案 §4.2 实机手工矩阵仍待完成。

默认处理独立 feature/bug；不要为普通任务读取或回写 EXECUTION、GOAL、ADR、KPI 或历史施工记录，也不要自行重开架构 Stage。

## 已落地的 C++23 架构规范与守卫（日常维护守则）

- 架构归档：**`.plan/refactor/00-HANDOFF.md`** —— 重构验收记录、硬禁止清单、已知陷阱。
- 方案归档：`.plan/refactor/zencrop-cxx23-architecture-plan.md`（方案书与基线设计）。
- 阶段闸门：`scripts/check_architecture.ps1 -Stage P0…P6`；守卫已挂在 `build.bat`，**每次构建都跑**。
- 回滚锚点：`.plan/refactor/rollback-anchors.md`（全阶段原子提交记录与锚点）。
- **本机环境铁律与历史事故**：`.workbuddy/memory/MEMORY.md`（shell `>>` 会截断已存在文件、`.git` 原子写不可靠、
  生成目录只允许删本次自己新建的文件等）——这些属于会真实造成损坏的约束，动手前务必读。
- **设置界面契约**：主设置窗口**不是**属性表，页面经 `CreateDialogParamW` 收到 `SettingsPageInit*`（L0），
  **禁止**依赖 `PROPSHEETPAGEW`/`PSN_APPLY`。新增或修改设置项一律落在 `src/ocr/ui/` 的既有文件里
  （`SettingsDialog.cpp` 只管宿主生命周期、路由与提交；页面在 `SettingsPages.cpp` / `SettingsSimplePages.cpp` /
  `SettingsOcrPage.cpp`），写盘只能经 L0 `CommitSettingsPatch`，不要新增 `Save*All` 式的整域回写。
  方案与遗留项见 `.plan/refactor/settings-ui-modernization-plan.md`。
- **设置读写契约**：六段持久化字段（general / alwaysOnTop / overlay / screenshot / ocr / hotkeys）的**读取、写入、字段级合并**共用 `src/core/Settings.cpp` 同一批 `SectionTable` 字段行。`Load*Settings` 只负责取顶层段并调用对应 `Read*Section`，**不得**再逐字段手写键名赋值。与写入故意不同的读取规则（只读夹取范围、非法 token 回退、显式空串、旧别名）就近声明在字段行或该段读取函数的显式后处理里；缺键默认保留结构体当前值，`ocrAlt` 清空、语言与 OCR 值归一化等例外按显式规则处理，**不得**把写入 clamp 当读取规则。方案见 `.plan/refactor/settings-persistence-read-plan.md`。


## ZenCrop 开发参考

ZenCrop 的构建、架构、踩坑规则等开发文档已迁移至 `docs/01_architecture/01_ZENCROP_DEV_GUIDE.md`。

**v3.6.5** 落地单屏 SDR 区域录制，支持 MP4、GIF、APNG 与动态 WebP。暂停与避录须保留带 QPC 时间戳的状态转换，覆盖 worker 阻塞时完整发生的避录区间。首帧前启动失败须保留准备态，边框、工具栏和预览窗均须校验捕获排除。成片拖尾按录制线程的单调时钟消退。**未签收**：硬件与负载矩阵见 [录制验证与待验项](.plan/feat/screen-recording-integration-plan.md#39-v365-验证与待验)。

**v3.7.0** 落地截图与贴图自动脱敏、段落聚合、QR/OCR 遮罩隔离、扫光和马赛克／高斯模糊／纯色填充。扫描请求按窗口隔离。输出必须等当前扫描的遮挡写入 `Document`，本地文字扫描未完成时取消排队输出，用户再次发起时明确确认。重扫复用匹配遮罩 ID 和用户开关，已启用遮罩随检测范围更新并记录撤销。预览和导出按同一标注顺序绘制。裁剪、贴图、录制与旋转采样须保留网格原点，旧强度 0／1 按 2 px 绘制。**未签收**：暗色页面、真实快捷键与刷新／失败确认、多窗口、多 DPI 和 4K 扫光见[开发指南](docs/01_architecture/01_ZENCROP_DEV_GUIDE.md#马赛克与自动脱敏)。

**v3.7.1** 根治屏幕录像音频卡顿与断音：`ScreenRecordingAudio` 拆出独立事件驱动 + MMCSS `Audio` 采集线程并由其独占创建、热切换与释放全部 WASAPI/COM 接口（1 s WASAPI 缓冲、6 s 有界包队列、异常退出同步排空、`DrainCaptureClient` 中途断连先入队已读包再上报失败），禁止再用 `ReleaseBuffer(0)` 扣留超前 QPC 回环包；`ScreenRecordingAudioMixer` 对前瞻偏移的上升与回落均采用待确认暂存（确认持续变化前不提交，跨暂停边界归属歧义样本直接丢弃，防止单包跳变或偏移在暂停边缘消失时把暂停音频拖入成片），无时间戳包按到达窗口约束回退且设备重置 `ResetSource` 前先按当前时间线刷出旧设备待确认包；每路连续样本游标配合 ±10 ms 抖动死区与 10–50 ms 线性插值漂移收敛（≥50 ms 重同步）消除包边界挖零与硬切；混音环形缓冲扩至 8 s（覆盖 6 s 队列上限与 `WriteAudioUntil` 250 ms 滞后保护窗口），并校验首包之后的 `AUDCLNT_BUFFERFLAGS_DATA_DISCONTINUITY`。**未签收**：设备热切换、物理蓝牙耳机、物理麦克风实录及 1080p 30 分钟长录矩阵仍待手工实机签收。

**v3.7.2** 内置免 Key 的实验性翻译服务商 Index-Translate (Bilibili)。新装和升级均提供该预设，升级保留现有活动服务商。固定模型 `Index-Translate-35B-A3B`，通过 OpenAI Chat Completions 非流式严格 JSON Schema 发送多段请求，默认温度 0 并关闭思考。模型池、手工输入和远端模型目录不参与该预设。（**v3.7.3** 为 LF 行尾资产重打包发布。）

**v3.7.4** 落地划词翻译全面增强：流式实时输出（`TranslationSseParser.*` + `AsyncHttpTransport.*` 覆盖 OpenAI Chat/Responses、Gemini、Ollama NDJSON 与 Index-Translate，`StreamHeadersCallback` 遇到 `text/html` 立即中断，保留目录外/Ollama 错误详情，`preview.js` 保持纯 LF 并修正流式底部自动跟随迟滞）、无按钮零焦点打断简约纯译文浮窗（`MinimalTranslationOverlayWindow.*` 采用 `WS_EX_NOACTIVATE` + `MA_NOACTIVATE`，支持多浮窗并存对比、延迟单击复制、双击展开、拖拽固定、精密触控板 `WHEEL_DELTA` 缩放/滚动与即时持久化；**钩子与层级铁律**：`OverlayHookHub` 严禁全局劫持 `Ctrl+C`，当任一其他 ZenCrop 窗口处于前台如截图 `OverlayWindow` 时立即 `CallNextHookEx`，浮窗尺寸/DPI/拖拽更新统一用 `SWP_NOZORDER | SWP_NOACTIVATE` 且 `OverlayWindow::Show()` 显式 `HWND_TOPMOST` 置顶；简约模式取词设置 `SelectionTargetSnapshot::preferPlainText = true` 直接交付权威 DOM/UIA 纯文本并取消待定单击复制，避免多余二次 verify 与剪贴板竞争误报 `TargetChanged`）、内置 MIT **ECDICT** 离线秒查词典（`OfflineDictionaryStore.*` + `assets/dict/ecdict.csv.gz` + `assets/dict/LICENSE.txt` + `scripts/build_ecdict_asset.ps1`，单英文词毫秒级查词并冷启动失败回退引擎）与 Youdao Web、译前清洗（`TranslationSourcePreprocessor.*` 保护 URL 边界与栈深限额）、编程命名芯片（`TranslationNamingFormatter.*`）、本地 SAPI 朗读（`TranslationSpeechPlayer.*`）、剪贴板保护原位替换（`SelectionReplacementController.*` 多行规范化对齐 + 前台复核 + 剪贴板快照重试/回滚）及可取消本地 LLM 网关发现（`LocalGatewayDiscovery.*`）；新增 `test_translation_enhancements_contract` 回归测试。**未签收**：多 DPI / 双屏 / 负坐标屏浮窗与缩放、真实 SAPI 多语种语音包切换、外部编辑器原位替换、真实网页连续多段划词与截图模式混用矩阵仍待实机手工签收。

**v3.7.8** 修复 **版面分析线程数假生效缺陷**并优化 OCR 推理线程预算（`LayoutEngine.cpp`、`OcrEngine.cpp`、`Settings.h`）：`LayoutEngine` 创建 session 时硬编码 `SetIntraOpNumThreads(opts, 4)`，导致设置页调整 Threads 对 PP-DocLayoutV3/V4 完全无效，现改为读取 `ppocrv6CpuThreads`（`LoadOcrSettings()` 调用点前移到 `CreateSession` 之前并移除原位置重复调用，避免变量重定义）；默认线程预算 **4 → 8**，依据是本机（Ryzen 7 9700X，8 物理核 / 16 逻辑核）7 张样张 × 3 runs × **交错 3 轮**实测 —— det / rec / layout 三条链路**全部在 8 线程（= 物理核数）最优**，16 线程因 SMT 争用一律更慢，收益 **PP-DocLayoutV4 1.46×**（187.7 → 128.2 ms）、**V3 1.31×**、**rec 1.21×**、**det 1.08×**；线程上限同时受硬件约束 `clamp(setting, 1, min(16, 逻辑处理器数))`（`GetNativeSystemInfo`），避免少核机器超订。**方法学铁律**：顺序单轮扫描会给出错误结论（首轮 1→2→4→8→16 误判 layout 16 线程最优 157 ms，ABBA 交错复测推翻为 8 线程 128 ms），性能结论必须交错多轮。基线与方案见 `benchmark/ort-thread-baseline-2026-12-10.md` 与 `.plan/feat/ocr-inference-runtime-optimization-plan.md`。**未签收**：默认 8 线程在 4 / 6 / 32 核机器上未实测（泛化需改为物理核数自动探测）；已保存旧默认值 4 的既有用户不会自动获得新默认值，需在设置页手动调整。

**v3.7.5** 落地截图取色器重构与 WASD/方向键 1px 精确操控（`HoverMagnifierWidget.*` GDI+ 32bpp PARGB 预乘绘制 + `Shift` 格式循环 + `hoverMagnifierFormatVersion=2` + `M` 键持久显隐）。

**v3.7.7** 将 `llama.cpp` 默认共享运行时从 `b9128` 升级至 **b11000**（`shared\llama\b11000\`），修复双列公式文档贪心解码重复循环并避开 `b11232+` 双语混排内容丢失回归；`OcrLlamaRuntimeCatalog` 与 `OcrModelRegistry` 支持 `fallbackSlotDir = L"b9128"` 兜底，已装旧版用户可无缝继续使用，`OcrModelInstaller` 按 `artifact.id` 区分 `b11000`（23 文件）与 `b9128`（22 文件）白名单。

**v3.7.6** 落地 **PaddleOCR-VL 1.8 与 PP-DocLayoutV4 插件化多版本并存与共享 llama.cpp 运行时**（方案 `.plan/feat/paddleocr-vl-1.8-plugin-versioning-plan.md` 与 `.plan/feat/llama-shared-runtime-versioning-plan.md`）：L0 新增 `OcrVlModelVersionCatalog.*`、`OcrLayoutModelCatalog.h`、`OcrLlamaRuntimeCatalog.h` 作为版本与共享运行时唯一权威（严格隔离 1.6 与 1.8，显式选定版本永不跨版本静默回退、同目录拒绝跨版本混配）；`LayoutEngine` 拆为薄宿主 + 家族插件（`PaddleDocLayoutV4Plugin` / 冻结 `V3` / `V2` / `Legacy`，`fetch_name_2` 张量契约校验，V4 接入四边形后处理、D²RO 排序与可选 `use_layout_deform` 纠偏，阈值对齐官方 `0.9 / 2.0°`）；共享运行时 `shared\llama\b9128\` 优先发现并在安装 1.8 时从老 `paddleocr-vl-1.6\llama` 原子本地迁移免重下；`ComposePaddleDocRecognitionGroup` 在文档模式多块垂直拼接时插入 `16px` 白色留白消除 V4 贴边导致的接缝公式双重下标错误；`llama-server` 显式传 `--ctx-size 32768 --parallel 3`（每槽 `11,008` tokens，对齐 `kMaxConcurrent=3`，实测内存 ~4.0 GB → ~2.26 GB 零精度损失），表格请求发 `"skip_special_tokens":false` 对齐 PaddleX 3.8；`Shift+Alt+X` 与 Dashboard 下拉框动态显示激活版本（移除 Dashboard `OCR:` 前缀），历史与批量/PDF manifest 持久化真实 `engineModelLabel`（老记录回退 `PaddleOCR-VL 1.6 Local`）。**未签收**：多 DPI / 真实拍照歪斜页纠偏与在线增量升级下载矩阵待实机签收。

## 可选公共参考仓库

- Read Frog 上游仓库为 `https://github.com/mengxi-ream/read-frog.git`，本机约定参考 checkout 为 `D:\GITHUB_melody0709\#REF\read-frog`。


## 公共仓库边界

- 反编译输出、目标程序路径和历史施工计划不得写入本仓库。
- 生产源码和公共文档只描述 ZenCrop 自身行为，不引用私有证据路径。
- 新增图片、图标、字体或第三方代码时，必须记录来源与许可证。

## 可选本地研究工作区

- `.research/` 可以是被 Git 忽略的本地目录或目录联接，指向独立私有研究仓库的根目录。
- 私有逆向文档、脚本和生成证据通过 `.research/reverse/` 访问；公共仓库的 `reverse/` 路径保持空缺和忽略。
- 只有任务明确需要互操作性研究或证据追查时才读取该目录；普通 feature/bug 不读取。
- `.research/` 下的内容、目标路径和研究结论不得加入本仓库的 Git 索引或公共文档。
- 若本地 `.research/AGENTS.md` 存在，研究任务同时遵守其中的私有仓库规则。
- 执行研究脚本时先切换到 `.research/`，或设置 `ZENCROP_RESEARCH_ROOT=.research`；禁止在公共仓库恢复旧 `reverse/` 目录联接。
- 研究环境自检入口为 `.research/scripts/verify_research_workspace.ps1`。

## 必须守住的边界

- 开工先看 `git status --short`，保留用户已有修改，不回退或整理无关差异。
- 做解决当前问题的最小完整修改，不借小功能进行无关重构、批量 rename 或格式化。
- `Document` 是 annotation committed model 的唯一权威；`AnnotationEditSession` 只负责 active draft、before snapshot 与 commit/rollback。禁止第二份可变权威和长期 dual-write。
- Window/Host 只保留 HWND lifecycle、路由和 transaction shell；业务状态与策略进入现有 owner。禁止 callback facade、`private→public` 和 test-only production API。
- production class-method `.inl` 保持为 0；避免新增依赖环、反向 include 和无边界公共 header。
- 不让已有大文件重新无边界膨胀；新增独立责任域时放入现有 owner 或专用 TU，小修改不要机械拆 helper。
- 复用现有测试目标，不为小功能新建独立 test executable；测试目标必须链接库，禁止再列 `src/**/*.cpp`。

## C++23 语言标准（硬约束）

- 本仓唯一语言标准是 **C++23**。`CMakeLists.txt` 保持 `set(CMAKE_CXX_STANDARD 23)`；CMake 3.31 对 MSVC ≥19.29 会展开为 `/std:c++latest`（依据 VS 自带 `Modules/Compiler/MSVC-CXX.cmake` 的 `CMAKE_CXX23_STANDARD_COMPILE_OPTION`），这是正确取值。
- **禁止手写 `/std:c++23`**。实测（MSVC 14.44.35207）该开关使 `_MSVC_LANG` 变为 `201402L`、`_HAS_CXX17/20/23` 全为 0，STL 静默退回 C++14：`std::span`/`std::format`/`std::optional`/`std::jthread` 全部消失，而纯语法特性仍可用，症状极难定位。守卫对此硬 FAIL。
- 新增和修改的代码按 C++23 惯用法书写：只读切片用 `std::span`；可恢复失败用 `std::expected`；只读字符串参数用 `std::string_view`；协作式取消用 `std::jthread` + `std::stop_token`；格式化用 `std::format`（宽字符场景用 `L"..."` 形态，已验证可产出 `std::wstring`）。
- 本工具链**没有 `<flat_map>`**，不要引入。`<print>`/`std::println` 仅在 `c++latest` 下可用。
- 依赖 `/Zc:__cplusplus` 让 `__cplusplus` 报真值，不得依赖其 199711L 的旧行为。
- 语言标准与上述惯用法属于架构契约：调整必须同步本文件、开发指南和守卫基线。

## 分层架构契约

依赖方向严格单向，下层不得 include 上层：

| 层 | 目录 | 允许依赖 |
|---|---|---|
| L5 App | `src/`（`main.cpp`） | 全部 |
| L4 Feature UI | `src/ocr/ui/`、`src/ocr/ui/dashboard/` | L0–L2、同层 |
| L3 Feature Domain | `src/screenshot/`（含 `overlay`/`render`/`editor`/`annotation`/`longshot`）、`src/translation/`、`src/selection/` | L0–L2 |
| L2 OCR Domain | `src/ocr/`、`src/ocr/{engine,layout,batch,document,model_download}/` | L0–L1 |
| L1 Platform | `src/window/`、`src/detect/`、`src/net/` | L0 |
| L0 Core | `src/core/`、`src/image/` | 仅 SDK/STL/third_party；**出边必须为 0** |

- 新增 `src/` 子目录前，必须先在 `scripts/check_architecture.ps1` 的层表与本文档中登记；未登记目录守卫硬 FAIL。
- 层内"家族互依"只减不增且必须登记在守卫基线中；不得新增跨特性直连，需要时走 L0/L1 接口。
- 现存倒置边是历史债，不是先例：不得以"别处也这样"为由新增反向 include。

## 架构守卫（强制门禁）

- `scripts/check_architecture.ps1` 挂在 `build.bat` 主流程（编译环境就绪后、编译前），**每次产品构建都执行**；失败即构建失败，报告写入 `build/artifacts/diagnostics/architecture-guard.json`。
- 基线唯一权威是 `.plan/refactor/architecture-baseline.json`，**只允许下调**；上调必须显式使用 `-AllowBaselineChange` 并在提交说明中写明理由。
- 新增结构规则必须同时加入规则清单与规则命中自检：守卫必须能失败，当前要求 **15/15 全部命中**（规则命中自检在**每次运行**都会执行，不只在 `-SelfTest` 时）。禁止提交"只会 PASS 的守卫"。
- `scripts/architecture_audit.ps1` 仍是手工诊断工具；其 `runtimeStagingDiff` 是手写表、`%CLIPPER_SRC%` 硬编码，**不得作为门禁依据**。
- 每个静态库必须提供 `EXCLUDE_FROM_ALL` 的 `smoke_<lib>` 空 main 链接目标；每层独立可链接是分层契约的验收方式。
- 不得以注释、重命名或条件分支移除 `build.bat` 中的守卫调用；守卫会读 `build.bat` 断言该调用仍存在（`ARC-WIRING`）。这属于需要评审的构建契约改动。
- `-UpdateBaseline` **不允许抬高**棘轮：抬高需显式 `-AllowBaselineChange`，否则 `ARC-RAISE` 失败且不写基线。stage 期望属代码侧策略，不受 `-UpdateBaseline` 影响。
- 代码格式：仓库根 `.clang-format`（4 空格、同行大括号、`T *x`、120 列）与 `.clang-tidy`（顾问性质，非门禁）。**`SortIncludes` 必须保持关闭**——include 顺序是承重结构（winsock2 必须先于 windows.h）。只对正在修改的文件运行，**禁止一次性全仓格式化**。

## 脚本约定

- `scripts/` 下由 `build.bat` / 测试脚本调用的 `.ps1` 保持纯 ASCII（本仓用 pwsh 7，仍以纯 ASCII 换取可移植性）。
- 读源码必须显式 UTF-8：用 `[System.IO.File]::ReadAllLines($path, $utf8)`，不要用 `Get-Content`（Windows PowerShell 5.1 会按 ANSI 代码页解码并吞掉紧跟非 ASCII 字节的换行，导致行数/匹配错位）。
- **PowerShell 函数返回数组必须使用一元逗号**（如 `return ,$lines`）。函数输出会被展开，只有一个元素的数组会退化成裸字符串，调用方 `$lines[0]` 随即变成"取第一个字符"；本仓已因该行为发生一次静默失效。
- 可复用的测量/守卫工具放入 `scripts/`（或 `scripts/python/`）；一次性诊断脚手架在交付前删除，只保留生成的证据文件。

## `build/` 生成目录边界

- `build/` 完全属于可删除、gitignored 的生成输出；禁止在其中保存源码、手工脚本、截图、OCR 输入/输出、临时分析、用户数据或人工备份。
- `build/` 顶层白名单仅为 `cmake/`、`cmake-msvc/`、`run/`、`artifacts/`、`logs/`、`packages/` 和 `README.txt`。新增顶层项必须同时修改 `build.bat`、开发指南和布局校验脚本，禁止临时另起目录。
- 唯一可运行开发目录是 `build/run/x64-release/`；不得运行 `build/cmake/ZenCrop.exe`，不得手工向运行目录复制 EXE、DLL 或资源，运行载荷只能由 CMake install 生成。
- **改完代码默认交付最新可运行资产**：每次修改完代码后，默认必须完成 `ZenCrop` 构建并通过 CMake install 将最新载荷安装到 `build/run/x64-release/`（常规走 `cmd.exe /d /c build.bat`；受沙箱拦截 `vcvars64.bat` 时走同等的停进程 → `scripts/check_architecture.ps1` → `cmake --build --preset x64-release --target ZenCrop` → `cmake --install build/cmake --prefix <repo>/build/run/x64-release --config Release --component Runtime` → `scripts/validate_build_layout.ps1` 闭环），确保用户可直接运行 `build/run/x64-release/ZenCrop.exe`。
- 测试输出只能进入 `build/artifacts/tests/`，诊断进入 `build/artifacts/diagnostics/`，显式日志进入 `build/logs/`。
- 发布包只在 `build.bat --package`、`--package-msi` 或 `--package-portable` 时进入 `build/packages/<版本号>/`（如 `build/packages/2.9.30/`），**禁止平铺在 `build/packages/` 根下**。目录名是裸三段版本号，不带 `v` 前缀。
- 手工保留的历史归档只能放在 `build/packages/_archive/`；该目录不由任何构建产生。
- 布局校验会拒绝其他形态，并校验目录内文件名版本号与目录名一致（`2.9.30/` 内只能是 `ZenCrop-v2.9.30-*`）。
- 可变应用数据默认只能写入 `%LOCALAPPDATA%\ZenCrop`；`ZENCROP_DATA_DIR` 是显式覆盖，只有用户明确要求便携模式时才可在 EXE 旁创建 `portable.flag`。禁止静默回退到运行目录。
- 构建、安装或清理前若本仓库 `build/run/x64-release/ZenCrop.exe` 正在运行，必须先只结束该绝对路径对应的进程再继续；禁止按进程名终止其他目录中的 ZenCrop 实例。
- 安装完成及打包前必须运行布局校验；发现未知文件时应失败并报告，不自动删除未知项。清理由 `build.bat --clean` 负责，且保留 `build/packages/`。

## MSI 发布与升级边界

- `packaging/windows/ProductIdentity.wxi` 中的 UpgradeCode、ProductCode UUID namespace 和 Component UUID namespace 已永久固定；构建、CI 与 AI 均只可验证，不得重新生成。详见 `packaging/windows/UPGRADE_CONTRACT.md`。
- 每个公开 payload、签名或安装器语义变化都必须提升三段 ProductVersion，并走 `afterInstallInitialize` Major Upgrade；同版本发布资产及其 checksum 不得覆盖或重发。
- MSI 首装默认 `ProgramFiles64Folder\ZenCrop`；用户选择的安装根目录只能由独立的 x64 HKLM `Software\ZenCrop\InstallFolder` Component 保存，并必须用 AppSearch 在 `RemoveExistingProducts` 前恢复。禁止用 custom action、type-51 属性设置或递归清理来迁移/删除该目录；正式升级矩阵须覆盖非默认安装根目录。
- MSI 只能精确拥有已列出的 Program Files payload；禁止 wildcard、递归清空未知安装目录，禁止用 MSI custom action 迁移或删除 `%LOCALAPPDATA%\ZenCrop`。
- 正式发布前必须在隔离 Windows VM 运行 N-1、oldest-supported 与适用架构边界的升级矩阵；正常构建只允许 WiX 静态验证和 `msiexec /a`，绝不隐式安装、升级、修复或卸载。

## 验证与文档

- **版本更新记录只写 `doc/CHANGELOG.md`**；`README.md` 与 `doc/README_zh.md` **不再按版本堆叠** "What's new / 更新重点" 段（已于 v3.1.9 一次性删除 v2.2.0…v3.1.9 共 14 段），两个 README 只保留标题版本号、语言切换、功能特性/用法/构建等**当前状态描述**加一条指向 CHANGELOG 的链接。提升版本号时**不要**再往 README 加新版本段。
- **门禁可信度自查（v3.1.9 两次踩坑后固化）**: 改 webview 资产做反证实验（临时改坏以确认测试会失败）时，**必须先删掉 `build/cmake/tests/webview_assets` 强制重建**，并核对安装副本确实含有改动——实测出现过源码已修复、已安装资产仍是探针版本、门禁给出相反结论的情况。测试夹具不得使用固定名共享目录或独占句柄：资产夹具已按 PID 隔离，预览图片夹具已改共享句柄；新增夹具须沿用该规则，否则并发跑门禁与手工运行会随机变红。
- 按风险运行一次增量构建和直接相关的既有测试；只有跨域、高风险、release 验收或用户明确要求时才跑完整 hermetic/audit。
- 禁止从普通 `pwsh` 会话直接调用 `cmake`、`ctest`、`ninja` 或 `cl`，也不得假设子进程中 `vcvars64.bat` 设置的环境会返回父进程。
- 产品构建统一走 `cmd.exe /d /c build.bat`；测试统一走 `cmd.exe /d /c tests\build_and_run.bat <test_name>`，由现有脚本负责发现 VS/CMake、初始化编译环境和设置测试输出目录。
- 只有调试构建系统本身时，才可在同一个 `cmd.exe` 进程中先调用 `vcvars64.bat`，再直接调用 VS 自带的 CMake。
- 最终源码未再变化时不重复构建或测试；交付前运行 `git diff --check`。
- 普通 feature/bug 不更新 AGENTS、EXECUTION、GOAL、ADR 或架构 KPI；只有稳定架构契约真的变化时才更新架构文档。

## Git

- 默认不 stage、不 commit、不 amend、不 rebase、不 push、不 tag；完成修改后保留工作区差异并汇报。
- 只有用户明确要求 Git 写操作时才执行，并且只纳入当前任务文件，不夹带已有修改。

Build：`cmd.exe /d /c build.bat`（生成唯一可运行目录 `build/run/x64-release/`）

Test：`cmd.exe /d /c tests\build_and_run.bat <test_name>`
