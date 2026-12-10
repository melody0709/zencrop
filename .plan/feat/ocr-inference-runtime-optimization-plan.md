# ZenCrop OCR 推理运行时优化方案（线程预算 / GPU EP / ORT 版本评估）

> **状态**：只读调研产出的**优化候选清单**；**P1 + P6 已于 2026-12-10 实施**，其余项未实施。
> **目标版本**：**v3.7.8**（`CMakeLists.txt` `project(VERSION)` 为唯一权威）。
> **调研日期**：2026-12-10（审查与 P1 实施同日）
> **关联文档**：
> - [.plan/feat/llama-shared-runtime-versioning-plan.md](llama-shared-runtime-versioning-plan.md)（ORT 版本锁定结论出处）
> - [.plan/feat/paddleocr-vl-1.8-plugin-versioning-plan.md](paddleocr-vl-1.8-plugin-versioning-plan.md) §1.4 / §1.5（V4 实测与版本评估）
> - **基线数据**：[`benchmark/ort-thread-baseline-2026-12-10.md`](../../benchmark/ort-thread-baseline-2026-12-10.md)
> - 调研过程与证据：`.workbuddy/memory/2026-12-10.md`
>
> **重要**：本文档中所有"现状"均来自 2026-12-10 对仓库代码的**实际读取**与对模型文件的**实际算子分析**，
> 非推测；标注"待实测"的项目**不得**在实测前当作结论使用。
> **P2 / P5 经实测证伪**（分别见 §3 P2 / P5），**P3 经审查后前提被推翻**（随包 DLL 为纯 CPU 构建，
> 无 DirectML EP），详见 §3 各节。

---

## 0. 结论摘要（先看这段）

| 优化项 | 性质 | 预期收益 | 改动量 | 建议 |
|---|---|---|---|---|
| **P1** Layout 线程数硬编码 | **真实缺陷** | 用户调线程数对 layout 无效 | 极小 | **已实施**（待实机签收） |
| **P2** det/rec 线程预算拆分 | **假设被证伪** | — | — | **放弃**（三者均 8 线程最优） |
| **P3** 接 GPU EP | **前提不成立** | **当前不可实施** | 需换 DLL | **本轮不做**，见 §3 P3 |
| **P4** 升级 ORT 1.25 → 1.32 | 版本升级 | **热路径 ≈ 0**，仅冷启动 | 小（但回归面大） | **不建议** |
| **P5** rec 模型 Identity 残留 | **伪问题** | — | — | **无需改动**（ORT 已 100% 折叠） |
| **P6** 线程预算上下限 / SMT 感知 | 性能优化 | **layout 1.46× / rec 1.21× / det 1.08×** | 小 | **已实施** |

**一句话**：P1 + P6 已实施并实测验证；**P2 假设被实测证伪**、**P5 是伪问题**、P3 前提不成立、P4 无收益。
完整基线数据见 [`benchmark/ort-thread-baseline-2026-12-10.md`](../../benchmark/ort-thread-baseline-2026-12-10.md)。

> **实测修正（2026-12-10 晚）**：基线建立后，P2 / P5 的结论被数据推翻，详见 §3 各节与基线报告。

---

## 1. 背景：本轮调研的触发与范围

本方案由两轮只读调研合并而来：

1. **SimdPaddleOCR 整合可行性**（结论：不可整合，详见 `.workbuddy/memory/2026-12-10.md`）
   —— 关键发现：它**仍吃 ONNX 模型**（`docs/cn/platforms.md:18`「直接加载 paddle2onnx / 官方 ONNX 原始导出」），
   换掉的只是推理引擎（ORT → 自研托管 SimdOnnx）；且为纯 C# 库、**零原生互操作面**
   （全 `src/` 无 `UnmanagedCallersOnly` / `DllExport` / `LibraryImport` / `extern "C"`），
   我方全仓亦无任何 .NET 宿主（无 hostfxr / coreclr / netstandard）。
2. **升级 ONNX Runtime 是否有正收益** —— 本方案 §4 的核心议题。

虽然不整合，但 SimdPaddleOCR 的**两级并行拆分**与**线程预算策略**可零成本借鉴（→ P2 / P6）。

---

## 2. 我方现状（代码实测）

### 2.1 ORT 版本

| 项 | 实测值 | 证据 |
|---|---|---|
| 随包 DLL | `onnxruntime.dll` 14.04 MB | `ocr/onnxruntime/lib/` |
| `FileVersion` | **`1.25.20260427.3.8a77e45`** | 文件版本信息实测 |
| `ORT_API_VERSION` | **25** | `ocr/onnxruntime/include/onnxruntime_c_api.h:41` |
| 上游最新 | `v1.32.0` | GitHub releases |

与 [paddleocr-vl-1.8 方案](paddleocr-vl-1.8-plugin-versioning-plan.md) §1.5 所记 `1.25.0` 一致。

### 2.2 ORT 调用面（很薄，是干净的替换缝）

- `g_ort->` 调用共 **98 处**，集中在 **2 个文件**：
  - `src/ocr/engine/PPOcrV6OrtSession.cpp`（696 行）
  - `src/ocr/layout/LayoutEngine.cpp`（1135 行）
- `PPOcrV6OrtSession.h:28-29` 已明确边界：「adapter 拥有管线语义，不拥有 Ort 句柄 / 模型 I/O 发现 / 原始张量调用」，
  `PPOcrV6TensorOutput{values, shape}` 是纯 POD。
- **未接任何 GPU EP**：全仓无 `AppendExecutionProvider` 调用；`PPOcrV6Config::provider` 字段
  （`OcrEngine.cpp:30` 恒赋 `L"cpu"`）只是配置透传，**不产生实际 EP 选择**。

### 2.3 线程配置现状（**P1 / P2 的依据**）

| 位置 | 代码 | 问题 |
|---|---|---|
| `PPOcrV6OrtSession.cpp:103-105` | `ORT_ENABLE_ALL`；`SetInterOpNumThreads(opts, 1)`；`SetIntraOpNumThreads(opts, cpuThreads)` | det 与 rec **共用同一个 `cpuThreads`**（`:371-372` 两处 `Initialize` 都传 `runtime->cpuThreads`） |
| **`LayoutEngine.cpp:206`** | `g_ort->SetIntraOpNumThreads(opts, 4);` | **硬编码 4**，未读 `settings.ppocrv6CpuThreads` |
| `OcrEngine.cpp:31` | `cfg.cpuThreads = clamp(settings.ppocrv6CpuThreads, 1, 16)` | 上限 16、无下限外的 SMT/亲和策略 |
| `Settings.h:461` | `int ppocrv6CpuThreads = 4;` | 默认 4 |
| `Settings.cpp:1172` | `{ L"ppocrv6CpuThreads", ..., { true, 1, 16 } }` | 范围 1–16 |

> **注**：`IDC_PADDLE_LOCAL_PORT` 这一控件 ID 在 PP-OCRv6 模式下被**有意复用**为 Threads
> （`SettingsOcrPage.cpp:740-749` 切换标签与取值），这是
> [settings-ui-modernization-plan.md](../refactor/settings-ui-modernization-plan.md):288 记录的既有设计，**不是缺陷**。

### 2.4 模型算子构成（`onnx` 1.23.2 实测，**P4 的决定性证据**）

| 模型 | 节点数 | opset | 主要算子 | LayerNorm / Attention |
|---|---|---|---|---|
| `ocr/pp-ocrv6/small/det/inference.onnx` | 242 | 14 | **Conv 83**、Mul 39、Add 36、Relu 20、HardSigmoid 13、Div 13、Erf 13 | **无** |
| `ocr/pp-ocrv6/small/rec/inference.onnx` | 481 | 11 | Conv 57、Add 103、**Identity 135**、Mul 43、MatMul 13、Softmax 3、Erf 13 | **无** |
| `ocr/pp-ocrv6/medium/rec/inference.onnx` | 508 | 11 | Conv 62、Add 109、**Identity 143**、MatMul 13、Softmax 3 | **无** |
| `ocr/shared/PP-DocLayoutV4.onnx` | **6759** | 16 | **Constant 2626 + Identity 1666**、MatMul 122、Conv 114、BatchNorm 98、Softmax 17 | **无** |

**全部 initializer `data_type = 1`（float32）—— 无 float16、无量化。**

- rec 里的 LayerNorm 是 `ReduceMean + Div + Erf` **手写展开**，图中**不存在**
  `LayerNormalization` / `RMSNormalization` / `Attention` / `MultiHeadAttention` 算子。
- V4 的 Constant + Identity 合计 4292 个，占 6759 节点的 **63%**（常量密集图）。

---

## 3. 优化项详述

### P1 — `LayoutEngine` 线程数硬编码（真实缺陷，**已实施**）

**问题**：`LayoutEngine.cpp:206` 写死 `SetIntraOpNumThreads(opts, 4)`，而设置项
`ppocrv6CpuThreads`（`Settings.h:461`，范围 1–16）只流向 `PPOcrV6Config::cpuThreads`
（`OcrEngine.cpp:31`）→ `PPOcrV6OrtSession`。**用户在设置页调整线程数对版面分析完全无效**，
设置项对 layout 属于"假生效"。

**实施（2026-12-10，已完成）**：

```cpp
// LayoutEngine.cpp:202-211
// 线程预算与 PP-OCRv6 共用同一设置项与同一套夹取规则（OcrEngine.cpp:31）。
// 此前此处硬编码 4，导致设置页调整 Threads 对版面分析完全无效（假生效）。
OcrSettings settings = LoadOcrSettings();
const int intraOpThreads = (std::max)(1, (std::min)(settings.ppocrv6CpuThreads, 16));

OrtSessionOptions* opts = nullptr;
g_ort->CreateSessionOptions(&opts);
g_ort->SetSessionGraphOptimizationLevel(opts, ORT_ENABLE_ALL);
g_ort->SetInterOpNumThreads(opts, 1);
g_ort->SetIntraOpNumThreads(opts, intraOpThreads);
```

**关键细节**：`LoadOcrSettings()` 原本在 `CreateSession` **之后**（原 `:225`）才调用，
现**前移**到 session 创建前，并把原位置的那次调用**删除**（避免重复读取与变量重定义）——
`settings` 仍被 `:235`（`layoutModelFamily`）与 `:238`（`layoutThresholdProfile`）使用，引用完整。

**已验证**：
- `zencrop_ocr` 静态库与 `ZenCrop.exe` 链接**均编译通过**；
- `scripts/architecture_audit.ps1` **通过**（`[Pass 1/1]`，退出码 0，`Forbidden include edges: 0`）；
- 4 个 layout 契约测试全绿（`test_paddle_doc_layout_postprocess`、
  `test_paddle_doc_layout_v4_d2ro_contract`、`test_paddle_doc_layout_v4_quad_postprocess_contract`、
  `test_paddle_doc_layout_profile`，退出码均 0）。

**仍未签收**：线程数 1 / 8 / 16 下 layout 耗时应随之变化——**需实机确认**（自动化无法覆盖性能行为）。

---

### P2 — det / rec 线程预算拆分（**实测证伪，放弃**）

> [!NOTE]
> **2026-12-10 基线实测推翻本项假设。** 原推测"det 大图卷积适合多线程、rec 逐行小图适合多路并发，
> 二者最优线程数不同"。实测（7 样张 × 3 runs × 交错 3 轮，Ryzen 7 9700X 8C/16T）：
>
> | 链路 | 4 线程 | 6 | **8** | 12 | 16 |
> |---|---:|---:|---:|---:|---:|
> | layout V4 | 187.7 | 143.8 | **128.2** | 149.6 | 156.8 |
> | det | 133.0 | 125.3 | **123.3** | 132.0 | 146.3 |
> | rec（24 行） | 88.8 | — | **73.6** | — | 92.4 |
>
> **三条链路全部在 8 线程（= 物理核数）最优，16 线程一律更慢**（SMT 超线程对计算密集型
> 卷积/矩阵乘无收益，反而引入线程争用）。**不存在"det 与 rec 需要不同预算"的现象**，
> 因此**无需拆分**。真正的收益来自把默认 4 提到 8（→ P6）。
>
> 完整数据：[`benchmark/ort-thread-baseline-2026-12-10.md`](../../benchmark/ort-thread-baseline-2026-12-10.md)

**原方案内容（保留备查）**：

**现状问题**：`PPOcrV6OrtSession.cpp:371-372` 对 det 与 rec 两个 session 传**同一个**
`cpuThreads`。但两者负载形态差异很大：

- **det**：单张大图（`detLimitSideLen` 默认 960、`detMaxSideLimit` 4000），Conv 83 主导 → 适合多线程；
- **rec**：逐行小图，已有 `PPOcrV6RecBatchPlan`（按宽度升序分桶 + `maxWidthRatio` 桶切分）
  与 `recBatchSize` → 天然适合**多路并发**而非单图多线程。

**参照**：SimdPaddleOCR 把两者显式拆开（`docs/cn/options.md:29-30`）：
`DetIntraOpThreads`（检测图内卷积线程，默认最多 8）与 `LineWorkerCount`
（行级 CLS/REC worker 路数，每路一个 session，上限 `min(请求, ProcessorCount)`，`0` 为 `min(ProcessorCount, 4)`）。

**改法方向（待实测后定稿）**：
1. `PPOcrV6Config` 增加独立的 rec 线程/路数字段（不破坏现有 `cpuThreads` 语义）；
2. det 保持图内多线程；rec 侧在 `RunPPOcrV6RecognitionBatch` 之上引入行级并发；
3. **注意 `AcquirePPOcrV6Runtime` 的 config 指纹缓存**（`PPOcrV6OrtSession.cpp:206-207`
   比较 `modelDir/variant/provider/cpuThreads` 等）——新增字段**必须**纳入指纹，
   否则改设置后不会重建 session，会拿到旧配置的 session（**这是易漏的回归点**）。

**前置条件（强制）**：必须先建立**同机基线**，在相同模型/图片/方向分类设置下预热后比较
**单张延迟**与**批量吞吐**两个维度（两者可能反向变化）。没有基线不得宣称收益。

**风险**：rec 多路并发会推高 CPU 占用与峰值内存；`PaddleOCR-VL` 等其他引擎同时运行时可能争抢核。

---

### P3 — 接入 GPU EP（**原判"收益上限最高"→ 审查后推翻：当前不可实施**）

> [!CAUTION]
> **2026-12-10 审查发现：本项的前提不成立。** 随包 `onnxruntime.dll` 是**纯 CPU 构建**，
> 导出表仅 2 个符号（`OrtGetApiBase`、`OrtSessionOptionsAppendExecutionProvider_CPU`），
> 导入表也**不含** `DirectML.dll` / `onnxruntime_providers_*.dll`。
> 字符串层面虽能搜到 `CUDA` / `TensorRT` / `OpenVINO` / `AppendExecutionProvider` 等字样
> （来自 EP 注册表代码），但**没有任何对应 EP 的实际入口**。
> → **不换 DLL 就无法接任何 GPU EP**，`OrtSessionOptionsAppendExecutionProvider_DML1` 等符号不存在。

**现状（实测）**：

| 项 | 实测结果 |
|---|---|
| 导出符号 | 仅 `OrtGetApiBase` + `OrtSessionOptionsAppendExecutionProvider_CPU` |
| 导入依赖 | KERNEL32 / ADVAPI32 / MSVCP140 / dbghelp / SETUPAPI / dxgi / VCRUNTIME140（**无 DirectML、无 providers 库**） |
| 仓库内其他 ORT 副本 | `build/run/x64-release/`、`tmp/cmake-ppocrv6*/`、`.bak/`、`ocr/_legacy_flat_layout/` 均为同版本 CPU 构建 |
| CMake 链接 | `target_link_libraries(... onnxruntime)`，链接 `ocr/onnxruntime/lib/onnxruntime.lib` |

**本机硬件（实测）**：AMD Ryzen 7 9700X（8 核 16 线程）+ **AMD Radeon 核显**（驱动 32.0.21043.12001），
另有 3 个虚拟显示适配器（Todesk / OrayIdd / IddSample，均非真实 GPU）。

**结论：P3 要成立必须先换 DLL**，即改用 ORT 官方 DirectML 包（含 `DirectML.dll` + 新的 `onnxruntime.dll`），
这会带来：新增原生依赖与分发体积、DirectML 版本与驱动兼容矩阵、GPU 不可用时的回退路径、
以及**全部 ONNX 引擎的重新回归**——已经不是"接一个 EP"的量级。

**而且收益方向存疑**：方案原引的 SimdPaddleOCR 数据里，**Intel UHD 770 核显 Vulkan 明确慢于 CPU**
（README：`Auto` 默认走 CPU）；`table`（42 步自回归解码）在 3080Ti 与 Adreno 750 上 GPU 反而更慢。
本机是核显而非独显，属该数据中"收益最小甚至为负"的档位。

**建议**：**本轮不实施**。若未来要做，前置条件是"更换 DirectML 版 ORT"独立立项，
并先在**核显上实测**确认是否真的快于 8 核 16 线程 CPU（AMD Zen 5 的 AVX-512 并不弱）。
在此之前不得宣称 GPU EP 有收益。

---

### P4 — 升级 ONNX Runtime 1.25 → 1.32（**结论：不建议**）

#### 4.1 1.26–1.32 的 CPU 相关变更（GitHub releases）

| 版本 | CPU 相关变更 |
|---|---|
| v1.28.3 / v1.30.1 / v1.31.1 | 修复版，**无 CPU EP 性能项** |
| **v1.30.0** | fused CPU LinearAttention（AVX-512 / NEON / SVE）、**AVX2 LayerNorm/RMSNorm 加速** |
| **v1.31.0** | 并行化 weight prepacking 降 **session 初始化**开销、MLAS QNBit（INT4/INT8 QMoE）、x86 **FP16** LayerNorm/RMSNorm |
| **v1.32.0** | **session 初始化**：消除 allocation planning / constant sharing / graph I/O mapping / 拓扑排序的超线性瓶颈（10 万节点常量密集图分钟级 → 秒级）、CPU QMoE、CPU 零拷贝外部初始化器 |

#### 4.2 与我方算子构成的交集分析

| 上游加速项 | 我方是否命中 | 依据 |
|---|---|---|
| AVX2 LayerNorm/RMSNorm（1.30.0） | **否** | 图中无 `LayerNormalization` / `RMSNormalization` 算子；rec 的 LayerNorm 是 `ReduceMean+Div+Erf` 展开，ORT 无法归一为融合算子 |
| fused LinearAttention（1.30.0） | **否** | 无 `Attention` / `MultiHeadAttention` 算子 |
| FP16 LayerNorm（1.31.0） | **否** | 全部 initializer 为 float32，无 FP16 |
| MLAS QNBit INT4/INT8 QMoE（1.31.0） | **否** | 无量化、无 MoE |
| CPU QMoE（1.32.0） | **否** | 同上 |
| **session 初始化加速（1.31.0 / 1.32.0）** | **是（唯一命中）** | V4 是 63% Constant/Identity 的常量密集图 |

**热路径主体是 Conv + MatMul，这两个算子的 MLAS 内核在 1.26–1.32 没有针对性优化记录。**

#### 4.3 唯一真实收益：冷启动，且日常无感

V4 的常量密集形态正对 1.32.0 的 session 初始化优化。但我方 session 是**进程内复用**的
（`AcquirePPOcrV6Runtime` 带 config 指纹缓存，`PPOcrV6OrtSession.cpp:206`），
冷启动**只发生一次** → 对日常划词 / OCR **无感**，仅"首次启动 / 切换模型"场景可能受益。

#### 4.4 成本

跨 7 个 minor 版本升级需：重测全部 ONNX 引擎（PP-OCRv6 det/rec、PP-DocLayoutV3/V4、legacy）、
`ORT_API_VERSION` 25 → 32 的 API 兼容性核查、打包体积与旧 CPU（无 AVX）兼容性回归、
`docs/03_ocr_system/04_PPOCRV6_ONNX_SETUP.md` 与安装脚本同步。

**判定：收益风险比低，不建议升级。**

---

### P5 — rec 模型 Identity 残留（**伪问题，无需改动**）

> [!NOTE]
> **2026-12-10 实测证伪。** 用 `SetOptimizedModelFilePath` 导出 ORT `ORT_ENABLE_ALL` 优化后的
> 实际执行图并统计节点：
>
> | 模型 | 原始节点 | 优化后 | Identity | Constant |
> |---|---:|---:|---:|---:|
> | `pp-ocrv6/small/rec` | 481 | **201** | 135 → **0** | 0 → 0 |
> | `PP-DocLayoutV4` | 6759 | **1433** | 1666 → **0** | 2626 → **0** |
>
> **Identity 与 Constant 被 100% 消除**，无需 `onnxsim` 离线精简，因此**完全不存在破坏
> SHA-256 校验契约的风险**。→ **本项无需任何改动。**
>
> 附带信息：优化后 layout V4 的 top 算子为 `Add:199 / Reshape:199 / Slice:115 / Conv:113 /
> MatMul:100`，确认热路径是 Conv + MatMul，与 P4「升级 ORT 无收益」的算子级判断一致。

**原方案内容（保留备查）**：

**现状**：`small/rec` 有 **135** 个 `Identity`（占 481 节点的 28%），
`medium/rec` 有 **143** 个（占 508 节点的 28%），是 Paddle2ONNX 导出残留。

**关键**：我方已开 `ORT_ENABLE_ALL`（`PPOcrV6OrtSession.cpp:103`、`LayoutEngine.cpp:204`），
ORT 图优化**通常会折叠** Identity。**必须先实测优化后的实际节点数**，确认残留是否已被消除。

**禁止盲改**：模型文件受 SHA-256 校验契约保护（`OcrModelDownloadCatalog.cpp` 每个 artifact 都带
`expectedBytes` + `sha256`，并由 `OcrModelDownloadValidateCatalog` 校验）。离线 `onnxsim` 精简会
**破坏该契约**，若要精简必须同步：改 catalog 的 sha256/bytes、重新验证安装器、评估精度是否变化。
**收益不确定而契约风险明确，建议先只做量化测量，不改模型。**

---

### P6 — 线程预算上下限 / SMT 感知（**已实施**）

**现状（原）**：`OcrEngine.cpp:31` 仅 `clamp(1, 16)`，无 SMT / 物理核感知、无 CPU 亲和设置、
无 `SetSessionExecutionMode` 显式声明。

**实测结论（2026-12-10）**：本机 8 物理核 / 16 逻辑核，**三条链路全部在 8 线程最优**，
16 线程因 SMT 争用一律更慢。SimdPaddleOCR 的 `perf-hint-smt.md` 把默认线程 4→16，
但那是物理核更多的机器，**本机不能照搬**。

**实施（已完成）**：

1. `src/core/Settings.h`：`ppocrv6CpuThreads` 默认 **4 → 8**（附实测依据注释）；
2. `src/ocr/engine/OcrEngine.cpp` 与 `src/ocr/layout/LayoutEngine.cpp`：夹取规则统一为
   `clamp(setting, 1, min(16, 逻辑处理器数))`，用 `GetNativeSystemInfo` 取硬件上限，
   **避免在少核机器上默认 8 线程造成超订**。

**实测收益**：

| 链路 | 4 线程 | 8 线程 | 收益 |
|---|---:|---:|---:|
| layout V4 | 187.7 ms | **128.2 ms** | **1.46×** |
| layout V3 | 263.9 ms | **201.3 ms** | **1.31×** |
| rec（24 行） | 88.8 ms | **73.6 ms** | **1.21×** |
| det | 133.0 ms | **123.3 ms** | **1.08×** |

**已验证**：`zencrop_ocr` / `ZenCrop.exe` 编译链接通过；`architecture_audit.ps1` 通过
（`[Pass 1/1]`，退出码 0，`Forbidden include edges: 0`）；契约测试全绿
（`test_paddle_doc_layout_postprocess` / `_profile` / `_v4_d2ro_contract` /
`_v4_quad_postprocess_contract` / `test_ppocrv6_preset_contract`）。

**未签收**：
- 默认 8 线程在其他核数机器（4 / 6 / 32 核）上**未经实测**——硬件夹取只保证不超过逻辑处理器数，
  不保证同样最优；泛化需改为"物理核数自动探测"（需新增设置语义，未做）。
- **已有用户若设置里已保存旧默认 4，不会自动获得新默认值**，需在设置页手动调到 8。

---

## 4. 需修正的既有结论（两处）

> [!WARNING]
> 以下两条出自 [paddleocr-vl-1.8-plugin-versioning-plan.md](paddleocr-vl-1.8-plugin-versioning-plan.md)，
> 经本轮调研判定**依据不成立**，建议在该文档中修正。

1. **§1.5 表格把「V4 提速 1.40×–1.55×」列为保持 ORT 1.25 的依据 —— 归因错误。**
   该数据（§1.4 五张样张表格）是 **V3 → V4 模型对比**（同一 ORT 1.25、同样 CPU 4 线程），
   属**模型代际差异**，与 ORT 版本无关，**不能**作为"1.25 够用 / 升级无益"的证据。
   正确表述：V4 在 1.25 上零报错且比 V3 快 1.40–1.55×（**模型收益**）。

2. **§1.5 称三个模型「均为常规 FP32 CNN/RT-DETR」—— 对 V4 不准确。**
   V4 是 6759 节点、63% 为 Constant/Identity 的**常量密集图**，非典型紧凑 CNN；
   这恰恰是唯一可能被新版 ORT 改善的形态。理由方向应反过来写：
   **「冷启动可能受益，热路径无收益」**。

---

## 5. 实施结果（2026-12-10）

1. **P1**（缺陷）—— **已实施**，编译/守卫/契约测试通过，待实机签收性能行为。
2. **基线** —— **已完成**，7 样张 × 3 runs × 交错 3 轮，
   见 [`benchmark/ort-thread-baseline-2026-12-10.md`](../../benchmark/ort-thread-baseline-2026-12-10.md)。
3. **P2 + P6** —— **P2 假设被实测证伪**（三者均 8 线程最优，无需拆分）；**P6 已实施**。
4. **P5** —— **伪问题**，ORT 已 100% 折叠 Identity/Constant，无需改动。
5. **P3** —— **本轮不做**。前置条件是"更换 DirectML 版 ORT"独立立项 + 核显实测确认收益为正。
6. **P4** —— **不实施**；仅当未来 `PP-DocLayoutV5` / `PP-OCRv7` 需要更高 opset 时重新评估。

### 方法学铁律（本轮代价换来）

> **顺序单轮扫描会给出错误结论。** 首轮 1→2→4→8→16 顺序扫描得出"layout 16 线程最优（157 ms）"，
> ABBA 交错复测推翻为"8 线程最优（128 ms）"。差异来自热节流/频率漂移。
> **所有性能结论必须用交错多轮**（本轮用 3 轮），单轮顺序扫描不可信。

---

## 6. 验证要求

- **P1**：设置线程数 1 / 8 / 16，layout 耗时须随之变化；`build.bat`（含 `check_architecture.ps1` 16/16）
  与既有契约测试全绿。
- **P2 / P6**：必须给出**同机 ABBA 对照**数据（改前/改后交替），分别报告**单张延迟**与**批量吞吐**，
  并记录峰值内存与 CPU 占用；不得只报单一指标。
- **P3**：需覆盖独显 / 核显 / 无 GPU 三类机器，并验证 GPU 不可用时安全回退 CPU。
- **P5**：量化报告须包含"优化前后节点数 + 实际执行图"，不改模型文件。
- **P4**：若未来重新评估，须单独测 V4 冷启动 session 初始化耗时（当前无数据）。

> **未签收声明**：本方案所有性能预期均为**待实测**。P2/P3/P6 的收益数字在完成 §5 第 2 步基线测量前
> **不得**写入任何对外结论；P4 的"热路径无收益"基于算子构成分析，若未来模型更换（如引入
> LayerNorm/Attention/量化模型）需重新评估。
