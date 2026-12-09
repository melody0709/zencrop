# ZenCrop v3.7.5 截图颜色拾取模块全面优化方案

## Goal Description

参照 `D:\GITHUB_melody0709\snow-shot` 的截图取色器架构与交互体验，对 ZenCrop 截图颜色拾取模块（`HoverMagnifierWidget`、`ScreenshotColorFormat`、`OverlayWindow`、`ScreenshotShortcutHints`、`Settings`）进行系统性优化，并先行将版本号由 `3.7.4` 递增至 **`3.7.5`**。

本次改造解决以下核心诉求与既有缺陷：
1. **首次自动选框（`Hover`）方向键 1 物理像素移动光标**：支持 `↑↓←→` 按物理像素精调光标（含长按连发、对角线组合与相反键抵消），移动后绕过帧率节流立即刷新取色器、智能选框与辅助线；`DragCreate` 期间不启用方向键移光标，`Adjust` 阶段保持现有选框微调语义。
2. **单按 `Shift` 切换颜色格式（`#HEX → HEX → RGB → HSL` 四档）**：废弃 `Ctrl+Shift+C`，通过 `WM_KEYDOWN` 武装 + `WM_KEYUP` 触发的防误触 Tap 机制在 `Hover` 与 `Adjust` 统一生效，切完即刻持久化；同步修复 `HSL` 实际输出 `HSV` 的历史 Bug，并做旧配置（0..5）无损迁移。
3. **全面更新双语提示**：同步更新悬浮快捷键提示面板（`Hover` / `Adjust`）与取色器面板底部提示条的中英文案，并更新契约测试。
4. **全量修复调研发现的 Bug 与体验/视觉短板**：`Hover` 不再强依赖 `hasSmartRect` 且启动即显示、`DragCreate` 与 `Adjust` 拖边持续显示并锚定选区边角、多显示器按当前监视器边界翻转夹取、命中工具栏自动隐藏、隐藏态保留单点后台采样与 ±4px 容差、`Shift+P` 切换全局/相对坐标、`M` 提升至 `Hover`/`Adjust` 通用、清理重复网格绘制、采用 GDI+ 32bpp PARGB 升级为圆角阴影卡片 + 均方像素网格 + 自适应反色中心框 + 全宽采样色条。

---

## User Review Required

> [!IMPORTANT]
> **不兼容快捷键变更**：按确认要求，原 `Ctrl+Shift+C` 切换颜色格式快捷键将**彻底移除**，统一改为单按 **`Shift`**（在释放时触发，避免与 `Shift+C` / `Shift+D` / `Shift+P` / `Shift+方向键` / `Ctrl+Shift+Z` / `Shift+拖拽` 冲突）。

> [!IMPORTANT]
> **设置项向下兼容迁移**：`hoverMagnifierColorFormat` 从 6 档（`0=RGB, 1=BGR, 2=HEX, 3=#HEX, 4=HSV, 5=HSL`）收敛为 4 档（`0=#HEX, 1=HEX, 2=RGB, 3=HSL`）。将引入只写常量版本键 `hoverMagnifierFormatVersion = 2`（复用 `longShotBehaviorVersion` 同款模式），仅对未带该键的旧配置做一次性迁移（`2→1(HEX)`、`5→3(HSL)`、其余→`0(#HEX)`），带版本键的新配置直接按 `0..3` 读取。

---

## Confirmed Decisions

1. **方向键与 WASD 语义**：
   - `Hover`（首次自动选框）：`↑↓←→` 与 `W/A/S/D` 均按 1 物理像素移动光标（支持斜向组合与反向抵消）；
   - `DragCreate`（拖拽画框期间）：`W/A/S/D` 按 1 物理像素移动鼠标光标（实时微调选区终点），`↑↓←→`（含 `Shift`/`Ctrl`）调节正在拖拽的选框；
   - `Adjust`：`↑↓←→`（含 `Shift`/`Ctrl`）保持既有选框微调，`W/A/S/D`（无修饰键、非文本编辑/非原位 OCR）可按 1 物理像素微调光标方便精确取色。
2. **颜色文本格式**：4 档采用一致的 CSS 友好格式：`#2D8CFF` → `2D8CFF` → `rgb(45, 140, 255)` → `hsl(213, 100.0%, 58.8%)`，彻底移除旧 `Ctrl+Shift+C`。
3. **放大网格比例**：保持现有 `15×9` 比例不变，采用等宽 `12×12` 逻辑像素单元（预览区 `180×108`，保留 `Power=11` 为 1:1 采样基准）。
4. **开关默认值**：`hoverMagnifierEnabled` 保持默认 `false`。

---

## Architecture & Interaction Flow

```mermaid
flowchart TD
    A["OverlayWindow WndProc"] --> B{"WM_KEYDOWN / WM_KEYUP"}
    B -->|"Hover + Arrows (no modifiers)"| C["ScreenshotCursorNudgeState"]
    C --> D["GetPhysicalCursorPos + SetPhysicalCursorPos (1px)"]
    D --> E["Sync m_editorState + SmartDetect + Force UpdateMagnifier"]
    B -->|"VK_SHIFT down (non-repeat, eligible)"| F["ScreenshotShiftTapState.Arm"]
    B -->|"Other key / Drag / KillFocus"| G["ScreenshotShiftTapState.Disarm"]
    B -->|"VK_SHIFT up (still armed)"| H["Cycle Format 0..3 + FlushSettings + Force Refresh"]
    B -->|"Shift+P (Hover / Adjust)"| I["Disarm ShiftTap + Toggle RelativeCoord + FlushSettings"]
    B -->|"M (Hover / Adjust)"| J["Toggle userEnabled + UpdateMagnifier"]
    B -->|"C (Hover / Adjust)"| K{"HasColor && Enabled?"}
    K -->|"Yes"| L["CopyColor -> Hover close / Adjust toast"]
    K -->|"No"| M["No-op (preserve SmartRect)"]
```

---

## Proposed Changes

### 0. 版本号递增（`3.7.4` → `3.7.5`）

#### [MODIFY] [CMakeLists.txt](../../CMakeLists.txt)
- 第 2 行：`project(ZenCrop VERSION 3.7.4)` → `project(ZenCrop VERSION 3.7.5)`。
- 依赖 `cmake/ZenCropVersion.cmake` 自动同步生成 VERSIONINFO 与运行时版本串。

#### [MODIFY] [architecture-baseline.json](../refactor/architecture-baseline.json)
- `"version": "3.7.4"` → `"version": "3.7.5"`。

#### [MODIFY] [check_architecture.ps1](../../scripts/check_architecture.ps1)
- `Get-DefaultBaseline` 中 `version = '3.7.4'` → `'3.7.5'`。

---

### 1. 颜色格式与配置模型（L0 / L2）

#### [MODIFY] [ScreenshotColorFormat.h](../../src/screenshot/ScreenshotColorFormat.h)
#### [MODIFY] [ScreenshotColorFormat.cpp](../../src/screenshot/ScreenshotColorFormat.cpp)
- 将预设表收敛为 4 档（`kHoverColorFormatCount = 4`）：
  ```cpp
  const HoverColorFormat kHoverColorFormats[4] = {
      { L"#HEX", L"#%ReX%GrX%BlX" },
      { L"HEX",  L"%ReX%GrX%BlX" },
      { L"RGB",  L"rgb(%Re, %Gr, %Bl)" },
      { L"HSL",  L"hsl(%Hh, %Hs, %Hl)" },
  };
  ```
- 新增真正 RGB → HSL 转换函数 `ScreenshotRgbToHsl(COLORREF color, int& hueDeg, double& satPct, double& lightPct)`：
  - $r, g, b \in [0, 1]$，$C_{\max} = \max(r,g,b)$，$C_{\min} = \min(r,g,b)$，$\Delta = C_{\max} - C_{\min}$；
  - $L = (C_{\max} + C_{\min}) / 2$；
  - 若 $\Delta = 0$ 则 $H = 0, S = 0$；否则 $S = \Delta / (1 - |2L - 1|)$，$H$ 按标准六区段求值并归一至 $[0, 360)$；
  - 格式化为 `hsl(213, 100.0%, 58.8%)`（与 `snow-shot` 保持一致）。
- 保留 `FormatHoverColorText` 占位符机制，新增 `%Hh`（整数色相 0..359）、`%Hs`（1 位小数百分比）、`%Hl`（1 位小数百分比）解析，同时保留 `%Re/%Gr/%Bl/%Hu/%Sb/%Va/%Mx/%My/%Rx/%Ry/%Rw/%Rh` 兼容。

#### [MODIFY] [Settings.h](../../src/core/Settings.h)
- `ScreenshotSettings`：
  - `hoverMagnifierEnabled = false`（保持默认不变）；
  - `hoverMagnifierColorFormat = 0`（`0=#HEX, 1=HEX, 2=RGB, 3=HSL`）；
  - 新增 `bool hoverMagnifierRelativeCoord = false;`（`Shift+P` 切换的相对坐标模式持久化）。

#### [MODIFY] [Settings.cpp](../../src/core/Settings.cpp)
- 严格遵循 `SectionTable` 契约：
  - `kScreenshotExternalBools` 新增 `{ L"hoverMagnifierRelativeCoord", &ScreenshotSettings::hoverMagnifierRelativeCoord }`；
  - `kScreenshotExternalConstants` 新增 `{ L"hoverMagnifierFormatVersion", L"2" }`；
  - `kScreenshotExternalInts` 中 `hoverMagnifierColorFormat` 写入夹取 `[0, 3]`，读取范围放宽至 `[0, 5]` 以承接未版本化旧值；
  - `ReadScreenshotSection` 中替换旧 `== 0 -> 3` 规则为基于 `HasJsonKey(section, L"hoverMagnifierFormatVersion")` 的一次性迁移：
    - 无版本键：`2 -> 1`（`HEX`），`5 -> 3`（`HSL`），其余（`0/1/3/4`）→ `0`（`#HEX`）；
    - 有版本键：夹取 `[0, 3]`。

#### [MODIFY] [ScreenshotEditorState.h](../../src/screenshot/editor/ScreenshotEditorState.h)
- `ScreenshotEditorHoverMagnifierPrefs` 默认 `colorFormat = 0`，新增 `bool relativeCoord = false;`。
- 新增只读查询辅助函数 `ScreenshotEditorIsHoverMagnifierRelativeCoord(state)`。

#### [MODIFY] [OverlayWindowScreenshot.Settings.cpp](../../src/screenshot/overlay/OverlayWindowScreenshot.Settings.cpp)
- `LoadScreenshotToolSettings()` 与 `SaveScreenshotToolSettings()` 同步 `hoverMagnifierColorFormat`（夹取 `[0, 3]`）与 `hoverMagnifierRelativeCoord`，并调用 `m_hoverMagnifier.SetRelativeCoord(...)`。

---

### 2. 纯策略状态机与几何计算（无 HWND 依赖，可单测）

#### [NEW] [ScreenshotColorPickerPolicy.h](../../src/screenshot/ScreenshotColorPickerPolicy.h)
（放入 `CMakeLists.txt` 的 `zencrop_screenshot` 显式清单，无 glob，不破坏分层架构）
包含 5 个纯函数/状态机组件：
1. **`ScreenshotCursorNudgeState`**：
   - 维护按住方向集合（`Up/Down/Left/Right`）；
   - `OnKeyDown(unsigned int vk)` 返回合成位移 `POINT{ dx, dy }`（支持对角线，相反键抵消为 `{0,0}` 且仍标记为已处理）；
   - `OnKeyUp(unsigned int vk)` 释放单方向；`Reset()` 全清。
2. **`ScreenshotShiftTapState`**：
   - `OnKeyDown(vk, isRepeat, ctrl, alt, eligible)`：仅纯 `VK_SHIFT` 首次按下武装；任何其他键或修饰键或不可用态立即撤防；
   - `Disarm()`：供鼠标事件、`WM_KILLFOCUS`、状态切换调用；
   - `OnKeyUp(vk, eligible)`：仅 `VK_SHIFT` 抬起且仍武装且 `eligible` 时返回 `true`。
3. **`ScreenshotEvaluateColorPickerVisibility(...)`**：
   - 返回 `struct ScreenshotColorPickerVisibility { bool showPanel; bool sampleBackground; };`
   - 统一规则：
     - 未开启 / 用户 `M` 关闭 / 刷新保持 / 原位 OCR / 绘制工具或绘制中 / 文本编辑 / 光标落在工具栏或浮层上 → `{ false, false }`；
     - `Hover` 或 `DragCreate` → `{ true, true }`（不再要求 `hasSmartRect`）；
     - `Adjust` 且正在拖边/拖角/移动 → `{ true, true }`；
     - `Adjust` 悬停：先对 `cropRect` 外扩 **±4px 容差**判定，在容差内 `{ true, true }`，容差外 `{ false, true }`（隐藏窗口但保留后台单点采样）。
4. **`ScreenshotResolveMagnifierSamplePoint(...)`**：
   - `DragCreate`：返回当前拖拽角点；
   - `Adjust` 拖边/拖角（`ResizeTL/TR/BL/BR/T/B/L/R`）：返回当前 `cropRect` 对应被拖动边/角的精确像素点（例如 `ResizeL` 取 `(crop.left, clamp(pt.y, crop.top, crop.bottom-1))`，`ResizeBR` 取 `(crop.right-1, crop.bottom-1)`）；
   - 其他：返回光标点。
5. **`ScreenshotComputeMagnifierPanelPos(POINT cursor, int panelW, int panelH, int gap, RECT bounds)`**：
   - 在指定监视器矩形 `bounds` 内按「右下 → 左下 → 右上 → 左上」顺序翻转并夹取，保证永不落入异形多屏死区或跨 DPI 边界。

#### [MODIFY] [ScreenshotKeyboardShortcuts.h](../../src/screenshot/ScreenshotKeyboardShortcuts.h)
- 新增 `ScreenshotIsToggleColorCoordModeShortcut(vk, ctrl, shift, alt)`（`Shift+P`）。

---

### 3. `HoverMagnifierWidget` 视觉与性能全面升级

#### [MODIFY] [HoverMagnifierWidget.h](../../src/screenshot/HoverMagnifierWidget.h)
#### [MODIFY] [HoverMagnifierWidget.cpp](../../src/screenshot/HoverMagnifierWidget.cpp)
1. **单点采样与网格预览解耦**：
   - 新增 `UpdateColorSample(POINT screenPt, const DWORD* pixels, int width, int height, RECT screenRect, RECT cropRect)`：仅采中心 1 像素，记录 `m_currentPoint` / `m_currentColor` / `m_cropRect` / `m_hasColor`，坐标变化时置 `m_previewDirty = true`。
   - `UpdatePreview(...)` 仅在显示且 `m_previewDirty` 为真时采样网格，切换颜色格式或坐标模式时零重复采样。
   - 新增 `HasColor() const` 与 `SetRelativeCoord(bool relative)`；`CopyColor(HWND owner)` 仅要求 `m_hasColor`（不再要求 `m_visible`，支持隐藏态按 `C` 复制），同时保留调用侧的 `enabled && userEnabled` 门控。
2. **分层窗口预热**：
   - 新增 `PrepareLayeredWindow(HWND owner)`：在 `OverlayWindow::Show()` 预创建隐藏工具窗和 32bpp DIB 并清零透明，消除首次亮出闪烁。
3. **当前显示器边界定位**：
   - `RenderLayeredWindow(HWND owner, RECT monitorBounds, RECT cropRect)` 接收通过 `MonitorFromPoint(m_currentPoint, MONITOR_DEFAULTS TO NEAREST)` 查得的当前监视器 `rcMonitor`（fallback 为 `screenRect`），调用 `ScreenshotComputeMagnifierPanelPos` 定位（扣除阴影外边距）。
4. **GDI+ 32bpp PARGB 现代化卡片渲染**：
   - 修复原 GDI `DrawTextW` 在 `ULW_ALPHA` DIB 上写 alpha=0 导致的渲染瑕疵，统一改用 GDI+ `Bitmap(w, h, stride, PixelFormat32bppPARGB, pixels)` + `Graphics` 绘制（同 `ScreenshotShortcutHints` 方案）：
     - **真圆角 + 柔和外阴影**：阴影留白 `shadowMargin = 8` 逻辑像素、圆角 `8px`、深色卡片底 `#1E1E22` 与 1px 细边框；
     - **均方放大网格（保持 `15×9` 比例）**：每个采样格等宽等高整数像素（`12×12` 逻辑像素，总预览 `180×108`，面板内容宽 `188px`），彻底删除旧的重复网格线循环；
     - **自适应高反差中心像素框与十字准星**：根据 `m_currentColor` 亮度自动选用黑/白高反差描边与准星色，在任意颜色界面上清晰可见；
     - **可折叠坐标行**：`m_showCoord == false` 时动态收缩面板高度，不留空白；`m_relativeCoord && !IsRectEmpty(&m_cropRect)` 时显示相对选区左上角偏移（如 `X: 120  Y: 45 (相对)` / `X: 120  Y: 45 (Rel)`，全局模式显示 `X: 1920  Y: 1080`）；
     - **全宽自适应采样色条**：底部彩色色条直接填充当前采样色 `m_currentColor`，文字按 WCAG 相对亮度自动反黑/反白，并启用 `StringTrimmingEllipsisCharacter` 彻底防止长文本裁切；
     - **底部精简操作提示行**：中文 `C 复制 · Shift 切格式` / 英文 `C Copy · Shift Format`。

---

### 4. `OverlayWindow` 交互集成

#### [MODIFY] [OverlayWindow.h](../../src/screenshot/OverlayWindow.h)
#### [MODIFY] [OverlayWindow.cpp](../../src/screenshot/OverlayWindow.cpp)
1. **成员变量**：
   - `ScreenshotCursorNudgeState m_cursorNudgeState;`
   - `ScreenshotShiftTapState m_shiftTapState;`
2. **启动即亮出取色器**（`Show()`）：
   - 在 `ScreenshotMode && hoverMagnifierEnabled` 下预热 `m_hoverMagnifier.PrepareLayeredWindow(m_window)` 并立即对当前 `cursorPt` 刷新一次 `Hover` 态取色器（不再等待鼠标移动或智能检测返回）。
3. **统一 `UpdateHoverMagnifierForPoint`**：
   - 接入 `ScreenshotEvaluateColorPickerVisibility`：
     - `showPanel == true`：设置当前点所在屏 DPI，采样 + `RenderLayeredWindow`（传入当前监视器 `rcMonitor`）；
     - `showPanel == false && sampleBackground == true`：隐藏分层窗并仅执行 `m_hoverMagnifier.UpdateColorSample(...)`；
     - `showPanel == false && sampleBackground == false`：隐藏分层窗并清空缓存。
   - 新增辅助 `IsPointOverScreenshotToolbarUi(POINT pt) const`：综合 `HitTestScreenshotToolbar(pt, cmd)` 与 `m_screenshotToolbarAvoidRectsLocal`（转换屏幕坐标）判定，光标移到工具栏/二级面板上自动隐藏取色器。
4. **`Hover` 方向键 1px 移动物理光标**：
   - 在 `WM_KEYDOWN` 的 `m_state == OverlayState::Hover` 分支处理 `VK_UP/DOWN/LEFT/RIGHT`（无 Ctrl/Shift/Alt）：
     - `m_cursorNudgeState.OnKeyDown(vk)` → 得 `(dx, dy)`；
     - 调用 `GetPhysicalCursorPos` + 夹取至 `ScreenshotEditorScreenRect(m_editorState)` + `SetPhysicalCursorPos`；
     - 立即更新 `m_editorState` 鼠标坐标、`UpdateHoveredWindow(newPt)`、`UpdateHoverMagnifierForPoint(newPt, ..., /*force=*/true)`、辅助十字线与快捷键提示状态。
   - `DragCreate` 分支**不处理**方向键（明确禁用）。
5. **`DragCreate` 与 `Adjust` 拖边持续显示并锚定**：
   - 移除 `WM_LBUTTONDOWN` 进入 `DragCreate` 时隐藏取色器的代码；
   - `WM_MOUSEMOVE` 的 `DragCreate` 分支实时更新取色器；
   - `WM_MOUSEMOVE` 的 `Adjust` 拖拽调整分支使用 `ScreenshotResolveMagnifierSamplePoint` 将采样锚点锁在正在拖动的选区边/角。
6. **`WM_KEYUP` 与 `Shift` Tap 切格式 / `Shift+P` 切坐标 / `M` 通用 / `C` 防误清**：
   - 删除 `Ctrl+Shift+C` 分支；
   - `WM_KEYDOWN` 接入 `m_shiftTapState.OnKeyDown(...)`；在 `WM_LBUTTONDOWN`、`WM_RBUTTONDOWN`、`WM_KILLFOCUS`、状态切换时调用 `m_shiftTapState.Disarm()` 与 `m_cursorNudgeState.Reset()`；
   - 新增 `case WM_KEYUP:`：处理方向键释放 `m_cursorNudgeState.OnKeyUp(vk)` 与 `VK_SHIFT` 释放 `m_shiftTapState.OnKeyUp(vk, eligible)`；触发切格式时调用 `GetNextHoverColorFormat` → `m_hoverMagnifier.SetFormatIndex` → `FlushScreenshotToolSettingsIfDirty()` → `UpdateHoverMagnifierForPoint(..., /*force=*/true)`；
   - 在 `Hover` 和 `Adjust` 均支持：
     - `Shift+P`：切换 `relativeCoord` → `FlushScreenshotToolSettingsIfDirty()` → 强制刷新取色器（`Adjust` 下额外 Toast 提示全局/相对坐标）；
     - `M`：切换 `userEnabled` 并即时隐藏/恢复取色器；
     - `C`：仅在 `copiedColor == true` 时才执行 `ClearSmartHoverSelection`（`Hover` 直接复制关闭，`Adjust` 弹 `已复制颜色值 / Color Copied` Toast）；无有效颜色时不再误清自动选框。

---

### 5. 双语快捷键提示同步

#### [MODIFY] [ScreenshotShortcutHints.h](../../src/screenshot/ScreenshotShortcutHints.h)
#### [MODIFY] [ScreenshotShortcutHints.cpp](../../src/screenshot/ScreenshotShortcutHints.cpp)
#### [MODIFY] [OverlayWindowScreenshot.ToolbarRender.cpp](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp)
- `Hover` 阶段提示行更新：
  - 新增：`移动光标` / `Move cursor` → `方向键` / `Arrows`；
  - 当 `colorPickerEnabled && colorPickerUserEnabled`（不再要求 `hasSmartRect`）：
    - `复制颜色` / `Copy color` → `C`；
    - `切换颜色格式` / `Switch color format` → `Shift`；
  - 当 `colorPickerEnabled`：
    - `开关取色器` / `Toggle color picker` → `M`。
- `Adjust` 阶段提示行更新：
  - 当 `colorPickerEnabled && colorPickerUserEnabled`：
    - `复制颜色` / `Copy color` → `C`；
    - `切换颜色格式` / `Switch color format` → `Shift`；
    - `切换坐标模式` / `Toggle coord mode` → `Shift+P`（在开启坐标显示时展示）；
  - 当 `colorPickerEnabled`：
    - `开关取色器` / `Toggle color picker` → `M`（彻底移除 `Ctrl+Shift+C`）。
- 如 `ScreenshotHintContext` 新增字段（`colorPickerShowCoord`），同步纳入 `m_screenshotHintSpriteCache` 的 `contextKeyMatch` 键比对。

---

### 6. 契约测试与文档同步

#### [MODIFY] [test_screenshot_editor_state_contract.cpp](../../tests/test_screenshot_editor_state_contract.cpp)
- 同步更新 `ScreenshotBuildHintRows` 的 `Hover` / `Adjust` 英文与中文断言（校验 `方向键 / Arrows`、`Shift`、`M`、`Shift+P`，并断言不再出现 `Ctrl+Shift+C`）。
- 新增独立契约测试节：
  1. `ScreenshotColorFormat` 4 档循环与格式输出（含真实 RGB→HSL 黑/白/灰/纯红/纯绿/纯蓝/中间色校验）；
  2. `ScreenshotCursorNudgeState` 单向/对角线/反向抵消/释放/重置；
  3. `ScreenshotShiftTapState` 正常 Tap、长按重复键抑制、`Shift+C`/`Shift+D`/`Shift+P`/`Shift+方向键`/鼠标拖拽/失焦撤防；
  4. `ScreenshotEvaluateColorPickerVisibility` 全阶段矩阵（`Hover` 无 `smartRect`、`DragCreate`、`Adjust` 选区内/±4px 边界/选区外后台采样/工具栏悬停/绘制工具）；
  5. `ScreenshotResolveMagnifierSamplePoint` 各拖边/拖角锚点计算；
  6. `ScreenshotComputeMagnifierPanelPos` 多屏错位、负坐标屏、贴边翻转与夹取。

#### [MODIFY] [test_startup_registration_contract.cpp](../../tests/test_startup_registration_contract.cpp)
- 更新 `hoverMagnifierColorFormat` 版本化迁移测试（无版本键 `0/1/2/3/4/5 → 0/0/1/0/0/3`，带 `hoverMagnifierFormatVersion: 2` 保留 `0..3` 并夹取越界值）及 `hoverMagnifierRelativeCoord` 读写往返测试。

---

## Verification Plan

### Automated Tests
1. 构建 `ZenCrop` 主程序目标及 `test_screenshot_editor_state_contract`、`test_startup_registration_contract`、`smoke_zencrop_screenshot`、`smoke_zencrop_core`；
2. 运行 `test_screenshot_editor_state_contract` 与 `test_startup_registration_contract` 核查全部用例通过；
3. 运行 `rtk pwsh -NoProfile -File scripts/check_architecture.ps1 -Stage P6`（要求 16/16 规则全通过，含基线版本号 `3.7.5`）；
4. 运行 `rtk pwsh -NoProfile -File scripts/check_i18n_literals.ps1`（要求零裸 CJK 违规）。

### Manual Verification（实机手工验收矩阵，代码完成后仍须用户实机签收）
1. **默认关闭确认**：全新配置下设置页「启用取色器」默认未勾选；勾选开启后进入截图。
2. **首次自动选框（`Hover`）体验**：
   - 启动截图不移动鼠标即看到圆角阴影取色器（即便停在空白桌面无智能选框）；
   - 按 `↑↓←→` 与斜向组合键（如同时按 `↑` + `→`）确认光标每次精确走 1 物理像素，放大镜与中心采样色实时同步无滞后；
   - 单按 `Shift` 在 `#HEX → HEX → RGB → HSL` 间循环切换，底部提示与格式实时更新；按 `C` 复制并关闭，重新截图确认上次格式已持久化；
   - 按 `M` 临时隐藏/恢复取色器；按 `Shift+P` 切换全局/相对坐标。
3. **`DragCreate` 与 `Adjust` 体验**：
   - 按住左键拉框期间方向键不移动光标，放大镜持续跟随拖拽角点辅助对齐；
   - `Adjust` 阶段确认 `Shift+C`（OCR 复制）、`Shift+D`（贴图）、`Shift+方向键`（单边内缩）、`Ctrl+Shift+Z`（重做）均**不会误切颜色格式**；
   - 拖选区边/角时放大镜锁定被拖动边缘；鼠标悬停在工具栏或浮层上时取色器自动隐藏；移出选区超过 4px 时隐藏面板但按 `C` 仍可复制鼠标下像素颜色。
4. **多屏 / 高 DPI / 负坐标屏**：
   - 100% / 150% / 200% DPI 及上下错位双屏边缘移动光标，确认圆角卡片无裁剪、无模糊、不跑出当前显示器边界；
   - 中/英文切换下悬浮快捷键提示面板与取色器底部提示条完整无截断。
