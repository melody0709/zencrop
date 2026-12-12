# ZenCrop v3.7.11

浏览器网页元素自动选框使用可选的 [Chrome/Edge 配套扩展](../extensions/browser-companion/README.md)（可在“设置 ➔ 常规 ➔ 打开扩展目录”一键直达）；未安装时默认选择浏览器整窗或手动框选，待机 0% 性能负担。

[English](../README.md)

ZenCrop 是对 [PowerToys Crop And Lock](https://github.com/microsoft/PowerToys/tree/main/src/modules/CropAndLock/) 的独立、**增强型**重构实现，并融合了丰富的截图标注、长截图、多引擎 OCR 和 OCR 工作台。

## 更新记录

版本更新记录见 [CHANGELOG.md](CHANGELOG.md)；本 README 只描述当前功能特性，不再按版本堆叠。

---

## 🚀 为什么选择 ZenCrop 胜过官方 PowerToys？

微软官方的 PowerToys 模块在尝试裁剪现代 Windows 应用（UWP/WinUI/XAML 应用，如计算器、系统设置等）时，会触发底层的渲染断连，导致严重的["全白/黑屏"已知缺陷](https://learn.microsoft.com/en-us/windows/powertoys/crop-and-lock#known-issues)。

**ZenCrop 彻底攻克了这一技术壁垒！** 官方 PowerToys Crop And Lock **明确无法支持**、**一剪就崩溃或全白**的应用，ZenCrop 如今皆能通过独创的双引擎架构完美交互式裁剪：

**1. 原生 Viewport (视口) 裁剪技术:**
- **Windows 计算器、设置、Microsoft To Do (微软待办)** 等现代 UWP 沙盒应用
- 通过视口区域操作而非跨进程 DWM 挂载，彻底避免了传统 Reparent 机制引发的底层渲染管线断连 Bug，完美保留交互能力。
📖 *技术深度解析：[ZenCrop Viewport 技术实现报告](viewport_technology_report.md)*

**2. 深度视觉树雷达检测与高级重父化 (Reparenting):**
- **Win11 画图 (Paint)** (采用现代 `DesktopChildSiteBridge` WinUI 3 架构)
- **Magpie (麦皮)** 等内嵌现代 XAML 组件的传统 Win32 程序 (`DesktopWindowContentBridge`)
- 毫秒级智能识别底层架构，动态分支其重父化逻辑：通过智能背景色伪装（修复深色模式 Mica 材质丢失问题）、差异化的标题栏剥夺技术以及精密的逆向坐标推移补偿算法，安全绕过了 Windows 脆弱的组合机制，彻底消除了崩溃与标题栏错位 Bug，实现无缝视觉融合。
📖 *技术深度解析：[攻克现代应用裁剪难题：WinUI 3 Reparenting 技术实现报告](WinUI3_Reparenting_Fix_zh.md)*

## 项目起源

PowerToys Crop And Lock 是微软 PowerToys 工具集中的一个模块，允许用户将任意窗口裁剪为子窗口并锁定在屏幕上。然而，原项目深度依赖 PowerToys 框架，难以独立使用和定制。

ZenCrop 从零开始重构，完全独立运行，不依赖 PowerToys，不仅保持了原有核心功能，更在兼容性上实现了对官方的全面超越。

## 功能特性

- **智能 Reparent 模式**: 将目标窗口裁剪为独立子窗口。ZenCrop 会自动检测现代 UWP/WinUI 应用（如计算器或设置），并无缝回退到特殊的 **Viewport (视口) 模式**。这彻底解决了传统 Reparent 模式导致的现代应用"全白"渲染 Bug，确保所有应用都能被完美裁剪并保持交互。
- **Thumbnail 模式**: 使用 Windows DWM 缩略图 API 实时显示目标窗口内容，带浅蓝色边框标识。*在 V2.2.0 和 V2.2.1 中全新升级:* 目标窗口能够自动从屏幕和任务栏完全隐藏，并且保证 Chromium/Electron 等引擎维持满血 60FPS 渲染；同时 Thumbnail 窗口自身拥有了独立的任务栏图标，方便找回。完美支持原生拖拽以及 AltSnap 等工具的严格等比例缩放操作。
📖 *技术深度解析：[ZenCrop Thumbnail 缩放与隐身技术](thumbnail_scaling_hiding_technology_zh.md)*
- **Always On Top**: 按 `Alt+T` 将任意窗口置顶，支持自定义边框（颜色、透明度、粗细、圆角、内收）
- **快捷键自定义**: 所有快捷键均可自定义——点击输入框后按下组合键即可录入，支持冲突检测
- **Crop On Top**: 可在设置中开启，裁剪窗口后自动置顶
- **智能窗口检测**: 裁剪覆盖层自动跟随鼠标，动态高亮鼠标下方的窗口，支持裁剪屏幕上任意窗口
- **智能内容区域检测**: 高性能 MSAA 智能框选——覆盖层通过 `IAccessible::accHitTest` 热路径识别鼠标下方的 UI 区域，使用缓存窗口快照和单 rect 异步 worker 保持高速移动时的跟手动画。鼠标滚轮可沿 MSAA 父子关系放大/缩小区域，滚轮选择后在区域内移动不会重置
- **浏览器网页智能选框（配套扩展）**: 支持对 Chrome / Edge 网页中按钮、段落、图片、卡片及跨域/iframe 元素的毫米级 DOM 自动吸附与滚轮层级导航。
  - **安装与启用**: MSI 安装器自动注册桥接；便携版或开发版先在 ZenCrop **设置 ➔ 常规** 点击 **“一键注册”**，无需管理员权限或 PowerShell。然后打开 `chrome://extensions` 或 `edge://extensions` ➔ 开启“开发者模式” ➔ 点击“加载已解压的扩展程序”，选择 `extensions/browser-companion/`（可通过 **“打开扩展目录”** 定位）。扩展已加载时注册、或移动程序目录后重新注册，须重新加载扩展或点击扩展图标重连。
  - **优雅降级与 0 负担保证**: 若未安装扩展，截取浏览器时会自动吸附整个浏览器窗口，用户亦可随意拖拽框选任意区域；由于彻底剥离了 Chromium 无障碍注入，**待机 0% 额外负担，绝不拖慢浏览器**。
- **截图标注**: 完整的截图编辑器，支持可配置工具栏（始终显示 / 更多工具 / 始终隐藏，拖拽排序）、丰富标注工具（矩形、椭圆、直线、箭头、画笔、荧光笔、画布网格对齐面积均值马赛克 / 边界填充高斯模糊、智能**自动脱敏**（扫描动画、按段落聚合 OCR 文本块、QR/文字遮罩隔离与隐私正则 + 视觉头像/气泡识别）、**测量标尺**、**对话气泡**、带描边/背景的文字、序号、放大镜、橡皮擦、水印，可选同步工具颜色与十字/三等分辅助线）、调色板（含自定义取色器）、后处理效果（圆角、阴影、边框）以及快捷操作（复制、保存、置顶、**原位 OCR 划词选字**）。内置支持 **`BottomLeft → TopLeft → BottomRight → TopRight`** 四角自动让位的双语快捷键提示面板、`Ctrl+Z/Y` 撤销重做、`R` 复现上次选区、双击尺寸标签编辑精确 `X/Y/W/H`、后台**二维码自动检测**、双击/延时/聚焦窗口/当前全屏直截选项、可选截图时隐藏贴图（`excludePinsDuringCapture`），并在 HDR 显示器上支持 **Active HDR（WGC + Tonemap）** 自动采集与多屏混拼。支持 PNG/JPEG/BMP 输出、自动复制、快速保存目录和文件名模板。
- **截图贴图工作台**: 基于 `HTCLIENT` 交互的桌面贴图工作台，支持围绕指针锚点缩放（`10%–500%`，滚轮 / `Ctrl+滚轮`）、`Shift+滚轮` 透明度调节（`10%–100%`）、90° 旋转与水平/垂直翻转、`56×56 DIP` 缩略图模式、所属显示器顶部工作区 5px 贴边收起与悬停展开（支持多屏与负坐标屏）、锁定窗口、鼠标点击穿透及托盘/热键逃生恢复、直接贴入剪贴板图片/文字卡片与拖放文件（含后台异步 WebP/AVIF 解码，以及兼容 AltSnap 等外部窗口管理器的分层表面自愈与 GDI 防黑屏回退），并支持**原位 OCR 选字**以及通过外置悬浮工具条延续编辑截图矢量标注。
- **长截图**: 对网页、文档、聊天记录等可滚动窗口自动滚动截取。支持纵向和横向拼接、手动滚动模式、实时累计预览、导出和复制。
- **屏幕录制**：录制单块 SDR 屏幕上的选区，输出 MP4、GIF、APNG 或动态 WebP。沿用截图标注，可在标注和操作桌面之间切换，开录前可预览鼠标特效。 [录制操作与限制](#屏幕录制)
- **OCR 与文档解析**: 四种 OCR 引擎——Windows OCR（内置 WinRT）、**PP-OCRv6 Local**（ONNX Runtime CPU，小/中模型）、**PaddleOCR-VL 1.8 / 1.6 Local**（插件化多版本并存，共享 `llama.cpp` 运行时，老用户 1.6 零重下无缝升级，适用复杂版面、公式、表格、图表）、PaddleOCR Cloud（官方 API）。双 OCR 快捷键可分别绑定不同引擎。内置插件化 **PP-DocLayoutV4**（四边形几何、D²RO 双关系阅读顺序与可选倾斜/翻拍页面矫正）与 **PP-DocLayoutV3** 版面检测、表格/公式/图表/印章识别、页眉页脚/脚注控制、应用内模型下载管理器（HuggingFace/ModelScope，断点续传、SHA-256 校验、自动复用既有 llama 运行时）、本地 VLM 3 槽并发内存收敛与空闲自动释放、可选 Recursive XY-Cut 多栏物理排序以及结果置顶浮动窗口。
- **OCR 工作台**: 从托盘菜单打开的全功能 OCR 工作台——持久化历史记录并准确标注每条记录真实执行的模型与版面版本（如 `PaddleOCR-VL 1.8 (V4)` 与 `PaddleOCR-VL 1.6 (V3)`，老历史自动保留为 `1.6 Local`，支持按模型搜索过滤以对比耗时）、动态版本下拉选择器、图片预览（缩放/平移/文字块高亮）、拖拽导入图片/文件夹、PDF 批量 OCR（可选页码范围）、批量队列监控（重试/恢复）、Markdown/TXT/JSON 输出产物、WebView2 Markdown 预览（KaTeX 公式、Mermaid 图表、Chart.js、HTML 表格）、源码/预览切换以及源图文字/布局块叠加可视化。
- **快速 OCR 结果**：支持同时打开多个可编辑结果窗，也可在窗口内换引擎重识同一截图。点击「翻译」按需展开译文卡。纯文本先用原生编辑器打开，富文本可用 WebView2 预览，块级公式、代码和表格支持单独复制。
- **划词翻译**: 在其他应用中选中文字后使用可自定义的 `Shift+A` 快捷键直接翻译，支持 OpenAI Chat/Responses、Gemini、Ollama 与免 Key Index-Translate 的**流式实时输出**。可选完整非模态结果窗（无可读选区时提供所见即所得输入编辑器，内置 **SAPI 语音朗读**、**原位替换原文** 与 `camelCase` / `snake_case` / `PascalCase` / `UPPER_SNAKE` / `kebab-case` **编程命名快捷复制芯片**）或无按钮、零焦点打断的**简约纯译文浮窗**（支持多段划词并存对比、单击复制、按住 `Ctrl` 单击译文并松开 `Ctrl` 替换原编辑器中的选区、双击展开、拖拽固定、`Ctrl+滚轮`/`Ctrl++/-/0` 缩放字号）。内置基于 MIT 协议 **ECDICT** 的**离线英汉词典秒查**、**有道网页翻译**、可配置的**源文预处理**（合并 PDF/OCR 断行、拆分驼峰/下划线、剥离代码注释与 Markdown 符号）以及**本地 LLM 网关一键发现**。优先通过浏览器配套扩展 DOM 与无障碍接口读取文本，可选模拟复制兜底并恢复原剪贴板。
- **单击接受建议**: 单击即可接受智能建议，拖拽仍可手动绘制矩形
- **裁剪区域调整**: 绘制裁剪矩形后可拖拽边/角拉伸、拖拽内部移动、双击确认，避免误操作
  - **方向键控制**: 调整模式下支持键盘精确操控裁剪框
    - 方向键 ↑↓←→：整体移动 1px
    - Ctrl+方向键：对应边扩大 1px
    - Shift+方向键：对应边缩小 1px（受最小尺寸保护）
    - Enter 键：确认裁剪（等同双击）
  - **坐标尺寸标注**: 调整模式下裁剪框左上角动态显示顶点坐标和框选尺寸，格式如 `1077, 864 · 320 x 240 px`，空间不足时自动移至下方
- **Borderless / Titlebar 切换**: 默认无边框，可通过托盘菜单切换显示标题栏
- **失效窗口自动清理**: 目标窗口被外部关闭时，自动移除对应的裁剪窗口
- **系统托盘**: 后台运行，右键托盘图标访问菜单

## 快捷键

| 快捷键 | 功能 |
|--------|------|
| `Ctrl+Alt+X` | 启动智能 Reparent 裁剪模式 |
| `Ctrl+Alt+C` | 启动 Thumbnail 裁剪模式 |
| `Ctrl+Alt+V` | 强制使用 Viewport 裁剪模式（手动降级回退） |
| `Ctrl+Alt+Z` | 一键关闭所有正在生效的裁剪窗口 |
| `Alt+T` | 切换前台窗口的 Always On Top 状态 |
| `Alt+Shift+S` | 启动截图 |
| `Shift+X` | OCR 识别（主引擎；Enter 确认 → 结果窗 / 历史） |
| `Alt+Shift+X` | OCR 识别（备用引擎，可配置） |
| `Shift+A` | 翻译前台选中文字；无可读选区时打开结果窗并支持所见即所得手动输入（可自定义） |
| `Shift+C` | 截图或 OCR 调整模式：识别选区并仅复制文本（toast，不弹结果窗、不写历史）。引擎路由与本次会话一致（`Shift+X` → 主引擎，`Alt+Shift+X` → 备用引擎） |
| `Shift+D` | 截图调整模式：将当前选区直接贴图到屏幕（`Pin to screen`） |
| `F1` | 截图模式：显示或隐藏快捷键提示面板 |
| `ESC` | 取消当前裁剪矩形 / 取消整个裁剪模式 / 关闭当前 Thumbnail 窗口 |
| 右键托盘图标 | 打开菜单 (切换标题栏 / OCR 工作台 / 贴入剪贴板 / 恢复穿透贴图 / 关闭全部贴图 / 设置 / 退出) |

> 所有全局热键均可在设置中自定义（右键托盘 → Settings），并在 Screenshot / Translate 页提供可选的聚焦窗口直截、当前全屏直截、延时截图、贴入剪贴板、切换全部贴图点击穿透与切换简约翻译浮窗热键。
> 在截图**调整模式**下：`Ctrl+Z` / `Ctrl+Y`（`Ctrl+Shift+Z`）撤销/重做，`Shift+D` 贴图，`R` 复现上次选区，`F1` 切换快捷键提示显隐，双击尺寸标签可精确修改 `X / Y / W / H`。

## 使用方式

1. 按下 `Ctrl+Alt+X` 或 `Ctrl+Alt+C` 进入裁剪模式
2. 移动鼠标——红色虚线框自动高亮检测到的 UI 元素（基于 MSAA 智能检测）
3. **滚动鼠标滚轮**切换候选区域（从小到大），手动选择后在区域内移动不会重置
4. **单击**接受智能建议进入调整模式，或**拖拽**手动绘制裁剪矩形
5. 在**调整模式**中：
   - 拖拽边/角 → 拉伸矩形
   - 拖拽矩形内部 → 移动矩形
   - 双击矩形内部 → 确认裁剪，生成窗口
   - **方向键** (↑↓←→) 移动裁剪框 1px
   - **Ctrl+方向键** 扩大对应边 1px
   - **Shift+方向键** 缩小对应边 1px
   - **鼠标滚轮** 等比例缩放裁剪框
   - **Enter** 确认裁剪（等同双击）
   - **Shift+C**（OCR 模式或截图）：识别文字并仅复制到剪贴板——不弹 OCR 结果对话框、不写工作台历史
   - 按 `ESC` 取消当前矩形可重新绘制，再按 `ESC` 退出
   - 点击矩形外部 → 取消当前矩形，可重新绘制
6. 按 `Ctrl+Alt+Z` 关闭所有 Reparent 窗口
7. 按 `Alt+T` 切换任意窗口的 Always On Top 状态
8. 按 `Alt+Shift+S` 启动截图并使用标注工具
9. 按 `Shift+X` 或 `Alt+Shift+X` 选择 OCR 区域。按 **Enter** 复制结果并写入历史，结果显示在已打开的工作台或快速 OCR 窗口。按 **Shift+C** 静默复制。

> **注意**: 桌面背景无法被选为裁剪目标，鼠标移到桌面时点击将自动退出裁剪模式。

### 自动脱敏

在截图工具栏或贴图标注工具栏的**马赛克**组中选择**自动马赛克**，也可以点马赛克设置栏里的**自动脱敏**。扫描使用本地 OCR 和图像分析，可识别手机号、邮箱等敏感文字，以及二维码和疑似头像。查看结果后，点击候选区域可开关遮挡。启用**同步操作**后可同时切换匹配的区域。遮挡支持**马赛克**、**模糊**和**纯色填充**。需要完全盖住文字或标识时，请使用纯色填充。

扫描期间，复制、保存和原位 OCR 等输出会等待。如果本地文字扫描未完成，ZenCrop 会保留已生成的遮挡并取消排队操作。检查图片后，可以重扫，或再次发起操作并确认继续。刷新截图会取消上一张图的扫描。贴图菜单里的**复制无标注原底图**会直接复制底图，图中没有标注遮挡。

### 屏幕录制

1. 按 `Alt+Shift+S`，在同一块 SDR 屏幕内框选，再点截图工具栏的 **录制屏幕**。开录前可拖动边框调整大小，按住 **Shift** 拖动边框可移动整个录区。
2. 选择 **MP4**、**GIF**、**APNG** 或 **WebP**。文件夹按钮可指定并记住保存位置。齿轮打开 MP4 和动图设置，可调整分辨率、帧率、循环播放和保存后的提示。MP4 还提供画质滑杆和编码器选择。
3. 点击 **开始**即录制，点击 **停止**后自动保存带时间的文件。默认位置是 Windows「视频」目录下的 `ZenCrop` 子目录。录制工具栏有焦点时，`Ctrl+S` 开始、暂停或继续，`Esc` 关闭菜单、取消准备或停止保存。

MP4 默认 1080p、30 fps、80% 画质。系统声音默认开启，采集 Windows 默认播放设备。麦克风默认关闭。两路音源可在开录前独立切换，同时启用时混入一条双声道 AAC 音轨。音源重新连接 Windows 默认设备期间，录像仍会继续。三种动图共用默认 540p、10 fps 和循环播放设置，最长 60 秒，无音轨。连续相同的帧会合并并累加时长。APNG 和 WebP 在本机无损编码，保留完整 RGB 色彩。分辨率上限随录区方向调整，1080p 的竖屏录区最高可输出 1080 × 1920。超出上限时等比缩小。

MP4 默认使用 H.264，硬件编码通过开录检查后会自动启用。选择 H.265 或 AV1 时，开录前会用所选分辨率和帧率检查编码。Windows 原生 AV1 不可用时，可用 PATH 中已安装且带 SVT-AV1 或 libaom 的 FFmpeg 在停止后导出，工具栏显示可用的导出进度。导出取消或失败时会保留可播放的源 MP4，并提示路径。

需要 Windows 10 2004 或更新版本。首帧采集前开录失败时会保留录区与标注。可在原窗口换目录、关闭不可用音源或扩大选区后重试。 [录制验收情况](../.plan/feat/screen-recording-integration-plan.md#39-v365-验证与待验)

## 设置

右键托盘图标 → **Settings** 打开标签式设置对话框：

- **General 标签页**: 开机自启、语言
- **ZenCrop 标签页**: 裁剪覆盖层颜色和粗细、Crop On Top 开关、Reparent/Thumbnail/Close Reparent 快捷键自定义
- **Screenshot 标签页**: 输出格式（PNG/JPEG/BMP）、JPEG 质量、包含光标、双击确认动作、延时截图（0/3/5s）、截图时暂时隐藏桌面贴图、贴图双击/中键动作、贴图保留可编辑矢量标注、同步标注工具颜色、显示十字/三等分辅助线、快速保存目录、文件名模板、标注默认值（当前工具、颜色、线宽、箭头样式、文字/字体/水印设置）、工具栏布局（始终显示 / 更多工具 / 始终隐藏）、后处理（圆角、阴影、边框）与可选直截/贴图热键
- **Always On Top 标签页**: 边框显示开关、颜色（系统强调色或自定义）、透明度、粗细、圆角、内收、AOT 快捷键自定义
- **OCR 标签页**: OCR 字体大小、结果置顶、OCR 模式（Windows OCR / PP-OCRv6 Local / PaddleOCR-VL 1.6 Local / PaddleOCR Cloud）、模型目录及"Manage Models..."下载按钮（HuggingFace/ModelScope、断点续传、SHA-256 校验）、PP-OCRv6 模型变体（small/medium）与线程数、PaddleOCR Cloud 设置（固定 PaddleOCR-VL-1.6、API 地址/Token/超时）、文档解析选项（版面阈值档位、图表/图片/印章识别、页眉页脚/脚注控制）、双 OCR 快捷键自定义
- **Translate 标签页**: 启用划词翻译、配置 `Shift+A` 快捷键、可选简约浮窗开关热键和模拟复制兜底、选择直接机器翻译（含 **Youdao Web**）或 LLM 提供商（支持一键扫描本机网关）、管理 endpoint/model/凭据，以及配置流式显示、简约纯译文浮窗、失焦自动隐藏、离线词典秒查、编程命名快捷复制与源文预处理开关
  - 在 **设置 → 翻译 → 服务商** 选择 **Index-Translate (Bilibili)**，即可免 API Key 翻译划词和 OCR 结果。该实验性预设固定使用 `Index-Translate-35B-A3B` 并支持流式输出，待译文本发送至哔哩哔哩的公网服务。

本地 OCR 引擎需要模型文件。通过设置 → OCR 中的 **Manage Models...** 按钮在应用内下载。手动下载说明参见 [docs/03_ocr_system/00_OCR_MODEL_DOWNLOAD.md](../docs/03_ocr_system/00_OCR_MODEL_DOWNLOAD.md)。

## 技术栈

- **语言**: C++23（`/std:c++latest`）
- **框架**: Native Windows Win32 API
- **核心依赖**: ONNX Runtime（PP-OCRv6 与 PP-DocLayout）、llama.cpp（通过 HTTP 调用 PaddleOCR-VL）、OpenCV（`imgproc` / `objdetect`，用于版面后处理、二维码检测与视觉脱敏）、Direct3D 11 / DXGI / WinRT WGC（Active HDR 采集与 Tonemap）、WinHTTP（云端 API 与模型下载）、miniz（ZIP 解压）、WebView2（Markdown 预览）、GDI+（图像渲染）
- **系统库**: user32, gdi32, gdiplus, dwmapi, shcore, shell32, ole32, oleaut32, oleacc, shlwapi, comctl32, comdlg32, advapi32, d3d11, dxgi, windowsapp, winhttp, ws2_32, uxtheme, windowscodecs

## 构建

### 前提条件

- Visual Studio 2022 (含 vcvars64)
- Windows SDK

### 编译

```bash
# 使用 build.bat (推荐)
build.bat

# 编译并生成 MSI + 便携版 7z 安装包
build.bat --package
```

编译完成后唯一可运行的开发输出是 `build/run/x64-release/ZenCrop.exe`。
同目录下的 `runtime-manifest.json` 记录了可执行文件和外部资源的 hash，支持仅资源增量构建。
`build.bat` 在必要时只会结束本仓库运行目录的进程，并在安装或打包前拒绝未知的构建/运行时文件。

## 项目结构

```
zencrop/
├── src/
│   ├── main.cpp              # 主入口，系统托盘，消息循环，热键分发
│   ├── app.ico               # 应用图标
│   ├── resources.rc          # 对话框模板与图标资源
│   ├── app.manifest          # DPI 感知与兼容性配置
│   ├── core/                 # 核心工具与设置
│   │   ├── AppDataPaths.h/cpp      # %LOCALAPPDATA% 路径解析
│   │   ├── ClipboardUtils.h/cpp    # 剪贴板（图片/文本）辅助
│   │   ├── HotkeyEdit.h/cpp        # 自定义快捷键输入控件
│   │   ├── Settings.h/cpp          # 设置持久化（JSON）
│   │   ├── Sha256.h/cpp            # SHA-256 哈希
│   │   ├── StartupRegistration.h/cpp # Windows 开机自启注册
│   │   └── Strings.h/cpp           # 本地化字符串
│   ├── detect/               # 智能检测模块
│   │   ├── SmartDetector.h/cpp       # 基于 MSAA 的智能内容区域检测
│   │   └── SmartDetectorThread.h/cpp # 后台 STA 检测 worker
│   ├── window/               # 窗口模式与 HDR 采集后端
│   │   ├── ReparentWindow.h/cpp  # Reparent 模式窗口
│   │   ├── ThumbnailWindow.h/cpp # Thumbnail 模式窗口
│   │   ├── ViewportWindow.h/cpp  # Viewport 模式窗口（专为现代应用设计）
│   │   ├── AlwaysOnTop.h/cpp     # Always On Top 管理器与边框窗口
│   │   ├── WindowCapturePrivacy.h/cpp     # 捕获隐藏辅助（WDA_EXCLUDEFROMCAPTURE）
│   │   └── DisplayHdrCaptureBackend.h/cpp # Active HDR WGC 采集与 Tonemap 拼接
│   ├── screenshot/           # 截图遮罩、贴图工作台与标注
│   │   ├── OverlayWindow.h/cpp            # 裁剪与截图选区叠加层
│   │   ├── ScreenshotSession.h/cpp        # 截图会话与延时/直截生命周期
│   │   ├── ScreenshotSession.Recording.cpp # 录制会话、工具栏命令与输出交接
│   │   ├── RecordingCanvas.h/cpp          # 实时标注与鼠标特效预览
│   │   ├── ScreenshotShortcutHints.h/cpp  # 四角自动让位快捷键提示面板模型
│   │   ├── PinnedImageWindow.h/cpp        # 截图贴图工作台窗口
│   │   ├── PinnedImageState.h/cpp         # 贴图缩放/透明度/变换/贴边状态数学
│   │   ├── PinnedImageMenu.h/cpp          # 贴图右键菜单与剪贴板/异步图像解码
│   │   ├── PinnedAnnotationToolbarWindow.h/cpp # 贴图外置悬浮标注工具条
│   │   ├── AnnotationEditController.h/cpp # 可复用矢量标注编辑控制器
│   │   ├── InPlaceOcrOverlay.h/cpp        # 原位 OCR 划词选字与快捷翻译
│   │   ├── annotation/                    # 标注数据模型、撤销/重做历史
│   │   ├── editor/                        # 工具栏模型、调色板、命令系统
│   │   ├── longshot/                      # 长截图：自动滚动、拼接、导出
│   │   ├── overlay/                       # 截图覆盖层渲染、辅助线与交互
│   │   └── render/                        # 标注几何体/内容渲染器
│   ├── ocr/                  # OCR 模块
│   │   ├── OcrUtils.h/cpp            # OCR 工具函数
│   │   ├── OcrTextGeometry.h/cpp     # 词/行文本几何坐标与命中测试
│   │   ├── AutoRedactDetector.h/cpp  # PII 正则与视觉头像/气泡智能脱敏
│   │   ├── QrCodeDetector.h/cpp      # 后台 OpenCV 二维码检测
│   │   ├── engine/                   # OCR 引擎实现
│   │   │   ├── OcrEngine.h/cpp           # OCR 引擎工厂与接口
│   │   │   ├── OcrEngine_Local.h/cpp     # Windows OCR 引擎 (WinRT)
│   │   │   ├── OcrEngine_PPOCRv6_ONNX.h/cpp # PP-OCRv6 Local (ONNX Runtime)
│   │   │   ├── OcrEngine_PaddleOCR_Cloud.h/cpp # PaddleOCR 云端 API
│   │   │   ├── OcrEngine_PaddleOCR_Local.h/cpp # PaddleOCR-VL 1.6 Local (llama.cpp)
│   │   │   └── OcrEngine_PaddleOCR_Doc.h/cpp   # PaddleOCR Doc (版面+VLM)
│   │   ├── layout/                   # PP-DocLayout ONNX 版面检测
│   │   ├── batch/                    # 批量 OCR：PDF 渲染、清单、输出写入器
│   │   ├── document/                 # PaddleOCR 云端文档协议与工作流
│   │   ├── model_download/           # 内置模型下载器（WinHTTP、断点续传、SHA-256）
│   │   ├── ui/                       # 设置、OCR 与工作台 UI 窗口
│   │   │   ├── SettingsDialog.h/cpp      # 标签式设置对话框
│   │   │   ├── OcrResultWindow.h/cpp     # 快速 OCR 结果会话
│   │   │   ├── OcrProgressWindow.h/cpp   # OCR 进度窗口
│   │   │   ├── OcrCopyToastWindow.h/cpp  # 复制确认提示
│   │   │   ├── OcrModelDownloadDialog.h/cpp # 模型下载对话框
│   │   │   ├── OcrDashboardWindow.h/cpp   # OCR 工作台与批量面板
│   │   │   ├── OcrMarkdownPreviewHost.h/cpp # WebView2 Markdown 预览宿主
│   │   │   ├── dashboard/                # 工作台：历史、批量、PDF、预览逻辑
│   │   │   └── webview_assets/           # WebView2 静态资源（KaTeX、Mermaid、Chart.js）
│   │   └── templates/                    # PP-OCRv6 识别字典（内置）
│   ├── selection/            # 划词取词与原位替换模块
│   │   ├── SelectionTextAcquirer.h/cpp       # 浏览器 DOM / UIA / 剪贴板取词
│   │   ├── SelectionTranslationController.h/cpp # 划词翻译流程编排
│   │   └── SelectionReplacementController.h/cpp # 剪贴板安全恢复的原位替换
│   ├── translation/          # 划词翻译、流式传输与 LLM / MT 适配器
│   │   ├── TranslationCoordinator.h/cpp      # 翻译流程协调器
│   │   ├── TranslationEngineFactory.h/cpp    # 服务商/引擎工厂
│   │   ├── TranslationSseParser.h/cpp        # SSE / NDJSON / Gemini 流式解析器
│   │   ├── MinimalTranslationOverlayWindow.h/cpp # 零焦点打断简约纯译文浮窗
│   │   ├── OfflineDictionaryStore.h/cpp      # 内置 MIT ECDICT 离线秒查词库
│   │   ├── TranslationSourcePreprocessor.h/cpp # 断行合并、标识符拆分与符号清洗
│   │   ├── TranslationNamingFormatter.h/cpp  # 编程命名风格快捷复制芯片
│   │   ├── TranslationSpeechPlayer.h/cpp     # 本地 Windows SAPI 语音朗读
│   │   ├── LocalGatewayDiscovery.h/cpp       # 本地 Ollama / LM Studio / vLLM 扫描
│   │   └── TranslationSettingsPage.h/cpp     # 翻译、服务商与提示词设置页
│   ├── net/                  # 网络模块
│   │   ├── Network.h/cpp             # WinHTTP 封装
│   │   ├── TcpHelper.h/cpp           # TCP 辅助（端口分配）
│   │   ├── LlamaServerManager.h/cpp  # llama.cpp 服务器生命周期管理
│   │   ├── WinHttpFileDownloader.h/cpp # 断点续传文件下载器
│   │   └── MiniHttpServer.h/cpp      # HTTP 图片服务器（预览缓存）
│   └── image/                # 位图编解码
│       └── BitmapCodec.h/cpp         # PNG/JPEG/BMP 编码解码
├── assets/
│   └── dict/                 # 离线 MIT ECDICT 词典子集（`ecdict.csv.gz` 与 `LICENSE.txt`）
├── third_party/
│   └── miniz/                # miniz 单文件 ZIP 库（模型解压）
├── build.bat             # MSVC 构建脚本
├── CMakeLists.txt        # CMake 配置
├── AGENTS.md             # AI 开发指导与踩坑记录
├── README.md             # 英文文档
└── doc/
    ├── CHANGELOG.md                   # 更新日志
    ├── README_zh.md                   # 中文文档
    ├── thumbnail_scaling_hiding_technology_en.md # Thumbnail 技术报告 (英文)
    ├── thumbnail_scaling_hiding_technology_zh.md # Thumbnail 技术报告 (中文)
    ├── viewport_technology_report.md  # Viewport 模式技术报告 (中文)
    ├── viewport_technology_report_en.md # Viewport 模式技术报告 (英文)
    ├── WinUI3_Reparenting_Fix.md     # WinUI 3 Reparenting 报告 (英文)
    └── WinUI3_Reparenting_Fix_zh.md  # WinUI 3 Reparenting 报告 (中文)
```

## ☕ 请作者喝杯咖啡

如果这个项目对您有帮助，欢迎打赏支持，您的每一份支持都是我持续更新的动力 ❤️

<table>
<tr>
<td align="center" width="33%">
<img src="../assets/wechat.png" width="250" alt="微信赞赏"><br>
<b>微信赞赏</b>
</td>
<td align="center" width="33%">
<img src="../assets/alipay.jpg" width="250" alt="支付宝"><br>
<b>支付宝</b>
</td>
<td align="center" width="33%">
<a href="https://buymeacoffee.com/relakkes" target="_blank">
<img src="https://cdn.buymeacoffee.com/buttons/v2/default-yellow.png" width="250" alt="Buy Me a Coffee">
</a><br>
<b>Buy Me a Coffee</b>
</td>
</tr>
</table>

---

## 许可证

MIT License
