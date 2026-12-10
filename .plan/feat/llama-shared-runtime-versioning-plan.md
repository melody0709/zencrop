# `llama.cpp` 共享运行时目录（`shared\llama\`）与版本化升级优化方案

> **状态**：独立小型优化方案（可与 [paddleocr-vl-1.8-plugin-versioning-plan.md](paddleocr-vl-1.8-plugin-versioning-plan.md) 衔接实施，也可作为其 Phase 2 前置/独立迭代落地）
> **前置评估结论**：
> - **`llama.cpp`**：上游已演进至 `v1.1.1`（SemVer + `ggml v1.2.0`），但 Gate-0 已实测现行 `b9128` 100% 兼容 `PaddleOCR-VL-1.6` 与 `1.8`。**本期锁定 `b9128` 不升级**，优先把运行时目录结构理顺，为后续独立升级（如 `v1.1.1+` 或 CUDA/Vulkan 后端）铺路。
> - **`onnxruntime.dll`**：上游已至 `v1.32.0`，ZenCrop 随包打包 `1.25.0`（`ORT_API_VERSION=25`），`PP-OCRv6` / `PP-DocLayoutV3` / `PP-DocLayoutV4` 均实测零报错且 V4 提速 1.40×–1.55×。**本期不升级 `onnxruntime.dll`**（不在本方案范围）。

---

## 0. 问题背景与优化目标

### 0.1 现状痛点
1. **多版本模型并列导致 `llama.cpp` 冗余下载与磁盘重复**：当前 `paddle_vl_16` 将 `llama-b9128` 解压到 `paddleocr-vl-1.6\llama\`（解压后 ~40–140 MB，22 个文件）。若 `1.6`、`1.8`、未来的 `1.9`、`2.0` 各自内嵌一份，既浪费磁盘，又迫使国内用户在只有 GitHub 单源的情况下重复下载 `llama-b9128-bin-win-cpu-x64.zip`。
2. **下载目录守卫限制共享路径**：[OcrModelDownloadCatalog.cpp](../../src/ocr/model_download/OcrModelDownloadCatalog.cpp#L283-L288) 的 `InstallPathConflicts` 禁止两个 bundle 声明相同的 `relativeInstallPath`，因此不能简单把两个 bundle 的 artifact 都指到同一个 `shared\llama`。
3. **未来升级 `llama.cpp` 缺乏安全隔离机制**：如果直接把新版覆盖进平铺的 `shared\llama\`：
   - 新旧版 DLL 清单不同（例如 `ggml v1.2.0` 增删后端 DLL）会留下脏文件；
   - 正在运行旧版 `llama-server.exe` 时覆盖易触发 `ModelInUse`；
   - 新版若对某个旧 VLM 模型出现回归（例如模板解析或特定 CPU 指令集问题），无法按模型版本隔离回退。

### 0.2 核心设计目标
1. **同版本运行时只存一份、只下一次**：`1.6`、`1.8` 及未来同代模型共用同一份 `shared\llama\b9128\`。
2. **老用户零下载平滑复用**：本机已有 `paddleocr-vl-1.6\llama\` 时，下载 `1.8` **不连 GitHub**，直接校验/复用本地 `b9128`（或迁移至 `shared\llama\b9128\`）。
3. **纳入版本化升级治理**：未来升级 `llama.cpp`（例如新增 `v1.1.1`、CUDA/Vulkan 包）就像新增一个插件槽位——落盘到 `shared\llama\<runtimeId>\`，不覆盖旧槽位、按 VLM 版本描述表绑定所需运行时、可安全回滚与清理旧槽位。

---

## 1. 目录布局设计（版本化共享运行时槽位）

```text
<modelRoot>/
  .zencrop/
    staging/
    receipts/
  shared/
    PP-DocLayoutV3.onnx
    PP-DocLayoutV4.onnx
    llama/
      b9128/                         # 共享运行时槽位（1.6 / 1.8 / 未来兼容版共用此一份）
        llama-server.exe
        ggml-base.dll
        ggml-cpu-*.dll ... (22 files)
        .zencrop-llama-b9128.receipt
      v1.1.1/                        # [未来示例] 升级新版或引入 GPU 后端时独立落槽，不覆盖 b9128
        llama-server.exe
        ...
        .zencrop-llama-v1.1.1.receipt
  paddleocr-vl-1.6/
    model/
      PaddleOCR-VL-1.6-GGUF.gguf
      PaddleOCR-VL-1.6-GGUF-mmproj.gguf
    llama/                           # [老用户历史目录] 只读兼容兜底，不强制删除
  paddleocr-vl-1.8/
    model/                           # 纯模型权重，不再各自存放 llama/
      PaddleOCR-VL-1.8-GGUF.gguf
      PaddleOCR-VL-1.8-GGUF-mmproj.gguf
```

---

## 2. 技术设计（不破现有分层，改动小而精准）

### 2.1 L0 运行时注册表（`src/core/OcrLlamaRuntimeCatalog.h`）

与 VLM/Layout 插件化架构保持一致，将 `llama.cpp` 运行时也收口为 L0 描述表（零高频头依赖）：

```cpp
struct OcrLlamaRuntimeDescriptor {
    const wchar_t* id;                // 稳定 ID，如 L"llama-b9128-cpu-x64"
    const wchar_t* slotDirName;       // 共享槽位目录名，如 L"b9128" -> shared\llama\b9128
    const wchar_t* receiptFilename;   // L".zencrop-llama-b9128.receipt"
    const wchar_t* backendKind;       // L"cpu" (未来可扩展 L"vulkan" / L"cuda")
    const wchar_t* downloadBundleId;  // 对应下载管理器中的运行时 bundle 或依赖 ID
    bool           deprecated;
};
```

- 在 `OcrVlVersionDescriptor` 中仅记录一个 `const wchar_t* requiredLlamaRuntimeId;`（当前 `1.6` 与 `1.8` 均指向 `L"llama-b9128-cpu-x64"`）。
- 未来如果 `VL-2.0` 必须用新版 `llama.cpp`，只需在 `OcrLlamaRuntimeCatalog` 加 1 条新槽位描述并把 `VL-2.0` 的 `requiredLlamaRuntimeId` 指向它，**`1.6 / 1.8` 继续稳稳跑在 `b9128` 上**。

### 2.2 下载与依赖复用机制（`src/ocr/model_download/`）

解决 `InstallPathConflicts` 且保证用户操作“一键完成、无需分两步下”：

1. **方案选型：独立运行时 Bundle + 自动前置依赖（`dependsOnBundle`）**
   - 在 `OcrModelDownloadCatalog.cpp` 中：
     - 新增共享运行时 bundle：`OcrModelBundleId::LlamaRuntimeB9128`（`stableId = L"llama_runtime_b9128"`，唯一拥有安装路径 `shared\llama\b9128`），满足 `InstallPathConflicts` 零路径冲突。
     - `OcrModelBundleSpec` 新增可选字段 `std::vector<OcrModelBundleId> requiredDependencies;`：
       - `paddle_vl_16`：`artifacts` 仅含 2 个 `.gguf`，`requiredDependencies = { LlamaRuntimeB9128 }`；
       - `paddle_vl_18`：`artifacts` 仅含 2 个 `.gguf`，`requiredDependencies = { LlamaRuntimeB9128 }`。
   - **用户体验**：
     - 用户在 `Manage Models...` 选中 `PaddleOCR-VL 1.8` 点 `Download` 时，`OcrModelDownloadService` 自动展开依赖顺序：`[LlamaRuntimeB9128 (若未就绪), PaddleOcrVl18]`，一次点击完成，进度条统一汇总总字节数。
     - 下载完 `1.8` 后再下 `1.6`（或反向），`LlamaRuntimeB9128` 已在 `shared\llama\b9128` 通过 receipt 校验，**直接跳过，0 字节重复下载**。
2. **老用户零网络迁移（`TrySeedSharedLlamaFromLegacy`）**
   - 当 `OcrModelDownloadService` 检查到 `shared\llama\b9128` 尚未就绪、即将从 GitHub 下载 `llama-b9128` 前：
     - 自动扫描 `<modelRoot>\paddleocr-vl-1.6\llama\`（老用户历史安装位置）：
       - 若存在全部 22 个白名单文件 **且** `.zencrop-llama-b9128.receipt` 与当前 `b9128` SHA-256 匹配：直接本地原子复制到 `shared\llama\b9128\` 并写 receipt（< 0.2s，**跳过 GitHub 下载**）。
       - 若老用户是脚本/手动安装（无 receipt 但 22 个文件齐全且 `llama-server.exe --version` 输出 `9128`）：运行时回退路径依然直接可用（见 §2.3），不强制重下；若用户主动点 `Verify / Repair` 则按严谨 SHA-256 契约补齐。
3. **动态按运行时槽位校验白名单**：
   - 将 [OcrModelInstaller.cpp](../../src/ocr/model_download/OcrModelInstaller.cpp#L27-L56) 中硬编码的 `kLlamaReceiptName` 与 `LlamaRuntimeFiles()` 改为按 `runtimeId` 查表，这样未来新增 `v1.1.1`（若其 DLL 清单增减）不会破坏 `b9128` 的既有白名单校验。

### 2.3 `OcrModelRegistry` 查找顺序与旧目录兼容（`src/core/OcrModelRegistry.h`）

按如下确定性优先级查找 `llama-server.exe`（兼顾新共享槽位与老用户历史目录）：
1. `<modelRoot>\shared\llama\<requiredSlotDir>\`（如 `shared\llama\b9128\`，**首选**）
2. `<modelRoot>\<versionRelativeDir>\llama\`（兼容老用户已有的 `paddleocr-vl-1.6\llama\` 或手工独立放置）
3. `<modelRoot>\shared\llama\`（兼容用户手动平铺放入的自定义 CUDA/Vulkan `llama-server`）
4. `<modelRoot>\llama\` 或 `<modelRoot>\` 本身
5. 若当前版本与其它已注册版本要求**相同的 `requiredLlamaRuntimeId`**，允许回退查找同 `modelRoot` 下另一版本目录中的 `<otherVersionDir>\llama\`（例如老用户只手动放了 `paddleocr-vl-1.8\model\*.gguf`，直接复用已有的 `paddleocr-vl-1.6\llama\`）

> **跨版本安全约束**：仅在 `requiredLlamaRuntimeId` 相同时允许跨目录回退；若未来 `VL-2.0` 要求新版 `v2.0` 运行时，绝不会误拿旧的 `b9128` 去跑 `VL-2.0`。

---

## 3. 未来 `llama.cpp` 版本升级策略（如何治理）

以后 `llama.cpp` **应该纳入受控版本升级**，但不跟随上游每周/每月滚动追新，而是采用**“按需升槽 + A/B 实测 + 慢淘汰”**策略：

1. **触发升级的 3 个正当理由**（满足其一才开新槽位，否则保持不动）：
   - 新 OCR 模型（如 `VL-1.9` / `2.0`）需要 `b9128` 不支持的新模型架构或 GGUF 张量类型；
   - 新版 `llama.cpp` 在目标硬件上经实机 A/B 基准验证有显著收益（例如 CPU 推理提速 ≥ 15%–20%，或修复明确影响用户的 Bug 如 AMD Vulkan/ROCm 零输出）；
   - 需要扩展官方预编译 GPU 后端包（如 Vulkan / CUDA sidecar 运行时）。
2. **升级落地标准流程（4 步）**：
   - **Step 1**：离线核验目标 release ZIP 的精确文件清单与 SHA-256，并在本机对**所有现役 VL 模型（1.6 + 1.8 + …）**跑通 `/v1/models`、`/props`、`Formula / OCR / Table` 回归与耗时对比。
   - **Step 2**：在 `OcrLlamaRuntimeCatalog` 新增槽位（如 `shared\llama\v1.1.1\`）并在 `OcrModelInstaller` 登记其专属文件白名单，**不删除 `b9128` 槽位**。
   - **Step 3**：按需更新对应 VL 版本的 `requiredLlamaRuntimeId`（或允许用户在高级设置里切换运行时槽位做对比）。
   - **Step 4**：待新版稳定 1–2 个版本后，将旧槽位标记 `deprecated = true`，并在模型管理器提供“清理未使用旧运行时”提示（不静默删用户文件）。

---

## 4. 验证与回归门禁

1. **新增单元测试（`test_llama_shared_runtime_contract`）**：
   - 验证 `OcrModelDownloadValidateCatalog` 在 `paddle_vl_16` / `paddle_vl_18` 共享依赖 `LlamaRuntimeB9128` 时无路径冲突、无循环依赖；
   - 验证存在已校验 `paddleocr-vl-1.6\llama\`（含合法 receipt）时，安装 `1.8` 会零网络本地复制到 `shared\llama\b9128\`；
   - 验证删除 `paddleocr-vl-1.6\` 后，`1.8` 经 `shared\llama\b9128\` 仍完全可用；
   - 验证老用户未升级目录（仅 `paddleocr-vl-1.6\llama\`、无 `shared\llama\`）时，`OcrModelRegistry` 100% 命中旧路径零破坏；
   - 验证未来不同 `requiredLlamaRuntimeId` 的两个模型之间不会发生跨版本运行时误用。
2. **既有门禁全绿**：`build.bat`（含 `check_architecture.ps1` 16/16）、`check_i18n_literals.ps1`、`test_ocr_model_registry_contract`、`scripts/setup_zencrop_models.ps1` 同步支持 `shared\llama\b9128\`。

---

## 5. 与主方案的实施衔接建议

- **最省返工的时机**：在 [paddleocr-vl-1.8-plugin-versioning-plan.md](paddleocr-vl-1.8-plugin-versioning-plan.md) 的 **Phase 1（底座）与 Phase 2（接入 VL-1.8）之间** 顺手落地本方案（改动量约 5–6 个文件），这样 `paddle_vl_18` 从第一天起就只含纯模型文件并自动复用 `shared\llama\b9128\`，避免先按双份 `llama/` 写一遍后面再迁移。
