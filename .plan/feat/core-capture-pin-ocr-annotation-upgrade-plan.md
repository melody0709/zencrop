# ZenCrop 核心体验跃迁优化方案（借鉴 Snow Shot 行为与架构）

> **状态**：Phase 1–5 已于 `v3.5.0` 落地实施（含两轮审查优化与外部拉伸自愈：`PinnedAnnotationToolbarWindow` 自适应向上翻折与紧凑屏防裁剪、`PinnedImageWindow` 兼容 AltSnap 等外部窗口管理器的 `UpdateLayeredWindow` 自愈与 `WM_PAINT` GDI 防黑屏回退、会话级 `HdrDeviceSessionCache` 复用与 CPU 64KB LUT Tonemap、主窗口异步消息路由 + `std::weak_ptr` 身份防复用与自动打码/剪贴板/QR 全常驻工作线程、`VisionOcrPortAdapter` 后台编码/Ollama/思考方言统一与表格/公式 `docOrCloud → visionPort` 级联降级、以及悬停与局部增量共用像素渲染链路；§5.2 实机手工验收矩阵仍待签收）  
> **起始基线 / 交付版本**：ZenCrop `3.4.0` → **`3.5.0`**（`CMakeLists.txt`）  
> **设计参考**：`D:\GITHUB_melody0709\snow-shot`（GPL-3.0-or-later，仅作交互语义与系统设计参考）  
> **前置关联方案**：[screenshot-shortcut-hint-panel-plan.md](./screenshot-shortcut-hint-panel-plan.md)（左下角快捷键提示面板）

---

## 0. Clean-Room 工程边界与非目标

### 0.1 知识产权与技术栈隔离
- **Clean-Room 铁律**：`snow-shot` 采用 GPL-3.0-or-later，本方案**严禁复制或移植**其 C++/Rust/HLSL 源码、Qt 资产或资源文件；所有新增能力均基于 ZenCrop 现有 **C++23 (`/std:c++latest`) + Win32 + WinRT + D3D11 + GDI+ + ONNX Runtime + OpenCV 5 + WebView2** 自主实现。
- **架构红线**（实查 [architecture-baseline.json](../refactor/architecture-baseline.json)、[architecture-guard.json](../../build/artifacts/diagnostics/architecture-guard.json) 与 [CMakeLists.txt](../../CMakeLists.txt)）：
  1. 严格维持 L0–L5 单向依赖（`moduleInversionEdges: 0`、`moduleMutualPairs <= 10`、`inlFileCount: 0`、`testsCompilingProductCpp: 0`、`stdCxx23Occurrences: 0`）。
  2. **`hubHeaderDirectIncluders` 当前已达 `39 / 39` 满额（不是 40）**：`core/WideFormatNumbers.h` 已达 39 个直接包含者且上限卡死在 **39**（`core/WideCompareOps.h` 36、`core/GdiHandles.h` 34、`core/WideCaseOps.h` 33、`Strings.h` 31）。**严禁**任何新增 `.cpp` 直接包含 `WideFormatNumbers.h`，同时把 `GdiHandles.h` / `WideCompareOps.h` 限制在真正持有原生资源的宿主/适配器 TU，纯状态/纯逻辑/独立服务优先用标准库 `<memory>`/`std::format` 或先裁剪存量冗余 include，避免突破 39 上限触发 `ARC-RATCHET:maxHeaderDirectIncluders` 失败。
  3. **禁止直接手写 `/std:c++23`**（保持 `CMAKE_CXX_STANDARD 23`）；所有新增系统句柄封装使用 `zencrop::Scoped*`（不增加 `gdiManualReleases`），并发线程使用 `std::jthread` + `std::stop_token`，错误返回优先使用 `std::expected`。
  4. **新增 `src/` 子目录须先登记**：尽量将新文件归入既有 `src/` 目录；若新增子目录或静态库，须同步更新 `scripts/check_architecture.ps1`、`AGENTS.md` 及对应 `smoke_<lib>` 目标。
  5. **双语契约**：新增/改动 UI 字符串必须同步 EN/ZH 并通过 `scripts/check_i18n_literals.ps1`。

### 0.2 已确认范围（`/grill-me` Q1–Q5 结论）与明确非目标
- **本次主战场（Q1）**：聚焦「**贴图窗口 + 捕获交互效率 + 原位 OCR/表格 + 标注与自动打码**」核心主链路，并将高风险 **HDR WGC 跨屏采集与 Tonemap** 从 Phase 1 彻底拆出为独立专项 **Phase 5**。
- **推荐实施里程碑排期**：`Plan 1 (提示面板)` / `Phase 1 (热键/直截/会话隔离)` → `Phase 3.1 (Overlay 原位 OCR)` → `Phase 2A (贴图交互工作台 + 原位 OCR)` → `Phase 3.2/3.3 + Phase 4 (表格/公式/QR/智能打码/拓展工具)` → `Phase 2B (贴图可编辑标注)` → `Phase 5 (独立 HDR 专项)`。
- **贴图窗口定位（Q2 / Q5）**：采用 **工作台级两步演进**（Step 2A 补全缩放/透明度/穿透/锁定/旋转/贴边/右键菜单/剪贴板贴图并默认保留左键双击关闭与 `Esc` 关闭；Step 2B 复用 `ScreenshotAnnotationModel` 保留二次标注与原位 OCR）。
- **明确非目标（Out of Scope）**：
  - 屏幕录像 / GIF 动图导出（`ScreenshotToolbarCommand::GifShot`）、音频采集、摄像头画中画。后续录制和音频工作见 [屏幕录像集成方案](screen-recording-integration-plan.md)。
  - 独立的多图拼图、九宫格切图、批量压缩工具与资源管理器右键扩展；
  - 贴图多分组切换器（Group Switcher）与贴图/截图历史磁盘仓储恢复；
  - 桌面边缘悬浮拖放工具条、全局屏幕白板、云配置同步、MCP Server。

---

## 1. 现状诊断与可借鉴能力矩阵

| 主链路 | ZenCrop 当前真实状态（实查基线） | Snow Shot 标杆能力（行为参考） | 本方案拟落地收益 |
|---|---|---|---|
| **选区交互与快捷键** | [OverlayWindow.cpp](../../src/screenshot/OverlayWindow.cpp#L2382-L2670) 未接 `Ctrl+Z/Y`；无重复上次选区、无双击直截选项、无数字调框、无延时/全屏/聚焦窗口直截；滚轮实际为四边对称 `±2px` 扩缩。 | 完整键盘撤销重做、`persistedselectioncodec` 重复上次选区、数字尺寸调整、直截/延时模式、全屏/选区参考线。 | **小时级高 ROI 起手**：直接补全高频操作缺口并与 Plan 1 提示面板联动。 |
| **贴图窗口** | [PinnedImageWindow.cpp](../../src/screenshot/PinnedImageWindow.cpp#L246-L297) 客户区 `HitTest` 误返 `HTCAPTION`（屏蔽客户区滑词/拖拽与 `WM_LBUTTONDBLCLK`）、最小 `80×60`、右键直接关闭，无缩放/透明度/穿透/旋转/贴边/OCR/标注。 | `ScreenshotPinnedWindow`（[pinned-window-actions.md](file:///D:/GITHUB_melody0709/snow-shot/snow_shot/docs/pinned-window-actions.md)）：缩放/透明度/穿透/锁定/贴边/缩略图/旋转翻转/右键菜单/剪贴板图文贴图/保留矢量标注编辑/原位 OCR。 | **代差级跃迁**：修正 Win32 客户区命中基座，分 2A/2B 两步升级为桌面对照与标注工作台。 |
| **原位 OCR / 表格 / 公式** | `OcrEngine_Local` ([OcrEngine_Local.cpp](../../src/ocr/engine/OcrEngine_Local.cpp)) 与 PP-OCRv6 已产出词行框 `OcrOutput::bboxes/blocks`；`ScreenshotSession.cpp:325-336` 传 `nullptr` 给 `CanonicalizeLocalRaster`；`OcrTableUtils.h` 已有 OTSL 转换；工具栏 `OcrTable`/`LatexRecognition` 被禁用。 | `ScreenshotOcrTextLayer` 原位透明文本拖选高亮；`ScreenshotQrController` 自动检出二维码气泡；独立表格/LaTeX 预览与复制。 | **打通最后 10 厘米**：补齐原图坐标系对齐底座，实现画面原位拖选、唤醒表格与公式按钮、无额外三方库实现二维码识别。 |
| **标注与自动打码** | `ScreenshotAnnotationModel` ([AnnotationModel.h](../../src/screenshot/annotation/AnnotationModel.h)) 与 `ScreenshotAnnotationRendererRegistry` ([AnnotationRendererRegistry.h](../../src/screenshot/render/AnnotationRendererRegistry.h)) 已解耦；但编辑控制器耦合在 Overlay，且 `ToolAutoMosaic` 实为普通马赛克别称。 | `ScreenshotAutoFilterController` 自动识别文本/头像/气泡等区域一键打码；矢量化标注传给贴图继续改；测量/气泡等拓展工具。 | **真·智能打码 + 非破坏性标注流转 + 高频测量/气泡工具补齐。** |
| **HDR WGC 捕获（独立专项）** | [ScreenshotUtils.cpp](../../src/screenshot/ScreenshotUtils.cpp#L78-L112) `CaptureScreenRect` 与 [ScreenshotOverlayRuntime.cpp](../../src/screenshot/ScreenshotOverlayRuntime.cpp#L63-L110) 仅走 GDI `BitBlt`；`windowsapp` / `/await` 当前只挂在 L5 exe，L1 尚无此依赖。 | `screenshotcapturepolicy.cpp` 通过 `QueryDisplayConfig` 区分真实 HDR（走 WGC+Tonemap）与 SDR（走 GDI）。 | **独立 Phase 5 专项推进**：彻底避免高风险 WGC 跨屏拼接劫持前面低风险模块。 |

```mermaid
flowchart LR
    P1["Phase 1: 选区快捷键/直截与会话隔离\n(constexpr热键, Ctrl+Z/Y, 重复选区, 数字调框, 会话隐藏贴图闭环)"]
    P2A["Phase 2A: PinnedImageWindow 交互完善\n(HTCLIENT改造, 缩放/透明度/穿透/锁定/贴边/旋转, 剪贴板含异步AVIF)"]
    P2B["Phase 2B: 非破坏性标注流转\n(抽离 AnnotationEditController, 贴图外置悬浮条继续编辑)"]
    P3["Phase 3: 原位 OCR + 表格/LaTeX/二维码\n(LocalRaster坐标系对齐, 原位划词, 唤醒Table/LaTeX, OpenCV QR取消代际)"]
    P4["Phase 4: 智能打码与工具补全\n(正则+CV区域 AutoRedact, 测量/气泡, 可选自适应十字参考线)"]
    P5["Phase 5 [独立专项]: HDR WGC 跨屏拼接与 D3D11 Tonemap\n(L1依赖补全, 分屏WGC+Tonemap拼接, 超时回退GDI)"]
    P1 --> P2A
    P1 --> P3
    P2A --> P2B
    P3 --> P4
    P2B --> P4
```

---

## 2. 分期详细设计与技术落地

### Phase 1：高频交互补全、直截模式与会话防自截闭环（L0 + L1 + L3）

> **设计原则**：零高风险图形管线改造，以小时/天级代价集中交付用户感知最强的热键、选区效率与状态隔离修复。

#### 1.1 基于策略头的键盘映射与快捷选区交互
1. **选区/标注撤销重做与纯策略头扩展（沿用 `ScreenshotKeyboardShortcuts.h` 惯例）**：
   - 现状：`OverlayWindow.cpp` 的 `WM_KEYDOWN` 未响应 `Ctrl+Z` / `Ctrl+Y` / `Ctrl+Shift+Z`；而仓内已有 [ScreenshotKeyboardShortcuts.h](../../src/screenshot/ScreenshotKeyboardShortcuts.h) 用于存放不依赖 `<windows.h>` 的 `constexpr` 修饰键判断（供主程序与契约测试共享）。
   - 方案：在 `ScreenshotKeyboardShortcuts.h` 中新增 `ScreenshotIsUndoShortcut`（`Ctrl+Z`）、`ScreenshotIsRedoShortcut`（`Ctrl+Y` 或 `Ctrl+Shift+Z`）与 `ScreenshotIsRepeatSelectionShortcut`（暂定 `R`，单键且无修饰符），然后在 `OverlayWindow.cpp` 键盘分发处接入对应 `Undo` / `Redo` 命令（`IsEditingScreenshotText()` 聚焦时优先交由文本输入消费）。
   - 与 [screenshot-shortcut-hint-panel-plan.md](./screenshot-shortcut-hint-panel-plan.md) 联调：接入后同步把 `ScreenshotHintContext` 的 `undoRedoShortcutEnabled` 置为 `true`，并将当前 `doubleClickAction` 与 `keepAspectRatio` 传入提示面板（两份方案已统一控高 `<= 10–11` 行且“对称扩缩/等比缩放”术语完全对齐）。
2. **最近选区恢复（Repeat Last Region）与精确数值调整**：
   - 在 `ScreenshotSession` 会话层保留最近一次成功导出（复制/保存/Pin/OCR）的物理像素矩形 `m_lastSelectionRect`。
   - **Hover 态一键复现**：按下 `RepeatSelection` 热键，先按所在虚拟屏幕工作区做有效交集夹取（防切换分辨率/拔掉副屏后越界），随后直接切入 `Adjust` 状态。
   - **双击尺寸标签精确调框**：在 `Adjust` 状态双击选区尺寸标签（或通过快捷键），弹出极简 Win32 子输入弹窗修改 `X / Y / W / H` 与宽高比锁定状态，确定后校验边界更新选区。
3. **直截模式与双击响应（已拍板默认行为）**：
   - 在 `ScreenshotSettings`（L0 `SectionTable` 表驱动同步）新增：
     - `doubleClickAction`（0=无，**1=复制并关闭 [已拍板默认保持既有习惯]**，2=Pin 到屏幕，3=OCR 复制）
     - `captureDelayMs`（延时毫秒数：`0 / 3000 / 5000`）
     - `excludePinsDuringCapture`（bool，默认 `false`，关闭时不隐藏桌面已有贴图）
   - 在 `HotkeySettings` + `src/main.cpp` 可选预留（**默认留空不强制抢占全局热键**）：`screenshotFocusedWindow`（聚焦窗口直截复制）、`screenshotFullscreen`（当前屏全屏直截复制）、`screenshotDelay`（延时截图）。

#### 1.2 防自身 UI 捕获闭环与大缓冲及时释放
1. **明确 `WDA_EXCLUDEFROMCAPTURE` 与贴图按住刷新的唯一闭环策略（已拍板）**：
   - **禁止临时切 `WDA` 不配 `DwmFlush()`**：Windows Display Affinity 需等 DWM 下一帧合成才生效，删去一切“采集前瞬间设 WDA、采完立刻摘”的伪同步方案。
   - **自身临时状态 UI**：封装 L1 Helper `SetWindowExcludeFromCapture(HWND, bool)`，在 Win10 2004+ 系统上仅对 `OcrProgressWindow`、`OcrCopyToastWindow`（不会常驻于屏幕共享中的短时反馈浮层）在创建时开启一次；`OverlayWindow` 在“按住刷新截图 `ScreenshotSideRefresh`”期间仍沿用 `ScreenshotOverlayRuntime.cpp:63-78` 的 `SW_HIDE + DwmFlush()`（保证屏幕共享时他人仍能看见选框，且仅在用户主动按住 Refresh 时发生隐藏抓帧）。
   - **贴图在“截图 + 按住刷新”中的行为三选一拍板结论**：
     - 若 `excludePinsDuringCapture == false`（默认）：桌面贴图如同常规软件窗口正常保留在首帧与刷新帧中；
     - 若用户开启 `excludePinsDuringCapture == true`：**在 `ScreenshotSession` 按热键建窗前的入口瞬间，集中 `SW_HIDE` 隐藏所有自有 `PinnedImageWindow` + 执行 `1` 次 `DwmFlush()`，并在整个截图遮罩会话生命周期内保持这些贴图隐藏，直到用户完成导出或 `Esc` 关闭遮罩后统一恢复显示**。这样：**首帧与 `ScreenshotRefreshTimerId`（[OverlayWindow.cpp:1778-1782](../../src/screenshot/OverlayWindow.cpp#L1778-L1782)）按住刷新帧语义 100% 一致（均不含贴图）、刷新循环期间零贴图闪烁、也绝不给贴图挂全局 `WDA_EXCLUDEFROMCAPTURE` 污染 Zoom / 腾讯会议 / OBS**。
2. **显式内存回收（取代安慰剂式 `HeapOptimizeResources`）**：
   - 经核实，`HeapOptimizeResources` 只作用于进程 Win32 Heap，对 `CreateDIBSection` 大位图与 ONNX arena 收益微弱；强换页型 `EmptyWorkingSet` 又会导致下次热键冷启触发硬缺页卡顿。
   - 取消 `MemoryTrimGuard` 条目，改为严格落实 **确定性大缓冲释放**：Overlay 关闭/取消后立即清理 `m_frozenPixels` / 离屏缩放缓冲并 `shrink_to_fit()`，LongShot 导出结束后清理拼接临时带状缓冲，`PinnedImageWindow` 关闭后从 `ScreenshotSession::m_pins` 及时摘除失效指针释放 `m_sourcePixels`。

---

### Phase 2：贴图窗口 `PinnedImageWindow` 工作台级两步演进（L3 + L0）

#### 2.1 Step 2A：全功能 Win32 贴图窗口（纯图像层先交付）
1. **文件解耦与 Win32 命中测试基底改造（关键前置修复）**：
   - **修复旧 `HitTest` 返回 `HTCAPTION` 的 Win32 阻塞**：实查 [PinnedImageWindow.cpp:246-266,293-297](../../src/screenshot/PinnedImageWindow.cpp#L246-L266)，当前客户区全部返回 `HTCAPTION`，且 `WM_GETMINMAXINFO` 写死最小 `80×60`、`WM_LBUTTONDBLCLK` 在非客户区实际上触发 `WM_NCLBUTTONDBLCLK`。`HTCAPTION` 会彻底屏蔽客户区 `WM_MOUSEMOVE`、`TrackMouseEvent(TME_LEAVE)`、`WM_SETCURSOR(IDC_IBEAM)` 以及原位 OCR/标注拖拽。
   - 重构方案：① **常规预览态维持四周 `8px` 边缘 `HTLEFT..HTBOTTOMRIGHT` 系统缩放，而将客户区内部命中从 `HTCAPTION` 改为 `HTCLIENT`**，改在 `WM_LBUTTONDOWN + 移动阈值` 内用自定义拖拽（或非绘制/非取字态触发拖动）；② 在 `WM_GETMINMAXINFO` 中根据 `collapsedToEdge` / `thumbnailMode` 动态放行至 `4px` 高与 `56×56`；③ 在 `collapsedToEdge` / `thumbnailMode` / `locked` 态关闭四周 `8px` 边缘命中（整窗返回 `HTCLIENT`），避免 5px 贴边条或锁定窗误触 `HTTOP/HTBOTTOM` 缩放；④ 在 `WM_SIZING` 增加等比锁与旋转 `90°/270°` 宽高交换适配；⑤ 补充外部窗口管理器（如 AltSnap 移动/拉伸透明度注入 `SetLayeredWindowAttributes` 或修改 `WS_EX_LAYERED`）时的 `EnsureUlwLayeredMode` / `ResetLayeredExStyle`、`WM_PAINT` GDI 防黑屏回退及 `WM_STYLECHANGED` / `WM_EXITSIZEMOVE` → `WM_APP_PIN_RECOVER_LAYERED` 自愈恢复。
   - **模块拆分**：拆为同层 `src/screenshot/` 下的 `PinnedImageState.h/.cpp`、`PinnedImageMenu.h/.cpp`、`PinnedImageWindow.h/.cpp`。
2. **核心交互能力清单**：
   - **缩放与透明度**：
     - 滚轮：按预设阶梯缩放（`10%–500%`）；`Ctrl + 滚轮` 按 `1%–5%` 精细缩放，**以鼠标指针所在位置为缩放锚点**换算新窗口左上角，支持快捷键/菜单“重置为 100%”。
     - 透明度：`Shift + 滚轮`（或快捷键 `Alt+↑/↓` / 菜单滑块）在 `10%–100%` 间调节，写入 `UpdateLayeredWindow` 的 `SourceConstantAlpha`。
   - **右键菜单、双击与 `Esc` 行为（已拍板）**：
     - 右键改为弹出全功能双语菜单：`复制图像` / `复制无标注原底图` / `另存为...` / `OCR 原位取字` / `标注编辑` / `显示边框与阴影` / `透明背景棋盘格` / `旋转与翻转 (左旋90° / 右旋90° / 水平翻转 / 垂直翻转 / 重置变换)` / `缩略图模式` / `贴边收起 (隐藏到顶部)` / `锁定窗口` / `鼠标点击穿透` / `关闭此贴图` / `关闭全部贴图`。
     - **保留既有 `Esc` 快捷键**：处于预览态且未处于 `locked`（或经退出编辑确认）时，按 `Esc` 仍关闭当前贴图（若处于编辑模式或原位 OCR 拖选态，第一下 `Esc` 先退出编辑/OCR 回到纯贴图浏览，再按关闭）。
     - **左键双击默认保留「关闭贴图」**（设置页可选切换为「进入标注编辑」或「重置 100%」）；中键可配置为「切换缩略图 / 切换标注编辑 / 关闭」。
   - **缩略图模式 & 顶部贴边收起 (`Hide to Top`)**：
     - **缩略图模式**：一键折叠为正方形圆角微缩卡片（`56×56 DIP`，居中裁切缩略），再点/快捷键恢复折叠前准确位置与缩放；
     - **顶部贴边收起**：停靠至所在显示器顶部工作区边界，仅露出 `5px` 细条指示条；鼠标移入平滑展开、移出延迟缩回（支持多屏与负坐标屏，用 `MonitorFromWindow` 判定所属屏）。
   - **锁定与鼠标点击穿透（含防卡死安全逃生）**：
     - **锁定态**：屏蔽拖拽移动与边缘 Resize，边框渲染为琥珀色提示并在菜单/快捷键拦截误关闭。
     - **鼠标点击穿透**：切换 `WS_EX_LAYERED | WS_EX_TRANSPARENT`，窗口不再吃鼠标消息。
     - **必配防卡死逃生路径**：① 托盘右键菜单增加「恢复所有穿透贴图交互」一键开关；② 在 `HotkeySettings` 新增可选全局热键「切换所有贴图点击穿透」；③ 任一贴图首次进入穿透态时给出一次性非阻塞轻提示告知如何恢复。
   - **剪贴板直接贴图与文件拖入替换（零新增编解码库）**：
     - 托盘/全局热键 `pinClipboard` 与 `WM_DROPFILES` 读取：
       - `CF_BITMAP` / `CF_DIBV5` / PNG 自定义格式（保留透明 Alpha）；
       - `CF_HDROP`（支持 `png/jpg/webp/bmp/avif`）：复用现有 [BitmapCodec.cpp:631-722](../../src/image/BitmapCodec.cpp#L631-L722)（`.webp` 静态链 `libwebp.lib`，`.avif` 早已内置 `LoadAvifViaTool` 调用仓库捆绑的 `avifdec.exe` + WIC 兜底，无需新增任何三方库）；**明确约定：`avifdec.exe` 为子进程外部解码且批量导入可能偏大，所有 `CF_HDROP` / 拖入文件解码一律放 `std::jthread` 后台线程执行并限制并发，避免卡死主 UI 线程**；
       - `CF_UNICODETEXT`：用 DirectWrite/GDI+ 自动换行按卡片样式渲染成高清贴图。

#### 2.2 Step 2B：非破坏性矢量标注延续（L3 渲染与编辑控制器抽离）
1. **抽离可复用 `AnnotationEditController`**：将耦合在 `OverlayWindowScreenshot.AnnotationEdit.cpp` / `AnnotationHitTest.cpp` / `AnnotationRender.cpp` 的控制点命中、新建/拖拽草稿、撤销事务收敛为脱离遮罩窗的控制器，底层仍以 `ScreenshotAnnotationModel` ([AnnotationModel.h](../../src/screenshot/annotation/AnnotationModel.h)) 为唯一 committed 权威，通过抽象坐标映射适配遮罩 1:1 与贴图缩放+旋转逆变换。
2. **截图 Pin 交接协议与外置附属工具条（`UpdateLayeredWindow` 约束）**：
   - `ScreenshotSettings::pinKeepEditableAnnotations`（默认 `true`）：点击 `Pin` 时 [ScreenshotSession.cpp:356](../../src/screenshot/ScreenshotSession.cpp#L356) 传递 `PinnedSessionPayload`（干净无标注底图 `HBITMAP` + 移动移交 `ScreenshotAnnotationModel` + `AnnotationHistory` + 样式快照）。
   - 未编辑时贴图缓存单张合图；进入编辑模式后，因 `PinnedImageWindow` 为 `UpdateLayeredWindow` 分层窗且自身可能只有 `120×80` 大小，编辑工具条**作为独立 Owned `WS_POPUP` 悬浮窗停靠贴图上/下方**（绝不画进贴图自身表面或使用原生 `EDIT` 子控件），文字标注沿用 `OverlayWindow.cpp:2376-2383` 的自绘 `WM_CHAR`/IME 光标输入路径。

---

### Phase 3：原位 OCR、唤醒表格/公式识别与二维码气泡（L2 + L3）

#### 3.1 原位透明 OCR 划词选字层 (`InPlaceOcrOverlay`)
- **设计原则**：纯 Win32/GDI+（或 Direct2D）在静态画布上叠加轻量坐标层，不引 WebView2；截图态与贴图态共用纯几何文本模型与交互（贴图态浮条为独立 Owned `WS_POPUP`）。
- **`CanonicalizeLocalRaster` 前置坐标对齐设计与精度边界**：
  - 实查 [LocalRaster.h:18-41](../../src/ocr/LocalRaster.h#L18-L41) 与 [ScreenshotSession.cpp:325-336](../../src/screenshot/ScreenshotSession.cpp#L325-L336)，当截图超过 `LocalRasterLimits` 时 `CanonicalizeLocalRaster` 会等比缩图后再送 OCR。作为原位选字的前提底座，须停止向 `CanonicalizeLocalRaster` 传 `nullptr`，保留 `LocalRasterInfo`（`sourceWidth/Height` 与 `canonicalWidth/Height`）并**逐引擎核实**输入/输出空间（例如 [OcrEngine_PPOCRv6_ONNX.cpp:76](../../src/ocr/engine/OcrEngine_PPOCRv6_ONNX.cpp#L76) 与 [OcrEngine_Local.cpp:60-71](../../src/ocr/engine/OcrEngine_Local.cpp#L60-L71) 输出均落在传入规范化 `hBitmap` 尺度，而云端文档通道若直接发原图或另有缩放限则按实际发图尺寸做比率换算），回写 `OcrOutput` 前统一映射回原始截图逻辑坐标。
  - **字/词热区精度声明**：`OcrEngine_Local` 同步保留 `Word` 级 `BoundingRect` 到 `OcrTextWordBox`；对 `PP-OCRv6` 等仅输出行框的引擎，按 CJK/ASCII 宽比切分字符边界在西文比例字体（如 `i/W` 混排）下存在固有限度横向漂移——必须显式允许“局部精度不足时自动整行高亮/选行复制”的容错体验，并在单测中覆盖边界校验。
- **核心交互**：支持鼠标跨行拖选反色高亮、双击选词、三击选行、`Ctrl+A` 全选、`Ctrl+C` 复制、切换保留换行/合并段落，以及“顺带划词翻译”——**严禁直接 `#include "TranslationResultWindow.h"` 新增跨特性家族边**，须扩展 [ScreenshotSession.cpp:157-163](../../src/screenshot/ScreenshotSession.cpp#L157-L163) 既有的 `translation::TranslationCoordinator` 通道（如新增 `StartWithText(owner, sourceRect, selectedText)`）投递；既有 `Shift+C` 静默复制、`OcrResultWindow` 与 `OcrDashboardWindow` 全保留。

#### 3.2 唤醒工具栏禁用项：`OcrTable` 与 `LatexRecognition`（跨层解耦设计）
- **严禁 L2 反向依赖 L3**：实查 [CMakeLists.txt:296-303,418-423](../../CMakeLists.txt#L296-L303)，`zencrop_ocr`（L2）不链 `zencrop_translate`（L3）。须在 L2 定义纯虚端口 `IVisionOcrPort`，由 L5 `main.cpp` 在组合根可选注入 L3 多模态适配器（保持 `moduleInversionEdges == 0` 且不增 L3 家族互依边）。
- **`OcrTable` 三级路由**：① 优先 L2 `PaddleOCR_Doc` / `PaddleOCR_Cloud`（复用 [OcrTableUtils.h](../../src/ocr/OcrTableUtils.h) `ConvertOTSLToMarkdown` / `ConvertOTSLToHTML`）；② 其次 L5 注入的 L3 视觉模型端口；③ 无视觉大模型时按 L2 词框 X/Y 坐标行列聚类输出 TSV/Markdown 表格兜底，同时写 `CF_UNICODETEXT` 与 `CF_HTML`（或导入 `OcrDashboardWindow`）。
- **`LatexRecognition`**：优先走 `PaddleOCR_Doc` / `Cloud` 或 L5 注入端口，未配置时弹窗清晰引导去设置页开启（告别 silent `MessageBeep`）；输出利用 `OcrMarkdownPreviewHost` 内置 KaTeX 资产渲染验真，一键复制 `$...$` / `$$...$$` / 纯 TeX。

#### 3.3 后台零感二维码识别（补充代际取消语义）
- **零新增库**：利用既有 `third_party/opencv`（`opencv_world500.lib` + `opencv2/objdetect.hpp`），在 [CMakeLists.txt:603](../../CMakeLists.txt#L603) 增补 `objdetect` 组件（保留缺失降级守卫）。
- **防抖、取消与安全交互**：选区静止 `150ms` 后携带当前 **`sessionId + selectionGeneration` 与 `std::stop_token`** 在工作线程调用 `cv::QRCodeDetector`；一旦用户在结果返回前拖改选框、重刷截图或关闭会话，立即触发 `request_stop()` 并在 UI 投递口按代际号丢弃陈旧气泡；未检出零打扰，检出后点击悬浮标签展开内容预览与显式确认跳转（仅限 `http://` / `https://`）。

---

### Phase 4：真·智能打码（Auto-Redact）、工具扩充与可选参考线（L2 + L3）

1. **让 `ToolAutoMosaic` 名副其实**：在 L2 `AutoRedactDetector` 结合 Phase 3.1 还原后的 OCR 行/词框执行离线 `<regex>` 隐私匹配（手机/邮箱/身份证/银行卡/IP/常见 Token 前缀）+ OpenCV `imgproc` 轻量连通域识别头像/弹窗气泡；**若比例字体导致正则子串水平子框宽度估计存在偏移，默认横向微扩安全余量或提供“一键转整行马赛克”回退切换**；所有选中框以标准 `AnnotationRole::AutoMosaicRect` 写入 `AnnotationDocument` 并纳入 `Undo/Redo`，不破坏原图。
2. **标注工具高性价比扩充**：遵循 `ScreenshotAnnotationRendererRegistry` 单一自由函数注册表，补充 **像素距离/角度测量标注**、**对话气泡 (`SpeechBubble`)**、以及 **`syncToolColors` & `CycleToolOptions`**。
3. **可选新增选区辅助线与自适应反色**（修正原误述）：澄清当前 [Surface.cpp](../../src/screenshot/overlay/OverlayWindowScreenshot.Surface.cpp) **并不存在十字准星或居中参考线**；将“可选全屏十字线 / 选框三等分居中辅助线 + 背景像素稀疏采样自动反色绘制”归入本阶段作为全新可控选项落地。

---

### Phase 5（独立高风险专项）：HDR WGC 跨屏采集与 D3D11 Tonemap（L1 + L3）

> **独立拆分理由**：涉及 L1 CMake 底层链接改动、Windows Runtime 异步帧池与多显混拼，独立立项评估不阻碍 Phase 1–4 按期交付。

1. **前置工程依赖改造（L1 不可跳过）**：
   - 实查 [CMakeLists.txt:191-228,525,543,575](../../CMakeLists.txt#L191-L228)，`windowsapp`、`/await` 与 `WINRT_LEAN_AND_MEAN` 目前**仅配置在 L5 `ZenCrop` exe** 上，`zencrop_platform`（L1）未链接 `d3d11`、`dxgi`、`windowsapp` 且未开 `/await`。
   - 必须显式在 `zencrop_platform`（或新建并登记的 `src/capture/` 静态库）配置私有用 `/await` 与 D3D11/DXGI/WindowsApp 链接（WinRT/COM 头严格封闭在 `.cpp` Pimpl 内不污染 L1 对外头文件），并验证 `smoke_zencrop_platform`（若新建 `src/capture/` 库则对应新的 `smoke_zencrop_capture` 目标）独立空链接 PASS。
2. **Active HDR 精准探测 + 跨屏 HDR/SDR 拼接规格**：
   - 使用 `QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, ...)` + `DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2`（回退 `_INFO`）识别每个活跃显示器是否为真正 `DISPLAYCONFIG_ADVANCED_COLOR_MODE_HDR`（排除 Win11 SDR 自动色彩管理 WCG 误切）；全 SDR 环境直接走既有零开销 `BitBlt`。
   - **跨 HDR+SDR（含混合显卡 / 混合 DPI 与负坐标）分屏采集拼图管线**：因 WGC 仅支持单 `HMONITOR` 创建 capture item，目标选区或虚拟屏包含 HDR 显示器时，按**相交显示器列表**逐屏并行启动捕获：① Active HDR 屏经 `IGraphicsCaptureItemInterop::CreateForMonitor` + `Direct3D11CaptureFramePool` 抓单帧（按相交适配器绑定设备，含 `150ms` 超时保护与失败回退 GDI 降级）并通过 **CPU 64KB 预编译 LUT Tonemap** 转 8-bit sRGB（免额外 HLSL/Compute Shader 编译并支持单步测试验证）；② SDR 屏继续直接抓 `BitBlt`（或同屏尺寸对齐）；③ 依据各屏虚拟桌面逻辑/物理坐标原点与缩放比映射裁剪并拼合成完整 `HBITMAP`；④ 通过 **会话级 `HdrDeviceSessionCache`** 在单次截图叠加层会话内复用按 `HMONITOR` 索引的 D3D11 设备 / `IDirect3DDevice` / `GraphicsCaptureItem`（消除按住刷新连帧重建开销，关闭叠加层时立即释放）。

---

## 3. L0–L5 分层与文件落点规划

| 层级 | 模块 / 目录 | 主要变更内容 | 架构守卫注意力 |
|---|---|---|---|
| **L0 Core** | `src/core/Settings.h/.cpp` | 在 `ScreenshotSettings` / `HotkeySettings` 按 **`SectionTable` 表驱动** 增补字段（`doubleClickAction` 默认 `1`、`captureDelayMs`、`excludePinsDuringCapture`、`pinKeepEditableAnnotations`、选区直截与恢复穿透热键等）；严格走 `CommitSettingsPatch`。 | 控制 `Settings.h` 不加不必要 `#include`；严禁让新增纯逻辑文件触及 39/39 的 `WideFormatNumbers.h`。 |
| **L1 Platform** | `src/window/`（P5 可含登记之 `src/capture/`） | Phase 1：`SetWindowExcludeFromCapture`（仅临时 UI）；Phase 5 专项：`DisplayHdrCaptureBackend`（独立补齐 L1 `d3d11/dxgi/windowsapp` 与 `/await`、会话级 `HdrDeviceSessionCache`、多屏分采与 CPU 64KB LUT Tonemap 拼接）。 | 不从 L1 引入 `zencrop_ocr`/`zencrop_shot`；Phase 5 必须验证 `smoke_zencrop_platform`（新建 `src/capture/` 时验证对应 `smoke_zencrop_capture`）；WinRT 仅放 `.cpp` 内。 |
| **L2 OCR** | `src/ocr/` | ① `OcrOutput` 扩展 `OcrWordBox` 并根据 `LocalRasterInfo` 逐引擎校验逆缩放回原图尺度；② `QrCodeDetector`（OpenCV `objdetect`）；③ `IVisionOcrPort` + `ScreenshotTableLatexService`（含坐标行列聚类表格兜底）；④ `AutoRedactDetector`。 | 保持 `ZENCROP_ENABLE_OPENCV_DBPOST` / 无 OpenCV 降级；严禁直接 include L3 `translation/`；遵循工作线程安全回调。 |
| **L3 Feature** | `src/screenshot/` | ① `ScreenshotKeyboardShortcuts.h` 扩充 `constexpr` 纯按键策略（`Ctrl+Z/Y/Shift+Z` / `R`），`OverlayWindow.cpp` 接键盘、调框、直截与会话隐藏自有贴图闭环；② 抽离 `AnnotationEditController` + `InPlaceOcrOverlay` + 启用 `OcrTable`/`LatexRecognition`/智能打码（含 QR `stop_token + generation` 取消）；③ 重构 `PinnedImageWindow`（`HTCLIENT` + 动态 `WM_GETMINMAXINFO` + Owned 浮窗 + 后台解码 AVIF/WebP + 保留 `Esc`/默认双击关闭）。 | **红线盯防**：严禁任何新 `.cpp` 引入 `WideFormatNumbers.h`（39/39），管控 `GdiHandles.h`（34/39）/ `WideCompareOps.h`（36/39）扇入；新增 `.cpp/.h` 显式列出于 `CMakeLists.txt` 的 `zencrop_shot`；大缓冲退出显式 `shrink_to_fit()`。 |
| **L4 UI** | `src/ocr/ui/SettingsPages.cpp` | 在既有 Screenshot 页面增加双击/延时/截图时隐藏贴图、贴图双击动作与保留标注、自动打码与可选辅助线选项，同步 EN/ZH；新增「恢复全部穿透贴图」与「贴入剪贴板」托盘项挂载于 `src/main.cpp`（L5）。 | 禁止 `PROPSHEETPAGEW`/`PSN_APPLY`；设置页写入经 L0 `CommitSettingsPatch`；通过 `scripts/check_i18n_literals.ps1`。 |

---

## 4. `/grill-me` 与互审已决口径清单（零未决悬案）

经本轮对比源码排查、`/grill-me` Q1–Q5 以及外部审查交互收敛，全部关键策略均已拍板定稿：
1. **Plan 1 与 Plan 2 联动**：Plan 1 精简缩扩行至 `<= 10–11` 行、改为精确反映行为的“对称扩缩/等比缩放”、用**纯前景 PARGB Sprite 缓存**根治鬼影、补充 `Esc` 清空避让与活跃 `Toast` 避让。
2. **截图排除贴图与按住刷新**：`WDA_EXCLUDEFROMCAPTURE` 仅用于短时进度/Toast；开启“截图时排除已有贴图”后，会话入口集中隐藏贴图 + 1 次 `DwmFlush()` 并保持隐藏至遮罩结束恢复，首帧与按住刷新帧语义 100% 一致、无闪烁且不污染外部会议共享。
3. **`doubleClickAction` 默认值**：选区默认双击保持 `1 (ConfirmCopy)`；贴图右键改菜单后，**贴图左键双击默认保持「关闭贴图」且保留 `Esc` 关闭**，设置页开放改绑。
4. **`OcrTable` / `LatexRecognition` 跨层**：L2 `PaddleOCR_Doc`/`Cloud` 优先 + L2 抽象视觉端口由 L5 注入 L3 + 词框行列聚类 TSV/Markdown 兜底。
5. **Phase 5 HDR WGC 拆分**：彻底从 Phase 1 拆出，独立承担 L1 WinRT/D3D11 链接改造、跨 HDR+SDR 混屏拼接与超时代价。
6. **AVIF / 内存治理**：贴图导入 `.avif` 复用仓库已有 `BitmapCodec` (`avifdec.exe` + WIC)，强制在 `std::jthread` 后台异步解码；放弃 `HeapOptimizeResources` / `EmptyWorkingSet`，改用会话结束显式释放大缓冲。
7. **实施时仅余 2 项低风险用户偏好多选开关**：直截全局热键初始留空由设置页按需录制；后台二维码探测默认开启防抖 150ms（无码零打扰）。

---

## 5. 验证与签收标准

### 5.1 离线自动化与架构门禁（每 Phase 必过）
扩展 `tests/CMakeLists.txt` 中既有对应静态库测试目标（**严禁新建无关可执行文件或直接列举 `src/**/*.cpp`**）：
- **架构与规范门**：`scripts/check_architecture.ps1` 全部 16 条规则 PASS（严格确认 `hubHeaderDirectIncluders <= 39`、`moduleInversionEdges == 0`、`inlFileCount == 0`）、所有 `smoke_<lib>` 链接通过、`scripts/check_i18n_literals.ps1` 零新增违规。
- **Phase 1 单测**：[ScreenshotKeyboardShortcuts.h](../../src/screenshot/ScreenshotKeyboardShortcuts.h) 新增 `Ctrl+Z/Y/Shift+Z` / `R` 修饰键纯 `constexpr` 契约用例、最近选区跨虚拟屏夹取边界、数值调框宽高比校验、`Settings` 新增字段 `SectionTable` 往返读写测试。
- **Phase 2 单测**：`PinnedImageState` 缩放锚点数学（`10%–500%`）、透明度边界、旋转/翻转变换矩阵与视口逆映射、缩略图/贴边坐标收敛、锁定状态与 `WM_GETMINMAXINFO`/`HTCLIENT` 门控校验、`AnnotationEditController` + `PinnedSessionPayload` 所有权交接与 Undo/Redo 回归、`.avif`/`.webp` 后台解码失败/超时容错用例。
- **Phase 3–4 单测**：`CanonicalizeLocalRaster` 降采样条件下各引擎 `LocalRasterInfo` 逆缩放还原精度测试（4K/长图场景不漂移）、比例字体降级行选容错、几何表格行列聚类 TSV/Markdown 测试、常见敏感正则（手机/邮箱/身份证/Token）边界与安全行回退、二维码检测与陈旧 `generation/stop_token` 取消测试、测量/气泡渲染器契约与 `ScreenshotAnnotationRendererRegistry` 完备性测试。
- **Phase 5（独立专项）单测**：HDR `DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2` 模拟判定（Active HDR vs Win11 WCG SDR）、跨 HDR+SDR 混拼坐标/DPI 对齐数学与 `FramePool` 超时降级 GDI 回退验证 + `smoke_zencrop_platform`（若新建 `src/capture/` 库则对应 `smoke_zencrop_capture`）独立可链接验收。

### 5.2 实机手工验收矩阵（自动化通过 ≠ 签收）
- [ ] **Phase 1 会话与快捷键闭环**：`Ctrl+Z/Y`、`R` 重复选区、双击尺寸标签调框、`doubleClickAction` 切换均生效；开启“排除贴图”后截图首帧与按住刷新帧（`ScreenshotRefreshTimerId`）均不含贴图、贴图全程不闪烁且结束恢复、OBS/腾讯会议共享正常显示桌面贴图；Overlay 退出大缓冲及时回收无 GDI 句柄泄漏。
- [ ] **Phase 2 贴图完整闭环**：`HTCLIENT` 拖拽与 5px 顶部贴边条悬停展开/收回正常（不触发 8px 边缘误 resize 或被 `80×60` 强行拉回）；滚轮缩放围绕指针无漂移、`Ctrl+滚轮` 微调、`Shift+滚轮` 透明度；AltSnap `Alt+右键` 拉伸放大（含 `MoveTrans` 开启场景）与释放恢复后全程无黑屏；穿透态下点托盘「恢复所有穿透贴图」有效找回；左键双击按默认关闭、`Esc` 关闭、切换标注模式均正常；截图带文字/箭头 Pin 后在贴图外置悬浮条内二次修改文本/移动/删除并导出无锯齿；剪贴板贴 `.avif`/`.webp` 大图界面不卡死。
- [ ] **Phase 3–4 原位 OCR & 表格公式二维码 & 智能打码**：中英混排大图与 4K 图原位拖选局部不偏移、合并段落、直达划词翻译；`OcrTable` 粘贴 Excel；公式 KaTeX 渲染；QR 选区变化后无陈旧气泡错弹；含手机号/邮箱/头像长图一键隐私高亮与单独撤销。
- [ ] **Phase 5（独立专项）HDR 与多屏混拼**：1 台 Active HDR + 1 台 SDR 异构缩放（如 150% + 100%，含负坐标主/副屏），以及**双 HDR 显示器（`HDR + HDR` 并行采集与 1→2 屏连接变化跨线程套间复用）**环境下，跨屏截图与导出色彩/坐标 1:1 吻合无灰暗泛白、按住刷新会话复用稳定无泄漏。
