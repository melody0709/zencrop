# 浏览器划词翻译性能修复方案：复用配套扩展与现有 WebSocket

- 状态：**方案已实施并交付（v3.3.1）；离线契约已覆盖，实机功能与性能签收待实机环境确认。本文不是实机验收证明。**
- 日期：2026-10-16（方案）；2026-10-17（实施）
- 目标：切断划词翻译对浏览器的平台无障碍访问，复用已有认证 WebSocket 与扩展，保留现有剪贴板事务和非浏览器采集能力。
- 本次交付范围：只修订方案；未修改产品代码、扩展或浏览器设置，未重新跑分。（该行仅指 2026-10-16 的审查轮次；实施记录见下。）
- 实施记录（2026-10-17）：产品与扩展代码已落地 `selection_text_v1` capability、独立有界文本槽位、每次采集的取消与 generation、读取前身份复核、64 rect 几何上限与 64 KiB UTF-8 上限，扩展升到 2.1.0；`tests/browser-companion/worker_contract.cjs` 与桌面契约测试已同步。离线已覆盖项与仍需实机项分列于 [验证记录](../../doc/browser-companion-validation.md)。

## 1. 审查结论与证据边界

**方向可行，原稿不宜直接照抄实施。** 浏览器划词仍进入 UIA 是源码可确认的问题；用扩展读取选区替换这条路径合理。但原稿遗漏窗口/文档绑定、协议兼容、请求隔离、安全状态与容量限制，还会把现有富文本能力无意降级为纯文本。

| 优先级 | 原稿缺口 | 修订后的实施约束 |
| --- | --- | --- |
| P0 | lastFocusedWindow 被当成精确窗口绑定，广播取首个非空选区 | HWND 先绑定唯一认证 peer/window，再沿焦点 frame 链读取；歧义不取文本 |
| P0 | 新查询会占用 Bridge/worker 现有单一 session/reply | 只复用传输与身份校验；文本请求使用独立、有界槽位，不覆盖选框租约 |
| P0 | 增加类型却漏掉接收分发和旧版本 | capability 协商、严格新 schema、原生接收循环/worker/content 全链路接线 |
| P0 | 只读 window.getSelection，无密码/输入控件保护 | 先判安全状态与真实焦点；输入框使用 selectionStart/End；不支持与无选区分开 |
| P0 | 100000 UTF-16 文本上限与 65536 字节帧上限冲突 | 保持双重限制；完整 JSON 按 UTF-8 字节计数，不截断、不放大全局帧限 |
| P0 | worker shutdown token 无法表达热键取消 | 每次采集独立取消，防旧 generation/旧连接/迟到响应污染 |
| P1 | DOM 成功即纯文本，丢掉现有 CF_HTML 等结构 | DOM 替代 UIA，保留现有剪贴板结构获取策略 |
| P1 | 只乘缩放，遗漏 visual viewport offset/iframe/多 viewport | 固定坐标契约，文本与几何可独立降级，不能直接套 MapCandidate |
| P1 | 固定 AX 位、永久不可逆、30%–70%、<5ms、零开销 | 分清事实、推断与待测目标；用重复对照和持续开销验收 |
| P1 | 广义浏览器识别被当成 Chromium 判断 | 当前识别表包括 Firefox；禁 AX 范围与可直连 Chrome/Edge 范围分开 |

### 1.1 当前源码事实

按函数定位，实施前重新检索调用者，不依赖旧行号。

| 位置 | 当前行为与影响 |
| --- | --- |
| `src/selection/SelectionTranslationController.cpp`：Start/CaptureTarget | 捕获 HWND/PID/TID、光标、generation，普通采集预算 2200ms；自有预览有独立优先路径 |
| `src/selection/SelectionTextAcquirer.cpp`：AcquireByUiAutomation | 调用 ElementFromHandle、全局 GetFocusedElement、ElementFromPoint，可能触及浏览器 provider |
| 同文件：worker | UIA 工作流 850ms、冷态 100ms 重试；Cancel 主要推进 generation，worker token 用于关闭 |
| 同文件：结果选择 | `selectionCopyFallbackEnabled` 开启时，即使 UIA 成功也优先尝试复制以获得 HTML 等结构，失败才保留 UIA 纯文本 |
| `src/selection/ClipboardCopyTransaction.cpp` | 已有按键释放、目标校验、Ctrl+C 冲突、事务哨兵、外部更新、恢复状态与取消保护 |
| `src/detect/BrowserDomDetector.cpp` | IsBrowserWindow/FindBrowserViewports 可复用，前者包括 Firefox；viewport 探测为 Win32，不需要 AX |
| `src/net/BrowserCompanionBridge.cpp` | 已有认证 peer 与 HWND/window 匹配；Peer 只有一份选框 session/reply/document/valid；Query 预算 100ms |
| `src/net/BrowserCompanionProtocol.*` | v1 业务面、v2 认证/心跳；消息上限 65536 字节；旧 v1 并非所有类型都闭合字段集 |
| `extensions/browser-companion/worker.js` | 已有 connectionId、每连接 context、窗口清单、frame 身份与坐标链；选框会启动租约 |
| `extensions/browser-companion/content.js` | inspect 会启动 MutationObserver/滚动监听/租约，不能拿来实现一次性读文本 |
| `extensions/browser-companion/manifest.json` | 当前 2.0.0，最低 Chromium **140**，all_frames/ISOLATED/HTTP(S) 权限 |
| `doc/browser-companion-validation.md` | 明确区分离线覆盖与直连/多 profile/实体屏幕未签收项；旧选框矩阵不能替新划词链路签收 |

### 1.2 根因如何表述

源码证明划词热键进入 UIA；本次应切断浏览器入口。Chromium 的 `EnableAXModeFromPlatform` 会累积平台请求模式，但具体位取决于版本和访问能力，不能断言一次查询必然开启完整读屏树；所查源码也存在有条件的后台网页 AX 关闭机制，故不能写成“永远不可逆”。ZenCrop 不依赖释放 COM 对象恢复性能，也不修改浏览器全局无障碍设置。[Chromium 模式实现](https://chromium.googlesource.com/chromium/src/+/HEAD/content/browser/accessibility/browser_accessibility_state_impl.cc)

既有研究中的 Speedometer 3.1 52→36 是历史观察，并非本次划词 A/B，不能推广成普遍 30%–70% 降幅。[既有研究](browser-accessibility-dom-disconnect-research.md)

DOM 文本/几何查询也有成本，getClientRects 可能触发布局。承诺的是**本链路不访问浏览器 AX、不新增常驻页面扫描**；固定毫秒数、零成本和恢复幅度均待实测。新修复也不能撤销其他工具或旧版本已经开启的 AX 状态。

## 2. 范围与兼容性选择

1. **浏览器分流必须早于任何 UIA job 提交。** 禁止 UIA、MSAA、WM_GETOBJECT 预热与失败后的 AX 回退。
2. 沿用 IsBrowserWindow 的广义边界：被识别为浏览器的目标均不走 AX，**包括表内 Firefox**。目前 DOM 直连仍只支持已有 Chrome/Edge 认证 peer；其他浏览器走原剪贴板/手动输入，不扩充配对进程白名单。
3. 不因 Chrome_WidgetWin 类名把所有 Electron/WebView 宿主当作受支持浏览器；VSCode 等已确认非浏览器保留原生能力。若进程身份读取失败，不能把 false 识别结果当作已证明非浏览器，应走无 AX 降级。
4. 复用现有 `ws://127.0.0.1:19227/zencrop/browser/v2`、认证、凭据快照、心跳和生命周期；不新增端口、进程、CDP、日常 native host 请求、依赖或权限。
5. 保留自有 ZenCrop 预览结构化采集优先级、热键配置、非浏览器能力、已有数据与剪贴板恢复提示。

### 2.1 内容行为：保留现有结构获取，不暗改成纯文本产品

- DOM 成功、复制关闭：来源 BrowserCompanion，内容 Plain/Plain，直接使用文本及可用锚点。
- DOM 成功、复制开启：仍由原事务尝试 CF_HTML/Markdown/代码等结构；复制成功用其内容，DOM 提供**同一选区**的锚点和受限的纯文本备选。
- 权威无选区、密码、超业务长度、目标变化、取消均禁止继续复制。
- 本次不扩展 HTML/整页上下文/URL 采集，不把 cloneContents/innerHTML 接入现有结构化可信入口。

默认开启复制时，完整响应仍可能由按键释放/剪贴板决定。核心收益是避免 AX 副作用，不能拿 DOM 单次耗时冒充整个划词耗时。

### 2.2 非浏览器 UIA 的必要收口

仅热键时分类一次仍有漏洞：原生应用 job 排队后用户切到 Chrome，全局 GetFocusedElement 会触及新前台，光标也可能移到别的浏览器。

- native job 实际执行前重新校验目标身份、前台；失效返回 TargetChanged。
- 查询限定在已验证的 snapshot.focusWindow/topLevelWindow 或该目标子树；**不能继续全桌面 GetFocusedElement/ElementFromPoint，然后事后检查 PID**。局部替换这两个全局取样入口，复用现有身份与父级检查，不扫描全桌面或无界后代树。
- 保留 native TextPattern、安全/长度判定、冷态重试、quarantine 与 worker 生命周期；不借本次重构线程架构。
- 此局部安全调整必须验证记事本/Word/VSCode 与“native job 排队后切入浏览器”，不能以“非浏览器不变”为由保留越界入口。

## 3. 决策与状态契约

```text
热键 → 既有自有预览优先路径 → 目标/generation/deadline
  ├─ 已确认非浏览器 → 限定目标的 UIA + 既有复制策略
  └─ 浏览器/身份不确定 → 不提交 UIA
       ├─ 唯一匹配且支持能力的认证 direct peer → 一次性 DOM 查询 → 状态分流
       └─ 无能力/未连接/未授权 → 允许时原复制事务，否则手动输入
```

| 状态 | 自动复制 | 结果与保护 |
| --- | --- | --- |
| success | 按原配置获取结构 | 复制关闭则直接 DOM；几何不可用不丢文本 |
| no_selection | 否 | 仅权威焦点叶文档完成检查后返回；映射 NoSelection，沿用手动输入分流，不伪造静默成功 |
| secure_field | 否 | SecureField；响应不含 value/文本 |
| text_too_long | 否 | TextTooLong；业务上限 100000 UTF-16 单元，不截断 |
| payload_too_large | 可 | 仅完整 JSON 超帧容量；原复制或明确手动输入，不放大全局帧限 |
| restricted_page/not_authorized/unsupported_control/unsupported_range/not_connected/unsupported_capability | 可 | 不代表没有选区；受原配置/焦点/冲突/取消/预算约束 |
| target_changed/身份歧义 | 否 | 丢弃，不把复制发往另一窗口/profile/tab |
| cancelled/过期 | 否 | 取消或结束，不交付旧内容 |
| timeout/disconnected/暂时忙 | 有条件 | 已观察切页/焦点变化则禁止；否则仅能按现有窗口级保护降级，不能承诺 DOM 级一致性 |
| 非法消息/身份不符 | 否 | 拒绝响应，沿用通道违规策略；不能视为普通可复制 miss |

使用强类型状态，不靠页面任意错误字符串决定安全分支。新增错误同步 ClassifySelectionAcquisition、controller 的错误/手动输入文案与测试，不把所有失败都塞成 UiaSelectionUnavailable。

## 4. 共用连接，隔离事务

### 4.1 窗口与文档绑定

- 桌面复用 Bridge 的进程身份、当前凭据、MatchBounds、窗口清单选择出唯一 peer + connectionId + windowId。IsConnectedBrowser(pid) 只是粗判断，不是请求授权；无需先查它制造检查/使用竞态。
- 同位置窗口、多 profile 都声称 lastFocused 时，必须唯一消歧；不能取第一个。保持现有进程句柄/PID 复用保护。
- worker 根据传入 windowId 用 windows.get/populate 找该窗口 active tab；**禁止 tabs.query({active:true,lastFocusedWindow:true}) 代替 HWND 绑定**。
- 首次绑定捕获 tabId + topDocumentId；frame 消息定向到 frameId + documentId。回复前确认 active tab、top/leaf 文档、焦点链与 live context 未变化。
- 导航、切 tab、frame 替换、BFCache、关闭页面、扩展重载和配对撤销不允许旧请求重绑定新文档；下次热键可重新查询。
- 这是请求期间防漂移，不是跨 Win32/扩展的热键瞬间原子快照，限制见 §7。

### 4.2 有界文本请求槽位

- Peer 新增**最多一个**文本请求槽位，保存独立身份/结果/完成/取消；不复用选框 session/reply/document/valid，不用选框 End 清理文本。
- 唯一 session/request 与 generation 关联；响应同时匹配 peer、connection、request、session、window 和已绑定文档。接收循环按类型写正确槽位，旧包不能覆盖新包。
- 同 peer 新文本请求替换/取消旧文本；与选框可独立进行。worker 对应 context 内单一 text request，不挂 context.session/renewal，也不排进可能被选框 await 阻塞的串行队列。
- 每次 await 后复核连接、当前 request、截止时间和文档；只对有效请求继续读取/发包。取消入口单独处理，不能排在被取消任务之后。
- 成功/失败/取消/超时/断连都清理本请求 timer/槽位/文本引用；迟到回包丢弃。不创建每热键线程/socket、无界 map 或 Promise 链。
- 等页面期间不持全局 peer 锁或写锁，复用短锁与 stop-aware 条件等待。查询前及接纳结果时复核当前凭据；单 profile 重配只失效该 profile，撤销全部失效全部，仍按现有规则关闭失效连接。

## 5. 协议与容量

### 5.1 版本兼容

1. v2 认证/心跳不变，新查询是 v1 业务面的增量，不混入控制分支。
2. hello 增加有界 capability，例如 `capabilities:["selection_text_v1"]`；只有认证 direct peer 声明后才发送新命令。缺字段表示旧版本。
3. 新增 read_selection、selection_result、cancel_selection；新类型独立严格 schema，复用 envelope 的 UTF-8/深度/重复键保护，不放宽或全面重写旧 v1 选框解析。
4. 旧 desktop 当前允许 hello 附加字段，新 extension 保持旧选框兼容；必须用旧夹具证实。新 desktop + 旧扩展/旧 pipe peer 无 capability 则安全降级，不发送陌生类型弄断旧连接。
5. 新 worker + 尚未刷新的旧 content script：按不支持处理并说明刷新页面，不靠扩展版本号假定所有页面已升级。
6. 实施时提升 manifest 版本；保持最低 **140**、ID/key、Origin、路径、认证版本与权限。历史计划的 116 不是当前下调依据。

### 5.2 固定新 schema

“通用身份”指 version=1、type、connectionId/sessionId/requestId；三个标识均非空且最多 64。实施时在协议声明旁固定精确的闭合字段契约，双端与测试一致。

| 消息/分支 | 字段 |
| --- | --- |
| read_selection 首次读取 | 通用身份；windowId；viewports（可空、最多 64 个合法物理屏幕 RECT）；budgetMs（整数 1…200）；不要求鼠标命中 |
| read_selection 定向复核 | 首次读取字段，加 expected 对象：原 tabId、topDocumentId、frameId、documentId；不携带原文；先匹配身份再读取，禁止重绑定 |
| cancel_selection | 通用身份，仅取消完全匹配的文本请求 |
| selection_result 通用 | 通用身份；windowId；闭合 status，失败也必须匹配请求身份 |
| 已绑定页面的响应 | 必须补 tabId、topDocumentId、frameId、documentId；从扩展 API 固定，不能信 content 自报身份 |
| success | 上述文档身份；text；geometry（null 或下述对象），无 HTML/URL/任意诊断串 |
| 非 null geometry | geometryVersion=1、viewport、scale、rectangles（1…64，归一到顶层 visual viewport 原点的 CSS RECT） |
| 非成功 | 不含文本和几何；未绑定文档的失败无文档字段，已绑定则文档身份组完整 |

ID 校验非负整数及 INT32 范围，拒绝布尔/浮点；document ID 非空且最多 128。expected 不存在表示首次读取，存在则四个身份字段全部必填，不接受空对象或部分约束。状态分支确定必填/允许字段：未知/重复键、部分文档身份、状态与 payload 矛盾均拒绝。不能把表解释成全部字段随意可选。

wire status 闭合为 `success/no_selection/secure_field/text_too_long/payload_too_large/restricted_page/not_authorized/unsupported_control/unsupported_range/target_changed/unavailable/timeout/cancelled`。not_connected、unsupported_capability、disconnected、busy 为 native 本地状态，不让页面自报连接授权事实。viewports 为安全 LONG 范围内、正面积整数 RECT；geometry.scale 沿用现有 0.25…16 校验，CSS 坐标绝对值 ≤1000000，换算屏幕坐标绝对值 ≤10000000；空 viewport 集只允许文本，不猜几何。

### 5.3 双重上限与隐私

- 保留业务 100000 UTF-16 单元与帧 65536 字节上限。L1 不 include L3 SelectionTypes；必要的协议常量在 L1 定义，用契约测试保证业务接纳上限一致，不为一个常量搬层。
- JS `.length` 不是 UTF-8 字节数；检查 `TextEncoder().encode(JSON.stringify(完整响应)).byteLength`，包含 envelope、汉字/emoji 与 JSON 转义膨胀。
- 放不下则只发小的 payload_too_large；不静默 send 失败、不截断、不提高通用帧限/队列，也不在本次引入分块协议。
- 超业务上限终止；仅超传输容量可走已有复制，禁复制则手动输入，明确这一限制。
- 双端验证非空白、编码与 UTF-16 完整性，拒绝孤立代理项/内嵌 NUL；保留原文空格换行，trim 只判断空白不改内容。
- 几何 finite、范围有界、正面积；裁剪后再次检查，防原稿产生负面积 RECT 和数值溢出。
- 选区仅留在本请求内存，不写日志/磁盘/storage/心跳/hello；认证前不读页面，不新增网页可主动推送文本的 postMessage/runtime 入口。

## 6. DOM：焦点链、安全控件与一次性有界读取

### 6.1 frame/Shadow DOM

- all_frames 只覆盖实际权限/匹配允许的文档；tab 广播不是响应汇总器。按 frameId/documentId 定向发送，不广播文本查询后取首个回答。[Chrome tabs API](https://developer.chrome.com/docs/extensions/reference/api/tabs)、[消息响应规则](https://developer.chrome.com/docs/extensions/develop/concepts/messaging)
- 从 top document 的 hasFocus 与深层 activeElement 找到唯一叶焦点；ancestor 也可能 hasFocus，不能单凭布尔选择。iframe 路由复用现有 sibling route 元信息与扩展 API 身份映射。
- 最大深度沿用 16，frame 列表最多 512，单层兄弟 frame 超过 64 判不支持（unavailable 降级），兄弟路由按 8 个一组分批并发；超预算或不能唯一绑定则失败。只读焦点路径/必要兄弟的元信息，仅最终叶文档读文本，不扫描全 tab/frame/node/shadow root 选区。
- open shadow 沿 activeElement/选区端点可达路径处理；getComposedRanges 等 feature detection 后局部验证。closed root/不能确认的跨 shadow 范围返回 unsupported_range，禁止用 host 整段文本代替。
- 已授权跨域 iframe 可读；未授权/sandbox/about:blank/srcdoc/blob 按实际注入和身份判定，不扩大权限，不能把失败报 no_selection。
- 文本可信但 iframe 3D/矩阵/裁剪无法还原时可 success + geometry=null；焦点文档不唯一则不读取任何候选文本。

### 6.2 密码与控件

1. **先判焦点控件安全，再读 Selection/value**。input password 等已识别安全字段返回 secure_field，不读 value、不发文本、不复制，不取页面旧选区。
2. 支持 selection API 的 input/textarea 使用 selectionStart/End 对 value 切片，仅传送所选片段，禁止发送整个 value；折叠才为 no_selection。不支持该 API 的类型报 unsupported_control。
3. 普通文档/contenteditable 验证选区非折叠、端点在当前允许文档。多 range 未实现则 unsupported_range，不能文本覆盖全部而几何仅来自第一段。
4. canvas/PDF 插件/复杂编辑器未提供可信 DOM 选区则不支持，交原复制；不能把外围空 Selection 当权威无选区。Google Docs/Monaco 等真实页面单独验证，不预先宣称通吃。
5. 地址栏、DevTools、菜单/侧栏或文档未获得焦点时，不读残留页面选区，也不主动把焦点切回页面。
6. 不调用 focus/select/execCommand 或合成网页输入，不改用户选区，不 MAIN-world 注入；不为输入框精确几何创建镜像 DOM，geometry=null 即可。

文本控件与文档选区按不同标准处理：[Selection API](https://w3c.github.io/selection-api/)、[HTML 控件选区](https://html.spec.whatwg.org/multipage/form-control-infrastructure.html#textFieldSelection)。

### 6.3 页面成本保护

- 新 handler 在 inspect/begin 之前独立分派，不调用它们；不启动 MutationObserver、selectionchange/scroll 监听、页面心跳或 30 秒选框 lease。
- 只处理当前范围，不 clone 整页、不提取 HTML、不为每个热键刷新全部窗口列表；结束释放引用。
- 超大选区不能先无界 toString 再称“有限制”：仅在当前范围内作有界预检（最多 4096 访问节点、累计文本单元限制）；超界报 unsupported_range/payload_too_large，不从 document 根扫无关内容。单个大 Text 用长度判断，不先复制全部文本；隐藏节点估算只能判不支持，不能伪报业务 text_too_long。
- 普通范围最多一次实际文本转换、一轮几何读取；大范围跳过全部行矩形计算，保留文本和光标锚点。初始大范围阈值可为 >4096 文本单元或 >128 个范围内文本节点，属于几何降级阈值，不是新业务文本上限。
- 最多保留 64 行矩形，必要时有界合并；屏外/部分可见/RTL/竖排不能因此丢文本，全部不可见则 geometry=null。
- JS timer 无法硬中断一次同步 DOM 布局；200ms 是请求接纳/等待预算，有界读取与大范围跳过几何才是页面侧保护，不承诺同步布局可取消。

## 7. 取消、时效与剪贴板

### 7.1 预算与取消

- 新 DOM 请求初始上限 **200ms**，含匹配、排队、发送、路由和等待，待实测；现有选框 100ms 不改。
- native 共用绝对 deadline=`min(snapshot.deadlineTick, queryStart+200ms)`；各层只消费剩余时间，不每 frame 重开预算，不同次热键内循环重试 DOM。
- QuerySelection 参数应覆盖 HWND、viewport 候选、绝对 deadline、请求身份、per-acquisition stop token；公开结果为 L1 自有 DTO，不依赖 selection 类型，不把裸 Json 交给业务 owner。
- Start/Cancel/Shutdown 接上每次采集独立 stop source/context，新 generation 先取消旧请求；只传 worker shutdown token 不足。
- 等待可响应 stop；本地先移除槽位，再 best-effort 发 cancel_selection；不为取消文本关闭共用 socket。每次 await 后检查取消，旧 callback 不继续新的页面读取。
- 取消/过期后不启动复制；沿用 BaseResult、generation、交付闸门/PostResult，保留 cursor/clipboardDisposition。不能照抄旧稿从 worker 返回 CandidateResult 或漏初始化。
- 保持总采集 2200ms 与原有剪贴板恢复保留预算，不为了按时返回跳过恢复，不改 UIA quarantine/shutdown 架构。

### 7.2 DOM/复制组合

- 先按状态表排除终止分支；复制前再检查 generation、stop、deadline、原前台 HWND/PID/TID、焦点和 Ctrl+C 冲突，交给原 ClipboardCopyTransaction。
- 原 ValidateTarget 不能验证同一 Chrome HWND 内 tab 是否改变。有 DOM 成功快照、准备获取结构时，作一次有界定向复核：read_selection 携带 expected 身份，worker 先确认原 tab/top/leaf document 和焦点链，再读文本，由 native 比较选区文本。复核消费采集剩余预算，不能重绑定新页面；不新增验证专用永久会话。时间不足（0<剩余预算≤40ms，尚未超采集 deadline）或无法复核时，为避免误击按键放弃继续尝试复制，只要当前前台顶层窗口未变，直接交付初次已成功读取的 DOM 纯文本及可用锚点（标注 BROWSER_DOM_SUCCESS_UNVERIFIED_COPY_SKIPPED）；若前台窗口已改变则判 TargetChanged 终止；若采集 deadline 已过则按超时进手动输入，不交付未复核文本。
- 复制成功只在 plainText 与 DOM text 作最小换行归一（CRLF/CR→LF）后完全相同时使用 DOM 锚点；不 trim/折叠空格/大小写去掩盖变化。不一致判 TargetChanged，丢本次内容并保留恢复状态提示。
- 复制的 Cancelled/TargetChanged/SecureField/TextTooLong/TriggerKeysHeld/CopyShortcutConflict 不得被 DOM 成功覆盖；普通不可复制/忙/超时仅在快照仍有效时可保留 DOM，复核失败不得用旧文本。
- 无论最终用 DOM 或复制内容，都保留 ClipboardDisposition：外部更新跳过恢复、部分丢弃、恢复不完整不能被覆盖。
- 不另写备份恢复、不用热键前剪贴板冒充选区、不覆盖用户外部新复制。Ctrl+C 可能触发网页 copy handler，不能称该降级零成本。

### 7.3 原子性边界

Win32 全局热键、扩展、DOM、SendInput 之间没有原子事务。扩展首次绑定时刻不等于热键瞬间；无扩展/断连时只能窗口级校验，无法证明同一 HWND 在最后一瞬间未切 tab。

已观察切页/焦点/身份变化必须终止，绝不复制新目标。没有 DOM 快照时可按用户原配置走既有窗口/焦点/事务保护，不承诺 DOM 级时点一致性；有快照则用定向复核与文本一致性避免混合旧锚点，也不声称消除最后检查与按键间的一切竞态。实测仍有错误目标时优先收紧为手动输入，不用 UIA 或常驻监听掩盖。

## 8. 几何：文本优先，坐标可降级

1. 用 FindBrowserViewports 候选集，不能固定取最大；DevTools/侧栏/多个 renderer 可能产生歧义。无唯一 viewport 则 geometry=null；peer/window 不唯一则整请求失败。
2. 叶 RECT 为该文档 CSS 坐标，沿已确认父链复用 frameMatrix/mapRect 映到 top document，处理边框、逐级视口裁剪；旋转取包围盒，3D/不可逆降级，不只是加 iframe 左上角。
3. 归一顶层 visual viewport：`rVisual=rTop-(metrics.offsetX,metrics.offsetY)`；只扣一次，再用 `scale=dpr*visualScale` 转物理位移。
4. `screen=chosenViewport.left/top+rVisual*scale`，左上 floor/右下 ceil，裁剪并检查正面积和范围；负屏幕坐标合法，不 clamp 到 0。
5. 沿用 metrics/viewport 尺寸一致性校验，不把子 frame DPR 再乘一次、不缩放屏幕原点、不用 screenX 或 outerHeight-innerHeight 猜浏览器内容区。
6. **不能直接复用 MapCandidate**：它要求面积 >25 且矩形含鼠标，是选框契约；键盘选区/光标移开不满足。只复用数值/映射规则，在合适 L1 owner 中作无鼠标命中要求的有界矩形映射。
7. 正常行矩形交 ChooseSelectionAnchor；几何缺失/控件/屏外等用 CursorAnchorRect，不改翻译窗口布局算法。
8. 窗口移动/DPI/缩放/viewport 改变不允许用旧屏幕 RECT；文本仍有效可退光标锚点，文档/选区变化则终止。

## 9. 文件责任清单

| owner/文件 | 必需改动 |
| --- | --- |
| BrowserCompanionProtocol.h/.cpp | L1 DTO、新类型/capability、闭合分支校验、容量与坐标规则；旧报文兼容 |
| BrowserCompanionBridge.h/.cpp | QuerySelection、唯一绑定、独立槽位、接收分发、取消/过期/凭据复核；不复制认证服务 |
| BrowserDomDetector.h/.cpp | 复用识别和 Win32 viewport；确需共享才局部提取，不机械拆文件/造环 |
| worker.js/content.js | capability/新分派、独立文本 context、焦点路由/文档复核、一次性有界安全读取，不启动选框监视器 |
| SelectionTextAcquirer.* | 提交 UIA 前分流、独立取消、DOM/复制组合、原生全局取样收口 |
| SelectionTypes.* | 新来源/必要错误、分类与成功判定；搜索所有 enum 使用处 |
| SelectionTranslationController.* | 仅必要的文案/交付时效局部更新，保留预览优先与恢复 warning |
| 既有测试/公开 HTML/frame 夹具 | 下述矩阵；不新增 test executable，不把 product cpp 再列进测试 |
| manifest、companion README、doc/browser-companion-validation.md、doc/CHANGELOG.md | 实施后记录能力/版本/刷新页面/复制行为、已测和待测；公开 payload 版本按仓库规则，审查阶段不抬版本 |

L3→L1 合法但 net/detect 不 include selection，core 不增出边，静态库可独立链接。不增加设置持久化字段，不改 AGENTS、KPI 或历史施工记录，不做无关重构。

## 10. 实施顺序与自动化

| 阶段 | 完成判据 |
| --- | --- |
| A：隔离入口 | 浏览器先禁 AX，DOM 未接上时原复制/手动输入；原生查询限定目标，反例证明不会越界 |
| B：协议/请求 | capability/schema/独立槽位/分发/取消/旧版本；fake authenticated peer 与 worker 真接收入口先通 |
| C：DOM/几何 | 焦点链、安全控件、复杂范围、容量、坐标契约，不引入常驻扫描 |
| D：业务组合 | acquirer/结构保留/错误映射/代际交付；原生与自有预览回归 |
| E：运行证明 | 一次增量构建、直接相关测试、真实 Chrome/Edge 端到端与性能对照，未做明确待签收 |

复用 `test_translation_contract`、`test_screenshot_editor_state_contract` 内的 `tests/support/browser_companion_contracts.cpp`、`tests/browser-companion/worker_contract.cjs` 与现有公开页面。测试经过实际接收入口/异步调度，不只直接调用 helper。

| 组 | 必测断言与反例 |
| --- | --- |
| AX 隔离 | Chrome/Edge、扩展缺失/超时/禁复制均无 UIA job；native 排队后切 Chrome/光标移浏览器也不全局查询 |
| 身份 | 重叠最大化窗口、多 profile/peer/lastFocused、PID/连接替换；歧义不读页面、不串 profile |
| 时效 | 途中切 tab/导航/焦点、frameId 复用/documentId 变化、BFCache、页面关闭/旧脚本；旧结果不翻译 |
| 并发取消 | 连续热键、乱序/迟到、cancel/shutdown、重连旧回调、单 profile 重配/全部撤销；无污染/累积 |
| 选框共存 | 活跃选框 lease 中查文本，文本超时/cancel 不清选框，选框 end 不触文本，两种 reply 不误唤醒为成功 |
| 内容安全 | 空白/折叠/空选区、保留空格换行、文档/contenteditable/input/textarea、密码且有页面旧选区、iframe旧选区、shadow/插件 |
| 编码容量 | ASCII/汉字/emoji、JSON 膨胀、65536 字节/100000 单元边界、孤立代理项/NUL、未知/重复键、布尔/浮点 ID、部分身份/status矛盾/深度/矩形上限 |
| 大范围 | 有界预检、单大 Text、碎片/多 range/屏外，不截断、不扫整页，大范围跳过全部行几何 |
| 坐标 | 光标在选区外/键盘、极小字形、多行/RTL、iframe2D/3D、visual offset/分数DPR/负坐标/移动缩放 |
| 剪贴板 | 关闭复制、Ctrl+C冲突、按键未放、忙/超时/外部更新/恢复不完整；DOM 不吞安全错误或 warning，文本不符不混锚点 |
| 兼容 | 新旧 desktop/extension 四格、旧 pipe、新 worker+旧页面；无能力不发新类型，认证/Origin/限额/最低140不放宽 |
| 原生与预览 | 原 UIA/密码/console suppression、CF_HTML/代码、自有 preview nonce/generation 保留 |

增加能触发失败的浏览器划词入口契约，不能只匹配几个源码关键词就宣布运行安全。反证临时撤掉隔离/身份匹配应使相关断言失败，结束恢复精确原文，不 stash 用户工作。

实施后的验证入口（本次仅列路线，未运行）：

```text
cmd.exe /d /c build.bat
cmd.exe /d /c tests\build_and_run.bat test_translation_contract
cmd.exe /d /c tests\build_and_run.bat test_screenshot_editor_state_contract
cmd.exe /d /c tests\build_and_run.bat test_browser_companion_worker_contract
git diff --check
```

构建前只结束本仓唯一运行目录对应实例，布局校验不自动删除未知文件；输出遵守 build/artifacts/tests 边界。不默认全仓 hermetic/audit，不因只改方案构建产品。

## 11. 实机功能与性能签收

1. **环境记录**：Chrome/Edge 完整版本、扩展/ZenCrop revision及实际载荷、Windows/DPI、电源、网页、其他扩展/辅助工具。功能与性能矩阵分开。
2. **清洁基线**：用未被旧 UIA 路径污染的新浏览器进程；仅关 tab 不保证清进程状态。不禁用用户需要的读屏工具，有辅助工具的场景单列，不要求所有环境 AX Disabled。
3. **真实端到端**：热键→controller/acquirer→认证 WS→content→文字/翻译窗口锚点，不以内部函数单测替代。
4. **功能矩阵**：Chrome/Edge、普通/特权页/浏览器UI、嵌套跨域授权/未授权 iframe、输入/密码、复杂编辑器/PDF、缺扩展/掉线/重载、复制开关、连续热键切页、多 profile/重叠窗口。
5. **几何矩阵**：25%–500%页面缩放、visual viewport、100/125/150/200%DPI、负坐标/混合DPI跨屏、DevTools/侧栏/多renderer；无设备格子待测，脚本不替实体多屏。
6. **AX观察**：在无其他AX客户端的可控基线确认划词前后无新增激活。诊断本身不能点 Show tree/请求 AX 后跑分；状态观察与跑分分离，不把已有AX开启算本修复失败或强行关闭。
7. **对照组**：至少比较“未触发划词”与“新实现20次划词后”，复制开启/关闭分别测；旧UIA实现对照另起会话避免污染，20次后请求全部释放。
8. **性能口径**：同版Speedometer（可沿用3.1，不混3.0），每组至少5个有效样本、预热一致、交错组别，保留原始值/中位数/波动。下降>5%作为初始调查线，只有自然波动明显更小时才据此判定，否则补样本/控制环境，不用单次分数签收。
9. **持续开销**：同页相同负载前后看CPU、输入延迟/长任务及数分钟闲置；不新增timer/observer/Promise/句柄/槽位累积，不要求总浏览器CPU精确0%。
10. **延迟口径**：分报native DOM查询与热键→采集完成，排除provider网络耗时；报告p50/p95/最大值/超时和回退率，不排除超时后声称全量<5ms。

现有 `scripts/test_browser_companion.cjs` 是公开隔离夹具，可能开隔离浏览器/占固定端口，先读其要求，不能对用户登录浏览器盲跑。若用户要求操作自己的浏览器，按仓库 chrome-cdp skill 的唯一入口与授权规则执行。

## 12. 完成定义、回滚与交接

- **实现完成**：禁AX、身份/容量/取消/并发/兼容/内容契约落实，有对应自动化；增量构建、相关既有测试和diff检查通过。
- **实机签收**：实际覆盖与原始样本写入 `doc/browser-companion-validation.md`，明确离线、单机、Edge/profile、实体屏幕的区别；未测不改成PASS。
- **安全回滚**：DOM不稳定时保留浏览器禁AX，只退到已有复制/手动输入；不以回滚为由恢复UIA。旧扩展/无capability已提供此退路，不新增永久开关。
- **不做**：HTML新协议、权限扩张、Firefox新传输、Electron全覆盖、全局AX撤销、设置页改版、整个worker重构。
- **给实施AI**：先核对工作区与调用链，按A→E实施；不要复制旧稿伪代码，不要把纯文本替换当全部完成，不要以编译通过替代浏览器性能签收。
