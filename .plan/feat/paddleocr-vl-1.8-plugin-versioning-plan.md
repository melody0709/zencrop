# PaddleOCR-VL-1.8 / PP-DocLayoutV4 整合与插件化多版本 OCR 架构方案

> **状态**：**Gate-0 本地端实测全部通过**（`PP-DocLayoutV4.onnx` + `PaddleOCR-VL-1.8-GGUF` 已下载至 `ocr/` 并完成全量 SHA-256 校验与实机推理；Cloud 1.8 待实机 Token 核验）；方案已按实测结果修订，可进入 Phase 1 实施。
> **核心目标**：以**双版本并列（方案 2）**接入 `PaddleOCR-VL-1.8`（本地 GGUF + 云端 API）与 `PP-DocLayoutV4`（ONNX），保障既有 `1.6 + V3` 老用户**无痛零重下升级与零回归**；同时将散落各处的硬编码版本分支重构为**声明式注册表 + 隔离策略插件架构**，使未来新增（如 `VL-2.0`、`DocLayoutV5`）或退役任意模型版本都能像插拔插件一样低耦合完成，不影响其他版本。

---

## 0. 已拍板产品决策与架构边界

### 0.1 已确认核心决策

1. **双版本并列，老用户无痛升级**
   - `PaddleOCR-VL-1.6` 与 `PaddleOCR-VL-1.8`、`PP-DocLayoutV3` 与 `PP-DocLayoutV4` 在模型目录、下载管理器、设置页与运行时**完全并列共存**。
   - 既有用户升级后，本地已下载的 `paddleocr-vl-1.6/` 与 `shared/PP-DocLayoutV3.onnx` **无需重新下载即可继续按原行为工作**，既有 `settings.json` 不被破坏、不强制切换。
2. **支持任意交叉组合 A/B 对比**
   - 本地文档解析允许自由组合：`(V3 | V4 | V2) × (VL-1.6 | VL-1.8)`；本地纯 VLM 支持 `VL-1.6 / VL-1.8` 切换；云端异步 API 支持 `PaddleOCR-VL-1.6 / PaddleOCR-VL-1.8` 切换。
   - 显式选择某一版本时，运行时**严格锁定该版本资产**，绝不静默跨版本混配（例如禁止 `1.6.gguf + 1.8-mmproj.gguf` 或选中 `1.8` 却静默回落 `1.6`），保证对比测试结论可信。
3. **版本隔离与插件化重构**
   - 将版本元数据收敛到 L0 单一真源目录（`OcrVlModelVersionCatalog`、`OcrLayoutModelCatalog`），将各版面模型（V2 / V3 / V4 / Legacy）的 ONNX 契约校验、输出解码与几何后处理拆入**各自独立的策略插件单元**（`IPaddleDocLayoutPlugin`）。
   - `PP-DocLayoutV3` 与 `PaddleOCR-VL-1.6` 的已有推理、后处理、掩码轮廓提取、分组、重复防护逻辑作为**冻结基线（Frozen Baseline）**独立封装，任何 V4/1.8 变更均不得修改 V3/1.6 插件内部数学逻辑。
4. **分阶段落地，先立底座再插新版本**
   - 先完成“插件化底座重构 + 既有 1.6/V3 零回归锁门”，再以“插入新插件”的方式依次接入 `VL-1.8`（含 Cloud）、`PP-DocLayoutV4`（Quad + D²RO）与可选页面形变矫正（`use_layout_deform`）。

### 0.2 明确非目标（Out of Scope）

- 不引入运行时动态加载外部第三方 DLL 的插件系统（保持 C++23 静态库/编译期注册表插件形态，避免 ABI/签名/安全面膨胀）。
- 不在本期引入 PaddleX 3.8 多页文档后处理（`doc_postprocess` 独立模型包，需额外树模型依赖）；跨页表格合并/标题层级重构如后续需要，单独立项评估。
- 不改变 `PP-OCRv6`（ONNX CTC 管线）或系统原生 OCR（WinRT）的任何行为。
- 不将模型权重打入 MSI/Portable 安装包（沿用应用内 WinHTTP 下载管理器 + 不可变 HTTPS URL + 固定 SHA-256 契约）。

---

## 1. 上游核实基线（PaddleOCR-VL-1.8 & PP-DocLayoutV4）

以下事实均已直接核对 HuggingFace、ModelScope 与 `PaddlePaddle/PaddleX@release/3.8` 源码。

### 1.1 识别端（`PaddleOCR-VL-1.8-0.9B`）与 1.6 对比

| 维度 | PaddleOCR-VL-1.6 | PaddleOCR-VL-1.8 | 兼容性结论 |
|---|---|---|---|
| 网络架构 | NaViT + ERNIE-4.5-0.3B (0.9B) | **完全相同**（仅权重重训） | 无推理框架结构差异 |
| `preprocessor_config.json` | `min_pixels=112896`, `max_pixels=1003520`, `patch=14`, `merge=2` | **完全相同** | 视觉预处理零变化 |
| `chat_template.jinja` | `<\|begin_of_sentence\|>User: <\|IMAGE_START\|>...` | **逐字节相同** | 可共享或按版本登记同一模板 |
| 任务 Prompts | `OCR:`, `Table Recognition:`, `Formula Recognition:`, `Chart Recognition:`, `Seal Recognition:`, `Spotting:` | **完全相同** | `OcrUtils` / `PaddleVlLlamaClient` 零改动 |
| OTSL `<fcel>` 等 token | `special: false` | `special: false` | `skip_special_tokens: true` 行为一致 |
| 核心改进 | OmniDocBench v1.6 96.33 | OmniDocBench v1.6 **97.44**；生僻字 47.92→**98.91**；新增 8 种少数民族文字；复杂表格/公式强化 | 纯精度收益 |

### 1.2 版面端（`PP-DocLayoutV4`）与 V3 对比及真实 ONNX 契约

> **关键防坑点**：网上社区 PyTorch 导出的 ONNX（单输入 `pixel_values`，输出 `logits [1,300,25]` + `pred_boxes [1,300,10]` 偏移量）与**官方 Paddle2ONNX 导出的 `PaddlePaddle/PP-DocLayoutV4_onnx/inference.onnx` 完全不同**。ZenCrop 采用官方双源镜像，必须以 PaddleX `release/3.8` (`paddlex/inference/models/layout_analysis/predictor.py` & `processors.py`) 为准。

| 维度 | PP-DocLayoutV3（官方 ONNX） | PP-DocLayoutV4（官方 ONNX） |
|---|---|---|
| 输入张量 | 3 输入：`im_shape [1,2]`、`image [1,3,800,800]`（RGB `[0,1]`, Bicubic）、`scale_factor [1,2]` | **完全相同**（3 输入，`PaddleDocLayoutPreprocessor` 零改动） |
| 类别集合 | 25 类（`0: abstract` … `24: vision_footnote`） | **完全相同**（25 类，ID 顺序一致） |
| 输出张量 | 3 输出：`boxes [300,7]`、`bbox_num [1]`、`masks [300,200,200]` | **5 或 6 输出**：`bbox_pred [N,10]`、`bbox_num [1]`、`qi [1,N]`、`rel_logits [1,Q,Q]`、`roor_logits [1,Q,Q]`、可选 `warp_params [1,5]` |
| 几何表示 | 像素级掩码 → OpenCV 轮廓近似多边形 | 直接回归原图坐标 4 点四边形 `[x1,y1,x2,y2,x3,y3,x4,y4]`（无 mask 分支，速度提升约 52%） |
| 阅读顺序 | 单一预解码 `boxes[:,6]` | **D²RO 双关系解码**：用 `qi` 索引 `rel_logits`（全局偏序）与 `roor_logits`（局部直接后继）执行去环 + 拓扑排序 + 连通分量排序 |
| 页面形变 | 无 | `warp_params = (roll_deg, quadrant_conf, shear_deg, kx, ky)`，可选开启 `use_layout_deform` 做单应/90° 裁切矫正（默认关闭） |
| 官方默认阈值 | 全类 `0.30`；NMS `same=0.60 / diff=0.98` | 全类 `0.30`；Quad NMS `same=0.60 / diff=0.98`；`layout_merge_bboxes_mode` 相同（3/5/6/15/17 为 `large`，其余 `union`） |

### 1.3 官方固定模型产物（HuggingFace & ModelScope 双源核验一致）

| Artifact | HF Repo & Commit | ModelScope Commit | 固定字节数 | SHA-256 |
|---|---|---|---|---|
| `paddleocr-vl18-model` | `PaddlePaddle/PaddleOCR-VL-1.8-GGUF` @ `160d75aebaf1c56c6bd3b8b195e14d2a2b9b52a2` (`PaddleOCR-VL-1.8-GGUF.gguf`) | `c4d04eb93b9ddd7f36bac9343710b4419affeb23` | `935768736` | `01583c92c074f87c87b6b79f40097848fdc79c752eb312dd77dfed4af61414ac` |
| `paddleocr-vl18-mmproj` | 同上 (`PaddleOCR-VL-1.8-GGUF-mmproj.gguf`) | 同上 | `881770560` | `7562bdda11508e21e988791409a01b2e65a7e7dd97d8ecd5baec475ec76ab567` |
| `pp-doclayout-v4` | `PaddlePaddle/PP-DocLayoutV4_onnx` @ `70eac53301e3c064b848e7c9ec89b30a6f8d65ff` (`inference.onnx`) | `22a15de40785ff01b40332a5576d68bfe2f0e593` | `136864450` | `88729081d05408c7435a0c8766dc62f03d655767cca220bae00742e7a0cdf49a` |

### 1.4 Gate-0 实机摸底结果（已于 2026-12-10 在本机实测完成）

三个官方模型已下载至本地 `D:\GITHUB_melody0709\zencrop_ocr_pxipin\ocr\`（`shared\PP-DocLayoutV4.onnx`、`paddleocr-vl-1.8\model\PaddleOCR-VL-1.8-GGUF.gguf`、`PaddleOCR-VL-1.8-GGUF-mmproj.gguf`），全量 SHA-256 与 §1.3 100% 匹配，并完成以下实机验证：

1. **`PP-DocLayoutV4.onnx` 真实张量契约（ZenCrop 同代 ORT 1.25，`ORT_API_VERSION=25`）**
   - **输入（3 个，与 V3 完全一致）**：
     - `[0]` `im_shape`：`tensor(float)` `['DynamicDimension.0', 2]`
     - `[1]` `image`：`tensor(float)` `['DynamicDimension.1', 3, 800, 800]`
     - `[2]` `scale_factor`：`tensor(float)` `['DynamicDimension.2', 2]`
   - **输出（全部 6 个均使用 `fetch_name_0..5`，已确认内置第 6 输出 `warp_params`！）**：
     - `[0]` `fetch_name_0`：`FLOAT`，动态 `[-1, 10]` → 运行时 `[300, 10]`（`bbox_pred`：`[cls, score, x1, y1, x2, y2, x3, y3, x4, y4]`）
     - `[1]` `fetch_name_1`：`INT32`，动态 `[-1]` → 运行时 `[1]`（`bbox_num = 300`）
     - `[2]` `fetch_name_2`：**`INT64`**（实测确定非 `INT32`！），动态 `[-1, 300]` → 运行时 `[1, 300]`（`qi`）
     - `[3]` `fetch_name_3`：`FLOAT`，动态 `[-1, 300, 300]` → 运行时 `[1, 300, 300]`（`rel_logits`，实测跨度可达 `±134`）
     - `[4]` `fetch_name_4`：`FLOAT`，动态 `[-1, 300, 300]` → 运行时 `[1, 300, 300]`（`roor_logits`，实测含 `-1.001e4` 掩码极值）
     - `[5]` `fetch_name_5`：`FLOAT`，动态 `[-1, 5]` → 运行时 `[1, 5]`（`warp_params`；正摆文档实测 `conf≈0.9999`、`|roll|<0.31°`、`|shear|<0.65°`，完全低于 `2.0°` 门限不会误触发矫正）
   - **CPU 4 线程实测速度对比（5 张 `ocr/ocr_paper/` 真实样张）**：
     | 样张 | 分辨率 | V3 耗时 | V4 耗时 | 提速 |
     |---|---:|---:|---:|---:|
     | `双列文档.webp` | 1216×1711 | 302.3 ms | **194.9 ms** | **1.55×** |
     | `双列公式编号文档.webp` | 1306×1500 | 285.0 ms | **190.3 ms** | **1.50×** |
     | `多层表头与合并单元格.webp` | 1227×1205 | 260.9 ms | **183.5 ms** | **1.42×** |
     | `发票.jpg` | 976×681 | 265.3 ms | **183.8 ms** | **1.44×** |
     | `横排与竖排混合文档.webp` | 1635×1276 | 259.9 ms | **185.1 ms** | **1.40×** |
   - **实测发现的 3 个关键工程细节（已同步修正 §3.1 / §3.2 / §3.6）**：
     - **`fetch_name_2` 跨版本同名异义**：V3 的 `fetch_name_2` 是 `INT32 [300,200,200]` 掩码，V4 的 `fetch_name_2` 是 `INT64 [1,300]` 的 `qi`——**宿主 `LayoutEngine` 严禁预先解析 `fetch_name_2` 为掩码索引**，必须交由各插件在 `BindAndValidateSession()` 按 `(index/name, dtype, rank)` 绑定。
     - **V4 原始 Quad 顶点存在轻微负值/略超画布**：在 `多层表头与合并单元格.webp`（`min=-33.37`，主表格左缘 `-1.1`）和 `发票.jpg`（`min=-52.98`）中均出现；V4 后处理仅裁切派生 AABB 到 `[0, W] × [0, H]`，**不得因顶点负值拒绝有效 Quad**。
     - **ORT 加载日志噪音**：`PP-DocLayoutV4.onnx` 含 Paddle2ONNX 残留未使用 initializer，在 `ORT_LOGGING_LEVEL_WARNING` 下会输出若干无害的 `CleanUnusedInitializersAndNodeArgs` 警告（不影响精度与推理）。

2. **`llama-server b9128` + `PaddleOCR-VL-1.8-GGUF` 实测通过（无需升级 `llama.cpp`！）**
   - GGUF 元数据实测：`general.architecture=paddleocr`、`clip.projector_type=paddleocr`、`clip.vision.image_min_pixels=112896`、`clip.vision.image_max_pixels=1003520`，与 1.6 完全一致。
   - 使用既有 `src/ocr/chat_templates/paddleocr-vl-1.6.jinja` 与 ZenCrop 现行启动参数（`-m ... --mmproj ... --temp 0 -ngl 99 --jinja --chat-template-file ...`），**1.54s 就绪**：
     - `/v1/models` 返回 `id="PaddleOCR-VL-1.8-GGUF.gguf"`（可被既有 `ContainsNoCase(..., "PaddleOCR-VL-1.8")` 命中通过能力探针）；
     - `/props` 返回 `modalities.vision=true`、`total_slots=4`、`n_ctx=131072`、`chat_template_present=true`；
     - 3 类真实裁切全部 `finish_reason=stop`：`Formula Recognition:`（1.50s，输出准确 LaTeX）、`OCR:`（8.73s，含行内公式文本完整准确）、`Table Recognition:`（46.52s / 871 completion tokens，标准 OTSL `<fcel>/<lcel>/<ucel>/<xcel>/<ecel>/<nl>` 在 `skip_special_tokens=true` 下完好无损）。
   - **命名兼容实测发现**：本机已有 `ocr\paddleocr-vl-1.6\model\PaddleOCR-VL-1.6.gguf` 不带 `-GGUF` 后缀，而 1.8 官方文件名为 `PaddleOCR-VL-1.8-GGUF.gguf`；使用子串 `filenameToken`（`paddleocr-vl-1.6` / `paddleocr-vl-1.8`）配合 `ExtractModelName` 去后缀规则可同时兼容两种命名。
   - **上下文参数决定**：不传 `-c` 时默认 `n_ctx=131072` 已完全满足长表格/复杂公式需求，Phase 2 保持 `recommendedCtxSize = 0`（沿用 1.6 现行参数零回归）。

3. **Cloud API `model="PaddleOCR-VL-1.8"`**：待在 Phase 2 使用用户 AI Studio Token 做 1 次实机图 + PDF 核验，确认前默认 `supportsCloudNativePdf = false`（仅放开 `supportsCloudJobs = true` 或在实测通过后开启原生 PDF）。

### 1.5 运行时版本锁定评估（`llama.cpp` 与 `onnxruntime.dll` 本期均不升级）

已核查截至 2026-12 上游最新正式版，结论为**本期保持现行运行时锁定，不与 1.8/V4 及插件化重构混做**：

| 运行时 | ZenCrop 当前版本 | 上游最新版本 | 本期结论与依据 | 未来独立升级触发条件 |
|---|---|---|---|---|
| **llama.cpp** | `b9128`（按需下载） | `v1.1.1`（2026-11 起切 SemVer + `ggml v1.2.0`） | **保持 `b9128`**。① Gate-0 已实测 `b9128` 对 `VL-1.8-GGUF` 100% 兼容（1.54s 就绪、Formula/OCR/Table 全通）；② 保持 `b9128` 可让老用户下载 1.8 时**直接零网络复用本地 `b9128`**，且 1.6 vs 1.8 在同一推理引擎基线上对比最公平；③ `v1.0+` 起官方发布渠道与 DLL 集合有变化，换版需重新审计 22 文件白名单、`/props` 契约与全量回归。 | 未来 `VL-1.9/2.0` 引入 `b9128` 不支持的新模型结构，或单独 A/B 实测确认新版本 CPU 速度提升显著且 1.6/1.8 零回归时，独立立项升级。 |
| **ONNX Runtime** | `1.25.0`（随包打包，`ORT_API_VERSION=25`） | `v1.32.0` | **保持 `1.25.0`**。① `1.26–1.32` 新特性集中在 CPU QMoE 大模型、WebGPU EP、CUDA 13 与 opset 28；② `PP-OCRv6` / `PP-DocLayoutV3` / `PP-DocLayoutV4` 均为常规 FP32 CNN/RT-DETR，已在 `1.25` 上实测零报错且 V4 提速 1.40×–1.55×；③ 跨 7 个 minor 版本升级需重测全部 ONNX 引擎与打包体积/旧 CPU 兼容，收益风险比低。 | 未来 `PP-DocLayoutV5` / `PP-OCRv7` 需要更高 opset，或单独基准确认新版并行 weight prepacking 明显降低冷启动耗时时，独立立项升级。 |

---

## 2. 架构红线与守护约束

必须严格遵守 `.plan/refactor/00-HANDOFF.md` 与 `scripts/check_architecture.ps1` 的全部既有契约：

1. **严禁新增未登记 `src/` 子目录（`ARC-NEWDIR`）**
   - 所有新增源码必须落入已登记的既有目录：
     - L0：`src/core/`（版本元数据目录、路径解析）
     - L1：`src/net/`（`LlamaServerManager` 多版本感知）
     - L2：`src/ocr/layout/`（版面插件接口、各版本独立插件、D²RO 解码器、页面矫正器）
     - L2：`src/ocr/model_download/`（下载 catalog 扩展）
     - L2：`src/ocr/document/`（Cloud 多版本模型能力查表）
     - L4：`src/ocr/ui/`（设置页与模型管理器动态下拉）
2. **严禁跨层倒置与环依（L0 → L1 → L2 → L4）**
   - `src/net/LlamaServerManager.cpp`（L1）严禁 include 任何 `src/ocr/` 头文件。因此 VLM 与 Layout 的**纯元数据描述表**必须下沉在 **L0 `src/core/`**，供 L0/L1/L2/L4 单向消费。
   - L2 `src/ocr/layout/` 内部通过纯虚接口 `IPaddleDocLayoutPlugin` 解耦各版面插件，不引入新的跨层边。
3. **高频头文件 Direct Includers 棘轮（上限 ≤ 40）**
   - 新增 `.h` / `.cpp` **禁止**直接 include `Strings.h`、`WideFormatNumbers.h` 等已逼近上限的高频头。
   - 新增 L0 目录头仅依赖 STL（`<string>`, `<string_view>`, `<vector>`, `<array>`, `<cstdint>`）与 `WideCaseOps.h` / `WidePathUtils.h` 等低扇入头；UI 双语文案直接从描述表的 `displayNameEn` / `displayNameZh` 读取，不把 `Strings.h` 扩散到新 TU。
4. **显式构建清单与无 `.inl`**
   - 禁止 `file(GLOB)`；所有新增 `.cpp` 必须同步显式登记到 `CMakeLists.txt` 对应分层静态库（`zencrop_core` / `zencrop_ocr`）与 `build.bat`。
5. **设置持久化契约**
   - 所有新增 `OcrSettings` 字段必须通过 `src/core/Settings.cpp` 的 `kOcrOwnedStrings` / `kOcrOwnedBools` / `kOcrOwnedTransforms` 同一张 `SectionTable` 完成读写与合并，设置页提交走 L0 `CommitSettingsPatch`。
6. **双语门禁与安全铁律**
   - 所有新增 UI 字符串必须通过 `scripts/check_i18n_literals.ps1` 并响应 `WM_APP_LANGUAGE_CHANGED`。
   - 遵循本机操作约束：禁止 `git stash`，禁止用 shell `>`/`>>` 覆盖已有文件，禁止批量删除目录。

---

## 3. 插件化多版本核心架构设计

整体依赖拓扑如下（完全符合现有单向分层）：

```mermaid
flowchart TD
    subgraph L0["L0: src/core (纯元数据与无副作用发现)"]
        VLCAT["OcrVlModelVersionCatalog\n(VL 1.6 / VL 1.8 / 未来 VL-2.x)"]
        LCAT["OcrLayoutModelCatalog\n(V2 / V3 / V4 / 未来 V5)"]
        REG["OcrModelRegistry\n(按版本精确发现 GGUF/ONNX/Server)"]
        SET["Settings (OcrSettings SectionTable)"]
    end

    subgraph L1["L1: src/net"]
        LSM["LlamaServerManager\n(LaunchKey 切换重启 + 查表模板)"]
    end

    subgraph L2["L2: src/ocr"]
        DL["OcrModelDownloadCatalog\n(paddle_vl_16 / paddle_vl_18 / doc_layout / doc_layout_v4)"]
        CLOUD["PaddleCloud Protocol & Transport\n(按 VLCAT 能力校验模型)"]
        VLP["PaddleVlProtocolAdapter\n(V1 LlamaOpenAI / 未来 V2 协议插口)"]
        LE["LayoutEngine (薄 ORT 宿主)"]
        LPREG["PaddleDocLayoutPluginRegistry"]
        PV2["PaddleDocLayoutV2Plugin"]
        PV3["PaddleDocLayoutV3Plugin (冻结)"]
        PV4["PaddleDocLayoutV4Plugin (Quad+D2RO+Deform)"]
        PLEG["PaddleDocLayoutLegacyPlugin"]
    end

    subgraph L4["L4: src/ocr/ui"]
        UI["SettingsOcrPage / OcrModelDownloadDialog / Dashboard"]
    end

    SET --> VLCAT
    SET --> LCAT
    REG --> VLCAT
    REG --> LCAT
    LSM --> REG
    LSM --> VLCAT
    DL --> VLCAT
    DL --> LCAT
    CLOUD --> VLCAT
    VLP --> VLCAT
    LE --> LPREG
    LPREG --> PV2
    LPREG --> PV3
    LPREG --> PV4
    LPREG --> PLEG
    PV2 --> LCAT
    PV3 --> LCAT
    PV4 --> LCAT
    UI --> VLCAT
    UI --> LCAT
    UI --> DL
```

---

### 3.0 代码文件结构重构蓝图（不动顶层分层，仅做目录内文件解耦）

现有 L0–L4 目录边界已受 `scripts/check_architecture.ps1`（`ARC-NEWDIR` 等 16 条规则）严格守护，**不新建任何 `src/` 子目录**，而是在既有目录内完成“巨石拆薄宿主 + 按版本独立文件 + L0 单一真源目录”重构：

```text
src/core/                                         # L0：版本元数据唯一真源（无副作用、零高频头扩散）
├── OcrVlModelVersionCatalog.h / .cpp             # [新增] VLM 版本目录（1.6 / 1.8 / 未来 1.9, 2.0）
├── OcrLayoutModelCatalog.h                       # [新增] 版面模型目录（V2 / V3 / V4 / 未来 V5）
├── OcrModelRegistry.h                            # [改造] 版本感知发现 + 防跨版本混配
└── Settings.h / .cpp                             # [改造] SectionTable 改为查 L0 目录归一化

src/net/                                          # L1：子进程生命周期
└── LlamaServerManager.h / .cpp                   # [改造] LaunchSignature 切换重启 + 查表模板 + 失败复位

src/ocr/layout/                                   # L2：版面插件化核心（拆解 1,354 行巨石 LayoutEngine.cpp）
├── LayoutEngine.h / .cpp                         # [瘦身] 薄 ORT 宿主：会话、Preprocess、切片、物理排序、插件分发
├── PaddleDocLayoutPlugin.h                       # [新增] 统一版面插件接口 IPaddleDocLayoutPlugin
├── PaddleDocLayoutPluginRegistry.h / .cpp        # [新增] 唯一插件注册表 FindPaddleDocLayoutPlugin()
├── PaddleDocLayoutPreprocessor.h / .cpp          # [保持] 共享 800x800 预处理
├── PaddleDocLayoutProfile.h                      # [精简] 复用 L0 OcrLayoutModelCatalog，保留几何数学函数
├── PaddleDocLayoutPostprocess.h / .cpp           # [冻结] 保留 V2/V3 既有后处理与 Clipper2 几何公共函数
├── PaddleDocLayoutV2Plugin.cpp                   # [新增/平移] V2 契约与解码（冻结基线）
├── PaddleDocLayoutV3Plugin.cpp                   # [新增/平移] V3 契约与掩码轮廓解码（冻结基线，零行为改动）
├── PaddleDocLayoutV4Plugin.cpp                   # [新增] V4 契约 + Quad 几何后处理 + D²RO + warp_params
├── PaddleDocLayoutLegacyPlugin.cpp               # [新增/平移] Unknown 自定义模型旧版兜底
├── PaddleDocLayoutD2Ro.h / .cpp                  # [新增] 纯算法：D²RO 双关系阅读顺序解码器（V4/未来 V5 复用）
└── PaddleDocPageRectify.h / .cpp                 # [新增] 纯算法：页面单应/90° 矫正（Phase 4，V4/未来 V5 复用）

src/ocr/engine/                                   # L2：VLM 协议适配与文档组装
├── PaddleVlProtocolAdapter.h / .cpp              # [新增] 轻量协议策略层（1.6/1.8 共享 V1；未来 2.0 变协议可独立插拔）
├── PaddleVlLlamaClient.h / .cpp                  # [保持] OpenAI-compatible V1 传输与重复防护
├── OcrEngine_PaddleOCR_Local.cpp                 # [微调] 经 PaddleVlProtocolAdapter 按版本解析表格后处理与参数
├── OcrEngine_PaddleOCR_Doc.cpp                   # [微调] 透传协议适配器与可选 PageRectify 矫正
└── PaddleDocRecognitionImage.h / .cpp            # [微调] 支持 hasCustomPolygon (V4 quad) 与可选 warpPerspective 裁切

src/ocr/document/                                 # L2：Cloud 多版本解耦
├── PaddleCloudImageOcrWorkflow.cpp               # [改造] 取消硬编码 1.6，改由 L0 目录驱动 modelName
├── PaddleCloudDocumentProtocol.cpp               # [改造] 按 catalog.supportsCloudNativePdf 判定
├── PaddleCloudDocumentTransport.cpp              # [改造] 按 catalog.supportsCloudJobs 校验
└── PaddleCloudDocumentNormalizer.h / .cpp        # [改造] 透传规范模型名

src/ocr/model_download/                           # L2：下载清单与安装器
├── OcrModelDownloadTypes.h                       # [扩展] 新增 PaddleOcrVl18 / DocLayoutV4 与 paddleVlVersion 字段
├── OcrModelDownloadCatalog.cpp                   # [扩展] 追加 1.8 / V4 不可变双源清单，与 L0 目录双向契约校验
└── OcrModelInstaller.cpp                         # [保持] 复用流式下载、SHA-256 与 miniz 安全解压

src/ocr/ui/                                       # L4：动态目录驱动 UI（未来加版本零 UI 改动）
├── SettingsOcrPage.cpp                           # [改造] VL 版本 / Cloud 模型 / Layout Family 下拉全由 L0 目录遍历生成
├── OcrModelDownloadDialog.cpp                    # [保持/微调] 遍历下载 catalog + 合并 installResult.paddleVlVersion
└── dashboard/OcrDashboardWindow.Batch.cpp        # [改造] 读取当前配置的规范云端/本地模型名
```

> **构建清单约束**：上述所有新增 `.cpp` 必须显式加入 `CMakeLists.txt`（分别归入 `zencrop_core` 与 `zencrop_ocr`）和 `build.bat`，禁止 `file(GLOB)`。

---

### 3.1 L0 VLM 版本注册表（`src/core/OcrVlModelVersionCatalog.h` + `.cpp`）

单一真源描述每个 PaddleOCR-VL 版本，彻底消灭分散在 `LlamaServerManager`、`PaddleCloud*`、`SettingsOcrPage`、`OcrDashboardWindow.Batch` 里的硬编码版本字符串，并为未来 `1.9` / `2.0` 的协议演进预留稳定插口：

```cpp
enum class OcrVlProtocolKind {
    PaddleVlV1LlamaOpenAi = 0, // 1.6 / 1.8 共享：llama-server OpenAI /v1/chat/completions + 任务前缀 prompt
    // 未来 2.0 若改用全新请求协议或后端，可在此追加独立枚举并新增独立 Adapter 文件，不触碰 V1
};

enum class OcrVlTableOutputFormat {
    Otsl = 0,     // 1.6 / 1.8 输出 OTSL，需要 ConvertOTSLToHTML
    Html,         // 未来版本若直接输出 HTML，跳过 OTSL 转换
    Markdown,     // 未来版本若直接输出 Markdown 表格
};

struct OcrVlVersionDescriptor {
    const wchar_t*         id;                     // 稳定持久化 ID，如 L"paddleocr-vl-1.6", L"paddleocr-vl-1.8"
    const char*            canonicalModelName;     // API/日志规范名，如 "PaddleOCR-VL-1.6", "PaddleOCR-VL-1.8"
    const wchar_t*         displayNameEn;          // L"PaddleOCR-VL 1.6"
    const wchar_t*         displayNameZh;          // L"PaddleOCR-VL 1.6"
    const wchar_t*         relativeDir;            // L"paddleocr-vl-1.6", L"paddleocr-vl-1.8"
    const wchar_t*         filenameToken;          // 小写匹配子串，如 L"paddleocr-vl-1.6"
    const wchar_t*         chatTemplateFilename;   // L"paddleocr-vl-1.6.jinja" (或新版本独立模板文件)
    const wchar_t*         downloadBundleStableId; // L"paddle_vl_16", L"paddle_vl_18"
    OcrVlProtocolKind      protocolKind;           // PaddleVlV1LlamaOpenAi
    OcrVlTableOutputFormat tableOutputFormat;      // Otsl
    int                    defaultMaxTokens;       // 4096
    int                    recommendedCtxSize;     // 0=llama默认, 或 16384 (经 Gate-0 实测后定值)
    int                    autoPriority;           // auto 模式下多版本共存时的默认优先级（数值越大越优先）
    bool                   supportsLocalLlama;     // true
    bool                   supportsCloudJobs;      // true
    bool                   supportsCloudNativePdf; // 1.6=true; 1.8 经 Gate-0 实测验证后置 true
    bool                   deprecated;             // false（供未来软淘汰提示，不破坏老配置）
};
```

#### 3.1.1 面向未来 1.9 / 2.0 的 VLM 协议适配插口（`src/ocr/engine/PaddleVlProtocolAdapter.h/.cpp`）

- 1.6 与 1.8 目前在请求格式、任务提示词、重复防护、OTSL 转换上完全一致，**无需为 1.8 复制客户端代码**；二者在运行时共用 `PaddleVlV1LlamaOpenAi` 协议实现。
- 但将 `OcrEngine_PaddleOCR_Local.cpp` 与 `OcrEngine_PaddleOCR_Doc.cpp` 中原本写死的“默认 prompt 映射 + 表格是否调用 `ConvertOTSLToHTML` + 重复防护参数 + 发送调用”收口到一个轻量无状态策略入口 `PaddleVlProtocolAdapter`（按 `OcrVlVersionDescriptor::protocolKind` 分发）：
  - **当未来发布 1.9（同协议权重更新）**：零新增 C++ 逻辑文件，仅在 L0 目录和 L2 下载清单加 1 条记录。
  - **当未来发布 2.0（如果改了 prompt、不再输出 OTSL、改了多模态 JSON 协议或换用新推理后端）**：只需新增 `OcrVlProtocolKind::PaddleVlV2...` 与对应的独立实现文件，**1.6 与 1.8 的代码路径零改动**。

#### 目录发现与防混配规则（`src/core/OcrModelRegistry.h`）

1. **禁止盲扫跨版本混配**：现有 `OcrModelRegistryFindPaddleVlModelPair` 在根目录递归返回第一个含 `*.gguf + *mmproj*` 的目录，双版本并列时会产生不确定顺序，且可能把目录放错的 `1.6.gguf` 与 `1.8-mmproj.gguf` 拼在一起。
2. **新增版本感知解析函数 `OcrModelRegistryResolvePaddleVl(...)`**：
   - **当 `settings.paddleVlVersion != L"auto"`（显式指定版本，如 `paddleocr-vl-1.8`）**：
     - 仅按以下受控顺序查找该版本的模型对：
       1. `paddleVlRoot\<desc.relativeDir>\model\`
       2. `paddleVlRoot\<desc.relativeDir>\`
       3. `paddleVlRoot\` 本身（**仅当**找到的 `model` 与 `mmproj` 文件名均包含 `desc.filenameToken`，防止误命中另一版本！）
     - **严禁静默回退到其他版本**；找不到时返回明确诊断错误（指出缺失的精确版本 ID 与搜索路径）。
     - `llama-server.exe` 查找顺序：优先 `paddleVlRoot\<desc.relativeDir>\llama\` → `paddleVlRoot\llama\` → `paddleVlRoot\` → 若仍未找到，允许复用 `paddleVlRoot\shared\llama\`（或另一已安装兼容版本的 `llama\` 仅作可执行文件回退，且在启动诊断中记录 `serverExePath`）。
   - **当 `settings.paddleVlVersion == L"auto"`（默认，兼容全部老用户）**：
     - 若 `paddleVlRoot` 本身直接存放了一对合法 GGUF（老用户直接把 `paddleLocalModelDir` 指到 `...\ocr\paddleocr-vl-1.6` 这种历史配置）：直接命中，并按文件名反推 `resolvedVersionId`。
     - 否则按 `autoPriority` 从高到低遍历已注册版本子目录（先查 `1.8`，再查 `1.6`）：**只装了 1.6 的老用户 100% 自动命中 1.6**；装了双版本且保持 `auto` 时优先使用新版，或用户在设置中显式选定 `1.6` / `1.8`。
   - **同目录校验**：同一个匹配对内，若 `model` 与 `mmproj` 分别命中了不同的已注册 `filenameToken`（例如人为误放 `1.6.gguf` + `1.8-mmproj.gguf`），**直接拒绝并报错**。
   - **带/不带 `-GGUF` 文件名双向兼容**（Gate-0 实测确认）：老用户本地可能存在不带 `-GGUF` 后缀的手工/历史命名（如 `PaddleOCR-VL-1.6.gguf` / `PaddleOCR-VL-1.6-mmproj.gguf`），新版下载为官方名 `PaddleOCR-VL-1.8-GGUF.gguf` / `PaddleOCR-VL-1.8-GGUF-mmproj.gguf`；`filenameToken` 子串匹配与 `ExtractModelName` 去 `-GGUF` 规则必须双向兼容，且 `/v1/models` 能力探针均可通过。
3. **`--model-dry-run` 输出向后兼容扩展**：保留既有 JSON 顶层字段不变，新增 `paddleVlSelectedVersion`、`paddleVlResolvedVersion` 与 `installedVersions[]` 列表，方便自动化验收与排障。

---

### 3.2 L0 版面目录 + L2 版面插件架构（核心重构）

#### 3.2.1 L0 `OcrLayoutModelCatalog`（`src/core/OcrLayoutModelCatalog.h`）

统一管理版面模型元数据，替代散落在 `Settings.cpp`、`PaddleDocLayoutProfile.h`、`SettingsOcrPage.cpp`、`OcrModelRegistry.h` 的四套硬编码 switch/if：

```cpp
enum class LayoutModelFamily {
    Auto,
    PPDocLayoutV4,
    PPDocLayoutV3,
    PPDocLayoutV2,
    Unknown,
};

struct OcrLayoutVersionDescriptor {
    LayoutModelFamily family;
    const wchar_t*    id;                     // L"pp_doclayout_v4", L"pp_doclayout_v3", L"pp_doclayout_v2"
    const wchar_t*    aliases[4];             // {L"pp-doclayoutv4", L"v4", nullptr, nullptr}
    const wchar_t*    pathTokens[4];          // {L"pp-doclayoutv4", L"pp_doclayoutv4", L"doclayoutv4", nullptr}
    const wchar_t*    defaultFilename;        // L"PP-DocLayoutV4.onnx"
    const wchar_t*    comboLabelEn;           // L"PP-DocLayoutV4 (quad + D2RO)"
    const wchar_t*    comboLabelZh;           // L"PP-DocLayoutV4（四边形 + D²RO）"
    const wchar_t*    statusBadgeEn;          // L"Resolved: PP-DocLayoutV4 (quad + D2RO)"
    const wchar_t*    statusBadgeZh;          // L"已解析：PP-DocLayoutV4（四边形 + D²RO）"
    const wchar_t*    downloadBundleStableId; // L"doc_layout_v4", L"doc_layout", nullptr
    bool              supportsLayoutDeform;   // V4=true, V3/V2=false
    int               autoDiscoverPriority;   // 未显式配路径时自动发现优先级
};
```

> **注意**：`OcrModelRegistryFindDocLayoutModel` 在用户已填写 `docLayoutModelPath` 时**绝对尊重显式路径**（老用户指向 `shared\PP-DocLayoutV3.onnx` 时绝不会被悄悄改成 V4）；仅在路径为空且走目录探测时按 `autoDiscoverPriority` 查找。

#### 3.2.2 L2 `IPaddleDocLayoutPlugin`（`src/ocr/layout/PaddleDocLayoutPlugin.h`）

将当前 1,354 行的 [LayoutEngine.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/layout/LayoutEngine.cpp) 拆成 **薄宿主 + 每版本独立插件**：

- **`LayoutEngine.cpp`（薄 ORT 宿主）**：
  - 负责 `OrtEnv` / `OrtSession` 生命周期、模型文件 SHA-256 诊断、`Preprocess`（800×800 RGB `[0,1]`）、构造输入张量并调用 `g_ort->Run`、长图切片（`DetectTiled`）框架与多栏物理排序。
  - 初始化时根据 `ResolveLayoutModelFamily(...)` 从 `PaddleDocLayoutPluginRegistry` 获取对应 `const IPaddleDocLayoutPlugin*`。
- **`IPaddleDocLayoutPlugin` 接口（纯虚、无状态、线程安全）**：
  ```cpp
  struct LayoutSessionIoMeta {
      std::vector<std::string> inputNames;
      std::vector<std::string> outputNames;
      std::vector<LayoutTensorMeta> outputMeta;
  };

  struct LayoutTensorBinding {
      // 插件专属索引槽（每个插件按自身契约填充，宿主不解释其含义）
      int boxesIndex = -1;
      int bboxNumIndex = -1;
      int masksIndex = -1;
      int queryIndexIndex = -1;
      int relLogitsIndex = -1;
      int roorLogitsIndex = -1;
      int warpParamsIndex = -1;
      bool hasWarpParams = false;
  };

  struct LayoutPageWarpParams {
      bool valid = false;
      float rollDeg = 0.0f;
      float quadrantConf = 0.0f;
      float shearDeg = 0.0f;
      float kx = 0.0f;
      float ky = 0.0f;
  };

  struct LayoutDecodeContext {
      const OrtApi* ort = nullptr;
      const std::vector<OrtValue*>* outputs = nullptr;
      const LayoutTensorBinding* binding = nullptr;
      const PaddleDocLayoutProfile* profile = nullptr;
      int origWidth = 0;
      int origHeight = 0;
      LONG offsetX = 0;
      LONG offsetY = 0;
      int orderBase = 0;
      bool logDetails = false;
      bool isTile = false; // 切片模式禁止输出整页 warp_params
  };

  struct LayoutDecodeOutput {
      std::vector<LayoutRegion> regions;
      LayoutPageWarpParams warpParams; // 仅支持 deform 的插件在整页模式下填充
  };

  class IPaddleDocLayoutPlugin {
  public:
      virtual ~IPaddleDocLayoutPlugin() = default;
      virtual LayoutModelFamily Family() const = 0;
      virtual PaddleDocLayoutProfile BuildProfile(LayoutThresholdProfile thresholdProfile) const = 0;
      virtual bool BindAndValidateSession(
          const LayoutSessionIoMeta& ioMeta,
          LayoutTensorBinding& binding,
          std::string& error) const = 0;
      virtual bool DecodeAndPostprocess(
          const LayoutDecodeContext& ctx,
          LayoutDecodeOutput& out,
          LayoutDetectionStageCounts* stageCounts) const = 0;
  };
  ```
- **各版本独立插件文件（全部位于既有目录 `src/ocr/layout/`）**：
  1. `PaddleDocLayoutV3Plugin.cpp`：**逐行平移冻结**现有 V3 逻辑（3 输入 + `boxes [300,7]` + `bbox_num [1]` + `masks [300,200,200]` + `PostprocessPaddleDocLayoutCandidates` + OpenCV 掩码轮廓提取），**数学行为 0 变更**。
  2. `PaddleDocLayoutV2Plugin.cpp`：**逐行平移冻结**现有 V2 逻辑（3 输入 + `boxes [N,6|7]` + `bbox_num [1]` + 矩形后处理）。
  3. `PaddleDocLayoutLegacyPlugin.cpp`：**逐行平移冻结** `Unknown` 自定义模型回退路径。
  4. `PaddleDocLayoutV4Plugin.cpp`：**全新独立实现**（见 §3.6），与 V2/V3 零共享可变状态、零分支污染。
  5. `PaddleDocLayoutPluginRegistry.cpp`：唯一注册入口 `FindPaddleDocLayoutPlugin(LayoutModelFamily)`。以后增加 V5 = 新增 `PaddleDocLayoutV5Plugin.cpp` + 注册表多加 1 行；删除 V2 = 删除 `PaddleDocLayoutV2Plugin.cpp` + 注册表删 1 行。

---

### 3.3 `OcrModelDownloadCatalog` 与双版本目录隔离

目录布局设计（零路径冲突，严格满足 [OcrModelDownloadCatalog.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/model_download/OcrModelDownloadCatalog.cpp#L259-L303) 的 `InstallPathConflicts` 不变量）：

```text
<modelRoot>/
  pp-ocrv6/
    small/...
    medium/...
  paddleocr-vl-1.6/
    model/
      PaddleOCR-VL-1.6-GGUF.gguf
      PaddleOCR-VL-1.6-GGUF-mmproj.gguf
    llama/
      llama-server.exe + runtime DLLs
  paddleocr-vl-1.8/
    model/
      PaddleOCR-VL-1.8-GGUF.gguf
      PaddleOCR-VL-1.8-GGUF-mmproj.gguf
    llama/
      llama-server.exe + runtime DLLs    # 自包含隔离，删 1.6 目录不影响 1.8，反之亦然
  shared/
    PP-DocLayoutV3.onnx                  # bundle: doc_layout
    PP-DocLayoutV4.onnx                  # bundle: doc_layout_v4
```

- **新增 Bundle ID（[OcrModelDownloadTypes.h](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/model_download/OcrModelDownloadTypes.h)）**：
  - 保留原有 `PpOcrV6Small` (`pp_ocrv6_small`)、`PpOcrV6Medium` (`pp_ocrv6_medium`)、`PaddleOcrVl16` (`paddle_vl_16`)、`DocLayout` (`doc_layout` → 显示名明确为 `PP-DocLayoutV3`)，**不改旧 `stableId` 与旧安装路径**。
  - 新增 `PaddleOcrVl18` (`paddle_vl_18` → `PaddleOCR-VL 1.8`)、`DocLayoutV4` (`doc_layout_v4` → `PP-DocLayoutV4`)。
- **老用户下载 1.8 零网络复用已有 `b9128`（独立细化方案见 [llama-shared-runtime-versioning-plan.md](llama-shared-runtime-versioning-plan.md)）**：
  - 推荐在 Phase 1 与 Phase 2 之间优先落地共享运行时槽位 `shared\llama\b9128\`（独立运行时 bundle `llama_runtime_b9128` + `requiredDependencies` 自动串联），使 `1.6` / `1.8` / 未来同代模型只存一份运行时，且老用户已有 `paddleocr-vl-1.6\llama\` 时本地原子复用、**0 次 GitHub 下载**。
  - 若暂缓共享目录拆分，退化路径也可在 `OcrModelInstaller` 扫描同 `modelRoot` 下已有合法 `.zencrop-llama-b9128.receipt` 目录做本地复制，并在 `OcrModelRegistry` 保留运行时回退查找。
- **`OcrModelInstallResult` 扩展**：
  - 新增 `std::wstring paddleVlVersion;`（下载 `paddle_vl_16` 填充 `L"paddleocr-vl-1.6"`，下载 `paddle_vl_18` 填充 `L"paddleocr-vl-1.8"`），下载完成后只写入设置草稿，由用户点击 Apply 才生效，不破坏当前生效配置。
  - 下载 `doc_layout_v4` 时返回 `docLayoutModelPath = <modelRoot>\shared\PP-DocLayoutV4.onnx`，同时设置页草稿中 `layoutModelFamily` 若原为 `pp_doclayout_v3`（显式锁定）则自动建议切换为 `auto` 或 `pp_doclayout_v4`，避免“下载了 V4 路径但家族仍锁死 V3 导致加载拒绝”的坑！
- **开发恢复脚本同步**：同步更新 [scripts/setup_zencrop_models.ps1](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/scripts/setup_zencrop_models.ps1)，支持 `-Bundle paddle_vl_18`、`doc_layout_v4`（保持旧参数 `paddle_vl_16`、`doc_layout` 完整可用）。

---

### 3.4 `LlamaServerManager` 多版本感知生命周期

解决现有 [LlamaServerManager.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/net/LlamaServerManager.cpp) 在双版本并列下的 **3 个关键缺陷**：

1. **缺陷 1（切换版本不重启服务器）**：
   - 现状（L992–1001）：仅比较 `currentDir != m_lastModelDir || currentPortStr != m_lastPortStr`。双版本共存于同一 `paddleLocalModelDir` 根目录时，把 `paddleVlVersion` 从 `1.6` 切到 `1.8` **不会重启 `llama-server`**。
   - 改造：引入规范化 `LaunchSignature`（包含 `resolvedVersionId + serverExePath + modelPath + mmprojPath + chatTemplatePath + port`）。每次 `EnsureServerStarted()` 计算当前 `LaunchSignature`，任一字段变化即自动 `StopServerLocked()` 并以新版本重启。
2. **缺陷 2（`m_serverFailed` 卡死版本切换）**：
   - 现状（L1017）：一次启动失败置 `m_serverFailed = true` 后，即使用户在设置里改换了另一个已安装版本，后续请求也会直接返回失败。
   - 改造：`LaunchSignature` 变化时自动复位 `m_serverFailed = false`；同时当用户在设置页点击 `Test Server` 时也按新签名强制重试。
3. **缺陷 3（Chat Template 硬编码 `1.6`）**：
   - 现状（L560–573）：`FindPaddle16ChatTemplate` 只检查 `modelPath.find(L"paddleocr-vl-1.6")`。
   - 改造：改为 `FindPaddleVlChatTemplate(const OcrVlVersionDescriptor* desc, const std::wstring& modelPath)`，直接从 L0 `OcrVlModelVersionCatalog` 读取 `desc->chatTemplateFilename`（1.6 与 1.8 均映射到经核验逐字节一致的模板文件，同时在 `ocr_templates\` 下保持现有文件名不变以免破坏已有打包与审计规则，或登记统一文件名并同步 `CMakeLists.txt` / `build.bat` / `scripts/architecture_audit.ps1`）。
4. **运行参数与模型名**：
   - `ExtractModelName` 优先采纳目录中 `desc->canonicalModelName`（例如 `"PaddleOCR-VL-1.8"`），未识别自定义 GGUF 才回退文件名解析；`--ctx-size` 若经 Gate-0 验证确有必要（且不显著增加小内存/CPU 机器负担），由 `desc->recommendedCtxSize` 驱动。

---

### 3.5 `PaddleCloud` 多版本解耦

将目前硬编码 `"PaddleOCR-VL-1.6"` 的 6 个文件统一收口到 L0 `OcrVlModelVersionCatalog`：
- [PaddleCloudImageOcrWorkflow.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/document/PaddleCloudImageOcrWorkflow.cpp#L99)：`PaddleCloudImageOcrRequest` 新增 `std::string modelName;`（从 `settings.paddleCloudModel` 经 `OcrVlModelVersionCatalog` 归一化，默认向后兼容 `"PaddleOCR-VL-1.6"`）。
- [PaddleCloudDocumentProtocol.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/document/PaddleCloudDocumentProtocol.cpp#L85-L89)：`IsExpectedCloudEngine` 改为查询 `OcrVlVersionFindByCanonicalName(input.model)->supportsCloudNativePdf`。
- [PaddleCloudDocumentTransport.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/document/PaddleCloudDocumentTransport.cpp#L23-L27)：`IsSupportedPaddleCloudDocumentModel` 改为查询 `supportsCloudJobs`。
- [PaddleCloudDocumentNormalizer.h](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/document/PaddleCloudDocumentNormalizer.h#L12) & `.cpp`：透传请求模型名，不再假定单一常量。
- [OcrDashboardWindow.Batch.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/ui/dashboard/OcrDashboardWindow.Batch.cpp#L71) & [SettingsOcrPage.cpp](file:///d:/GITHUB_melody0709/zencrop_ocr_pxipin/src/ocr/ui/SettingsOcrPage.cpp#L838-L842)：Cloud 任务/模型下拉从 `OcrVlModelVersionCatalog` 动态生成（过滤 `supportsCloudJobs == true`），显示 `"Document Parsing (PaddleOCR-VL-1.6)"` / `"Document Parsing (PaddleOCR-VL-1.8)"`。

---

### 3.6 `PP-DocLayoutV4` 插件详细技术设计（`src/ocr/layout/`）

所有 V4 专有代码与 V3 物理隔离，包含 3 个模块化单元：

#### 1. 会话绑定与张量解析（`PaddleDocLayoutV4Plugin.cpp`）
- **宿主去耦要求（Gate-0 关键修正）**：由于 `fetch_name_2` 在 V3 中是 `INT32` 3D 掩码、在 V4 中是 `INT64` 2D `qi`，`LayoutEngine` 宿主**不得**在插件绑定之前按 `fetch_name_2` 预设 `m_masksOutputIndex`；输出绑定完全下沉至各插件的 `BindAndValidateSession()`。
- **输入契约**：严格校验 3 输入（`im_shape`、`image`、`scale_factor`），与 V3 相同。
- **输出契约**（已由 Gate-0 实测锁死）：
  - 允许 **5 输出**（无形变头）或 **6 输出**（官方 `PP-DocLayoutV4_onnx/inference.onnx` 实测为 6 输出），均需严格校验第 3 输出为 2D `qi`（而非 V3 的 3D `masks`）：
    - `[0] fetch_name_0`（`bbox_pred`）：`FLOAT`，2D `[300|-1, 10]`，行格式 `[cls_id, score, x1, y1, x2, y2, x3, y3, x4, y4]`。
    - `[1] fetch_name_1`（`bbox_num`）：`INT32`，1D `[1|-1]`，运行时 `[1]`，满足 `0 <= bbox_num[0] <= N`。
    - `[2] fetch_name_2`（`qi`）：**`INT64`**（同时兼容 `INT32` 读取兜底，统一转 `size_t`），2D `[1|-1, 300|-1]`，运行时 `[1, 300]`，值域校验 `0 <= qi < Q`。
    - `[3] fetch_name_3`（`rel_logits`）：`FLOAT`，3D `[1|-1, 300, 300]`（兼容动态 `Q`）。
    - `[4] fetch_name_4`（`roor_logits`）：`FLOAT`，3D `[1|-1, 300, 300]`，与 `rel_logits` 维度一致。
    - `[5] fetch_name_5`（`warp_params`，官方 ONNX 实测存在）：`FLOAT`，2D `[1|-1, 5]`。
- **Quad → AABB 派生与负坐标容忍（Gate-0 关键修正）**：每条记录同时保留原始 4 点 `quad`（`std::array<PaddleDocPointF, 4>`）和派生轴对齐 `AABB`（`min/max(x1..x4), min/max(y1..y4)` 经 `PaddleDocRoundNearestEven` 对齐上游 `np.round`）。Gate-0 实测显示 V4 原始 quad 顶点可能存在轻微负值（如 `-1.1` / `-33.4`）或略超 `W/H`，因此仅在最终步骤将 AABB 裁剪到 `[0, W] × [0, H]`，**不得因顶点轻微越界而丢弃或判定 quad 非法**；传给 `cv::fillPoly` 时 OpenCV 自动安全裁切负局部坐标。

#### 2. D²RO 双关系阅读顺序解码器（`PaddleDocLayoutD2Ro.h` + `.cpp`）
完全 1:1 复现 `PaddleX/release/3.8` `paddlex/inference/models/layout_analysis/utils.py::compute_reading_order`（纯 STL，零外部依赖，易单测）：
1. 接收阈值过滤后保留框的 `qi[0..K-1]`；若 `K <= 1` 直接返回 `{0}`。
2. 对 `qi` 去重排序得 `unique_qi[0..M-1]` 与逆映射 `inv_map[0..K-1]`，切片构造 `M × M` 的 `sub_roor` 与 `sub_rel`。
3. **构图**：`sub_roor[i, j] > 0` 且 `i != j` 作为有向边 `(i -> j)`，权重 `sub_roor[i, j]`。
4. **贪心去环**：循环 DFS 查找首个有向环，删除环内权重最小的边，直至形成 DAG。
5. **数值稳定 Sigmoid 与投票**：
   - `rel_scores[i, j] = (x >= 0) ? 1 / (1 + exp(-x)) : exp(x) / (1 + exp(x))`（`x = sub_rel[i, j]`，防 ±1e4 logits 溢出），对角线置 `0`。
   - `node_votes[j] = sum_i rel_scores[i, j]`（列和，对齐 `np.sum(rel_scores, axis=0)`）。
6. **连通分量 + 分量内 Kahn 拓扑排序**：
   - 无向并查集划分连通分量；
   - 分量内执行 Kahn 拓扑排序，多个零入度候选时选 Borda 分 `sum_{o in candidates, o != c} local_rel[c][o]` 最大者（平局选较小本地索引）；
   - 分量间按 `mean(node_votes[node])` 升序排列（保持确定性 tie-break），拼接得全页顺序并写回 `pos[inv_map[k]]`。

#### 3. Quad 几何后处理（`PaddleDocLayoutV4Plugin.cpp`，复用 `Clipper2`）
严格对齐 PaddleX `LayoutAnalysisProcess::apply` 与 `filter_boxes` 的 `quad != None` 路径（**独立函数，不改动 V3 现有的 `PostprocessPaddleDocLayoutCandidates` 行为**）：
1. **分数过滤**：严格 `score > classThreshold`（Official 全类 `0.30`，Balanced/Recall 映射同 V3 曲线）。
2. **D²RO 阅读顺序计算**：在分数过滤之后、NMS 之前调用 `ComputeD2RoReadingOrder`（与上游行 L1047 一致）。
3. **Quad NMS（`nms_quad`）**：用 `Clipper2` 构造每个 quad 的有效多边形（`Union(..., FillRule::NonZero)` 对应 Shapely `make_valid`），先做 AABB 不相交快筛再求交面积，按 `iou_same=0.60` / `iou_diff=0.98` 抑制。
4. **整页大图过滤**：对 `classId == 14`（`image`）用 Shoelace 公式算 quad 面积，横图 `> 0.82 * W * H`、竖图 `> 0.93 * W * H` 丢弃（全丢保护不变）。
5. **Containment 合并（`check_containment_quad`）**：对 `layout_merge_bboxes_mode == "large"` 的类（3/5/6/15/17），若 `quad_inter(i, j) / area(i) >= 0.90` 则丢弃被包含的 `i`。
6. **按 D²RO 排序 & 坐标裁剪**：按 `readingOrder` 升序排列（queryIndex 破平），将 AABB 裁到 `[0, W] × [0, H]` 并过滤退化框与 `reference`（classId=18）。
7. **Quad 重叠过滤（`filter_boxes`）**：
   - 小边 `< 6 px` 丢弃；
   - `inline_formula`（classId=15）与其他框小面积重叠率 `> 0.5` 时丢弃 `inline_formula`；
   - 一般重叠率 `> 0.7` 时，保护对（`{image, table, seal, chart}` 跨类规则与上游一致）跳过，否则按 Shoelace 面积保留更大者。
8. **裁切遮白衔接**：`LayoutRegion` 新增 `bool hasCustomPolygon = false;`（兼容既有 `polygonFromMask` 字段），V4 写入 4 点 quad 时置 `hasCustomPolygon = true`。`PaddleDocRecognitionImage.cpp` 的 `ApplyPolygonMask` 改判断 `region.polygonFromMask || region.hasCustomPolygon`，从而 V4 倾斜四边形裁切自动获得白底遮罩。

#### 4. 页面形变矫正（`PaddleDocPageRectify.h` + `.cpp`，Phase 4 接入，默认关闭）
完全对齐 PaddleX `page_rectify.py` + `crop_image_regions.py::rectify_shape_crop`：
- 门限：`conf >= 0.9`，且 `|residual_roll| >= 2.0°` 或 `|shear| >= 2.0°` 或 `keystone_deg >= 2.0°` 触发完整 3×3 RQ 单应矩阵（`_MIN_DENOM = 0.15` 防消失线退化）；仅 90° 倍数旋转（`q != 0` 且细微形变未超阈）走无插值 `rot90`；否则不矫正。
- 裁切时仅在 `PaddleDocRecognitionImage` 内部用 `cv::warpPerspective`（等面积缩放 + `max_scale=4.0` 上限 + 白色填充 + 变换后 quad 遮罩）生成送往 VLM 的位图；**绝不修改 `LayoutRegion::bbox` 与原图叠加框坐标**。
- 当 `OcrSettings::docUseLayoutDeform == false` 或当前插件 `supportsLayoutDeform == false`（V2/V3）或处于长图切片（`isTile == true`）时，完全跳过零开销。

#### 5. 长图切片（`DetectTiled`）在 V4 下的策略
- 每个 tile 独立执行 V4 检测与单 tile 内 D²RO 解码；`orderBase` 按 tile 顺序递增偏移（延续现有机制），tile 间拼接沿用 `ReconcileTileRegions` / `FuseFullAndTileRegions`；切片调用一律传 `isTile = true`，关闭整页 `warp_params` 以免局部块误估整页透视。

---

## 4. 持久化配置与 UI 交互设计

### 4.1 `OcrSettings` 字段扩展（`src/core/Settings.h` & `src/core/Settings.cpp`）

| 字段 | 类型 | 默认值 | SectionTable 归一化规则 | 作用范围 |
|---|---|---|---|---|
| `paddleVlVersion` | `std::wstring` | `L"auto"` | 允许 `L"auto"` 或 `OcrVlModelVersionCatalog` 中任意已注册 `id`（大小写不敏感归一）；非法值回退 `L"auto"` | 本地 VLM / 本地文档解析 |
| `paddleCloudModel` | `std::wstring` | `L"PaddleOCR-VL-1.6"` | 允许 catalog 中 `supportsCloudJobs == true` 的 `canonicalModelName`（大小写归一）；缺键保持 `L"PaddleOCR-VL-1.6"` | 云端图像 & 原生 PDF |
| `layoutModelFamily`（既有） | `std::wstring` | `L"auto"` | 改为查 `OcrLayoutModelCatalog`：支持 `auto`、`pp_doclayout_v4`（别名 `pp-doclayoutv4`/`v4`）、`pp_doclayout_v3`、`pp_doclayout_v2` | 本地文档解析 |
| `docUseLayoutDeform` | `bool` | `false` | 标准 bool 字段（`kOcrOwnedBools`） | 仅 V4 生效，默认关闭 |

### 4.2 老用户无痛升级迁移矩阵（6 类场景逐条核验）

| 老用户现状（`settings.json` 缺新字段） | 新版加载后解析结果 | 实际运行模型 | 是否需要重下 / 改配置 |
|---|---|---|---|
| `paddleLocalModelDir = <root>`（内有 `paddleocr-vl-1.6/`），`docLayoutModelPath = <root>\shared\PP-DocLayoutV3.onnx` | `paddleVlVersion="auto"`, `layoutModelFamily="auto"` | `VL-1.6` + `PP-DocLayoutV3` | **零操作，行为 100% 不变** |
| `paddleLocalModelDir = D:\...\ocr\paddleocr-vl-1.6`（直接指到 1.6 目录） | `paddleVlVersion="auto"` 命中目录内 1.6 对 | `VL-1.6` | **零操作，行为 100% 不变** |
| `layoutModelFamily = "pp_doclayout_v3"` + 显式 V3 路径 | 保持 `pp_doclayout_v3` → `PaddleDocLayoutV3Plugin` | `PP-DocLayoutV3` | **零操作，数学结果零漂移** |
| `paddle_cloud`（旧配置无 `paddleCloudModel`） | 缺键默认 `"PaddleOCR-VL-1.6"` | Cloud `1.6`（可在设置一键切 `1.8`） | **零操作，平滑可选升级** |
| 老用户接着下载了 `paddle_vl_18` + `doc_layout_v4` | `<root>` 下 `1.6` 与 `1.8`、`V3` 与 `V4` 完整共存 | 在设置里自由切换 1.6/1.8 与 V3/V4 做 A/B | **原有 1.6/V3 完好无损** |
| 老用户把 `paddleVlVersion` 显式设为 `paddleocr-vl-1.8` 但未下载 1.8 | 拒绝静默回落 1.6，报错提示缺少 1.8 模型 | 明确报错引导至 `Manage Models...` | **杜绝误测假阳性** |

### 4.3 UI 调整（双语全覆盖，遵守 `SettingsDialog` 页面契约）

1. **Settings → OCR 主页（`SettingsOcrPage.cpp` & `resources.rc`）**：
   - **PaddleOCR-VL Local 区域**：新增 `VL Version:` / `模型版本：` 下拉框（`Auto (prefer latest installed)` + 从 `OcrVlModelVersionCatalog` 动态枚举已注册版本，并在括号中提示本地是否已就绪，如 `PaddleOCR-VL 1.8` / `PaddleOCR-VL 1.6`）。
   - **PaddleOCR Cloud 区域**：既有 `IDC_PADDLE_TASK`（当前只有 1 项硬编码 `PaddleOCR-VL-1.6`）改为从 `OcrVlModelVersionCatalog` 动态枚举所有 `supportsCloudJobs == true` 的版本，支持切换 `Document Parsing (PaddleOCR-VL-1.6)` 与 `Document Parsing (PaddleOCR-VL-1.8)`。
   - **模式切换与 `Manage Models...` 默认选中**：若当前 `paddleVlVersion` 为 `paddleocr-vl-1.8`（或 `auto` 且未安装 1.6）则默认选中 `PaddleOCR-VL 1.8` bundle，若显式为 `1.6` 则默认选中 `PaddleOCR-VL 1.6` bundle。
2. **Document Options 子对话框（`OcrDocOptionsProc`）**：
   - `Model Family` 下拉由 `OcrLayoutModelCatalog` 动态填充：`Auto`、`PP-DocLayoutV4 (quad + D²RO)`、`PP-DocLayoutV3 (mask/auto polygon)`、`PP-DocLayoutV2 (rect)`。
   - **快捷同目录切换便利性**：当用户将 `Model Family` 从 V3 切到 V4（或反向），且当前 `docLayoutModelPath` 所在目录中存在目标版本的默认文件（如同目录既有 `PP-DocLayoutV3.onnx` 又有 `PP-DocLayoutV4.onnx`），提供自动/联动切换（或提示一键定位），大幅降低双版本对比测试的手工浏览成本；若目录中无对应文件则保持原路径并在 `IDC_LAYOUT_FAMILY_STATUS` 清晰提示不匹配。
   - 新增复选框 `Rectify skewed/photographed pages (PP-DocLayoutV4)` / `矫正倾斜/拍照页面形变（仅 PP-DocLayoutV4）`（绑定 `docUseLayoutDeform`，仅在解析家族 `supportsLayoutDeform == true` 时启用，V2/V3 时置灰不误导）。
3. **Model Manager 对话框（`OcrModelDownloadDialog.cpp`）**：
   - 下拉列表自动列出全部 6 个 bundle：`PP-OCRv6 Small`、`PP-OCRv6 Medium`、`PaddleOCR-VL 1.8`、`PaddleOCR-VL 1.6`、`PP-DocLayoutV4`、`PP-DocLayoutV3`。
   - 保持现有流式续传、SHA-256 校验、`Verify / Repair`、HF/ModelScope 镜像切换完全复用。

---

## 5. 守护与回归防线（Zero-Regression Guardrails）

### 5.1 既有测试“冻结不放宽”规则

以下既有契约测试在全周期内**禁止删改或放宽已有 V3 / 1.6 断言**（只允许追加新用例）：
- `tests/test_paddle_doc_layout_profile.cpp`
- `tests/test_paddle_doc_layout_postprocess.cpp`
- `tests/test_paddle_doc_layout_mask_postprocess.cpp`
- `tests/test_paddle_doc_layout_tile_reconciliation.cpp`
- `tests/test_paddle_doc_engine_policy.cpp`
- `tests/test_paddle_doc_vlm_request.cpp`
- `tests/test_ocr_model_registry_contract.cpp`
- `tests/test_cloud_native_pdf_contract.cpp`
- `tests/test_cloud_native_pdf_materializer_contract.cpp`
- `tests/test_startup_registration_contract.cpp`
- `tests/test_ocr_multiengine_runtime_contract.cpp`

### 5.2 新增自动化契约测试

| 新增测试目标 | 覆盖内容与守卫目标 |
|---|---|
| `test_ocr_version_plugin_catalog_contract` | 验证 VL/Layout 注册表 ID 唯一性、与下载 Catalog 双向映射一致、`OcrModelDownloadValidateCatalog` 全通过（无路径冲突、全不可变 HTTPS + SHA-256）、`auto` 对仅装 1.6+V3 的老用户 100% 命中 1.6+V3、显式选择 1.8 时绝不静默回落 1.6、跨版本混配 `1.6.gguf + 1.8-mmproj.gguf` 被明确拒绝 |
| `test_paddle_doc_layout_v4_d2ro_contract` | 覆盖 D²RO 关键边界：单框、多框无环、单环/双环贪心删最弱边、多连通分量、Borda 破平、±1e4 极端 logits 数值稳定（无 NaN/Inf）、同一 `qi` 多标签复用，与 PaddleX 3.8 Python 黄金输出逐项比对 |
| `test_paddle_doc_layout_v4_quad_postprocess_contract` | 覆盖 V4 Quad NMS（旋转框不误杀）、Shoelace 大图过滤（含全丢保护）、Quad containment（0.90 阈值）、Quad overlap 过滤（inline_formula 0.50、保护对、面积比较）、V3/V4 插件隔离性校验 |
| `test_paddle_doc_page_rectify_contract` | 覆盖 `plan_page_correction` / `build_page_homography`（`conf < 0.9` 不矫正、纯 90°/180°/270° 走无损 rot90、细微倾斜 ≥ 2° 走 RQ 单应、`_MIN_DENOM=0.15` 透视防退化、等面积缩放与 `max_scale=4.0`），与 PaddleX 3.8 `page_rectify.py` 数值对齐（误差 `< 1e-6`） |
| `test_settings_ocr_version_persistence_contract` | 覆盖 `paddleVlVersion`、`paddleCloudModel`、`layoutModelFamily=pp_doclayout_v4`、`docUseLayoutDeform` 的读写、缺键老配置向后兼容、非法值回退与字段级 merge |

### 5.3 每次提交必跑门禁

1. `cmd.exe /d /c build.bat`（自动执行 `scripts/check_architecture.ps1` 全 16 条规则 + 静态库与烟雾目标编译链接）
2. `pwsh -NoProfile -ExecutionPolicy Bypass -File scripts\check_i18n_literals.ps1`（中英双语零遗漏）
3. `ctest --test-dir build --output-on-failure -L hermetic`（含全部既有冻结测试 + 新增插件契约测试）

---

## 6. 分阶段实施路线与退出判据

### Gate-0：上游实机摸底（✅ 本地端已完成，见 §1.4）
- **结论**：`PP-DocLayoutV4.onnx`（6 输出含 `warp_params`，`qi` 为 `INT64`，CPU 实测较 V3 提速 `1.40×–1.55×`）与 `llama-server b9128 + PaddleOCR-VL-1.8-GGUF`（1.54s 就绪，Formula/OCR/Table OTSL 全部跑通，无需升级 `llama.cpp`）均已实机验证通过；仅剩 Cloud 1.8 待 Phase 2 用实机 Token 核验一次。

### Phase 1：插件化底座与文件解耦重构（仅搬迁现有 1.6 / V3 / V2，不引入新模型行为）
- **动作**：
  - 按 §3.0 文件蓝图完成目录内拆分，并将所有新增 `.cpp` 显式登记到 `CMakeLists.txt` 与 `build.bat`。
  - L0 新增 `OcrVlModelVersionCatalog`（含 `OcrVlProtocolKind` / `OcrVlTableOutputFormat` 预留）、`OcrLayoutModelCatalog`，升级 `OcrModelRegistry` 版本感知解析与防跨版本混配校验。
  - L1 `LlamaServerManager` 升级为 `LaunchSignature` 驱动（切换自动重启、失败状态复位、查表 chat template）。
  - L2 将 `LayoutEngine` 拆为薄宿主 + `PaddleDocLayoutPluginRegistry` + `V3/V2/Legacy` 独立插件文件（V3 逐行平移冻结）；新增 `PaddleVlProtocolAdapter` 收口 VLM 协议与表格后处理；`PaddleCloud*` 改为读 L0 catalog。
  - L4 设置页与下载对话框改为遍历 catalog 动态填充（此时列表中仍只有 1.6 与 V3/V2）。
- **退出判据**：`build.bat` + `check_architecture.ps1`（含 `ARC-NEWDIR` 与高频头棘轮全绿）+ `check_i18n_literals.ps1` + **全部既有测试 100% 零修改通过**（证明重构本身零回归）。

### Phase 2：像插件一样插入 `PaddleOCR-VL-1.8`（本地 GGUF + 云端 1.8）
- **动作**：
  - 在 `OcrVlModelVersionCatalog` 追加 `paddleocr-vl-1.8` 1 条描述项。
  - 在 `OcrModelDownloadCatalog` 与 `setup_zencrop_models.ps1` 追加 `paddle_vl_18` bundle（固定 HF/ModelScope commit + size + SHA-256）。
  - 补齐 `OcrSettings` 的 `paddleVlVersion` / `paddleCloudModel` UI 绑定与单元测试。
- **退出判据**：离线契约测试全绿；实机可在设置页自由切换 `VL-1.6` / `VL-1.8`（均配 `PP-DocLayoutV3`）以及 Cloud `1.6` / `1.8`，确认 `llama-server` 切换时自动重启且日志/诊断中 `modelName`、`sha256`、`chatTemplate` 准确无误。

### Phase 3：像插件一样插入 `PP-DocLayoutV4`（Quad + D²RO）
- **动作**：
  - 在 `OcrLayoutModelCatalog` 追加 `pp_doclayout_v4` 1 条描述项。
  - 新增 `PaddleDocLayoutD2Ro.h/.cpp` 与 `PaddleDocLayoutV4Plugin.cpp`，在 `PaddleDocLayoutPluginRegistry` 注册 1 行。
  - 在 `OcrModelDownloadCatalog` 与 `setup_zencrop_models.ps1` 追加 `doc_layout_v4` bundle（安装到 `shared\PP-DocLayoutV4.onnx`，与 `PP-DocLayoutV3.onnx` 共存）。
  - 扩展 `PaddleDocRecognitionImage::ApplyPolygonMask` 支持 `hasCustomPolygon`（V4 4 点 quad 遮白）。
  - 补齐 D²RO 与 Quad 后处理黄金契约测试。
- **退出判据**：全部 hermetic 测试全绿；实机完成 **2×2 交叉矩阵**（`V3+1.6`、`V3+1.8`、`V4+1.6`、`V4+1.8`）对比测试（多栏论文、复杂表格、公式、生僻字、倾斜截图、长图切片），确认 V3+1.6 结果与基线一致、V4 速度与阅读顺序达预期。

### Phase 4（已确认上游支持）：`PP-DocLayoutV4` 页面形变矫正（`use_layout_deform`）
- **动作**：
  - Gate-0 已确认官方 `PP-DocLayoutV4.onnx` 内置第 6 输出 `fetch_name_5`（`warp_params [1, 5]`），可直接实施。
  - 新增 `PaddleDocPageRectify.h/.cpp`，接入 `PaddleDocRecognitionImage` 裁切路径与 `docUseLayoutDeform` 设置开关（默认关闭）。
  - 补齐 `test_paddle_doc_page_rectify_contract` 数值对齐测试与拍照/透视畸变样张实机 A/B 验收。
- **退出判据**：默认关闭时对普通截图零性能/画质影响；开启后在 90° 旋转、倾斜与透视拍照样张上识别率显著提升，且工作台原图框选叠加层坐标完全不偏移。

---

## 7. 未来增删模型版本的“插件操作手册”

完成本方案后，未来演进不再需要满仓搜索硬编码字符串，也不必触碰已有稳定版本的代码：

### 7.1 未来 3 类常见演进的精确改动范围

| 未来场景 | 需改/新增的位置 | 绝对无需触碰的旧代码 |
|---|---|---|
| **新增 VL-1.9**（同架构/同协议权重升级） | ① `OcrVlModelVersionCatalog.cpp` 加 1 条描述项；② `OcrModelDownloadCatalog.cpp` + `setup_zencrop_models.ps1` 加 1 个固定 SHA-256 bundle | **0 行业务代码改动**：`LlamaServerManager`、`PaddleVlProtocolAdapter`、`PaddleCloud*`、`Settings.cpp`、`SettingsOcrPage.cpp`、`OcrModelDownloadDialog.cpp` 全部自动生效 |
| **新增 VL-2.0**（协议/Prompt/表格格式/后端大改） | ① `OcrVlProtocolKind` 加新枚举 + `src/ocr/engine/` 新增 1 个独立 `PaddleVlV2Adapter.cpp`（若改模板再放 1 份新 `.jinja`）；② 上述 2 张目录表各加 1 条 | **1.6 / 1.8 代码零触碰**：`PaddleVlLlamaClient` 与 V1 协议路径完全冻结 |
| **新增 PP-DocLayoutV5**（新 ONNX 输出结构） | ① `OcrLayoutModelCatalog.h` 加 1 个枚举值与 1 条描述项；② `src/ocr/layout/` 新增 1 个 `PaddleDocLayoutV5Plugin.cpp` + `Registry` 注册 1 行（可复用 `PaddleDocLayoutD2Ro` / `PaddleDocPageRectify`）；③ 下载表加 1 项 | **V2 / V3 / V4 与宿主零触碰**：`LayoutEngine.cpp`、`PaddleDocLayoutV2/V3/V4Plugin.cpp`、`Settings.cpp`、`SettingsOcrPage.cpp` 均不动 |

### 7.2 退役/移除一个旧版本（示例：未来移除 VL-1.6 或 V2）
1. **软退役（推荐首步）**：将目录项 `deprecated = true`，从下载管理器默认推荐中隐藏，但保留运行时插件，老用户本地已有文件仍可继续运行并看到温和升级提示。
2. **彻底移除**：删除对应 `*Plugin.cpp`（或独立协议 Adapter）、从 Registry / L0 Catalog / 下载表与构建清单移除该条目；老 `settings.json` 中的废弃 ID 自动经 `Settings.cpp` 的 catalog 校验安全回退为 `L"auto"`，绝不崩溃或破坏其他版本。
