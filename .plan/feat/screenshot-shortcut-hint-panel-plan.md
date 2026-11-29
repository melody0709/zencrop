# 截图叠加层左下角快捷键提示面板（对齐 Snow Shot）

- 状态：**已于 v3.5.0 落地实施（Decision 4 已演进为四角自动让位 `BottomLeft → TopLeft → BottomRight → TopRight` + 12px 迟滞 + 刷新期隐藏放大镜；§5.2 实机手工矩阵仍待签收）**
- 日期：2026-11-28
- 参考项目：`D:\GITHUB_melody0709\snow-shot`（GPL-3.0-or-later，只参考行为与结构，不复制代码）
- 范围：
  - 新增 `src/screenshot/ScreenshotShortcutHints.h/.cpp`（L3 纯模型，可 hermetic 测试）
  - `src/screenshot/overlay/OverlayWindowScreenshot.Surface.cpp`（调用点 / 绘制顺序）
  - `src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp`（Host 渲染方法，复用字体缓存与面板辅助函数）
  - `src/screenshot/OverlayWindow.h`、`src/screenshot/OverlayWindow.cpp`（声明 + 增量重绘补偿）
  - `CMakeLists.txt`、`tests/test_screenshot_editor_state_contract.cpp`
- 目标：截图叠加层（`ScreenshotSession` 的 `OverlayWindow`）在**光标/选框所在显示器的左下角**常驻一块上下文相关的快捷键提示面板；内容随阶段（悬停 / 拖拽创建 / 调整选框 / 绘图工具）变化；被选框、工具栏或鼠标指针遮挡时隐藏；不进入导出结果。

## 0. 实施摘要（先读这一节）

| 项 | 结论 |
|---|---|
| 位置 | 锚定「当前活动显示器」已夹取到 `m_bitmapWidth/Height` 后的 `rcWork` 左下角，边距 16 逻辑像素；Hover 启动第 0 帧即用 `GetCursorPos` 初始化光标坐标，避免副屏误锚定到主屏 `(0,0)` |
| 阶段 | Hover / DragCreate / Adjust（无绘图工具） / AdjustTool（绘图工具）；文本编辑中隐藏；折线绘制中切换为折线完成/取消提示 |
| 现有提示 | **截图模式的** Adjust **当前完全没有提示**；Hover 只有一条贴在悬停窗口右上角的单行提示（`DrawHintText`；非截图裁剪路径的 Adjust 另有旧单行提示） |
| 本方案 | 用面板替换截图模式的单行提示；非截图裁剪叠加层（OCR / Reparent 等）的 `DrawHintText` **保持不变** |
| 行内容 | 纯数据模型按阶段生成；每行 = 标签 + 右对齐 1..N 个按键胶囊（不加冒号）；不具备实际作用的行不显示（如取色器未启用/被 `M` 隐藏、浏览器降级下无滚轮层级等）；按 `keepAspectRatio` 准确切换"对称扩缩 / 等比缩放"，合并缩扩行并预留动态双击/撤销字段，控制当前总高 `<= 10` 行 |
| 遮挡规则 | 含外扩阴影的面板脏区与选框相交、与任意工具栏/菜单/弹层/Tooltip/活跃 Toast 相交、或鼠标指针位于面板内 → 隐藏（隐藏前仍缓存候选矩形供鼠标离开时恢复；退出 Adjust 回到 Hover 时立即清空工具栏避让集，非 Adjust 阶段传空工具栏集合避免幽灵矩形残留） |
| 渲染方式 | 将透明圆角填充（`0xF218181B`，不覆写背景 alpha）、1px 胶囊描边、纯灰阶抗锯齿文字（主选 GDI+ `DrawString` + `TextRenderingHintAntiAliasGridFit`；禁止使用带 `CLEARTYPE_QUALITY` 的 `m_toolbarFontCache` 提取灰阶 alpha，也禁止调用 `ForceOpaquePixelsLocal`）与 8px 外延阴影预先光栅化为**纯前景预乘 ARGB Sprite**（`PixelFormat32bppPARGB` 语义，**绝不预混底层冻结帧像素**），重绘时按 `SourceOver` 贴回当前 `m_pixels`，彻底避免动画帧重复模糊或"按住刷新"后残留上一帧鬼影 |
| 设置项 | 本期不新增设置控件；但 `ScreenshotHintContext` 预留 `doubleClickAction` / `keepAspectRatio` / `undoRedoShortcutEnabled` 扩展槽（默认保持现有双击复制行为），供核心体验升级方案直接复用，零返工 |
| 绘制与避让顺序 | 普通阶段在拖拽框之后、Toast 之前画；Adjust 中先执行 `DrawScreenshotToolbar()`，借助既有 `m_screenshotToolbarButtons` + `toolbarLocal`/`configPanel` 与 `More`/颜色选择器/Tooltip 仅 3 处外框矩形，再并入活跃 `Toast` 矩形组成 `avoidRects`，最后由 `DrawScreenshotShortcutHintPanel()` 校验避让并贴回（含阴影零重叠，无单帧滞后） |
| 增量重绘 | `UpdateOverlayPartial()` 进入遮罩恢复循环**之前**先与含阴影的 `m_screenshotHintDirtyRect` 取并集，统一重置底图再从**纯前景 Sprite 缓存** `SourceOver` 贴回（含相交时的 `DrawToast()` 补画），避免阴影残缺、逐帧变黑或每帧 16ms 重复模糊开销；`fallbackChanged` 时走全量刷新 |
| 测试 | 扩展现有 `test_screenshot_editor_state_contract`（已链接 `zencrop_shot`，覆盖中英双语），不新建测试可执行文件 |

## 1. 参考项目 Snow Shot 的实现（证据）

### 1.1 数据模型：提示是"上下文的函数"，不是 UI 内部状态

`snow_shot/include/snow_shot/presentation/screenshotshortcuthints.h`

- `ScreenshotShortcutHintMode { Hidden, SmartSelection, Selection, Tool, Scrolling }`（`:22-28`）
- `ScreenshotShortcutHintRow { label, shortcut, input, shortcutChips }`（`:35-40`）；`shortcutChips` 允许一行拆成多个胶囊（例如"上一张/下一张历史"拆成两个键）
- `ScreenshotShortcutHintContext` 汇总：当前工具、采集模式、快捷项禁用表、用户自定义绑定、智能选择开关、多区域编辑、区域操作/构造中（`:76-87`）
- 行矩阵由纯函数 `screenshotShortcutHintRowsForMode()` 生成（`:236-327`），工具矩阵在 `:360-544`：
  - 选区阶段与工具无关，按采集模式决定；
  - 绘图工具阶段按工具给出"保持比例 / 固定角度旋转 / 中心缩放 / 自动对齐 / 删除所选"等行；
  - OCR / 翻译 / 表格 / 二维码等没有快捷键的工具返回空行（`:529-541`）；
  - 用户禁用某项绑定时，对应行直接消失（`appendScreenshotConfiguredShortcutHintRow` 里 `if (!row.shortcut.isEmpty())`，`:212-221`）。
- 遮挡判定是纯函数 `screenshotShortcutHintAreaIsObscured(hintArea, selectionArea, cursor)`（`:89-98`）：**与选框矩形相交**或**指针在面板内**即视为被遮挡。

### 1.2 渲染：固定左下角 + 半透明圆角面板 + 按键胶囊

`snow_shot/src/presentation/overlay/screenshotoverlayuihost.cpp`

- `ScreenshotShortcutHintsWidget`：`WA_TranslucentBackground` + `WA_TransparentForMouseEvents` + `Qt::NoFocus`（`:61-79`），即点击穿透的纯展示层。
- 度量常量（`:41-55`）：
  - 边距 16、内边距 16、圆角 6
  - 字号 14px、行高 22、行间距 16
  - 胶囊水平内边距 16、垂直 2、圆角 6、间距 8
  - 胶囊内图标 14px + 图标文字间距 8
- 颜色（`:143-204`）：面板 `rgba(0,0,0,163)`；标签白色 72% 不透明；胶囊 1px 白色描边、白色文字。
- 胶囊内按 `row.input` 画"键盘"或"滚轮"小图标（`:169-174`），这是它区分鼠标动作与键盘动作的方式。
- 面板尺寸由 `updateSize()` 按文本测量得到（`:249-265`）。
- 位置：`updateShortcutHints()` 里 `hints->move(kShortcutHintsMargin, overlay->height() - hints->height() - kShortcutHintsMargin)`（`:689-691`），即**所属 overlay 的左下角**。
- 可见性：`refreshVisibility()` 每次鼠标移动重算，只在状态翻转时 `setVisible`（`:113-125`）；此外通过 `QCoreApplication` 的全局事件过滤器捕获鼠标移动（`:71-74`、`:128-134`），因为面板本身点击穿透、收不到自己的 hover。

### 1.3 上下文装配与刷新时机

`snow_shot/src/presentation/services/screenshotpresentationservices.cpp`

- 每次准备帧时从交互/选区/设置装配 `ScreenshotShortcutHintContext`（`:430-437`）。
- 只在 `semanticChanged || geometryChanged || hintOwner` 变化时重建面板（`:767-780`）；否则只更新指针（`:781-783`）。
- `hintOwner = selectionOwner ? selectionOwner : cursorOwner`（`:770-774`）：**多显示器下只由一块 overlay 显示提示**，不会每块屏都画一份。
- 旧注释明确写出"提示属于当前画布工作流，而不是 overlay 控件本身"，因此上下文用值类型、可脱离 UI 测试（`screenshotshortcuthints.h:73-87`）。

### 1.4 配置项

- 只暴露"提示不透明度"：`interface.screenshot.shortcut-hint-opacity`，默认 100%（`settingscatalog.cpp:691-700`；`screenshotcontroller.cpp:917-918` 把 0-100 转成 0.0-1.0）。
- **没有**"显示/隐藏提示"开关；提示是常驻的，靠遮挡规则自动避让。

### 1.5 测试

`snow_shot/tests/screenshot_shortcut_hints_tests.cpp` 是完整的行为规格，值得借鉴的点：

- 工具矩阵逐行断言（`:75-199`）；
- 用户自定义绑定、禁用绑定、`Enter` 别名归一（`:64-73`、`:201-265`、`:347-364`）；
- 未配置项回退到 schema 默认（`:366-410`）；
- 滚动截图的鼠标滚轮行（`:412-426`）；
- 区域操作/构造期间屏蔽被输入层拦截的快捷键（`:525-557`）；
- 遮挡规则（`:626-636`）；
- 末尾特别断言"没有快捷键的工具不留下陈旧提示"（`:190-198`）。

### 1.6 可提取项评估

| 候选 | 是否采纳 | 理由 |
|---|---|---|
| **左下角常驻上下文提示面板** | **采纳（本方案）** | 正是用户要求；Snow Shot 已有成熟行为 |
| **提示行由纯上下文模型生成 + 独立测试** | **采纳** | 我们当前的提示文案写死在 `DrawHintText()` 里，无法测试、容易与真实键位漂移 |
| **行随"实际可用性"显隐** | **采纳** | 例如关闭取色器后不再显示 C / M / Ctrl+Shift+C，避免教用户按无效键 |
| **多显示器只画一份、锚定活动屏** | **采纳（适配）** | 我们只有一块覆盖虚拟桌面的 overlay，改为"锚定活动显示器的 rcWork 左下角" |
| **指针移入/选框重叠即隐藏** | **采纳** | 点击穿透语义一致；同时避免面板压住待截取内容 |
| 一行拆多个按键胶囊 | **采纳** | `Shift + 方向键` / `Ctrl + Shift + C` 需要拆成多个胶囊才可读 |
| 胶囊内键盘/滚轮图标 | 不采纳（本期） | 需要新增图标资产与来源/许可证记录；先用文字胶囊 |
| 提示不透明度设置 | 暂缓 | 需要新增设置字段、读取/写入字段表与设置页项；用户本次未要求 |
| 自定义叠加层快捷键 + 提示跟随绑定 | 不适用 | 我们只有全局热键可配置，叠加层内快捷键是固定策略 |
| 顶部"区域类型"提示（Window/Area） | 暂缓 | 独立功能，不属于本次"左下角提示" |
| 对齐参考线 / 多区域截图 / 快速色板 | 不采纳 | 属于大功能，与本次目标无关 |
| 滚动截图提示（垂直/水平滚轮） | 暂缓 | 我们有自己的 LongShot 工具条；后续可复用同一面板模型 |

## 2. 我们当前的状态（证据）

### 2.1 现状

- 截图模式由 `OverlayWindow` 的截图构造函数进入（`src/screenshot/OverlayWindowScreenshot.cpp:21`），`m_editorState.isScreenshotMode = true`（`:27`）。
- 截图叠加层的整帧合成在 `OverlayWindowScreenshot.Surface.cpp::UpdateScreenshotOverlay()`：
  - **Adjust 分支**（`:417-480`）：画裁剪预览、标注、圆角边框、八个控制点、尺寸标签，最后 `DrawScreenshotToolbar()`；**截图模式的 Adjust 没有任何快捷键提示**（`DrawHintText()` 的 Adjust 分支 `:1021-1022` 只在非截图模式下被调用）。
  - **非 Adjust 分支**（`:481-551`）：先 `DrawHintText()`（`:482`），再画智能矩形/悬停窗口，再画拖拽框；DragCreate 时会把拖拽框内部清成冻结帧内容（`:536-550`）。
  - 末尾画 Toast（`:553-557`），最后 `CommitOverlay()`（`:559`）。
- `DrawHintText()`（`src/screenshot/OverlayWindow.cpp:1014-1120`）：
  - 在 `Hover`（存在智能矩形或悬停窗口）与（非截图模式的）`Adjust` 两个状态给文案；
  - 文案来自 `Strings.cpp:135-138`，是整句拼接（`点击选择窗口 · 拖拽选择区域 · ESC 取消`、`双击或按 Enter 确认 · ESC 取消 · 方向键微调 · 滚轮缩放` 等）；
  - 位置：Hover 贴悬停窗口右上角（`:1052-1062`），Adjust 贴选框左侧下方（`:1063-1093`）；
  - 字体 `NONANTIALIASED_QUALITY`（`:1027-1029`），画完后再把面板区域二值化成"白字 / 0xCC 黑底"（`:1109-1120`），所以文字是硬边锯齿。
- 截图 Adjust 的真实键位（`OverlayWindow.cpp:2382-2670`）：
  - `Enter` / 双击：复制并关闭（`:2598-2603`、`:2314-2333`）
  - `Esc`：逐级退出（结束绘制 → 关面板 → 退出工具 → 退出 Adjust）
  - 方向键移动、`Shift+方向键` 单边内缩 1px、`Ctrl+方向键` 单边外扩 1px（`:2604-2636`）
  - 滚轮：四边对称按 `±2px/格` 扩缩（`:869-905`、`:2647-2654`；仅当开启 `keepAspectRatio` 设置时于 `:896-902` 叠加居中比例修正）
  - `Ctrl+C` 复制图片、`Shift+C` OCR 复制（`:2539-2549`、`:2589-2592`）
  - `C` 复制颜色、`M` 取色器开关、`Ctrl+Shift+C` 切换颜色格式（均要求取色器已启用，`:2516-2587`）
  - `Delete` 删除选中标注（`:2593-2597`）
- 悬停阶段可用键位（`OverlayWindow.cpp:2655-2669`）：智能矩形 + 悬停窗口同时存在时，滚轮切换元素层级（父/子）。
- 工具条度量与绘制上下文：`OverlayWindowScreenshot.ToolbarRender.cpp`
  - `ScreenshotToolbarDrawContext`（`:86-160`）提供 `Scale`、`GetFont`、`MeasureText`、`DrawLabel`
  - 面板辅助：`ScreenshotDrawBlurredRoundedShadowLocal`、`FillRoundedRectPixelsLocal`、`StrokeRectPixelsLocal`、`ForceOpaquePixelsLocal`
  - 设计令牌（`:2241-2254`）：`#18181B` 面板、`#FCFCFC` 前景、`#A1A1AA` 弱化文字、`#52525B` 描边
  - 工具条锚定用的显示器工作区换算（`:2309-2346`），可复用同一套 `MonitorFromRect + rcWork -> 本地坐标` 逻辑
- 字体缓存：`ScreenshotFontCache`（`src/screenshot/ScreenshotFontCache.h:49-60`）按设备像素高度 + 字重缓存，`OverlayWindow` 已持有 `m_toolbarFontCache`（`OverlayWindow.h:114`）。
- 每显示器 DPI：`GetScreenPointDpiLocal(POINT)` / `GetScreenRectCenterDpiLocal(RECT)`（`src/screenshot/ScreenshotAnnotationGeometry.h:23-24`）。

### 2.2 由现状导出的问题

1. **截图模式的 Adjust 阶段没有任何提示**：用户看不到 Enter/Esc/方向键/Shift/Ctrl/滚轮等实际可用操作。
2. **Hover 提示位置反直觉**：贴在悬停窗口右上角，窗口最大化时跑到屏幕右上角，且随窗口跳动。
3. **提示文案与真实键位脱节**：例如只写"方向键微调"，没有说明 `Shift` 缩放、`Ctrl` 外扩；也没有 `Ctrl+C / Shift+C / M / C`。
4. **不可测试**：文案与布局都埋在 Host 绘制函数里。
5. **不可扩展**：后续想加"滚动截图提示""OCR 裁剪提示"只能继续堆 `if`。

## 3. 设计

### 3.1 决策记录

#### 决策 1：锚定活动显示器的 `rcWork` 左下角（不是虚拟桌面左下角）

我们只有**一块**覆盖虚拟桌面的 layered overlay（`OverlayWindowScreenshot.cpp` 用 `GetVirtualScreenRect()` 建窗），不像 Snow Shot 每屏一块 overlay。若直接取 overlay 左下角，在多屏且副屏在左侧/上方时会跑到用户不看的屏幕上。因此：

- Hover：取**鼠标所在显示器**；
- DragCreate：取**拖拽矩形中心所在显示器**（矩形为空时退回鼠标）；
- Adjust：取**选框中心所在显示器**（与工具条 `MonitorFromRect` 的选择一致，避免编辑时面板随鼠标跨屏跳）；
- 用 `MONITORINFO.rcWork` 而不是 `rcMonitor`，避免压在任务栏上（Snow Shot 用 overlay 全高，底部边距会落在任务栏区域）。

#### 决策 2：烘焙进既有位图，不新建子窗口，并用“纯前景 PARGB Sprite + SourceOver”保证透明、抗锯齿与动画零开销

Snow Shot 用独立 Qt 子控件，天然位于画布之上且点击穿透。我们的 overlay 是单张 layered 位图（`m_pixels` + `UpdateLayeredWindow`，`OverlayWindow.cpp:223-258`），新建子 HWND 会带来生命周期、z 序、命中测试与 DWM 合成的新问题。改为：

- **独立预栅格化纯前景 Sprite（严禁预混底层 `m_pixels`）**：在透明零初始化缓冲区按 `PixelFormat32bppPARGB` 预乘语义绘制 8px 柔和外阴影、圆角半透明面板底（`0xF218181B`）、1px 圆角胶囊描边以及纯灰阶抗锯齿文字，生成可复用的前景 Sprite 缓存（仅按 `ScreenshotHintContext + DPI + 语言` 缓存，与冻结帧内容无关）；
- **严禁调用 `ForceOpaquePixelsLocal` 覆盖面板或其内文字矩形**：不仅会破坏圆角外侧半透明阴影，也会把面板内部 `alpha=242` 的区域强行拉成 `255`，制造出肉眼可见的 3% 矩形块 alpha 接缝。改用纯灰阶抗锯齿文本直接按真实 alpha 混合进透明面板底，再在绘制阶段把整张前景 Sprite 以 `SourceOver` 贴回当前 `m_pixels`；
- **增量重绘零鬼影零重复模糊**：任何覆盖面板脏区（含 8px 外延阴影）的增量重绘路径（如 `UpdateOverlayPartial()`），只需先把脏区底图重置，再把缓存的纯前景 Sprite 直接 `SourceOver` 贴回（见 3.6）。

#### 决策 3：Adjust 中先绘制并收集工具栏避让集合，再绘制提示面板

Snow Shot 的提示控件在画布之上、工具条是独立窗口，z 序由系统决定。我们只有一个位图，且 `DrawScreenshotToolbar()` 除了主工具条外，还会绘制第二行工具配置条（`configPanel`）、侧边 4 按钮与 360px 浮层、`More` 菜单、颜色选择器（380×584）以及鼠标悬停 Tooltip。

- Adjust：`... 标注 → 边框/控制点/尺寸标签 → DrawScreenshotToolbar()（同时收集所有实际绘制面板/弹层/Tooltip 矩形到 m_screenshotToolbarAvoidRectsLocal） → DrawScreenshotShortcutHintPanel()`；
- 理由：主工具条与配置/弹层的布局全在 `DrawScreenshotToolbar()` 内一次算出，若先画提示面板再画工具栏，要么只能读**上一帧**的 `ScreenshotEditorToolbarRect`（导致刚进入 Adjust、方向键移动选框、滚轮缩放或 Esc 退工具后出现永久残影/漏判，且漏掉第二行配置栏与侧边/弹层），要么必须复制一套 300 行的布局计算代码；先画工具栏并收集所有避让矩形后，提示面板用含外扩阴影的 `hintDirtyRectLocal` 做零重叠判定——只要相交就直接隐藏不画，既零滞后又不重复逻辑，也不会与工具栏/弹层/Tooltip 发生像素交叉；
- Hover / DragCreate：在所有预览矩形与拖拽框之后、Toast 之前绘制，保证不被 `clearRect()` 擦掉。

#### 决策 4：四角自动让位优先顺位（v3.5.0 演进；仅全被遮挡时隐藏）

- **初稿决策（已于 v3.5.0 按实机体验反馈升级）**：初稿曾计划遮挡即直接隐藏；实机验证中，大选框与底部工具栏经常覆盖左下角，导致提示直接消失。
- **v3.5.0 最终落地策略**（遵守 `AGENTS.md` 浮层放置铁律）：
  - 在活动显示器的 `workAreaLocal` 内按 **`BottomLeft → TopLeft → BottomRight → TopRight`** 顺位自动切换停靠角（优先留在左侧上下躲避，减少跨屏横跳与底部工具条碰撞）；
  - 每次选角对含外扩阴影的脏区同时检测选框、工具栏/配置栏/弹层/Tooltip、活跃 Toast 与鼠标指针遮挡；
  - 从其他角返回原默认角或前序角时设置 `12px`（随 DPI 缩放，基于 `margin * 3 / 4`）恢复迟滞边距，避免临界边缘逐帧抖动；仅当四个角全部被遮挡时才隐藏。

#### 决策 5：本期不加设置项

不加"显示提示"开关，也不加透明度滑杆。理由：

- 用户明确要求"能提示"；默认常驻即可；
- 新增设置要走 `Settings.cpp` 六段字段表、设置页控件、i18n、守卫，属于另一个改动面；
- 若后续需要，按 3.3 的常量集中定义，追加一个 `hintOpacity` 字段即可，不影响模型。

#### 决策 6：非截图裁剪叠加层不动

`OverlayWindow.cpp` 的 `DrawHintText()` 同时服务 OCR 裁剪 / Reparent / 缩略图 / viewport 裁剪。本期只替换**截图模式**（`isScreenshotMode == true`）的提示，非截图路径保持原样，避免把 OCR 裁剪的单行提示一起改坏。

### 3.2 阶段矩阵

> 行格式：`标签` + `右对齐胶囊列表`（不加冒号）。`chips` 为多个时逐个绘制（如 `Shift` `方向键`）。

**Hover（未按下鼠标）**

| 标签 | 胶囊 | 条件 |
|---|---|---|
| 选择窗口 | 单击 | `HasHoveredWindow` |
| 框选区域 | 拖拽 | 总是 |
| 切换元素层级 | 滚轮 | `HasSmartRect && HasHoveredWindow && !browserFallback`（浏览器降级时 `SmartDetector::GetParentRect/GetChildRect` 同样无元素层级，且第 697 行显式解锁滚轮，不可虚报） |
| 复制颜色 | C | `HasSmartRect && colorPickerEnabled && colorPickerUserEnabled`（取色器只在智能矩形内可见，与 `m_hoverMagnifier.CopyColor` 的实际生效条件一致） |
| 取消 | Esc | 总是 |
| 网页选框不可用 | （无胶囊，状态提示行） | `m_browserWindowFallback`（第 1/2 行已展示点击/拖拽，不重复长句、避免撑宽整块面板） |

**DragCreate（按下并拖拽中）**

| 标签 | 胶囊 |
|---|---|
| 调整选框 | 拖拽 |
| 完成选框 | 松开 |
| 取消 | Esc |

**Adjust（已落定选框，未激活绘图工具）**

> 说明（已与 `core-capture-pin-ocr-annotation-upgrade-plan.md` 对齐）：  
> 1. 实查 `OverlayWindow.cpp:2609-2618`，`Shift+方向键` 为**单边内缩 1px**（如 `Shift+↑` 上边下移、`Shift+↓` 下边上移），与 `Ctrl+方向键` 单边外扩严格对称；把原本分开的 3 行微调行合并为 2 行，并把取色器 `M` 与 `Ctrl+Shift+C` 合并为 1 行，使当前阶段至多 `10` 行（后续开启 Plan 2 `Ctrl+Z/Y` 扩展槽且同时选中标注时至多 `11` 行，在高 DPI 1080p 下避免面板过高频繁被遮挡）。  
> 2. 确认与双击由上下文 `doubleClickAction` 驱动：当前固定保持 `ConfirmCopy`（输出 `确认并复制 [Enter, 双击]`）；未来启用自定义双击行为（如 Pin/OCR/无）时自动拆行或切换标签，无需修改绘制层。

| 标签 | 胶囊 | 条件 |
|---|---|---|
| 确认并复制 | Enter、双击 | `doubleClickAction == ConfirmCopy`（其它值时拆出 `确认 [Enter]` 与动态双击行，双击 `None` 时仅展示 `Enter`） |
| 取消 | Esc | 总是 |
| 移动选框 | 方向键 | 总是 |
| 单边内缩 / 外扩 | Shift / Ctrl、方向键 | 总是（由 `Shift` 单边内缩 1px、`Ctrl` 单边外扩 1px 合并精简 1 行） |
| 对称扩缩 / 等比缩放 | 滚轮 | 总是（默认 `!keepAspectRatio` 显示 `对称扩缩`，仅当 `keepAspectRatio == true` 时显示 `等比缩放`） |
| 复制图片 | Ctrl、C | 总是 |
| OCR 复制 | Shift、C | 总是 |
| 撤销 / 重做 | Ctrl、Z / Y | `undoRedoShortcutEnabled`（本期默认 `false`，后续补齐 `Ctrl+Z/Y` 键盘映射后由宿主传 `true` 立即生效） |
| 删除所选 | Delete | `annotationSelected`（与 `DeleteSelectedScreenshotAnnotation()` 一致，含 `activeItem()` 兜底） |
| 复制颜色 | C | `colorPickerEnabled && colorPickerUserEnabled`（按 `M` 隐藏取色器后 `CopyColor` 失效） |
| 取色器 / 切格式 | M / Ctrl、Shift、C | `colorPickerEnabled`（合并开关与格式切换 1 行，保持当前 `<= 10` 行上限） |

**AdjustTool（已激活绘图工具）**

- 当处于折线多点绘制中（`drawingBrokenLinePath == true`，`OverlayWindow.cpp:2316/2346/2392/2512` 拦截了 `Enter`/`Esc`/右键）：

| 标签 | 胶囊 | 条件 |
|---|---|---|
| 完成折线 | Enter、右键 | `drawingBrokenLinePath` |
| 取消绘制 | Esc | `drawingBrokenLinePath` |

- 常规绘图工具态（`drawingBrokenLinePath == false`）：

| 标签 | 胶囊 | 条件 |
|---|---|---|
| 退出工具 | Esc | 总是 |
| 删除所选 | Delete | `annotationSelected` |
| 确认并复制 | Enter | 总是 |

**文本编辑中**：整个面板隐藏（键盘被文本编辑消费，显示快捷键会误导）。

> 说明：我们的绘图工具没有 `Shift` 保持比例 / `Alt` 中心缩放之类的修饰键策略（已在 `AnnotationEdit.cpp` 检索确认），因此不照抄 Snow Shot 的工具矩阵；另外绘图态在悬停标注/滑块时支持滚轮调粗细，但为避免与“选框等比缩放”混淆且保持工具态精简，本期不额外列滚轮行。

### 3.3 视觉规格

按 96 DPI 逻辑像素定义，绘制时用目标显示器 DPI 缩放：

| 项 | 值 | 说明 |
|---|---|---|
| 外边距 | 16 | 距已夹取 `workAreaLocal` 左边与下边 |
| 内边距 | 水平 12 / 垂直 10 | 比 Snow Shot 略紧，控制高度 |
| 面板圆角 | 6 | 与工具条一致 |
| 面板填充 | `Color(242, 0x18, 0x18, 0x1B)`（`0xF218181B`） | 预乘入纯前景 PARGB Sprite，绘制/贴回时用 `SourceOver` 混合到当前 `m_pixels`（因文字直接按灰阶抗锯齿叠加，不再调 `ForceOpaquePixelsLocal`，无需按 `hasFrozenFrame` 切换双 alpha，全局统一 `242` 无任何接缝） |
| 面板阴影 | `ScreenshotDrawBlurredRoundedShadowLocal(..., radius 6, shadow 8, RGB(0,0,0), 90)` | 与 tooltip 相同；外延占用 `shadowPad = Scale(8)` |
| 标签字号 | Segoe UI 14px（`-Scale(14)`） | 复用 `m_toolbarFontCache`；96 DPI 下实际 `tmHeight` 约 19px |
| 胶囊字号 | Segoe UI 12px（`-Scale(12)`） | 96 DPI 下实际 `tmHeight` 约 16px；配合 `chipPadY=2` + `1px` 描边，总高 22px 不超行高 |
| 行高 | `max(Scale(24), max(labelTextH, chipH))` | 保证任意 DPI 缩放下胶囊不溢出、不挤压行距 |
| 行间距 | 8 | 当前阶段至多 10 行 ≈ 332px（含 Plan 2 扩展槽至多 11 行） |
| 标签与胶囊列间距 | 16 | 同一面板内标签左对齐、胶囊组右对齐 |
| 标签颜色 | `0xFFA1A1AA`（普通）/ `0xFFE4E4E7`（降级警示或 `0xFFA1A1AA`） | 弱化；使用 `DT_LEFT \| DT_VCENTER \| DT_SINGLELINE \| DT_END_ELLIPSIS \| DT_NOPREFIX` |
| 胶囊文字 | `0xFFFCFCFC` | 前景（`DT_CENTER \| DT_VCENTER \| DT_SINGLELINE \| DT_NOPREFIX`） |
| 胶囊描边 | `0xFF52525B`，`Scale(1)` px，圆角 6 | GDI+ 圆角 `GraphicsPath` + `PenAlignmentInset`（不用直角 `StrokeRectPixelsLocal`） |
| 胶囊内边距 | 水平 8 / 垂直 2 | |
| 胶囊间距 | 6 | |
| 面板最大宽 | `workAreaLocal 宽 - 2 * 外边距` | 超出时对单行标签按 `maxContentW - labelChipGap - chipsW` 做 `DT_END_ELLIPSIS` 截断，确保右侧胶囊不被挤出 |
| 面板最大高 | `workAreaLocal 高 - 2 * 外边距` | 超出时按模型顺序截断尾部行 |

颜色取工具条既有令牌（`ToolbarRender.cpp:2241-2254`），不引入新主题色；Snow Shot 的 `rgba(0,0,0,163)` 仅作为参考记录，不照搬，避免和我们深色工具条出现两套观感。

### 3.4 几何、坐标约定与 DPI

纯函数接口与调用约定显式区分 `*Local`（相对于 `m_bitmapWidth × m_bitmapHeight` 的位图局部坐标）与 `*Screen`（虚拟屏幕坐标，副屏可能为负）：

1. **先获取同一 `HMONITOR` 的 `rcWork` 与 DPI**：
   - Hover：用 `GetCursorPos(&cursorScreen)` 取 `MonitorFromPoint(cursorScreen, MONITOR_DEFAULTTONEAREST)`（同时在 `OverlayWindow` 截图 ctor / `Show()` 中也用 `GetCursorPos` 初始化 `cropCurrentX/Y`，避免未动鼠标的第 0 帧落在 `(0,0)` 主屏并修正第 0 帧 `SetScreenshotOverlayDpi`）；
   - DragCreate：取拖拽矩形中心所在显示器（矩形为空时退回 `GetCursorPos`）；
   - Adjust / AdjustTool：用 `MonitorFromRect(&cropRectScreen, MONITOR_DEFAULTTONEAREST)`（与工具栏锚定规则一致，避免跨双屏边界时 `MonitorFromRect` 与 `GetScreenRectCenterDpiLocal` 选到不同屏）。
   - 用该 `HMONITOR` 同时调 `GetMonitorInfoW` 拿 `rcWork` 和 `GetDpiForMonitor(..., MDT_EFFECTIVE_DPI, ...)` 拿目标显示器 DPI（不依赖全局 `GetScreenshotOverlayDpiLocal()`）。
2. **先夹取 `workAreaLocal` 再计算行数与矩形**：
   - 将 `rcWork` 减去 `ScreenshotEditorScreenRect` 左上角得到 `workAreaLocal`，再夹取到 `{0, 0, m_bitmapWidth, m_bitmapHeight}`（同 `ToolbarRender.cpp:2315-2328`）；若无效则不显示。
3. 纯函数：

```cpp
RECT ScreenshotHintPanelRectLocal(const RECT& workAreaLocal, int panelWidth, int panelHeight, int marginPx);
```

- 返回 `{work.left + margin, work.bottom - margin - panelHeight, ...}`；
- 若 `panelWidth > workAreaWidth - 2*margin`，宽度先被调用方限制，再计算；
- 若 `panelHeight > workAreaHeight - 2*margin`，调用方先按 `ScreenshotHintMaxVisibleRows()` 截断行；若连 1 行都放不下（返回 0），直接隐藏。

### 3.5 可见性与遮挡规则

纯函数（所有参数处于同一坐标系 `*Local`）：

```cpp
bool ScreenshotHintAreaIsObscured(
    const RECT& hintDirtyLocal,
    const RECT& hintPanelLocal,
    const RECT& selectionLocal,
    std::span<const RECT> toolbarAvoidRectsLocal,
    POINT cursorLocal);
```

判定顺序：

1. 阶段为 `Hidden` / 文本编辑中 / 面板宽高为 0 → 不画；
2. 选框矩形非空且与 `hintDirtyLocal`（含外扩阴影的面板脏区，确保阴影也不侵入）相交 → 不画（Hover 传空矩形，DragCreate 传拖拽框，Adjust 传 `cropRectLocal`）；
3. `avoidRectsLocal` 中任意非空矩形（仅 Adjust 态传入工具栏/配置条/侧边栏/菜单/`More`/颜色选择器/Tooltip，所有阶段均包含活跃 `Toast` 矩形；Hover / DragCreate 阶段绝不传入工具栏矩形）与 `hintDirtyLocal` 相交 → 不画；
4. `PtInRect(&hintPanelLocal, cursorLocal)`（指针进入面板本体）→ 不画。

注意：
- **Hover 不把悬停窗口/智能矩形当作"选框"**。Snow Shot 的 `selectionGlobal` 在预选阶段也是空的，因此悬停最大化窗口时提示仍然可见；
- **隐藏态也必须更新并缓存 `m_screenshotHintPanelRectLocal`**：如果仅因选框/工具栏/指针遮挡而隐藏，仍必须把本帧算出的候选 `m_screenshotHintPanelRectLocal` 写入缓存，否则后续 `WM_MOUSEMOVE` 无法判断指针是否移出面板。只有 `stage == Hidden`（如文本编辑中）或工作区放不下 1 行时才清空缓存矩形。`m_screenshotHintVisible` 单独标记本帧是否真正画到 `m_pixels` 上。
- **退出 Adjust 时清空工具栏避让集**：`Esc` 从 `Adjust` 退回 `Hover`（`OverlayWindow.cpp:2446-2479`）时必须立即 `m_screenshotToolbarAvoidRectsLocal.clear()`，且非 Adjust 阶段调用点只传 Toast（如有），防止上一次 Adjust 的幽灵工具栏矩形误挡 Hover 面板。

### 3.6 绘制顺序与增量重绘契约（必须遵守）

三条重绘路径：

1. **全量 `UpdateScreenshotOverlay()`**（`OverlayWindowScreenshot.Surface.cpp`）
   - 若存在有效未过期 Toast，先预计算当前帧 Toast 本地矩形（与 `DrawToast()` 共用布局纯函数）并加入本帧避让集合；
   - Adjust：先调用 `DrawScreenshotToolbar()`（用 `m_screenshotToolbarButtons` + `toolbarLocal` + `configPanel` + `More`/颜色选择器/Tooltip 仅 3 处外框矩形填充 `m_screenshotToolbarAvoidRectsLocal`），再并入 Toast 矩形后调用 `DrawScreenshotShortcutHintPanel()`（最后绘 Toast）；
   - Hover / DragCreate：在拖拽框绘制之后、Toast 之前调用 `DrawScreenshotShortcutHintPanel()`（避让集合只含活跃 Toast，不含陈旧工具栏）；
   - 非截图裁剪分支保持原样，仅删除截图 Hover/DragCreate 分支里旧的 `DrawHintText()` 调用（`:482`）。
2. **增量 `UpdateOverlayPartial(dirtyRectScreen)`**（`OverlayWindow.cpp:1605-1737`，智能矩形动画专用）
   - 现状：只对 `dirtyRectScreen` 填 shade、清智能矩形、画虚线边框，然后以 `dirtyRectScreen` 提交；
   - 必须补：在进入 `shadePixel` 恢复循环**之前**，若 `ScreenshotEditorIsScreenshotMode(m_editorState) && m_state == OverlayState::Hover && m_screenshotHintVisible && !IsRectEmpty(&m_screenshotHintDirtyRectLocal)`：
     - 将 `m_screenshotHintDirtyRectLocal` 转为 `hintDirtyScreen`，若与 `dirtyRectScreen` 相交，**先把 `hintDirtyScreen` `UnionRect` 进 `effectiveDirtyScreen`**；
     - 随后整个 `shadePixel` 恢复 + `smartRect` 清屏 + `drawDashedBorder` 都在 `effectiveDirtyScreen` 上执行；
     - 虚线边框画完后，若本帧触发了 `hintDirtyScreen` 相交，将**纯前景预乘 ARGB Sprite**（不含任何历史底图）按 `SourceOver` 贴回 `m_pixels`（若同时 `HasToast` 且与 `effectiveDirtyScreen` 相交也重画 `DrawToast()`）；
     - 最后 `CommitOverlay(&effectiveDirtyScreen)`。这样既不会漏擦 8px 外延阴影，也不会因只擦一半面板而把阴影二次叠加变黑，更不会在底图刷新或动画期间引入鬼影或每帧模糊计算；
   - **纯前景 Sprite 契约红线**：Sprite 位图**严禁预混合 `m_pixels` 底层背景**，必须维持独立透明前景（阴影 + 面板 + 胶囊 + 文字，预乘 `PixelFormat32bppPARGB` 语义），因此无论底图如何局部重绘或按住刷新替换，都不必把 `frozenFrameRevision` 编入缓存 key；
   - 另在 `ApplySmartDetectionResult()`（`OverlayWindow.cpp:772-779`）中，若 `fallbackChanged` 为 true（面板行数/高度变化），走 `UpdateOverlay()` 全量重绘而非 `StartRectAnimation()` 局部动画；
   - 该函数也被非截图裁剪叠加层的动画复用，必须用 `isScreenshotMode` 守卫，不能把截图面板画进 OCR/Reparent 叠加层。
3. **非截图 `UpdateOverlay()` 路径**：不受影响（不会调用新面板）。

另外，Hover 与 Adjust 的普通鼠标移动可能触发“面板所在显示器切换”或“指针进入/离开面板”：

- 在 `WM_MOUSEMOVE` 的 **Hover 分支**（`OverlayWindow.cpp:2017-2026` 之后）与 **Adjust 分支**（`OverlayWindow.cpp:2084-2180` 的 `needsOverlayUpdate` 聚合逻辑内，避免同一帧多次重绘）：
  - 用 `GetCursorPos(&cursor)` 与当前 `m_screenshotHintPanelRectLocal`、`m_screenshotToolbarAvoidRectsLocal`、选框做纯矩形判定 `(targetMonitor, isObscured)`，**仅当与缓存 `(m_screenshotHintLastMonitor, m_screenshotHintLastObscured)` 不同时**置 `needsOverlayUpdate = true`（Hover 分支直接调 `UpdateOverlay()`）；
  - 不在 `WM_MOUSEMOVE` 里测量文本；
  - DragCreate 每次移动本来就全量重绘，无需额外判断。

### 3.7 国际化

新增文案放在 `src/screenshot/ScreenshotShortcutHints.cpp` 的本地化访问器里，每行用 `S::IsChinese() ? L"中文" : L"English"` 形式，满足 `scripts/check_i18n_literals.ps1` 的 R1（同一行出现 `IsChinese`）。头文件只保留纯接口，不把 `Strings.h` 扩散出去（仅在 `.cpp` 包含 `core/Language.h`，遵守 `Language.h` 注释契约与 `hubHeaderDirectIncluders` 守卫）。

标签清单：

| 语义 | 中文 | English |
|---|---|---|
| 选择窗口 | 选择窗口 | Select window |
| 框选区域 | 框选区域 | Select area |
| 切换元素层级 | 切换元素层级 | Switch element level |
| 复制颜色 | 复制颜色 | Copy color |
| 取消 | 取消 | Cancel |
| 单击/拖拽/滚轮/松开/双击/方向键/右键 | 同左 | Click / Drag / Wheel / Release / Double-click / Arrows / Right-click |
| 调整选框（DragCreate） | 调整选框 | Resize selection |
| 完成选框 | 完成选框 | Finish selection |
| 确认并复制 | 确认并复制 | Confirm and copy |
| 移动选框 | 移动选框 | Move selection |
| 单边内缩 / 外扩 | 单边内缩 / 外扩 | Shrink / expand edge |
| 对称扩缩 | 对称扩缩 | Symmetric resize |
| 等比缩放 | 等比缩放 | Proportional scale |
| 复制图片 | 复制图片 | Copy image |
| OCR 复制 | OCR 复制 | OCR copy |
| 撤销 / 重做 | 撤销 / 重做 | Undo / redo |
| 确认并贴图（预留） | 确认并贴图 | Pin selection |
| 取色器 / 切格式 | 取色器 / 切格式 | Color picker / format |
| 退出工具 | 退出工具 | Exit tool |
| 删除所选 | 删除所选 | Delete selected |
| 复制并关闭 | 复制并关闭 | Copy and close |
| 完成折线 | 完成折线 | Finish polyline |
| 取消绘制 | 取消绘制 | Cancel drawing |
| 网页选框不可用（状态行） | 网页选框不可用 | Webpage selection unavailable |

## 4. 实施步骤

### 4.1 新增纯模型 `src/screenshot/ScreenshotShortcutHints.h/.cpp`

头文件只依赖 `<windows.h>`、`<span>`、`<vector>`（C++23 `std::span`）：

```cpp
enum class ScreenshotHintStage { Hidden, Hover, DragCreate, Adjust, AdjustTool };
enum class ScreenshotHintDoubleClickAction { None, ConfirmCopy, ConfirmPin, ConfirmOcr };

struct ScreenshotHintContext {
    ScreenshotHintStage stage = ScreenshotHintStage::Hidden;
    bool hasHoveredWindow = false;
    bool hasSmartRect = false;          // 与 hasHoveredWindow && !browserFallback 一起决定滚轮换层级是否可用
    bool browserFallback = false;
    bool colorPickerEnabled = false;      // ScreenshotSettings.hoverMagnifierEnabled
    bool colorPickerUserEnabled = true;   // hoverMagnifierPrefs.userEnabled
    bool annotationSelected = false;      // ScreenshotEditorHasSelection || activeItem != nullptr
    bool drawingBrokenLinePath = false;   // ScreenshotEditorIsDrawingBrokenLinePath
    bool keepAspectRatio = false;         // ScreenshotEditorIsKeepAspectRatio(m_editorState)
    ScreenshotHintDoubleClickAction doubleClickAction = ScreenshotHintDoubleClickAction::ConfirmCopy;
    bool undoRedoShortcutEnabled = false; // Plan 2 Phase 1 接通 Ctrl+Z/Y 后由宿主开启
};

struct ScreenshotHintRow {
    const wchar_t* label = L"";
    std::vector<const wchar_t*> chips;
};

struct ScreenshotHintMetrics {
    int margin, paddingX, paddingY, radius, shadowRadius, rowGap, lineHeight, labelChipGap;
    int chipPadX, chipPadY, chipGap, chipRadius, chipBorder;
};

ScreenshotHintMetrics ScreenshotHintMetricsForDpi(int dpi);
std::vector<ScreenshotHintRow> ScreenshotBuildHintRows(const ScreenshotHintContext& context);
int ScreenshotHintMaxVisibleRows(int availableHeightPx, const ScreenshotHintMetrics& metrics);
RECT ScreenshotHintPanelRectLocal(const RECT& workAreaLocal, int panelWidth, int panelHeight, int marginPx);
bool ScreenshotHintAreaIsObscured(
    const RECT& hintDirtyLocal,
    const RECT& hintPanelLocal,
    const RECT& selectionLocal,
    std::span<const RECT> toolbarAvoidRectsLocal,
    POINT cursorLocal);
```

约束：

- `ScreenshotBuildHintRows` 内部按"重要性从高到低"返回，尾部行优先被截断；
- `ScreenshotHintAreaIsObscured` 对空 `selectionLocal` / 空 `avoidRect`（`right <= left || bottom <= top`）返回不遮挡；空 `hintPanelLocal` 直接返回 true（视为隐藏）；
- 不允许 `std::wstring` 动态拼接标签，保持指针指向静态字符串，便于测试。

### 4.2 Host 渲染 `OverlayWindow::DrawScreenshotShortcutHintPanel()`

声明加到 `OverlayWindow.h`（放在 `DrawHintText()` 附近，不在 `OverlayWindow.h` 中 `#include "ScreenshotShortcutHints.h"`），实现放到 `OverlayWindowScreenshot.ToolbarRender.cpp`：

1. 组装 `ScreenshotHintContext`：
   - `stage`：`Hover` / `DragCreate` / `Adjust` / `AdjustTool`（`ScreenshotEditorHasDrawingTool()`）；`IsEditingScreenshotText()` → `Hidden`；
   - `hasHoveredWindow`、`hasSmartRect`、`browserFallback`（`m_browserWindowFallback`）、`colorPickerEnabled`、`colorPickerUserEnabled`、`annotationSelected`（`ScreenshotEditorHasSelection(m_editorState) || m_annotationDocument.activeItem() != nullptr`）、`drawingBrokenLinePath`、`keepAspectRatio`（`ScreenshotEditorIsKeepAspectRatio(m_editorState)`）。
2. 同源获取目标 `HMONITOR`、`dpi` 与已夹取到 `[0, m_bitmapWidth] × [0, m_bitmapHeight]` 的 `workAreaLocal`（3.4）。
3. 计算 `metrics`；用 `m_toolbarFontCache` 的 `-Scale(14)` 测标签宽度、`-Scale(12)` 测胶囊宽度，结合 `tmHeight` 算出 `rowHeight` 与 `maxRows = ScreenshotHintMaxVisibleRows(...)`；若 `maxRows <= 0` 清空缓存状态返回；截断尾部行并夹取面板宽度。
4. 计算候选 `panelLocal` 与含阴影脏区 `dirtyLocal`（`InflateRect` `metrics.shadowRadius`）；**先保存 `m_screenshotHintPanelRectLocal`、`m_screenshotHintDirtyRectLocal` 与 `m_screenshotHintLastMonitor`**，再调用 `ScreenshotHintAreaIsObscured(...)` 得出 `obscured` 并写入 `m_screenshotHintVisible = !obscured` 与 `m_screenshotHintLastObscured = obscured`；若 `obscured` 则直接 return（不贴像素）。
5. **纯前景 Sprite 光栅化 + 贴回**：
   - 若缓存 key（`ScreenshotHintContext` + `dpi` + `S::IsChinese()`；**不含 `hasFrozenFrame`**）失效，重建一张与 `dirtyLocal` 同宽高的独立零初始化 `PixelFormat32bppPARGB` 预乘透明 Sprite 缓冲：
     - 阴影：`ScreenshotDrawBlurredRoundedShadowLocal(..., spriteLocal, metrics.radius, metrics.shadowRadius, RGB(0, 0, 0), 90)`；
     - 圆角面板底：用 `Gdiplus::Graphics`（`PixelFormat32bppPARGB`、`CompositingModeSourceOver`、`SmoothingModeAntiAlias`、`ScreenshotBuildRoundedPathLocal`）统一填充 `Color(242, 0x18, 0x18, 0x1B)`（与外部阴影自然衔接）；
     - 每行文字：**主选 GDI+ `Graphics::DrawString` + `TextRenderingHintAntiAliasGridFit`** 直接向 PARGB Sprite 绘制纯灰阶抗锯齿字形与右对齐圆角胶囊文字（天然零额外临时缓冲、绝不调 `ForceOpaquePixelsLocal`）；若改用 GDI `DrawTextW` + 黑底临时缓冲提 alpha，**严禁复用带 `CLEARTYPE_QUALITY` 的 `m_toolbarFontCache`（否则亚像素条纹会污染 alpha 产生彩边），必须使用独立的 `ANTIALIASED_QUALITY` 灰阶字体**。
   - 贴回：把整块预乘 Sprite 通过轻量 `SourceOver` 像素循环混合到当前 `m_pixels` 对应 `dirtyLocal` 区域（绝不预先把底图存进 Sprite）。

### 4.3 调用点与初始化

1. `OverlayWindowScreenshot.cpp` / `OverlayWindow.cpp::Show()`：
   - 在截图模式构造与 `Show()` 时用 `GetCursorPos(&pt)` 初始化 `m_editorState` 的 `cropCurrentX/Y`，保证第 0 帧未移动鼠标时副屏 DPI 与面板锚定屏一致。
2. `OverlayWindowScreenshot.ToolbarRender.cpp`：
   - 轻量化收集 `m_screenshotToolbarAvoidRectsLocal`：在 `DrawScreenshotToolbar()` 开头清空集合；绘制完成后直接归集 **`toolbarLocal`（`:2335`）+ `configPanel`（`:2372` 已有返回值）+ `m_screenshotToolbarButtons` 中所有可见项/桥接矩形（覆盖组下拉项与侧栏浮窗）**，并只给 **`More` 面板（`surfaceRc`）、颜色选择器、以及不进 `buttons` 的 `DrawScreenshotToolbarTooltip`（`:73`）** 这 **3 处** 额外回传真实外框矩形（无需修改其余工具栏绘制函数签名）；全阶段若有有效 `Toast`，由公共纯函数算出其矩形加入避让集。
   - 面板渲染调用 4.2 的纯前景预乘 Sprite 缓存，供全量重绘与 `UpdateOverlayPartial()` 共享。
3. `OverlayWindowScreenshot.Surface.cpp`：
   - Adjust 分支：先 `DrawScreenshotToolbar()`，再收集活跃 Toast（若有）并调用 `DrawScreenshotShortcutHintPanel()`；
   - Hover / DragCreate 分支：删除旧 `DrawHintText()`（`:482`），在拖拽框绘制块之后、Toast 之前传入空工具栏避让集 + 活跃 Toast（如有）调用 `DrawScreenshotShortcutHintPanel()`。
4. `OverlayWindow.cpp`：
   - `Esc` 退出 `Adjust` 回 `Hover`（`:2446-2479`）：显式清空 `m_screenshotToolbarAvoidRectsLocal`；
   - `ApplySmartDetectionResult()`：当 `fallbackChanged` 为 true 时走 `UpdateOverlay()` 全量重绘；
   - `UpdateOverlayPartial(dirtyRect)`：先用 `m_screenshotHintDirtyRectLocal` 扩展 `effectiveDirtyScreen` 再执行底图恢复与智能框绘制，之后直接把**纯前景 Sprite** `SourceOver` 贴回（与必要时的 `DrawToast()` 补画）并提交 `effectiveDirtyScreen`；
   - `WM_MOUSEMOVE` 的 Hover 分支（`:2017-2026` 之后）与 Adjust 分支（并入 `:2178` 的 `needsOverlayUpdate`）：比较 `(目标 HMONITOR, ScreenshotHintAreaIsObscured(...))` 与缓存值（Hover 分支工具栏避让集合固定传空），变化时更新；DragCreate 无需处理。
5. `OverlayWindow.h`：新增 `DrawScreenshotShortcutHintPanel()` 声明及缓存字段。

不在截图构造函数里做任何提示文案预计算，全部从 `m_editorState` 现读，避免双份状态。

### 4.4 CMake

`CMakeLists.txt` 的 `zencrop_shot` 源列表（`:306-352`）加入：

```
src/screenshot/ScreenshotShortcutHints.h src/screenshot/ScreenshotShortcutHints.cpp
```

`scripts/check_architecture.ps1` 不需要改：`src/screenshot/` 已登记为 L3，新文件不新增目录、不新增反向依赖、不增加 `Strings.h` 直接包含者。  
**`hubHeaderDirectIncluders` 红线提示**：实查当前最高直接包含头 `core/WideFormatNumbers.h` 已达 `39 / 39` 满额（`core/WideCompareOps.h` 36、`core/GdiHandles.h` 34、`Strings.h` 31），新增 `ScreenshotShortcutHints.h/.cpp` **严禁** `#include` 这些高扇入工具头（只用 `core/Language.h` 与标准库 `<windows.h>/<span>/<vector>/<algorithm>`）。

### 4.5 测试

扩展现有 `tests/test_screenshot_editor_state_contract.cpp`（`tests/CMakeLists.txt:652-655` 已链接 `zencrop_shot`，无需新目标），加入：

1. Hover：无目标 / 有目标 / 智能矩形 + 悬停窗口 / 浏览器降级（验证滚轮行隐藏且状态行简短）/ 取色器 `enabled` 与 `userEnabled` 组合；
2. DragCreate：恰好 3 行且顺序固定；
3. Adjust：7 行基础矩阵（含合并后的 `单边内缩 / 外扩`、`Ctrl+C`、`Shift+C`、`对称扩缩 / 等比缩放` 随 `keepAspectRatio` 切换）+ 2 个取色器行（`M` 隐藏后 `C` 隐藏但 `取色器 / 切格式` 保留）+ 条件 `Delete` 行 + `doubleClickAction`（`ConfirmCopy` / `ConfirmPin` / `None`）与 `undoRedoShortcutEnabled`（true/false）分支；`Shift / Ctrl + 方向键` 与 `Ctrl+Shift+C` 多胶囊拆行正确，当前总行数 `<= 10`（开启 Plan 2 扩展槽且选中标注时 `<= 11`）；
4. AdjustTool：常规态 `Delete` 行随 `annotationSelected` 显隐；`drawingBrokenLinePath == true` 时切换为折线完成/取消行且不出现 `确认并复制 [Enter]`；
5. `ScreenshotHintAreaIsObscured`：空选框 + 指针在外 → false；`hintDirtyLocal`（阴影边缘）与选框或任意 `avoidRectsLocal`（含 `More`/颜色选择器/Tooltip/Toast）相交 → true；指针在 `hintPanelLocal` 内 → true；指针仅在 `hintDirtyLocal` 阴影外沿但不在 `hintPanelLocal` 内 → false；
6. 状态迁移与契约：`Adjust -> Hover`（模拟 `Esc`）清零工具栏避让集不误挡 Hover；非 `Adjust` 状态绝不继承幽灵工具栏矩形；
7. `ScreenshotHintPanelRectLocal`：正常屏、负坐标屏已转局部 `workAreaLocal`、面板高于工作区时行数归 0；
8. `ScreenshotHintMaxVisibleRows`：矮屏截断行数正确；
9. `ScreenshotHintMetricsForDpi(96/144/192)` 的缩放值；
10. 双语契约：调用 `S::SetLanguage(true)` / `S::SetLanguage(false)` 验证两套文案非空且 `Shrink / expand edge`、`Symmetric resize`、`Proportional scale`、`Undo / redo` 无重名与空白（测试结束恢复原语言）。

## 5. 验证

### 5.1 自动化

```
cmd.exe /d /c tests\build_and_run.bat test_screenshot_editor_state_contract
cmd.exe /d /c build.bat
```

- 架构守卫自动运行（16 条规则命中自检），确认 `ScreenshotShortcutHints.cpp` 未引入 L3→L4 反向 include 与 `hubHeaderDirectIncluders` 上涨；
- 手动跑一次 `scripts/check_i18n_literals.ps1`，确认新文件 0 offender；
- `git diff --check`。

### 5.2 手工矩阵（实机签收必须）

| # | 场景 | 期望 |
|---|---|---|
| 1 | 指针停在副屏按热键启动截图，未移动鼠标 | 光标所在**副屏**左下角立刻出现面板；含"框选区域 / 取消" |
| 2 | 悬停普通窗口 / 浏览器可识别元素 | 出现"选择窗口 / 切换元素层级"；滚轮确实换层级 |
| 3 | 悬停未配对浏览器（`browserFallback`） | 显示"网页选框不可用"状态行，**不显示**无效的"切换元素层级 [滚轮]" |
| 4 | 悬停最大化窗口 | 面板仍可见（不被悬停矩形隐藏），位于左下角，圆角与阴影无黑边毛刺 |
| 5 | 按下并拖拽 | 出现拖拽三行；拖拽框（含阴影边缘）覆盖左下角时面板隐藏，移开恢复 |
| 6 | 松开进入 Adjust | 基础 7 行；取色器开 +2 行；按 `M` 隐藏后 `C` 行消失、再按 `M` 恢复；选中标注 +1 行（Delete） |
| 7 | 选框、底部工具条、第二行配置条或颜色弹窗靠近/覆盖左下角 | 面板立即隐藏（包括方向键微调移入/移出第一帧无滞后残影） |
| 8 | 鼠标移到面板上 | 面板隐藏；离开后恢复；期间无闪烁 |
| 9 | 激活绘图工具 / 折线连续绘制 / 文本输入 | 常规工具显示 3 行；折线绘制中显示完成折线/取消；文本输入中面板消失 |
| 10 | 125% / 150% / 200% DPI | 字号、边距、行高与 1px 胶囊圆角描边清晰，胶囊不撑破行高 |
| 11 | 双屏混合 DPI，副屏在主屏左侧（负坐标） | 面板出现在鼠标/选框所在屏左下角，不被裁切，跨屏切换不残留 |
| 12 | 悬停动画跨过左下角与阴影外沿 | 动画过程中阴影不逐帧变黑，结束后面板完整无残影 |
| 13 | 语言切换为英文（重启） | 所有行英文，无截断/重名；中文同理 |
| 14 | OCR 裁剪 / Reparent 裁剪 | 旧单行提示行为不变（回归） |

## 6. 风险与演进备注

1. **四角自动让位与 Hover `[R]/[G]` 联动已纳入实现**：`ScreenshotResolveHintPlacementLocal` 按 `BottomLeft → TopLeft → BottomRight → TopRight` 寻址并带 `12px` 缩放恢复迟滞；按住刷新（`ScreenshotRefreshTimerId`）期间自动隐藏放大镜；Hover 阶段随 `hasLastSelection` 条件展示 `Repeat selection [R]` 并常驻 `Toggle crop guides [G]`（同时在 `UpdateHoverCrosshairIncremental` 与 `UpdateOverlayPartial` 中维持 Hover 十字准星增量重绘同步）；`test_screenshot_editor_state_contract` 已同步覆盖四角让位/迟滞/全遮挡及 Hover 行数用例。
2. **绘制开销与渲染约定**：通过纯前景预乘 `PixelFormat32bppPARGB` Sprite 缓存（key = `ScreenshotHintContext` + `DPI` + 语言，**禁止预混合底层冻结帧**）贴回 `m_pixels`，彻底避免按住刷新底图后出现鬼影以及每帧反复模糊开销；仅在上下文/DPI/语言变化时重光栅化。
3. **面板覆盖悬停预览**：Hover 阶段面板画在悬停窗口预览之上（Snow Shot 同样如此）；指针移入即尝试让位或隐藏，不阻塞操作。
4. **未做**：提示开关/透明度设置、滚动截图提示、顶部区域类型提示、图标资产。
5. **不做**：不改动 `DrawHintText()` 的非截图路径；不重构 `OverlayWindow.cpp` 的其他职责。

## 7. 后续可选（不在本次范围）

- 将同一模型接到 OCR 裁剪叠加层（替换 `OverlayWindow.cpp` 的 `DrawHintText`）。
- LongShot 滚动截图提示模式（垂直滚轮 / Shift+滚轮）。
- 提示不透明度设置（Snow Shot 的 `shortcut_hint_opacity` 等价物）。
- 顶部"窗口 / 区域"类型提示。
