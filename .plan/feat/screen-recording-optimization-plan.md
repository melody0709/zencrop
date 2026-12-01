# ZenCrop 屏幕录像模块深度优化与参考能力移植方案（对标 Snow Shot）

> **v3.6.5 状态**：本版实现与实测见 §5、§6 及 [录制验证与待验项](./screen-recording-integration-plan.md#39-v365-验证与待验)。§1–§4 记录优化前的诊断与备选方案。初始 4K→1080p 短测的私有内存为 742.84–774.41 MiB，工作集为 512.92–544.01 MiB。
>
> **参考项目**：Snow Shot 的录制相关目录按 GPL-3.0-or-later 授权，供状态机、算法与交互研究。录制代码在 ZenCrop 独立实现。 [上游许可](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/LICENSE.md)

---

## 0. Clean-Room 与仓库架构护栏（实施前置约束）

实查 [AGENTS.md](../../AGENTS.md)、[CMakeLists.txt](../../CMakeLists.txt)、[check_architecture.ps1](../../scripts/check_architecture.ps1)、[architecture-baseline.json](../refactor/architecture-baseline.json) 与 `build/artifacts/diagnostics/architecture-guard.json`，所有后续优化严格受以下约束：

1. **GPL-3.0 Clean-Room 隔离**：严禁复制、直译或链接 `snow-shot` 的 Rust/C++/HLSL 源码、Qt 资产，亦严禁静默引入 `x264`/`x265` 等 GPL 库。所有改进均须基于 ZenCrop 既有 **C++23 (`/std:c++latest`) + Windows SDK (D3D11/DXGI/WGC/WASAPI/Media Foundation/WIC) + 仓内 MIT/BSD 库 (`libwebp`, `miniz`)** 自主实现。
2. **头文件扇入已达 `39 / 39` 硬顶线**：
   - `architecture-guard.json` 显示 `maxHeaderDirectIncluders = 39`（上限 `39`，`src/core/GdiHandles.h` 当前恰好 **39 个直接包含者**，`src/core/WideFormatNumbers.h` 同样处于满额高危位）。
   - **硬性禁令**：任何优化新增的 `.cpp`/`.h` **严禁** 新增 `#include "core/GdiHandles.h"` 或 `#include "core/WideFormatNumbers.h"`。数值格式化一律用 `<format>`（`std::format`）；新 TU 的 Win32/GDI 对象优先放进已有包含者（如 [ScreenshotSession.Recording.cpp](../../src/screenshot/ScreenshotSession.Recording.cpp)）或使用本地轻量 `std::unique_ptr` 自定义删除器（注意 `gdiManualReleases = 123`，亦不可新增裸 `DeleteObject`/`DeleteDC`）。
3. **分层单向与既有测试复用**：
   - 保持 `L1 (src/window/) -> L0 (src/core/)` 与 `L3 (src/screenshot/) -> L1/L0` 严格单向（`moduleInversionEdges = 0`，`moduleMutualPairs = 10`）；优化优先落在 `src/window/`、`src/screenshot/` 既有文件及少量独立内部组件，避免新增未在 `$script:LayerMap` 和 `AGENTS.md` 登记的 `src/` 子目录。
   - 新增单元测试并入 [tests/CMakeLists.txt](../../tests/CMakeLists.txt) 既有契约目标（如 [test_annotation_renderer_registry_contract.cpp](../../tests/test_annotation_renderer_registry_contract.cpp) 与 `test_startup_registration_contract.cpp`），禁止测试直接编译 `src/**/*.cpp`。
4. **`libwebp.lib` 真实符号边界（二进制核验事实）**：
   - 经 `lib /list third_party/imagecodecs/libwebp/lib/libwebp.lib` 实测，仓内 `libwebp.lib` 仅编译了 `dec/`、`dsp/`、`utils/`、`enc/`、`sharpyuv/`，**并未包含 `libwebpmux`（无 `WebPAnimEncoderNewInternal` 等符号，尽管 [mux.h](../../third_party/imagecodecs/libwebp/include/webp/mux.h) 存在于头文件目录）**。
   - 因此落地 Animated WebP 时有两条合规路径：① **直接复用既有 `WebPEncode` + ~80 行自研纯 C++23 RIFF `WEBPVP8X`/`ANIM`/`ANMF` 分块封装器**（**0 第三方构建改动、0 新增依赖**）；② 如需 `WebPAnimEncoder` 帧间优化，需重新编译补充 `libwebpmux.lib`。本计划优先采用 **路径 ①**。
5. **HLSL 着色器工具链核验事实**：
   - 本机 Windows SDK 10.0.26100 已安装 `fxc.exe` 且系统目录内置 `D3DCompiler_47.dll`。GPU Shader（面积平均缩放 / HDR BT.2390 / Masked Cursor）可在构建期或离线用 `fxc` 生成 `constexpr unsigned char[]` 头文件（零运行时编译开销与 DLL 风险），可选保留 `LoadLibraryExW(L"d3dcompiler_47.dll", ..., LOAD_LIBRARY_SEARCH_SYSTEM32)` 调试回退。
6. **双语与配置持久化铁律**：
   - 所有新增 UI 文本必须具备 EN/ZH 双语且通过 `scripts/check_i18n_literals.ps1`；所有新增持久化字段进入 `src/core/Settings.h/.cpp` 的 `SectionTable` 读写与 `CommitSettingsPatch`；保持 `CMAKE_CXX_STANDARD 23`（禁止手写 `/std:c++23`）。

---

## 1. 现网代码深度诊断：ZenCrop vs Snow Shot 全维度对照

逐行对照 ZenCrop 已实施源码与 `snow-shot` 后，现状差距集中在以下 **8 个核心维度**：

| 维度 | ZenCrop 优化前实现 | 参考项目 `snow-shot` 对照实现 | 核心差距与优化收益 |
|---|---|---|---|
| **1. H.264 编码与 GPU 零拷贝** | [ScreenRecording.cpp#L709](../../src/window/ScreenRecording.cpp#L709) 写死 `allowHardware = output.codec != Codec::H264 && mf.createAttributes`，且第 715 行试软件回退时会把 `allowHardware = false` 写死，使 AV1 回退源 MP4 同样丢失硬编。全程没有 `IMFDXGIDeviceManager`，每帧都 `CopySubresourceRegion -> staging -> Map -> Nv12Converter -> MFCreateMemoryBuffer`。 | [direct_gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/direct_gpu.rs) + [gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gpu.rs) + [gpu_startup.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/gpu_startup.rs)：所有 H.264/HEVC 优先硬编、4 帧真实发包探测、D3D11 表面直接喂编码器（`LIVE_CAPACITY = 5`）、静止桌面复用已缩放 `desktop_output`。 | **P0 核心瓶颈**：去掉 4K CPU `Map` 与 `memcpy`、启用硬件 H.264 后，1080p/60fps 帧耗时与 CPU/内存占比将断崖式下降。 |
| **2. 缩放质量与竖屏分辨率** | [ScreenRecording.cpp#L149](../../src/window/ScreenRecording.cpp#L149) `Nv12Converter` 与 `ScreenGifWriter.cpp` 全采用**最近邻采样**；[ScreenRecording.cpp#L58-L62](../../src/window/ScreenRecording.cpp#L58-L62) `FitVideoSize` 固定按横向盒子限制，导致 `1080×1920` 竖屏选区在 `1080p` 上限下被压成 **`606×1080`**。 | [recording_resize.hlsl](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/recording_resize.hlsl)（`RGBA16F` 中间缓冲两趟可分离面积平均 + 旋转坐标）；[screenrecordinggeometry.cpp#L298-L307](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordinggeometry.cpp#L298-L307) 横竖自适应转置上限。 | 消除 4K→1080p/540p 小字发虚与笔画闪烁；竖长屏/手机模拟器录制清晰度直接翻倍（`606×1080 -> 1080×1920`）。 |
| **3. 内存复用与 4K 工作集** | 4K→1080p 短测私有内存 **`742.84–774.41 MiB`**。原因：在 4K 原图尺度同时持有 `clean`（31.6 MiB）+ `RecordingJob::annotationPixels`（31.6 MiB）+ `RecordingJob::effectPixels`（31.6 MiB）+ `RecordingCanvas::transparent_`（31.6 MiB）+ 4K DIB + 4K staging + 软件 MF lookahead + 每帧 `mf.createBuffer` 堆分配。 | 在 GPU 阶段先把桌面缩放到目标尺寸（`1080p` 仅 **7.9 MiB**，为 4K 的 1/4），且特效按 `64×64` 瓦片局部上传、编码缓冲池复用（[direct_gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/direct_gpu.rs)）。 | 预计将 4K 录屏私有内存从 ~770 MiB 压回 **200–350 MiB** 量级，降低 30 分钟长录换页风险。 |
| **4. 采集后端、HDR 与跨屏** | [ScreenRecording.cpp#L674-L676](../../src/window/ScreenRecording.cpp#L674-L676) 遇到 Active HDR 显示器直接返回 `UnsupportedDisplay`；仅使用 WGC（无 DXGI Duplication 主路，无 GDI 兜底）；`GetScreenRecordingMonitor` 拒绝一切跨双屏选区。 | [duplication_gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/platform/windows/duplication_gpu.rs)、[wgc/gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/platform/windows/wgc/gpu.rs)、[tonemap_cs.hlsl](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/platform/windows/tonemap_cs.hlsl)、[capture_policy.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/capture_policy.rs)：先裁剪选区再做 BT.2390 Tonemap，DXGI/WGC/GDI 自动降级，多屏混合支持。 | 复用 ZenCrop 已有 [DisplayHdrCaptureBackend.cpp](../../src/window/DisplayHdrCaptureBackend.cpp) LUT/算法，全面放开 HDR 显示器与跨屏录制，并补足多后端韧性。 |
| **5. GIF 编码效率与 WebP 动图** | `ScreenGifWriter.cpp` 每帧都用 WIC 对全图重算 256 色调色板 + 全幅 LZW；更关键的是 [ScreenRecording.cpp#L475-L528](../../src/window/ScreenRecording.cpp#L475-L528) 在画面完全静止时**仍按固定帧率拆成 `start..start+1` 逐帧写出**，仅在桌面静止时也在 10fps 下全量重算调色板写全帧，且硬限 60 秒；无 WebP 动图。 | [gif_encoder.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gif_encoder.rs) + [gif_palette.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gif_palette.rs)（RGB 前置差分最小脏矩形 + `DisposalMethod::Keep` + 32³ 直方图误差阈值 Median-Cut 稳态调色板）；支持真彩 Animated WebP / APNG。 | 静止画面写 GIF 实现近 0 增量体积；滚动/输入场景 GIF 体积预计下降 **50%–85%** 且文字不闪烁；接入 WebP 解锁真彩与长动图。 |
| **6. 线程模型、AV1 与故障自愈** | 抓帧、合成、转换、编码、WASAPI `Pump` 全部**单线程串行**在 [CaptureFrames](../../src/window/ScreenRecording.cpp#L348-L541) 运行。AV1 强依赖用户自己配置系统 `PATH` 中的 `ffmpeg.exe` 且 `-loglevel error` 无百分比进度条（[ScreenRecordingAv1.cpp#L11-L50](../../src/window/ScreenRecordingAv1.cpp#L11-L50)）。无录中 GPU 故障转软件分段拼接，无普通 MP4 强杀 `.recovery` 索引。 | [capture_queue.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/capture_queue.rs)（2 帧邮箱解耦）+ [streaming/recovery.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/streaming/recovery.rs)（分段自愈拼接）+ [recordingrecovery.h](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/recordingrecovery.h)（原子 `.recovery` 清单）。 | 消除编码/GIF 量化抖动引起的抓帧卡顿与音频缺口；提升 AV1 可用性与可取消进度可见性；防止长录意外中断血本无归。 |
| **7. WASAPI 音频工程完备性** | [ScreenRecordingAudio.cpp](../../src/window/ScreenRecordingAudio.cpp)：未用 `AUDCLNT_STREAMFLAGS_EVENTCALLBACK`；无独立源 `-24..+24 dB` 增益与防爆音斜坡；无实时电平与削波检测；无 `IMMNotificationClient` 热插拔自动重连（拔耳机或切默认设备会 `winrt::check_hresult` 抛异常中断录制）；`Capacity=48000`；长录直接把包贴到 `Frames(qpc)` 上，存在声卡晶振与 QPC 微漂移产生周期性 1–2 样本重叠/缺失风险。 | [wasapi_source.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/platform/windows/wasapi_source.rs) + [notification.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/platform/windows/notification.rs) + [control.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/control.rs) + [timeline.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/timeline.rs)（20ms 增益斜坡、无锁原子峰值/削波、5–50ms 漂移线性插值微调、双独立音轨支持）。 | 支撑 **30 分钟长录零口型漂移与无杂音**；拔插蓝牙/USB 耳机不断录；提供可视化的音频反馈与录中静音控制。 |
| **8. UI、输入特效与后处理** | • 边框用 `COLOR_HIGHLIGHT` 单色画刷（[ScreenshotSession.Recording.cpp#L133](../../src/screenshot/ScreenshotSession.Recording.cpp#L133)）且向内占用 3px 录区边缘（`L446-455`），缺整框拖动柄；<br>• 缺 3 秒倒计时、中心状态浮牌、左右贴边 20px 自动收起耳标（极窄直接失败）；<br>• 录中锁定麦/系统声开关（[OverlayWindowScreenshot.ToolbarRender.cpp#L3390](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp#L3390)）；工具条用 `WS_EX_APPWINDOW` + `SW_SHOW` 会抢被录窗口焦点；<br>• 无全局录屏热键；[RecordingMouseEffects.cpp](../../src/screenshot/RecordingMouseEffects.cpp) 为线性圆点戳绘，缺激光贝塞尔锥形、键盘 OSD、滚轮提示、跟随鼠标、录后裁剪与摄像头画中画。 | `screenrecordingareawindow.cpp`（3 色+1px 间隙+拖柄）、`recordingcountdownoverlay.cpp`、`recordingeffectpreview.cpp`、`screenrecordingtoolbarautohide.h`、`recordingaudiogainpopover.cpp`、`keyboard_overlay.rs`、`laser_trail.rs`、`recording_cursor.hlsl`、`follow_mouse.rs`、`deferred.rs` / `recordingtrimtoolbar.cpp`、`recordingwebcamcontrol.cpp`。 | 交互精致度、多场景可用性与教学/演示生产力对齐参考标杆，并消除 `SW_SHOW` 抢占目标窗口焦点的实用痛点。 |

---

## 2. 分期优化与移植详案（`Phase O1` → `Phase O4`）

```mermaid
flowchart LR
    O1["Phase O1: 核心链路纠偏与高 ROI 修复\n(H.264 硬编 / 竖屏转置 / GIF 差分+静帧合并 / 3色外扩边框+拖柄 / 焦点与窄屏修复)"]
    O2["Phase O2: GPU 零拷贝管线与能力扩展\n(IMFDXGIDeviceManager + 2-pass 面积平均 Shader / 目标分辨率合成 / HDR Tonemap / WebP 动图 / DXGI+GDI 后端)"]
    O3["Phase O3: 音频稳健性、异步队列与前端交互升级\n(双线程邮箱 + 事件驱动 WASAPI / 热插拔与长录插值 / 电平增益弹层 / 倒计时+侧边折叠+AV1 进度与恢复)"]
    O4["Phase O4: 演示特效与高阶工作流\n(按键 OSD + 贝塞尔激光拖尾 + Masked XOR 光标 / 跟随鼠标 / 原位裁剪工作台 / 摄像头 PiP)"]
    O1 --> O2 --> O3 --> O4
```

### Phase O1：高 ROI 核心链路纠偏与零风险增强（推荐最先落地）
> **目标**：不拆大架构、不改 L1/L3 模块边界，集中修掉影响最大、实现成本最低的编码、清晰度、GIF 体积与边框/交互问题。

1. **`O1.1` 解锁 H.264 硬件编码与修复 `allowHardware` 状态污染（L1：`ScreenRecording.cpp`）**：
   - 将 [ScreenRecording.cpp#L709](../../src/window/ScreenRecording.cpp#L709) 的 `allowHardware` 从仅限非 H.264 改为**由用户设置或默认开启（`H264 / HEVC / AV1` 均优先尝试 `MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS`）**；新增设置项 `recordingPreferHardwareEncoder`（默认 `true`）。
   - 修复第 711–726 行逻辑：先对请求的 `output.codec` 跑 8 帧写入 + 解码探针（保留传入值，不覆写后续回退开关）；若 AV1 原生探测失败转为录 H.264 中间源（`av1-source.mp4`），对 H.264 独立按 `preferHardwareEncoder` 再探测一次（硬编失败再落软件 H.264），不再因 AV1 MFT 不支持而被连带禁止硬件 H.264。
   - **收益**：消除常用 H.264 录制被迫纯 CPU 软编造成的风扇狂转与 1080p/60fps 丢帧。

2. **`O1.2` `FitVideoSize` 竖屏自适应转置与奇偶对齐防裁剪（L1：`ScreenRecording.cpp`）**：
   - 将 [ScreenRecording.cpp#L58-L62](../../src/window/ScreenRecording.cpp#L58-L62) 的 `FitVideoSize` 改为对标 [screenrecordinggeometry.cpp#L282-L307](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordinggeometry.cpp#L298-L307)：
     - 定义横向盒基准 `(maxLongSide = heightLimit * 16 / 9, maxShortSide = heightLimit)`（如 `1080p -> 1920×1080`，`540p -> 960×540`）。
     - 若选区高度大于宽度（`height > width`），自动转置上限盒为 `(maxShortSide, maxLongSide)`，再取 `min(1.0, limitW / width, limitH / height)` 并向下偶对齐（`& ~1u`）。
     - 同时更新 [ScreenshotSession.Recording.cpp#L33](../../src/screenshot/ScreenshotSession.Recording.cpp#L33) 与 `ScreenRecordingOutputFits` 校验逻辑。
   - **收益**：`1080×1920` 竖屏/手机窗口录制不再缩水成 `606×1080`，保持原生清晰度。

3. **`O1.3` GIF 静止帧延时合并 + 预量化差分脏矩形 + 稳定调色板（L1：`ScreenGifWriter.*`、`ScreenRecording.cpp`）**：
   - **静止帧合并（[ScreenRecording.cpp#L475-L528](../../src/window/ScreenRecording.cpp#L475-L528)）**：
     - 在 `CaptureFrames` 中引入 `contentChangedThisSlot` 判定：当 `!freshFrame && compositeResult != Changed`（既无桌面新帧，也无鼠标/批注变动）时，**不写出新帧，仅向后推移 `pending.end = slot + 1`**（上限例如连续 650s 防 16-bit GIF 厘秒溢出，超限再切一帧）。只有当桌面发生改变、特效/批注改变、暂停或结束时，才将 `pending` 一次性连同累计时长刷入编码器。
   - **Clean-Room 差分脏矩形 + 稳定 Median-Cut 调色板（重构动图写入器 [ScreenAnimationWriter.cpp](../../src/window/ScreenAnimationWriter.cpp)，复用 `zencrop_core` 标准库、不引入三方 GIF 库）**：
     - 在调用方/写入器内部维护上一帧的已编码参考 RGB（`previousRgb_`）与当前调色板（最多 `255` 色 + 保留索引 `255` 为透明色，色数根据 `quality` 映射为 `16..255`）。
     - 每写入变化帧时先统计与 `previousRgb_` 差异像素的最小脏边界框 `(left, top, right, bottom)` 及 `32×32×32` 颜色直方图：若**完全无差异**，仅延长上一帧或输出 `1×1` 透明占位；若当前调色板对差异像素的 RMS 误差 ≤ 8、最差桶误差 ≤ 32 且未出现更暗/更亮新极值，**直接复用现成调色板**不重建（彻底杜绝静物颜色边缘抖动）；仅在超阈值时执行 Median-Cut 重建。
     - 通过 WIC `IWICBitmapFrameEncode` + 元数据 `/imgdesc/Left`, `/imgdesc/Top`（`WICMetadataQueryWriter`）与 `/grctlext/Disposal = 1`（Do not dispose / Keep）及 `/grctlext/TransparentColorFlag = TRUE` + `/grctlext/TransparencyIndex = 255` 写出增量小块帧（或在验证 WIC 局部帧写入开销后，视实测吞吐直接用自研 80 行 GIF89a LZW 流写入代替 WIC `InitializeFromBitmap` COM 往返）。
     - **解除 60 秒硬卡**：将 `gifLimit` 从写死 `60 * fps` 改为可配置上限（设置支持 `60s / 120s / 无限制`，默认提示 60s 可选放宽）。

4. **`O1.4` 边框三态外扩 1px 隔离缝 + 整框拖移抓手 + 焦点不抢占（L3：`ScreenshotSession.Recording.cpp`、`PinnedAnnotationToolbarWindow.cpp`）**：
   - **彻底解决边框内侵 3px 与单色**：
     - 将 [ScreenshotSession.Recording.cpp#L130-L137](../../src/screenshot/ScreenshotSession.Recording.cpp#L130-L137) `WM_PAINT` 的 `COLOR_HIGHLIGHT` 改为按 `host.GetRecordingState()` 着色：Ready `#4096FF`、Recording `#F5222D`、Paused/Starting `#FAAD14`（支持 `WM_APP_RECORDING_CHANGED` / 状态切换即时重绘）。
     - 修正 `Place()` 几何（`L446-455`）：内镂空矩形向**外**再留 `1px` 物理像素透明隔离缝，边框窗口本身只画在 `[selection.left - borderWidth - 1, selection.left - 1)` 等外圈 4 条边，**绝对不与被录制像素重叠任何 1px**（为后续 GDI 兜底与 DPI 奇偶取整铺平道路）。
   - **增加整框拖移抓手（参考 `RecordingRegionDragHandle`）**：
     - 在准备态（`Ready`）边框外沿（如右下外侧贴靠 `16×16 DIP` 或顶部居中小条）或按住边框特定拖拽区时显示十字移动光标，通过 `GetCursorPos` **物理像素增量**整体平移 `selection` 并夹取在当前屏幕（或允许顺滑跨屏到另一副屏工作区）+ 同步移动 `RecordingCanvas` 与 `toolbar`。
   - **保护被录制窗口输入焦点**：
     - 给录制态的 `PinnedAnnotationToolbarWindow`（`m_recording != nullptr`）保留无框工具条特性同时改为 **`WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE`** + `ShowWindow(..., SW_SHOWNOACTIVATE)`（不再用抢焦点的 `WS_EX_APPWINDOW` + `SW_SHOW`），防止录制中点「暂停 / 关声音 / 开关光标」时把 IDE、终端或游戏窗口的焦点抢走；若仍需任务栏可见，仅在无可见工具窗交互需要时通过主隐藏/状态提示或托盘承载（已在 `main.cpp` 实现完整托盘菜单），并把 `Ctrl+S` 升级为可配置全局热键。

5. **`O1.5` AV1 转码进度与极窄屏交互兜底（L1 + L3 + L4）**：
   - **AV1 实时转码百分比（`ScreenRecordingAv1.cpp`）**：给 `RunFfmpeg` 增加匿名管道读取 `-progress pipe:1 -stats_period 0.2` 中的 `out_time_us=`（对比总录制微秒时长），将 `0..100` 原子进度写入 `ScreenRecordingControl::exportProgress`，在工具条与设置/提示上实时显示 `"AV1 转码 42%"` 而不是干等黑盒；同时先将 `Probe` 的结果按 `(ffmpeg路径 + 修改时间 + 编码器)` 做进程级短暂缓存，避免同一会话反复重试开录都耗费数秒重探。
   - **窄屏/全屏不直接报错**：在 [OverlayWindowScreenshot.ToolbarRender.cpp#L3501-L3502](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp#L3501-L3502) 与 `RepositionAroundOwner` 中，当前在宽度极窄时仍有拒绝阈值；补充最极限宽度下的单排精简折叠按钮，全屏模式若无外侧空位则优先靠上/靠下内嵌并自动靠边收起，保证交接不失败。

---

### Phase O2：GPU 零拷贝管线、2-Pass 面积平均降采样与 HDR/WebP 拓展
> **目标**：把 CPU 内存（当前 ~774 MiB）与高分屏缩小CPU算力打下来，并正式打通 Active HDR 屏录制、Animated WebP 与 DXGI 采集后端。

1. **`O2.1` GPU 硬件缩放 + 直出 `IMFDXGIDeviceManager`（L1：`src/window/ScreenRecordingGpu.*` 纳入 `zencrop_platform`）**：
   - **核心链路改造**：
     ```
     WGC / DXGI Fullscreen Texture
         └─► CopySubresourceRegion (仅裁剪选区 rectangle 到小纹理，立刻 ReleaseFrame!)
               ├─► [若 Active HDR (R16G16B16A16_FLOAT)] Compute Shader (64KB LUT/BT.2390) → BGRA8
               └─► [若 sourceSize != outputSize] 2-Pass 可分离面积平均 Compute Shader (RGBA16F 中间层) → outputSize Texture
                     ├─► [MP4 且桌面静止无动效] 直接复用缓存输出纹理/表面
                     ├─► [MP4 + 批注/鼠标] 仅以 1080p 目标尺寸(7.9 MiB)叠加增量 Alpha 纹理，不再回读 4K (31.6 MiB)!
                     └─► [硬编 MP4 路径] VideoProcessor BGRA→NV12 → MFCreateDXGISurfaceBuffer(outputTexture) → IMFSinkWriter
     ```
   - **Media Foundation 绑定共享设备**：调用 `MFCreateDXGIDeviceManager(&resetToken, &dxgiManager)` 并 `dxgiManager->ResetDevice(device.get(), resetToken)`，写入 `IMFAttributes` `MF_SINK_WRITER_D3D_MANAGER`。探测支持后，MP4 硬编全程帧数据停留在显存，仅当硬件 MFT 拒绝或用户选择 GIF/WebP/CPU 回退时才 `Staging Map`。
   - **动态纹理表面池与降级安全**：参考 `snow-shot` [gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gpu.rs)，对硬编输出表面限制有界池容量（5–6 张 `ID3D11Texture2D`，宽高 16px/32px 对齐，可见窗口裁剪元数据 `MF_MT_MINIMUM_DISPLAY_APERTURE`）；并保留运行时 CPU 软件回退通道。

2. **`O2.2` 在目标尺寸合成与局部脏块上传（L1 + L3：`RecordingCanvas.*`、`RecordingMouseEffects.*`）**：
   - **缩减 75% 内存**：当 4K 选区输出 1080p 时，`RecordingCanvas::CompositeFrame` 不应在 `3840×2160` 尺度上跑 CPU `Snapshot::Render`！改造 `Composite` 回调契约：
     - 纯录像且 `Composite::Clean` 时，**零 `clean` 缓冲分配，零 CPU `Map`**；
     - 仅有普通矢量标注（`!snapshot->NeedsDesktop()`，即不含实时马赛克/模糊/放大镜）时，直接以目标输出尺寸（如 `1920×1080`）光栅化透明标注图层并仅在快照 `generation` 变化时上传一次到 GPU `ID3D11Texture2D`（其余帧纯 GPU Blit，0 CPU 绘制、0 全图上传）；
     - 仅有马赛克/模糊等 `NeedsDesktop()` 工具时，才按目标输出尺寸读回已缩放帧合成；
     - **移除 `effectPixels` 全幅拷贝**：参考 [direct_damage.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/direct_damage.rs) 与 [direct_gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/direct_gpu.rs) 思路，CPU 回退路径直接在输出缓冲记录 `Rows` 脏区间原地擦除还原上帧特效（避免再复制一块整帧），GPU 路径按 `64×64` 瓦片 `UpdateSubresource` 局部上传特效图层。

3. **`O2.3` 开放 Active HDR 显示器录制与三级采集后端协商（L1：`ScreenRecording.*`、`DisplayHdrCaptureBackend.*`）**：
   - 移除 [ScreenRecording.cpp#L674-L676](../../src/window/ScreenRecording.cpp#L674-L676) 对 `isActiveHdr` 的拒绝：
     - 在初始化采集会话时从 `QueryDisplayColorRegions()` 读取显示器 `isActiveHdr` 与 `sdrWhiteScale`；
     - HDR 屏下 WGC 池使用 `DirectXPixelFormat::R16G16B16A16Float`（DXGI Duplication 若为 `DXGI_FORMAT_R16G16B16A16_FLOAT` 同理），先裁出 `crop` 小纹理，再由 GPU HDR Tonemap Compute Shader（逻辑对齐 [DisplayHdrCaptureBackend.cpp#L730-L838](../../src/window/DisplayHdrCaptureBackend.cpp#L730-L838) 与 [tonemap_cs.hlsl](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/platform/windows/tonemap_cs.hlsl)）转为标准 sRGB BT.709 `B8G8R8A8` 进入缩放/编码流。
   - **采集后端与跨屏增强**：
     - 增设后端策略 `Auto (DXGI Duplication -> WGC -> GDI) / WGC / DXGI / GDI`（`DXGI_ERROR_ACCESS_LOST` 自动重建并允许回退 WGC/GDI）；
     - 取消强制单屏硬限制：若选区跨越多个不同 DPI 或不同 HDR 属性的显示器，按 [BuildMixedCapturePlan](../../src/window/DisplayHdrCaptureBackend.cpp#L759-L789) 分屏裁剪并合成为统一虚拟像素画布后再下采样（单屏维持零拷贝单路直通）。

4. **`O2.4` 新增 Animated WebP（及可选 APNG）动图输出（L1 + L3 + L4）**：
   - **零依赖 WebP 动图（`ScreenWebpWriter`）**：
     - 在 `zencrop_platform`（已有 `zencrop_core` 的 `libwebp.lib` 与 `miniz` 传递链接）利用 `WebPConfig` + `WebPPicture` + `WebPEncode` 逐帧编码变化脏块（支持 `lossy` 质量控制或屏幕文字保真模式 `lossless / near_lossless`），再以约 80 行自研 RIFF 封装器写入标准 `WEBPVP8X`（Animated + Alpha flags）+ `ANIM`（Loop 计数）+ 每帧 `ANMF`（偏移 `(x, y)`、裁切尺寸 `(w, h)`、累加时长 `duration_ms`、透明融合模式），静态时段直接累加延长前一 `ANMF` 块时长，文件末尾回写全局 RIFF 总长。
     - UI 格式菜单扩展为 **`MP4` / `GIF` / `WebP`**（后续可选加复用 `miniz` deflate 的 `APNG`），并同样沿用 `loop` 循环选项。

---

### Phase O3：音频稳健性、有界并发双线程、前端交互与异常恢复
> **目标**：打磨 30 分钟以上长录音画稳定性、补全音频可控性与热插拔自愈、引入核心防误拍倒计时与极窄屏折叠交互。

1. **`O3.1` 有界双线程解耦与独立事件驱动 WASAPI 线程（L1：`ScreenRecording.*`、`ScreenRecordingAudio.*`）**：
   - 将 [CaptureFrames](../../src/window/ScreenRecording.cpp#L348) 拆分为**采集生产者线程**与**合成/编码消费者线程**，中间通过容量 = `2` 的有界覆写信箱 (`BoundedFrameSlot`) 传递帧（含帧图像/纹理租约 + 捕获 QPC 时间戳 + 内容代次）：
     - 若编码瞬间抖动，生产者用最新到达帧原子置换未消费旧帧，既不丢掉最后一张静止界面（容量留有余量），也绝不无限制队列膨胀。
     - 编码消费者按独立有理数输出时钟 (`RationalOutputClock`, 精确 integer 100ns 算术) 定时拉取最近到期帧，卡顿时自然跳帧不产生“快进爆发”。
    - **音频独立线程**：[ScreenRecordingAudio::Open](../../src/window/ScreenRecordingAudio.cpp#L20-L39) 可为每路音源启用 `AUDCLNT_STREAMFLAGS_EVENTCALLBACK`，由独立线程排空包写入有界时间线缓冲。是否解耦由长录和阻塞测量决定。零帧包可直接返回。非空但时间戳领先的包仍须等相应的暂停／避录状态可用后再混入。 [WASAPI 包消费契约](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiocaptureclient-getbuffer)

2. **`O3.2` 音频专业化：增益斜坡、电平/削波表、热插拔重连与长录漂移校准（L1 + L3）**：
   - **独立源增益与 20ms 平滑斜坡（Clean-Room 借鉴 [control.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/control.rs)）**：
     - 系统声与麦克风分别支持 `-24..+24 dB` 增益（持久化至 `ScreenshotSettings`），调增益时在 `SampleRate / 50`（960 样本 / 20ms）内做线性斜坡插值，彻底消除手动拖动音量滑块引起的阶跃爆音；两路混音改用软限幅/带防饱和指示替代粗暴直接截断；增设 `recordingSeparateAudioTracks` 选项可写双独立 AAC 流（Track 0 系统声 / Track 1 麦克风）。
   - **原子峰值电平与削波检测**：
     - 音频线程在每段处理后通过 64-bit 原子字打包发布 `peak (16-bit) + clipped (1-bit) + status (3-bit) + ms_timestamp`，UI Hover 时以 30ms Timer 无锁读取展示并清零区间峰值，无任何音频数据拷贝。
   - **设备热插拔与默认设备切换重连（借鉴 [notification.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/platform/windows/notification.rs)）**：
     - 注册轻量 COM `IMMNotificationClient` 监听 `OnDefaultDeviceChanged` / `OnDeviceRemoved` / `OnDeviceStateChanged` 并唤醒音频线程，遇到 `AUDCLNT_E_DEVICE_INVALIDATED` 时按指数退避（100ms → 2s）重连并期间向时间线注入静音断层标记，**禁止仅因拔插耳机就让 20 分钟录像报错中止**。
   - **30 分钟长录防晶振漂移（借鉴 [timeline.rs#L64-L200](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/timeline.rs#L64-L200)）**：
     - 为每路音源记录连续期望样本游标 `nextFrame_`；仅当物理时间戳与期望游标偏差超过 `5ms` 容差（且 `< 50ms` 重置阈值）时，对该包做单样本线性插值拉伸/压缩（`±1` 样本），偏差 ≥ `50ms` 时判定为断流重同步，兼顾顺滑无咔嗒声与长达数小时零音画偏移。
   - **UI 解禁录中静音 + `RecordingAudioMeterPopup`**：
     - 修改 [OverlayWindowScreenshot.ToolbarRender.cpp#L3390](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp#L3390) 使系统声/麦克风在 `Recording`/`Paused` 态也可一键静音（仅通过原子音量倍率置 0，不关闭底层 WASAPI 流以免停流后再开失步）；Hover 音源按钮 `150ms` 弹出自绘 `180×36 DIP` `RecordingAudioMeterPopup` 分层窗（轨道背景实时跳动绿/红电平，叠加 `-24..+24 dB` 滑块与 `0 dB` 刻度）。

3. **`O3.3` 前端仪式感与防遮挡工作流升级（L0 + L3 + L5）**：
   - **`88×88 DIP` 居中圆形倒计时（`RecordingCountdownWindow`）**：可选 `0s / 3s / 5s` 开录倒计时（参考 [recordingcountdownoverlay.cpp](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/recordingcountdownoverlay.cpp)），升级 [ScreenshotSession.cpp#L35-L97](../../src/screenshot/ScreenshotSession.cpp#L35-L97) 现有倒计时控件，使用 `WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE` + GDI+ 抗锯齿圆环与缩放数字，期间选区边框保持琥珀色 `#FAAD14` 且可随时取消。
   - **开录前中心轻量状态浮牌**：当工具条较远、隐藏或录制较大区域时，在选区正中显示鼠标完全穿透的小型深色半透明浮牌（展示当前 `MP4 / GIF / WebP` + 麦克风/系统声开关红绿状态，选区不足时自动隐藏，开录后立即隐藏）。
   - **左右屏边 `20px` 自动折叠耳标（`AutoHide`）**：借鉴 [screenrecordingtoolbarautohide.h](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordingtoolbarautohide.h)，当工具条开启自动隐藏或全屏/贴屏左/右缘 `<= 16px` 且无弹层展开、无拖拽调整时，延时 `200ms` 收缩为贴边 `20px` 宽圆角触发耳标；Hover `100ms` 自动展开，防止录全屏工具栏挡住操作界面。
   - **全局录屏热键 & 录完快捷动作**：在 `HotkeySettings`（默认留空）增补 `screenRecord` / `screenRecordPause` / `screenRecordStop` 经 [main.cpp](../../src/main.cpp) 派发；录制保存成功后除轻提示 Toast 外，可选提供快捷「打开目录 / 复制文件 / 立即贴图回屏调试」（并支持保存默认关闭音频/特效偏好的持久字段）。

4. **`O3.4` AV1 按需下载生态、分段软件回退与 `.recovery` 崩溃恢复（L1 + L3 + L4）**：
   - **AV1 零门槛供给**：若本机无硬件 AV1 MFT 且 `PATH` 无 `ffmpeg.exe`，在 [SettingsSimplePages.cpp](../../src/ocr/ui/SettingsSimplePages.cpp) 录制设置与失败弹窗内提供「一键获取内置转码器」入口，复用现有 `WinHttpFileDownloader` + SHA-256 校验（类比 `OcrModelDownloadService`）拉取极简 **LGPL FFmpeg + `SVT-AV1`（BSD-3-Clause Clear）** 扩展包到 `%LOCALAPPDATA%\ZenCrop\media\`（**主安装包仍零增量**）；亦支持若硬件 AV1 MFT 可用时实时直出（无需二次转码）。
   - **运行时分段自愈与强杀恢复**：
     - 在 `%LOCALAPPDATA%\ZenCrop\recording-recovery.json` 写入正在录制的临时文件路径与目标输出路径（原子覆盖写，成功移交后清理）。
     - 若录像中发生硬件编码器报错/GPU TDR，立即封存当前已写完 `seg-0.mp4`，自动切软件 H.264 新建 `seg-1.mp4` 继续录制（音频独立续写或同步时间戳重启），结束时用 MF `IMFSourceReader + IMFSinkWriter` 做流拼接合并；若进程意外崩溃，下次启动检测到可恢复碎片即提示用户一键挽救/导出或清理（彻底覆盖 `screen-recording-integration-plan.md` 第 11 条提及的强杀恢复后续项）。

---

### Phase O4：高阶演示特效、跟随鼠标与非破坏性原位裁剪（按需渐进）
> **目标**：面向专业教学、Bug 汇报与产品演示用户，在不破坏 Phase O1–O3 稳定性的前提下按独立开关接入。

1. **`O4.1` 键盘按键 OSD、二次贝塞尔激光拖尾与 Masked XOR 反色光标（L1 + L3）**：
   - **键盘按键 OSD & 滚轮气泡**：独立高优先级线程 `WH_KEYBOARD_LL` + 扩大 `RAWINPUT` 鼠标中键滚轮/`XBUTTON` 采样（回调仅写无锁环形队列，严禁 GDI/锁耗时以免触及 `LowLevelHooksTimeout`），支持分类过滤开关（数字 / 字母符号 / 控制修饰 / 仅保留 `Ctrl+C` 等快捷键）与最多 4 行胶囊上推淡出、滚轮连续滚动原地合并刷新。
   - **拖尾 & 高亮质感跃迁**：将 [RecordingMouseEffects.cpp](../../src/screenshot/RecordingMouseEffects.cpp) 升级为 **0.4 流线型中点二次贝塞尔 + 四次幂时间/长度双衰减锥形 + 单层覆盖并集**（半透明折返不反复叠加发黑）；点击波纹与拖尾复用自定义调色盘；光标高亮圆圈支持可调半径（`8..128px`）与 Multiply 混合不发白发灰。
   - **精确反色光标**：若用户启用自定义光标图层，由独立着色器以 `(background.rgb & pixel.aaa) ^ pixel.rgb` 合成 Windows Masked Color 光标并做可选缩放与点击隐藏，取代 WGC 粗粒度系统光标锁定。

2. **`O4.2` 跟随鼠标视口录制（`Follow Mouse`）（L1 + L3）**：
   - 保持导出分辨率不变，采集端按 **`1/12` 边缘死区防抖（Reduce Jitter） + `50ms` 半衰期指数平滑阻尼（Smooth Movement）** 在所在屏幕边界内移动裁剪视口；DXGI 模式下留一份全屏私有副本以支持鼠标微移但桌面未重绘时仍能平滑平移，边框 window 同步 `SetWindowPos`（以物理坐标跟踪）。

3. **`O4.3` 延迟渲染 + 原位非破坏性裁剪工作台（`Deferred`）与摄像头画中画（L1 + L3）**：
   - **原位裁剪（可选“停录后裁剪”开关）**：录制期用 `1s` GOP 高码率洁净流 + 旁路输入时间戳事件二进制索引，停录后**直接在原 `RecordingOutline` 内等比预览解码帧**（无须另弹播放器窗口），下方悬浮 `480 DIP` 双游标 `In/Out` 裁剪条与倍速选择（`0.25x–3.0x`），导失败永远保留源草稿可切换格式/画质重试。
   - **摄像头画中画**：在 L1 封装 Windows 原生 Media Foundation `MFEnumDeviceSources(VIDCAP)` + `IMFSourceReaderCallback`，在 L3 提供矩形/圆形（`CreateEllipticRgn`）可拖拽/缩放 (`50..500px`) 与 90° 旋转/镜像控制条，由 D3D11 着色器直接抗锯齿合成。

---

## 3. 涉及文件与 L0–L5 落点规划（严格对齐守卫基线）

| 层级 | 文件 / 目标 | 主要优化变更点 | 守卫核对 |
|---|---|---|---|
| **L0 Core** | [src/core/Settings.h](../../src/core/Settings.h)、[src/core/Settings.cpp](../../src/core/Settings.cpp)、[src/core/AppMessages.h](../../src/core/AppMessages.h)、[src/core/ResourceIds.h](../../src/core/ResourceIds.h) | 增补 `recordingPreferHardwareEncoder`、`recordingSystemAudio`、`recordingMicrophone`、`recordingSystemAudioGainDb`、`recordingMicGainDb`、`recordingSeparateAudioTracks`、`recordingCountdownSeconds`、`recordingAutoHideToolbar`、`recordingGifMaxSeconds`、特效持久化字段及 `HotkeySettings` 可选全局录屏热键；全部接入 `SectionTable` | 零新头文件入仓；禁止新增 `WideFormatNumbers.h` / `GdiHandles.h` 包含 |
| **L1 Platform** | [src/window/ScreenRecording.h](../../src/window/ScreenRecording.h)/.cpp、[src/window/ScreenAnimationWriter.h](../../src/window/ScreenAnimationWriter.h)/.cpp、[src/window/ScreenRecordingAudio.h](../../src/window/ScreenRecordingAudio.h)/.cpp、[src/window/ScreenRecordingAv1.h](../../src/window/ScreenRecordingAv1.h)/.cpp、`src/window/ScreenWebpWriter.*`、`src/window/ScreenRecordingGpu.*`（内置预编译 HLSL 字节码头文件） | 开放 H.264 硬编与 `IMFDXGIDeviceManager` 零拷贝、竖屏 `FitVideoSize`、2-pass 面积平均缩放、Active HDR Tonemap、DXGI/WGC/GDI 回退与跨屏拼接、GIF 静帧合并+脏矩调色板、WebP RIFF 封装器、有界 2 帧邮箱+事件驱动 WASAPI（增益斜坡/电平/热插拔/漂移插值）、AV1 进度与恢复 | 维持 L1 仅依赖 L0/SDK/`libwebp`/`miniz`；COM/WinRT/HLSL 不泄入头文件 |
| **L3 Feature** | [src/screenshot/ScreenshotSession.Recording.cpp](../../src/screenshot/ScreenshotSession.Recording.cpp)、[src/screenshot/RecordingCanvas.h](../../src/screenshot/RecordingCanvas.h)/.cpp、[src/screenshot/RecordingMouseEffects.h](../../src/screenshot/RecordingMouseEffects.h)/.cpp、[src/screenshot/PinnedAnnotationToolbarWindow.h](../../src/screenshot/PinnedAnnotationToolbarWindow.h)/.cpp、[src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp) | 三态外扩 1px 隔离边框+整框移动抓手、`WS_EX_NOACTIVATE` 不抢焦点、目标尺寸合成与局部脏块叠加、录中静音+Hover `180×36 DIP` 音频电平增益浮窗、3 秒圆环倒计时+中心状态牌+左右 20px 折叠耳标、贝塞尔拖尾、可选按键 OSD/跟随鼠标/原位裁剪/摄像头 | 复用既有 `GdiHandles.h` 包含单元或局部 RAII；确保所有新增浮窗先过 `RequireWindowCaptureExclusion`；严禁 `src/screenshot/` 出现 L4/L5 反向依赖 |
| **L4 UI** | [src/ocr/ui/SettingsSimplePages.cpp](../../src/ocr/ui/SettingsSimplePages.cpp)、[src/resources.rc](../../src/resources.rc) | 录屏设置弹窗补充：偏好硬件编码开关、倒计时选项、音频增益/分轨、GIF/WebP 选项、AV1 扩展下载状态与一键获取；通过 `check_i18n_literals.ps1` | 只走 `CommitSettingsPatch` |
| **L5 App** | [src/main.cpp](../../src/main.cpp) | 注册可选全局录屏/暂停/停止热键；启动时检查 `.recovery` 清单恢复未封存临时录像；处理保存后托盘/快捷打开行为 | 消息派发与语言广播沿用现有模式 |

---

## 4. 验证契约、门禁与定量 A/B 验收标准

### 4.1 自动化构建与契约门禁（每 Phase 必跑）
1. **构建与双语/架构守卫**：
   - `cmd.exe /d /c build.bat` 全绿，`scripts/check_architecture.ps1` 保持 16/16 规则 PASS（重点锁死 `hubHeaderDirectIncluders <= 39`、`moduleMutualPairs <= 10`、`gdiManualReleases <= 123`、`moduleInversionEdges = 0`）；
   - `scripts/check_i18n_literals.ps1` 零违规；`git diff --check` 零空白违规。
2. **扩充既有单元契约（并入 `tests/test_annotation_renderer_registry_contract.cpp` 与 `tests/test_startup_registration_contract.cpp` 等既有目标）**：
   - **`O1` 契约**：`FitVideoSize` 竖屏/横屏/超细条边界测试；GIF 静止帧时长合并、最小脏矩形裁切与调色板 RMS 复用稳定度校验（同一文字屏微调像素不触发调色板重洗）；边框外扩 1px 隔离区域几何校验（内圈零重合）。
   - **`O2` 契约**：HDR Tonemap 64KB LUT 与 Shader 数值一致性对比、2-pass 面积平均降采样与旋转坐标系校验、`ScreenWebpWriter` `WEBPVP8X`/`ANIM`/`ANMF` 文件头与总时长解析回环测试、`RecordingCanvas` 目标尺寸下按代次跳过全图渲染测试。
   - **`O3` 契约**：WASAPI 增益斜坡连续性 & `-24..+24 dB` 削波检测、模拟声卡晶振 +100ppm 漂移下 `PcmTimeline` 30 分钟等价时长（`108,000,000` frames）累积误差 `< 10ms`、设备失效重连注入与断流静音补齐校验、`RecordingRecoveryStore` 损坏 JSON 拒读校验。
   - **`O4` 契约**：键盘类别过滤与快捷键保留状态机、`LaserTrail` 覆盖并集不叠加发黑、跟随鼠标 `1/12` 死区与显示器边界夹取。

### 4.2 定量 A/B 与实机手工验收矩阵（自动化通过 ≠ 签收）
- [ ] **内存与 CPU/GPU 基线 A/B 对照（同机器 4K→1080p/30fps 与 60fps 固定负载）**：
  - 对比现状基线（§3.6 实测 `742.84–774.41 MiB` Private / `512.92–544.01 MiB` Working Set），Phase O2 落地后需在同场景录得 Private Bytes 与 Working Set 显著下降、且硬编开启后 CPU 占率明显低于软件基线，记录实测对照组数据。
- [ ] **高分屏小字锐度与 GIF 体积对比（`150%+` 缩放 IDE/终端录制 15 秒）**：
  - 同选区同操作对比当前 WIC 逐帧全幅 GIF 与 Phase O1 差分+稳态调色板 GIF 的文件体积与文字清晰度；对比 4K→1080p 最近邻 vs 2-pass 面积平均 MP4 截帧。
- [ ] **竖屏、Active HDR 与多屏混合 DPI / 负坐标实机矩阵**：
  - 验证 `1080×1920` 竖屏录屏清晰度、Active HDR 开启显示器色彩无过曝/发灰、主副屏跨屏/负坐标屏边框外扩 1px 与物理坐标拖移不跳尺寸、硬件支持（RTX 40+/RX 7000+/Intel Arc）与不支持设备上 AV1 流程与取消保留源片。
- [ ] **30 分钟长录 + 音画漂移 + 音频热插拔压测**：
  - 连续录制 30 分钟以上（含长静音段、中途暂停/避录、录中切换静音/调增益、拔插 USB 耳机或切换默认播放设备），停录后解码核对全片末尾音频流与视频流偏移及杂音情况。
- [ ] **焦点不抢占与强杀恢复演练**：
  - 在游戏全屏无边框 / 终端 / IDE 录制中点击工具栏暂停/静音开关，确认不抢走目标窗口键盘焦点；录制 1 分钟后任务管理器强杀进程，重启软件验证 `.recovery` 提示并可成功挽救前段视频。

## 5. 本轮实施范围

- **编码**。普通 H.264 和 AV1 回退所用的高码率 H.264 分别按实际写入参数探测。只有确认已选中硬件视频变换，短片的体积合理且可解码时才启用硬件。探测或实际写入器初始化失败时可沿用软件 H.264，无新增设置项。AV1 转码用 FFmpeg 输出时间计算百分比，取消仍保留源片。
- **画面与工具栏**。分辨率上限按横竖方向转置。MP4 在宽高恰好减半时对 2×2 输入做区域平均，GIF 缩小时使用 WIC Fant。GIF 合并连续且像素相同的帧，变化时只写受影响的矩形，保留累计时长、循环配置和 60 秒上限。边框空间充足时在录区外留 1 px 间隔，贴屏边时保留可操作边框并继续执行捕获排除。按住 Shift 可整体移动选区。
- **音频**。自动跟随 Windows 默认音频端点，暂时无法使用的音源用静音补齐，录制时钟与另一音源继续运行。活动录制中的音频断流会随保存提示告知。
- **动图格式**。`ScreenAnimationWriter` 共用帧差分和累计时长。APNG 和 WebP 分别由已有 miniz 和 libwebp 编码变化区域，保留完整 RGB，沿用 GIF 的设置和 60 秒上限。
- **后续触发条件**。GPU 零拷贝和音频线程拆分由实测瓶颈与成片对照决定。HDR、跨屏及不同采集后端要逐项验证浮层排除。强杀恢复要求已封存分段或可读碎片，并验证重启后实际可播放。摄像头与演示工具按独立功能评估。

### 5.1 对照验证

- 最终构建在本机 AMD Radeon 上用同一合成负载录制约 17 秒，4K 选区输出 1920×1080／60 fps。实际枚举到硬件视频变换。强制软件与自动硬件分别达到 59.88 与 60.00 fps，CPU 时间为 9.02 s 与 5.31 s，峰值私有内存为 795.6 MiB 与 206.9 MiB，峰值工作集为 569.4 MiB 与 228.1 MiB。硬件新版样片约 0.61 Mbps；早期驱动默认码控的样片约 33 Mbps，逐包确认多出的数据为 H.264 填充 NAL。人为让已验证的硬件写入器在实际初始化时失败，软件重试仍保存并完整解码。该结果使用本机单屏及特定负载。
- 同为 4K 到 1080p 的成片测试使用 1 px 黑白条纹夹具。点采样令条纹消失为白色（灰度 255）；2×2 区域平均得到灰度 128。MP4 的 CPU WIC Fant 原型在同类压力下明显降低实际帧率，因此生产 MP4 采用精确减半滤波并沿用其他尺寸的路径。
- 在生产后端完成 H.264、H.265、AV1 三种 1080×1920／60 fps MP4 的录制与全片解码。约 14.5 秒的最终版 AV1 导出出现 0%、27%、66%、99%，成功发布成片。另一次收到 0% 后取消，目录只留下可完整解码的 H.264/AAC 源片。
- GIF 测试录区输出 534×360。1.87 s 静止画面合为 1 帧（717 字节）；原色、变色、恢复原色的三段画面合为 3 帧，延时为 800／600／470 ms。循环开启和关闭分别解码确认。4K 选区输出 960×540 的两次合成动态负载均为 121 帧、8.07 s，同用 WIC Fant。全帧写入版 4,176,021 字节，变化矩形版 841,558 字节，减少约 79.8%。契约测试还核对了 1×1 变化帧的左右／上下坐标和小字条纹平均。
- 150% 单屏通过实际工具栏验证 Shift 移动整框、外侧角和边拉伸、内侧坐标穿透、边框捕获排除。前台测试窗口在点击开始和暂停后保持焦点。显式激活工具栏后，`Ctrl+S` 继续录制，`Esc` 停止且成片可解码。最终构建的产品、架构守卫、双语守卫与 9 项相关契约均通过。
- 录制端每秒检测默认音频端点。注入设备失效和一段无默认设备后，从 Realtek 回环切换到实体 BenQ 的音频端点，再切回 Realtek。成片中检出切换前、备用设备和切回后的三种参考音，断流时未检出原设备测试音，完成结果带音频中断标志。测试替换了录制器的端点解析输入，物理拔插和实际 Windows 默认设置切换留作设备矩阵。
- 连续输出流的长录复测产出 480×270／30 fps H.264/AAC 文件。视频和音轨时长分别为 1811.000 s 和 1811.008 s。用共同 QPC 调度的 6 组标记复核，首尾标记偏移变化 57.9 ms，全程偏移范围 62.5 ms，落在本轮两帧验收范围内。暂停与弹层避录的测试音幅值分别为 0.00082 和 0.00026，低于 0.008，六处有效参考音均保留。这组数据仍包含播放路径延迟，不能外推到其他设备或当作物理音画零延迟。

## 6. 后续优化与验收

- **纯 MP4 缩放**。在设备确认支持 BGRA 全范围到 BT.709 有限范围 NV12 转换后，D3D11 处理器先滤波缩放再读回色彩平面。标注和特效仍按原坐标从同份裁剪合成。硬件转换不支持或执行失败时使用现有 CPU 采集。处理器初始化与缩放独立于编码器选择，NV12 仍由 Media Foundation 从 CPU 缓冲接收。
- **本机成片 A/B**。3838×2160 选区 → 1918×1080／60 fps，CPU 和 GPU 两组分别输出 493 和 494 帧，均约 8.23 s。每个新桌面帧的映射字节从 33,177,600 降到 3,317,760。录制进程 CPU 时间从 2.09 s 降到 0.94 s，峰值私有内存从 172.2 MiB 降到 150.0 MiB。解码确认细条纹恢复为灰度约 128、红色块的通道无偏差，排除的洋红色浮窗未进入成片。录中切换合成路径时，标注只出现在启用区间。注入 GPU 映射失败后同一会话继续保存。通过实际工具栏移动鼠标高亮，两处高亮先后出现，停用后均消失。
- **CPU 合成与鼠标特效**。合成路径先画原尺寸标注，再用面积滤波缩小，最后在输出尺寸绘制鼠标特效。4K→720p 样片可完整解码为 361 帧、60 fps，面积滤波单独测得约 6.83 ms/帧。预览提交和编码拖尾各自验证通过。4K 同时开启标注和拖尾时，仍需对照预览间隔与成片实际画面更新率。
- **音频边界**。音频设备在首次 `Start` 失效时进入现有重连路径。注入首次启动失效、随后无设备和端点切换，视频保存并标记发生过断流。三段有效测试音分别来自 Realtek、BenQ 和回到 Realtek，断流期间的对照音低于阈值。相同音源的重叠帧先裁去，再与其他音源相加。在注入 144 样本时间戳偏移的双声道成片 A/B 中，幅度第 99.9 百分位由 0.611 降至 0.422，接近输入 0.42。系统声音暂停和弹层避录再次通过解码。57.9 ms 的长录标记偏移尚不能归因到设备晶振，实体拔插仍待实测。
- **GIF 和 AV1**。GIF 变化帧一次比较后交换双缓冲，未收到新像素的帧直接复用最后画面。AV1 失败显示最多 1 KiB 的 FFmpeg 诊断尾部，取消时保留按原输出文件名派生的 H.264 源片。模拟子进程在输出 45% 进度的同时写入超量诊断，验证导出错误码、进度和保留的最后一条诊断。真实 AV1 竖屏转码复测验证正常导出以及取消后只留下同名源片。
- **编码边界**。本机 H.264 的 480p、1080p 横屏和 1080p 竖屏各在 60 fps 和 20%／40%／80% 三档画质下通过硬件探测，九次耗时 141–260 ms。保持现有体积预算，每次开录重新确认编码能力。HEVC 的实际硬件写入器初始化失败注入能够用软件写入器继续，解码仍为 HEVC。
- **最终回归**。产品构建、架构守卫、双语守卫、运行目录校验和 26 项截图、标注及启动契约通过。设备覆盖为本机单屏 AMD Radeon 与 Realtek／BenQ 音频端点。
