# ZenCrop 屏幕录像集成方案

ZenCrop v3.6.5 支持单块 SDR 显示器的区域录制，输出 MP4、GIF、APNG 和动态 WebP。录制会话继承原有标注，可在标注和桌面穿透模式之间切换。采集使用 Windows Graphics Capture（WGC）。Snow Shot 提供交互与验收参考，工具栏、采集和编码在 ZenCrop 独立实现。 [验证与待验项](#39-v365-验证与待验) · [参考项目许可](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/LICENSE.md)

## 1. 已落地基线

1. 用户在截图遮罩选区并点选「录制屏幕」，进入录制准备态。工具栏优先放在选区下方，空间不足时尝试上方，最后夹到工作区内，因此全屏时可以叠在录区内。边框、工具栏、标注和鼠标预览窗口均校验捕获排除。录制窗口交接失败时，原截图选区和标注会恢复。
2. 「开始」按已选格式直接录制，生成带日期时间的文件名，默认写入 Windows「视频」目录下的 ZenCrop 子目录。文件夹图标单独选择并记住目录。开录后锁定格式和选区，保留录制光标开关、计时、暂停、继续、停止。暂停时冻结有效时长。托盘同时保留辅助控制。
3. 单屏 SDR 选区使用物理像素。MP4 默认 1080p / 30 fps / 80% 画质，三种动图共用 540p / 10 fps 与循环播放默认值，有效时长上限为 60 秒。齿轮可调分辨率、帧率、MP4 画质与编码器、动图循环。输出保持宽高比，向下对齐到偶数尺寸。开始前以选中的输出参数校验 16×16 下限。默认录制系统光标，光标开关可在录制时调整。录制要求 Windows 10 2004 或更高。
4. 录制持有已隐藏贴图的恢复责任，直到保存、取消或失败。录制、截图及长截图入口互斥。同一时间只允许一个活动录制。
5. 首帧前启动失败会保留准备态，修正目录、音源或尺寸后可直接重试。停止后后台封装并移动到用户选定路径。同路径在录制途中被占用时，保留已封装的临时文件并显示路径。设备中断时尽力封存已有片段。若已有样本写入而最终封装失败，保留未完成文件并提示路径。退出应用时先请求保存，再销毁消息接收窗口。普通 MP4 的强杀恢复作为后续工作。

交互参考来自 Snow Shot 的选区、工具栏状态和光标开关。格式属于开录前的输出配置，光标可在会话期间更新。 [Snow Shot 录制控制器](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordingcontroller.cpp#L1035)

## 2. 实施与测试

| 位置 | 责任 |
|---|---|
| L0 `zencrop_core` | 截图设置字段表同时负责录制目录、输出参数的读取、序列化与字段级合并。 |
| L1 `zencrop_platform` | WGC 复用监视器与 D3D11 初始化。采集、合成回调、WASAPI 与编码串行执行。MP4 支持 H.264、H.265、AV1 和可选 AAC。GIF 用 WIC 编码，APNG 和 WebP 分别复用 miniz 和 libwebp。动图共用差分矩形和停帧时长。 |
| L3 `zencrop_shot` | 截图遮罩移交标注文档和历史。`ScreenshotSession` 持有选区边框、工具栏、准备／录制／暂停／保存状态与贴图恢复责任。开录时复制输出配置，录中只推送可变的光标和特效选项。 |
| L4 `zencrop_ui` | 录制参数对话框和文件夹选择器。确认后走 `CommitSettingsPatch`。 |
| L5 `src/main.cpp` | 路由托盘、录制设置和文件夹对话框，处理完成消息与常规退出。 |

### 发布验收

- 产品增量构建、架构守卫、双语检查和截图工具栏契约测试通过。
- 实机从截图工具条录制一张合成测试画面。分别重新打开 MP4 和 GIF，核对实际格式、裁剪、尺寸、首尾帧、时长和 GIF 帧延时。录中来回切换光标，解码后核对光标有无和暂停剪除。仅收到 `WriteSample` 成功无法作为成片证明。[Sink Writer 统计](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/ns-mfreadwrite-mf_sink_writer_statistics)
- 实机矩阵分别覆盖静止 60 秒、典型 1080p 连续 30 分钟、暂停/继续、全屏时托盘菜单避录、负坐标单屏和禁录贴图。记录实际帧率、停止响应和工作集走势。
- 验证取消、重复停止、常规退出、选区跨屏、显示器断开、磁盘写满和录制期间目标同名文件出现。报告可播放的部分文件或暂存文件去向，并确认原同名文件及贴图状态。
- 用 §3.6 的回归条件复查短避录音频、失败后重试、边框排除和极窄布局。1080p 的 30 分钟结果仍待补齐。已有长录和短测的分辨率与覆盖范围见 §3.9。

### 早期工具栏与格式验证

- 早期夹具验证了实际 Win32 工具栏的键盘格式切换、开始、锁定格式、暂停、继续与停止，并解码 11 帧 GIF。当前的直接开录与目录按钮行为见 §3.4。
- 两种格式分别以 30 fps 和 10 fps 录制进程自建测试窗，输出 H.264 MP4（70 帧）和循环 GIF（24 帧）。两份成片解码后均验证了光标开启、关闭、再开启。模拟录区内排除窗的 80×80 色块在两个成片中均未出现。
- 负坐标放置、全屏避让与排除失败条件有编译期断言。构建与四项截图工具栏契约均通过。产品截图浮层的实际鼠标交接、混合 DPI、长录和设备故障矩阵仍需手工验收。

### 上一轮 MP4 基线验证（2026-11-29）

- 产品构建、架构守卫、运行目录布局、双语检查和截图工具栏契约通过。
- 采集后端直接录制合成窗口。320×240 的静止 60 秒成片为 60.03 秒，1801 帧。两秒暂停从四秒测试中扣除，成片为 2.03 秒。模拟托盘遮挡的测试解码了全部 61 帧，保持了正确的上下颜色。动态 1920×1080 录制为 5.03 秒、151 帧、30 fps，可完整解码。目标重名实验保留了原文件和可播放的临时 MP4。
- 产品界面仍待走通截图选区、保存对话框、托盘控制及退出。桌面自动化未返回可操作的截图浮层和托盘。30 分钟 1080p 工作集与设备断开、磁盘写满、混合 DPI 实机矩阵仍待验收。

### 兼容性与文件边界

- 首版以系统软件 H.264 为基准。WGC、Media Foundation 及编码器的可用性以运行结果为准。Windows N 安装 Media Feature Pack 后可复测。WGC 的系统提示边框保留，录制窗口排除能力以具体系统和成片验证为准。[Windows N](https://support.microsoft.com/en-au/windows/experience/platform-variants/media-feature-pack-for-windows-n) · [窗口捕获排除](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowdisplayaffinity)
- 成片只有在 `Finalize` 成功后才发布，损坏的普通 MP4 可能缺少必要头部。后续若要求抵御强杀，应先确定最大可接受损失时长，再实测独立可播放分段或碎片化 MP4。[Finalize](https://learn.microsoft.com/en-us/windows/win32/api/mfreadwrite/nf-mfreadwrite-imfsinkwriter-finalize)
- 当前缩放使用有界的轻量采样。高分屏小字清晰度、软件编码吞吐与 GPU 回读成本列入实测。硬编使用可解码的完整探针，支持矩阵分别记录视频编码器、MP4 封装和默认播放器。

## 3. 录中标注与双行工具栏

附件的结构是录区内的标注画布，加上录区旁的两行控件。Snow Shot 在上排复用截图画布命令和录像会话状态，在下排独立维护格式、轨迹色、点击色与光标选项。ZenCrop 沿用这个分工，使用现有截图图标、分组、样式面板与双语文案。 [Snow Shot 画布命令](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordingcontroller.cpp#L1217) · [Snow Shot 第二行](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/tools/screenshottoolpalette.cpp#L7615)

### 3.1 界面和操作约定

| 位置 | 交付内容 |
|---|---|
| 录区中的透明标注画布 | 保留进入录制前已画的标注。用「操作桌面」切回鼠标穿透，已有标注继续可见。用「标注」或直接点一种标注工具接管录区手势。准备时悬停选区边和角即显示对应拉伸光标，直接拖动调整；开录后锁定录区尺寸。 |
| 第一行 · 标注与录制控制 | 复用截图和贴图的工具栏绘制、分组下拉、样式面板及命中逻辑。操作桌面／标注、开始、暂停／继续、计时、麦克风、系统声音、选择录制文件夹和停止以图标与状态色呈现。MP4 默认录系统声音、关闭麦克风，开录前可独立切换。GIF 禁用音频选项。 |
| 第二行 · 输出与鼠标特效 | 保留 MP4 / GIF、轨迹和波纹的颜色及持续时间菜单，并使用图标控制轨迹、点击波纹、录制光标、光标高亮和录制设置。鼠标特效默认关闭，启用后在准备和录制阶段均显示实时预览。 |

两行共用现有分层工具栏宿主，优先放到录区下方，空间不足时翻到上方。窄屏和高 DPI 时将分组和鼠标次要选项收到菜单，保留模式切换、暂停／停止和计时。工具栏、内嵌下拉和实时鼠标预览均要求先完成录制排除登记。托盘和原生对话框仍使用帧门避录。 [Windows 窗口捕获排除](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowdisplayaffinity)

录制工具栏有焦点时，`Ctrl+S` 开始、暂停或继续，`Esc` 关闭当前菜单，或取消准备中的录制／停止并保存录制。新图标用现有绘制器和 Windows 自带 Segoe MDL2 Assets 字形绘制，无需打包字形文件。 [Windows 图标表](https://learn.microsoft.com/en-us/windows/apps/design/iconography/segoe-ui-symbol-font)

| 状态 | 用户可做的操作 |
|---|---|
| 准备 | 调框、标注、切换穿透、选格式、试用鼠标特效、选择 MP4 音源、选择输出目录和调整输出设置。 |
| 录制 | 锁定录区和格式，标注、撤销／重做、穿透和鼠标特效持续可用。手绘随帧显示，控制点和文本插入符只供编辑。撤销和重做影响后续帧。 |
| 暂停 | 有效计时和鼠标动画冻结，允许修改标注以及配置。继续时使用最新标注，清空暂停期间的点击与轨迹，不连接暂停前后的路径。 |
| 保存 | 结束输入手势并释放捕获。最后一帧取已完成的画布状态，停止发生在文字编辑时先按现有编辑规则提交。后台封装沿用同名保护和偏差提示。 |

### 3.2 成片合成与仓库落点

1. **从截图遮罩交接文档。** `GifShot` 入口沿用贴图交接的坐标平移与历史记录转换，把文档和历史移交给录制侧的 `AnnotationEditController`。先验证录制窗口建成，再移交并关闭截图遮罩。交接失败就恢复原遮罩、选区、标注和撤销栈。每个会话只有一份可编辑 `AnnotationDocument`，手势草稿继续由现有 `AnnotationEditSession` 持有。 [录制和贴图入口](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarInteraction.cpp) · [标注控制器](../../src/screenshot/AnnotationEditController.h)
2. **复用工具模型和渲染，保留录制自己的窗口状态。** 从截图／贴图的分组模型复用绘图项、历史项、配色、命中检测和快捷键，把复制／存图等贴图专属动作换成录制命令。录制画布仅负责 HWND、坐标换算、鼠标捕获与文字 IME 路由。穿透状态下已有笔迹也应让事件交给底层应用，进入标注时录区空白处同样可接收手势。模式切换、失焦、捕获丢失和显示变化都要结束或取消当前手势。 [贴图工具模型](../../src/screenshot/editor/ScreenshotMainToolbarModel.h#L146) · [贴图工具栏](../../src/screenshot/PinnedAnnotationToolbarWindow.h#L38) · [Windows 分层窗口与命中](https://learn.microsoft.com/windows/win32/winmsg/window-features)
3. **屏幕预览和录像共用标注内容。** 使用捕获排除保证边框、工具栏、预览窗口与选择控件留在桌面。采集端拿到干净桌面后，按录区物理像素合入标注与鼠标动效，再进入 MP4/GIF 路径。L3 发布带代次的只读绘制数据或透明像素，L1 只消费该数据，无需引用上层编辑器、窗口或可变文档。现有 `RenderComposite` 把一部分实时草稿和选择提示绑定在 `includeSelectionOverlay` 上，且会分配整张临时表面。应显式拆出「录制内容」和「编辑装饰」的渲染语义，复用内容绘制和栅格缓冲。画面静止、鼠标动画衰减或执行撤销时仍按有效时钟输出，需要重新合成时从干净底帧开始，避免笔迹或轨迹残留。 [当前合成入口](../../src/screenshot/overlay/OverlayAnnotationCompositeSurface.cpp#L20) · [WGC 帧循环](../../src/window/ScreenRecording.cpp#L227)
4. **轨迹和点击独立于“录制光标”。** 光标本体沿用 WGC 开关。轨迹与高亮按屏幕位置采样，点击用会话级鼠标事件。先验证 Raw Input 的设备覆盖与点击定位，用屏幕坐标映射到选区，过滤工具栏、弹层与区外点击。区外、暂停和结束时切断旧轨迹。事件队列有界且只在对应特效开启时读取。系统光标关闭而特效开启时，仍可输出启用的轨迹或波纹。明确记录触控板、鼠标和可访问性输入的实测差异。 [Windows Raw Input](https://learn.microsoft.com/en-us/windows/win32/inputdev/about-raw-input) · [RAWMOUSE 相对坐标语义](https://learn.microsoft.com/windows/win32/api/winuser/ns-winuser-rawmouse)
5. **需要取底图的工具单独过门。** 马赛克／模糊必须用对应时间点的录制底帧，支持区域内内容变化，缓存失效时不能输出漏遮挡帧。正式验收前可以使用已验证的实色遮盖。放大镜同样应从实时底帧采样。画布上存在这类旧标注时，录制准备态要识别并明确提示支持情况，保留用户标注与原截图会话。 [现有依赖底图的渲染](../../src/screenshot/render/AnnotationContentRenderer.h#L162)
6. **MP4 音频跟随有效录制时钟。** 系统声音通过 WASAPI 采集 Windows 默认输出的回环，麦克风使用默认输入。音源共用一个有界混音缓冲。QPC 状态转换供音视频共用，WASAPI 包按转换边界切段后写入 48 kHz 双声道 AAC。显式暂停和弹层避录都从媒体时间线扣除，即使 worker 忙时两次转换都发生在同一循环间隙内。两个开关都关闭时保存纯视频 MP4。 [WASAPI 回环](https://learn.microsoft.com/en-us/windows/win32/coreaudio/loopback-recording) · [Media Foundation AAC 编码器](https://learn.microsoft.com/en-us/windows/win32/medfound/aac-encoder)

### 3.3 实施顺序与验收

| 顺序 | 交付 | 验收证据 |
|---|---|---|
| A | 两行工具栏、画布模式、录前已有标注和撤销栈交接。 | 从实际截图入口带一个箭头和文字进入录制。取消、重新进入、窄屏放置、负坐标选区、工具栏和弹窗排除都有手工记录。验证穿透模式下可点击和滚动应用，标注模式下可画线和使用 IME。 |
| B | MP4/GIF 实时标注、录中删除和撤销／重做。 | 解码合成测试片，逐帧验证录前箭头首帧已存在、手绘未抬手时已出现、撤销后的帧没有残影。录区中不得出现控制点、选框线、文字插入符、工具栏或浮层。保留现有截图和贴图渲染契约。 |
| C | 光标、轨迹、点击波纹和高亮，录中可开关。 | 对比 MP4 与 GIF 的光标开启／关闭、静屏插入点击、离开录区、在两行工具栏上点按、暂停并恢复。用成片证明轨迹会衰减且高亮位置正确。以现有纯录制为基线，记录 1080p/30 的实际帧率、合成耗时和 30 分钟工作集走势。 |
| D | 马赛克／模糊等实时底帧工具。 | 背景持续变化时逐帧检查遮挡；人为延迟标注更新、拔屏和暂停恢复，确认原像素没有从已生效遮挡区域露出。 |

A、B、C 构成基础交付门。D 已实现并通过合成底图逐帧测试，暂停恢复和物理拔屏仍需覆盖。APNG 与动态 WebP 已纳入共用的动图写入器。键盘 OSD、跟随鼠标、摄像头和录后裁剪可另行评估。

### 3.4 本机验收记录

- Windows 11 26200、3840×2160、150% 缩放。从实际 ZenCrop 开发版进入截图遮罩、框选、画箭头并启动录制。开录后格式锁定。桌面模式把点击与滚轮交给底层测试窗口，标注模式接管画布。确认暂停、继续、工具栏停止保存，以及正常退出前完成封装。
- 实际应用样片为 640×360 H.264 MP4（27 帧、30 fps）及 GIF（13 帧、10 fps）。逐帧核对两份样片的首尾箭头，GIF 验证录像中输入的中英文标注进入成片。后端夹具另输出 81 帧 MP4、27 帧 GIF，验证未抬手笔迹、撤销、关闭光标后独立渲染轨迹和高亮，以及动态底图上的马赛克。点击波纹的生成、区外和工具栏过滤、过期与暂停清理通过契约测试。
- 全屏 4K 选区缩放到 1080p 后，逐帧检查了 81 帧的实际工具栏位置、83 帧的实际特效菜单位置，均与测试底色一致。窄布局用 DPI 注入验证了两行关键控件无重叠、次要控件迁入菜单、恢复正常布局，以及交接后的撤销和重做。布局验证所用 DPI 注入不代表混合 DPI 实机通过。
- 动态模糊夹具在一次 230 ms 合成延迟后主动中断。保存的 79 帧持续去除了合成底图的原始黑白条纹。注入写盘和封装失败时返回保留暂存文件的结果，目标路径无新成片。
- 独立测试窗口的 GIF 自动收尾为 60.00 秒、600 帧。实际显示器的 1080p 短测在编码前以测试图案替换桌面像素。纯录制及含笔迹与马赛克的录制均输出约 30 fps。移除 Alpha 临时缓冲后，三次 10 秒短测的标注合成 P95 为 3.59–3.66 ms，优化前一次测试为 6.51 ms。
- 本轮 30 分钟长录已按要求取消。独立测试窗口的有效录制最后采样为 17 分 01 秒，工作集由第 1 分钟的 477.77 MiB 变为 480.36 MiB，采样保存在 `build/artifacts/tests/recording-benchmark-window-cancelled.txt`。
- 用本机中文输入法在原生录制画布键入拼音并上屏「你好」。编辑器保存了两个汉字，且收到一对配套的合成开始／结束回调。已验证单屏输入与避录帧门的通知接线，候选框位置及跨屏行为仍待实体混合 DPI 复测。
- 在临时 64 MiB NTFS 虚拟盘完成真实空间耗尽测试。MP4 遇到 `ERROR_DISK_FULL`，发布的部分成片可完整解码（1 帧）；GIF 将盘写满后保留 `.part.gif`，其中有截断帧，目标路径无成品。虚拟盘已卸载。证据在 `build/artifacts/tests/recording-ntfs-disk-full.txt`。
- 用隔离设置启动最新开发版，经托盘回调打开原生菜单并选择取消、重新进入后的暂停、继续及停止。补发停止命令后只得到一份 32 帧 MP4。逐帧核对录区内的菜单覆盖位置，底色完整保留。样片为 `build/artifacts/tests/recording-product-tray.mp4`。
- 点击波纹使用原始输入消息在队列中记录的屏幕位置与时间。菜单期间的原生模态循环避开波纹入队，关闭和恢复清除排队点击，并拒绝迟到的旧消息。契约覆盖工具栏过滤、波纹过期、关闭前点击迟到和恢复后的新点击。
- 在实际开发版用 SendInput 产生 Raw Input 点击，逐帧解码静屏样片的 121 帧 MP4 和 41 帧 GIF。两个预期位置各出现一次波纹并衰减。区外点击、上下两行工具栏点击、暂停期间点击及关闭波纹后的点击均未产生新波纹。样片为 `build/artifacts/tests/recording-raw-click.mp4` 和 `build/artifacts/tests/recording-raw-click.gif`。
- 产品构建、运行目录布局、架构守卫、双语守卫与 8 项相关契约通过。本机只有一台显示器，实体负坐标屏、混合 DPI、跨屏 IME 和物理拔屏暂留待验收。物理鼠标和触控板的 Raw Input 兼容性同样保留现场验收。
- 工具栏改为共用截图与贴图渲染后，在 150% 缩放的开发版点开箭头分组、选择直箭头和虚线样式，并在录制中打开波纹选项。逐帧解码 107 帧 MP4 和 38 帧 GIF，确认虚线、轨迹、波纹和高亮。实时特效窗口随光标更新、允许点击底层应用、在暂停时隐藏，并设置捕获排除。350 px 的合成渲染检查覆盖了收纳菜单、关键按键与线型选项的命中范围。
- 在 150% 缩放的开发版验证边与角的横向、纵向和斜向系统拉伸光标，拖动后确认录像采用新尺寸，开录后边框切回穿透。MP4 和 GIF 准备态均出现轨迹、波纹和高亮。解码验证 523 Hz 系统声音和经 VB-Audio Virtual Cable 注入默认输入的 887 Hz 测试音，覆盖系统声、麦克风、两路混音及两路关闭。只在暂停期间播放的 1399 Hz 测试音在成片中低于检测阈值。AAC 与视频流时长差小于一帧，关闭音频的 MP4 和 GIF 只有视频流。样片在 `build/artifacts/tests/recording-audio-validated-*`。物理麦克风及音频设备热切换仍待实测。
- 实际开发版验证从文件夹按钮选择目录、齿轮修改与取消设置、重启重读和点击开始直接录制。480p／24 fps 的 MP4 输出为 712×480，含默认启用的 AAC。360p／15 fps 的 GIF 输出为 534×360，帧延时在 60／70 ms 之间补偿取整，关闭循环后没有循环扩展。另用 `Ctrl+S` 开始、`Esc` 停止并在默认「视频 / ZenCrop」目录拿到 650×330／60 fps 的 MP4。350 px 的合成布局中，文件夹与两路音频开关通过选项菜单可达，齿轮、开始和停止仍可直接点击。

### 3.5 对照 Snow Shot 后的优化顺序

录音体验可先补两路电平和削波提示，让用户确认系统声音和麦克风确有信号，再考虑独立增益及设备选择。全屏录制可以评估可唤回的侧边收起控制。录后首尾裁剪需要单独验证 AAC 与视频同步，以及保存失败后能否保留源文件。

1. 当前已裁剪后回读并复用干净底帧。编码器可直接消费标注缓冲，鼠标混合缓冲按需创建。短测见 §3.6。持续场景还需记录帧时间、工作集及停止延迟，再判断 GPU 合成和硬编是否有价值。 [Snow Shot GPU 合成](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/direct_gpu.rs)
2. 参考 Snow Shot 的实时特效预览，桌面预览与成片复用同一帧透明图层、时间和坐标。新工具栏的自绘下拉随宿主窗口一起排除，展开时无需暂停有效录制时钟。系统托盘、文件／颜色对话框和 IME 仍使用帧门保护。全屏侧边收起可以单独评估。 [Snow Shot 特效预览](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/recordingeffectpreview.cpp) · [Snow Shot 工具栏](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordingtoolbarwindow.cpp#L193)
3. 若录制故障测试表明确有数据损失，再按可接受丢失时长验证独立可播放分段及重启恢复。首版继续保持软件 H.264 与当前文件发布事务。
4. 若实测 GIF 体积或色板闪烁成为问题，先用同一组选区样片比较全帧编码与差分矩形，再决定是否更换 GIF 编码路径。 [Snow Shot GIF 编码](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gif_encoder.rs)

### 3.6 2026-11-30 代码审查

面向单用户桌面录制，覆盖 4K 物理选区、最高 1080p / 60 fps 的 MP4、GIF、系统声与麦克风。下表保留审查时的原始失败证据，并记录本轮修复后的检查。

| 优先级 | 发现及证据 | 修复与回归条件 |
|---|---|---|
| 1 · P1 | **短暂停或避录区间可被跳过。** worker 轮询当前状态，只记录观察到的变化。用当前平台库阻塞一次合成，在阻塞期间打开并关闭避录门 408 ms，1476 ms 的实际运行输出 1500 ms 视频。仅在避录期间通过虚拟音源播放的 947 Hz 测试音仍出现在 AAC 中。 [捕获循环](../../src/window/ScreenRecording.cpp#L361) · [避录门](../../src/window/ScreenRecording.cpp#L548) | 记录带时间戳的状态转换，按区间裁剪视频时间线和两路 PCM。让打开与关闭都发生在同一次人为阻塞期间，成片仍须缩短对应时长且解码无测试音。 |
| 2 · P2 | **可恢复的开录失败会清空准备态。** 实际产品选中临时目录后，将该路径换成同名普通文件，点击开始报 `0x800700B7`，录制工具栏和原截图浮层均消失。默认系统音频设备不可用也走相同会话销毁路径。准备态只用 1080p 校验最小尺寸，低分辨率下过薄的选区也可通过交接后才失败。 [准备态尺寸校验](../../src/window/ScreenRecording.cpp#L597) · [完成处理](../../src/screenshot/ScreenshotSession.Recording.cpp#L646) · [Windows 默认音频端点](https://learn.microsoft.com/en-us/windows/win32/api/mmdeviceapi/nf-mmdeviceapi-immdeviceenumerator-getdefaultaudioendpoint) | 以最终格式和参数预检尺寸。用户尚未请求取消且一帧都没开始采集时，保留录区、标注、撤销栈和选项，复位 worker 后可以换目录、关音源或调整设置再试。补目录失效、无音频端点和狭长选区回归。 |
| 3 · P2 | **边框捕获排除失败时仍可录制。** 边框绘制横跨录区边缘，创建时忽略 `SetWindowExcludeFromCapture` 的结果。该路径下边框可能进入成片。属代码确认，本机未自然触发该 API 失败。 [边框创建与区域](../../src/screenshot/ScreenshotSession.Recording.cpp#L415) · [Windows 捕获排除 API](https://learn.microsoft.com/en-us/windows/win32/api/winuser/nf-winuser-setwindowdisplayaffinity) | 与工具栏和画布一样校验 `WDA_EXCLUDEFROMCAPTURE`。注入排除失败时应保留原截图会话，或用不覆盖录区的边框降级，再解码核对边缘。 |
| 4 · P2 | **极窄工作区会裁掉停止与齿轮。** 复用同一生产渲染函数，350 px / 96 DPI 通过。240 px / 96 DPI 时，停止与齿轮的命中区都在 x=266–297，完全位于可用宽度外。 [压缩布局](../../src/screenshot/overlay/OverlayWindowScreenshot.ToolbarRender.cpp#L3426) | 用实测宽度决定再缩一档或换行，优先保证开始、暂停／继续、停止与齿轮可按。自动断言这些命中区完整落在工作区宽度内。 |

**修复与回归**

- 时间线保留生产端 QPC 状态转换，按时间段剔除音视频。复用审查夹具的 947 Hz 测试音，实际运行约 1471 ms、避录 413 ms，修复后视频为 1.066633 s，AAC 为 1.066646 s，避录测试音幅度为 0.00034，低于 0.004 检测阈值。另一轮在避录前后同时加入 523 Hz 和 661 Hz 测试音，两段有效音频均在成片检出。另测了音频采样数换算超过原约 222 天乘法溢出边界的情况。
- 产品回归确认保存路径换成同名普通文件后仍保留同一个录制工具栏、选区和标注画布。恢复目录后在原窗口重试成功，解码首帧确认保留了此前绘制的标注。选中输出尺寸的预检单独覆盖了狭长录区。
- 边框、工具栏、标注画布和鼠标预览统一使用严格的捕获排除校验。无效句柄的失败路径有契约测试。实机正常交接和保存已回归。边框自身的排除请求在本机未自然失败。
- 生产渲染函数在 350 px / 96 DPI、240 px / 96 和 144 DPI、120 px / 96 DPI 下均验证了关键命中区，并验证收纳的音源、文件夹和特效入口。极窄时优先保留开始、暂停／继续、停止和齿轮。工作区无法容纳这些按钮时，拒绝交接并保留截图选区。
- 4K BGRA 整帧约 31.6 MiB。纯录像省去一块全尺寸输出缓存，纯标注直接交给编码器，只有混入鼠标特效时才复制到临时混合缓冲。画布把同一轮的编辑通知合并为一次快照发布，开录和停止前同步提交待发布标注。 [帧缓冲](../../src/window/ScreenRecording.cpp#L325) · [快照发布](../../src/screenshot/RecordingCanvas.cpp#L167)
- 4K 选区输出 1080p / 30 fps 的约 2.23 s 短测使用合成画面。静态、动态、模拟标注三组各输出 67 帧。相同静态输入的两个独立运行中，一个额外分配了与旧版同样大小的缓存。两次私有内存分别为 742.84 与 774.41 MiB，工作集分别为 512.92 与 544.01 MiB。

已回归 9 项截图、标注和设置契约，产品构建、架构和双语守卫。MP4 和 GIF 实机入口均已重跑。仍待完成的实机矩阵包括 30 分钟长录、实体混合 DPI 和负坐标双屏、拔屏、物理麦克风与设备热切换。

### 3.7 MP4 编码与设置窗跟随

- H.264 仍是默认值，H.265 和 AV1 在齿轮内选择并随截图设置字段持久化。选中 H.265 或 AV1 后，开录前按实际偶数输出尺寸、帧率和目标码率写入八帧 MP4，封装并解码至少一帧。优先允许 Media Foundation 硬件变换，失败再用普通写入路径。探测未通过时保留准备态及标注。
- 原生 AV1 探测失败时，从绝对 PATH 目录解析已安装的 FFmpeg，按实际输出参数验证 SVT-AV1 或 libaom。录制阶段使用较高码率的 H.264 源文件，停止后转码并直接复制 AAC。导出进程可取消，失败或取消时保留源文件。最终发布仍使用同目录移动和同名保护。 [Media Foundation 硬件变换](https://learn.microsoft.com/en-us/windows/win32/medfound/mf-readwrite-enable-hardware-transforms) · [FFmpeg 编码库](https://ffmpeg.org/general.html)
- 设置窗按右、左、下、上依次尝试，录区变化时重新定位。当前屏无完整空位时尝试其他显示器。所有显示器都无完整空位时，沿用工作区内的侧边落点。实体混合 DPI 双屏待实测。
- 实际工具栏完成了 H.264、H.265 和 AV1 带 AAC 音轨的录制与全片解码。音轨是否收到系统声音见 §3.8。本机原生 AV1 不可用，成功成片来自 FFmpeg 路径；收窄 PATH 后，AV1 报明原因并保留同一录区。该构建的生产后端短测输出 1080p／60 fps 的 HEVC 和 AV1 各 133 帧。取消 AV1 导出后，唯一保留的文件为可完整解码的 H.264/AAC 源文件，共 110 帧。实机验证了设置窗随鼠标拖动录区边缘更新，四向放置及负坐标边界另有几何回归。

### 3.8 系统声音静音回归

- 本机四个 H.265 和 AV1 样片均有双声道 AAC，解码后的峰值均为 `-91.0 dBFS`。在默认 Realtek USB 扬声器播放 587 Hz 后，修复前的采集端能读到非零 PCM，但每包首样本的 QPC 时间比录制时钟领先约 300–320 ms。暂停与避录逻辑把录制时钟之后的包裁空并立即释放，导致成片静音。
- 实时混音遇到时间戳尚未覆盖的包时，以 `ReleaseBuffer(0)` 交还给 WASAPI。下一轮取得包含相应暂停或避录状态的快照后再消费。停止时处理最后一个跨截止时间包中落在录制范围内的样本。 [WASAPI 包释放约定](https://learn.microsoft.com/en-us/windows/win32/api/audioclient/nf-audioclient-iaudiocaptureclient-releasebuffer)
- 在修复后的实际工具栏分别录制 H.264、H.265 和 AV1，解码后的 AAC 均检出 617 Hz 系统测试音，单声道归一化幅值约 0.142。暂停及弹层避录各用独立样片验证，避录区间内的 1733 Hz 幅值低于 0.004，前后的 523 Hz 和 661 Hz 幅值约 0.170。系统声音使用 Windows 默认播放设备。
- 使用 VB-Audio Virtual Cable 复测麦克风避录。录制线程受阻、避录开关在 414 ms 内完成时，7331 Hz 的归一化幅值从未避录对照的 0.145 降至 0.00034，前后两段有效音频仍可识别。

竖屏、H.264 硬编、GIF 差分、AV1 进度、音频重连和 30 分钟长录结果见[录制优化对照验证](./screen-recording-optimization-plan.md#51-对照验证)。

### 3.9 v3.6.5 验证与待验

- 构建产物中的 EXE 版本和运行清单均已核对为 v3.6.5。产品构建、运行目录校验、架构守卫、双语守卫与 73 项 hermetic 测试通过。
- 本机单屏 150% 缩放实测了工具栏焦点、Shift 搬框时标注跟随、准备态马赛克和捕获排除。4K 选区经标注合成与面积滤波输出的 720p／60 fps MP4 完整解码为 361 帧。
- 4K 分层窗口基准中，复用 DIB 后预览提交 P95 从 15.15–15.60 ms 降至 11.94–11.98 ms。5 fps GIF 注入 344 ms 出帧延迟后，250 ms 的短波纹只出现在三帧中的一帧。拖尾回归覆盖 UI 停止采样时，成片中的旧轨迹仍会变细并按时消失。
- 480×270／30 fps 的 H.264/AAC 已连续录制约 30 分钟。发布验收仍需覆盖 1080p 30 分钟长录、实体混合 DPI 双屏与负坐标屏、极窄工作区、物理音频热插拔，以及 4K 标注与拖尾同时开启时的预览间隔和成片画面更新率。 [长录数据和实机矩阵](./screen-recording-optimization-plan.md#51-对照验证)

### 3.10 v3.7.1 音频卡顿与断音根治

- **根因诊断**：在实机与历史样片核验中确认两处叠加缺陷：① §3.8 引入的 `ReleaseBuffer(0)` 扣留逻辑在 `Realtek USB Audio` 等回环 QPC 超前挂钟 `+458..+545 ms` 时会迅速撑爆 `500 ms` WASAPI 缓冲，触发连续 `DATA_DISCONTINUITY`（3 秒内丢音约 29%，单次 10–70 ms 硬静音，且未置位 `audioInterrupted`）；② 混音器按单包裸 QPC 直接计算 `mediaFrame` 并在后退时截断、前进时留白，导致包间 QPC 抖动（`±1` 至 `±72` 样本）在系统声与麦克风（如 `VB-Audio CABLE Output`）中频繁插入全零空洞与相位跳变。另存在单线程与视频编码耦合、`100 ms` 滞后窗口过窄等放大因素。
- **修复方案**：已由 `ScreenRecordingAudio`（独立事件驱动 + MMCSS 线程独占全部 COM/WASAPI 对象生命周期、1 s 端点缓冲、6 s 包队列、`DrainCaptureClient` 故障前先入队已读包、热切换 `ResetSource` 先刷出旧设备待确认包）与 `ScreenRecordingAudioMixer`（前瞻 QPC 偏移上升与回落均暂存确认、到达窗口约束回退及跨暂停边界歧义样本丢弃、连续游标 + ±10 ms 抖动死区 + 10–50 ms 线性插值收敛、8 s 混音环、`250 ms` `WriteAudioUntil` 保护）替换原实现；新增 12 组确定性混合器与断连/暂停边界回归用例并入 `test_annotation_renderer_registry_contract`。设备热切换、物理蓝牙耳机、物理麦克风及 1080p 长录矩阵仍待手工实机签收。

## 附录 · Snow Shot 参考调研

以下为原方案的参考机制。它们给后续性能与可靠性验证提供候选方案。

### 整体分层与模块映射

| 层次 | 参考项目组件 | 核心职责 | 对 ZenCrop 的参考价值 |
|---|---|---|---|
| **采集抽象层** | `snow-capture`（[duplication_gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/platform/windows/duplication_gpu.rs)、[wgc/gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/platform/windows/wgc/gpu.rs)、[follow_mouse.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-capture/src/follow_mouse.rs)） | Windows DXGI Duplication / WGC / GDI 自动协商与回退；GPU 纹理租约池；先裁剪后 HDR Tonemap；跟随鼠标移动视口 | **极高**。ZenCrop 已有 WGC + D3D11 单帧抓屏，可直接扩展为连续流式采集与 DXGI Duplication |
| **音频采集层** | `snow-audio-recorder`（[wasapi_source.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-audio-recorder/src/platform/windows/wasapi_source.rs)） | WASAPI 事件驱动采集系统回环（Loopback）与麦克风；48kHz 统一采样、QPC 时基对齐、断流静音补齐、`AudioMonitor` 录前实时电平表 | **极高**。WASAPI 为纯 Windows SDK API，无外部依赖，可直接用 C++23 复现 |
| **摄像头画中画** | `snow-webcam`（[windows.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-webcam/src/windows.rs)） | Media Foundation `IMFSourceReaderCallback` 异步读取默认视频采集设备，支持方形/圆形裁切、拖拽定位与 0..7 旋转镜像 | **中**。属于增强项，可在核心录屏稳定后按 Phase 3 接入 |
| **输入特效层** | `snow-recording-effects` + `snow-recording-runtime`（[snow_recording_effects.h](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-effects-c/include/snow_recording_effects.h)、[recording_cursor.hlsl](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/recording_cursor.hlsl)） | 全局键鼠监听驱动：光标渲染（含 Windows Masked XOR 反色光标）、激光拖尾、点击波纹/聚光高亮、滚轮气泡、按类别过滤的按键 OSD、64×64 瓦片增量上传 | **高**。光标反色算法与按键 OSD 交互极实用；实现可用 Direct2D / D3D11 Shader 替代 Rust CPU 瓦片光栅化 |
| **运行时调度层** | `snow-recording-runtime`（[direct.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/direct.rs)、[deferred.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/deferred.rs)、[output_schedule.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/output_schedule.rs)、[gpu_startup.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-runtime/src/gpu_startup.rs)） | **双模式引擎**（Direct 直出 vs Deferred 延迟渲染）、有界背压队列、独立 PTS 输出时钟、GPU 4 帧真实发包探测、运行时分段软件回退 | **极高**。这是录屏稳定性的命脉，决定了长录不 OOM、静止不掉帧、驱动崩了不丢档 |
| **媒体封装与导出层** | `snow-recording-export` + `snow-recording-model`（[codec.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/codec.rs)、[gpu.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gpu.rs)、[gif_encoder.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/gif_encoder.rs)、[bundle.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-model/src/bundle.rs)、[clip.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-export/src/clip.rs)） | D3D11VA/QSV/NVENC/AMF/MF 硬编 + x264/x265/OpenH264 软编；自研预量化差分边界矩形 GIF 编码；APNG/WebP 单帧时长修补；`SNOWREC_BUNDLE` 容器及非破坏剪辑/变速导出 | **极高**。其中的 GIF 差分量化策略与 D3D11 硬件帧池设计可给独立实现提供验收样例 |
| **UI 与工作流层** | `snow_shot/src/presentation/recording/`（[screenrecordingcontroller.cpp](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordingcontroller.cpp)、[screenrecordingareawindow.cpp](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/screenrecordingareawindow.cpp)、[recordingrecovery.h](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow_shot/src/presentation/recording/recordingrecovery.h)） | 选区镂空边框 + 录中矢量批注开关 + 侧边自动隐藏工具条 + 倒计时浮窗 + 音频增益实时表弹出层 + 录后裁剪时间轴工具条 + 异常落盘恢复 | **高**。与 ZenCrop 的 `LongShotSession` / `ScreenshotActionCatalog` 形态高度同源，可直接按 Win32 原生风格整合 |

### 核心机制与关键工程智慧（必须重点吸收）

### A. 双模式架构：Direct（实时直出）vs Deferred（洁净源 + 延迟后处理）
1. **Direct 模式（`DirectRecordingSession`）**：
   - 采集桌面帧 → 叠加光标/拖尾/按键/摄像头 → 缩放到目标分辨率 → 直接送入流式编码器输出 `.mp4`/`.gif`/`.apng`/`.webp`。
   - 适用于：短时 GIF/APNG/WebP 动图录制、或关闭「后处理/裁剪」时的零等待秒出 MP4。
2. **Deferred 模式（`DeferredRecordingSession` + `SNOWREC_BUNDLE\0\x03`）**：
   - **录时极致轻量**：录制阶段关闭复杂叠加特效与慢速重编码，只以 `quality >= 95`、`VeryFast`、`zerolatency`、GOP = `1s` 录制**干净原画视频流**，并在尾部追加裸字节资产表（[bundle.rs](https://github.com/mg-chao/snow-shot/blob/e052f2212696dcdcd77b176e2602a698fe0d6b2b/snow-crates/crates/snow-recording-model/src/bundle.rs)）：视频帧索引 `SVIDX`、多轨原始 PCM `AudioTrack`、鼠标/光标形状 `MouseStore`、键盘记录 `InputEvents`、独立摄像头视频 `WebcamVideo`、时间线元数据 `RenderMetadata`（含精确 `PauseInterval`）。
   - **录后非破坏编修**：停止后不立刻覆盖目标文件，而是进入 `RecordingTrimSession` 预览裁剪与变速（支持 `25%–300%` 变速且音频保持音调）、可叠加进度条/播放时间水印、可反复导出不同格式或画质；且**渲染失败永不删除源文件**。

### B. GPU 零拷贝管线与“桌面缓存 + 脏瓦片特效”分离
1. **先裁剪、后转换（`duplication_gpu.rs` / `wgc/gpu.rs`）**：DXGI Duplication 拿到全屏纹理后，仅把选区矩形 `CopySubresourceRegion` 到自有小纹理，立即 `ReleaseFrame()` 释放系统桌面锁；HDR 色彩转换只在裁剪后的小纹理上运行，避免 4K/8K 全屏 Tonemap 浪费算力。
2. **桌面与特效解耦合成（`direct_gpu.rs`）**：
   - `DesktopRevision` 跟踪桌面像素内容代次（`content_generation`）与尺寸；若桌面画面静止（如停留在 PPT/IDE 上仅移动鼠标或打字），直接复用已缩放的 `desktop_output` 纹理，**零重采、零重缩放**。
   - 鼠标拖尾/波纹/键盘 OSD 采用 **`64×64` 瓦片内容哈希表**：仅向 GPU 上传发生变化的局部矩形（`UpdateSubresource`），并在着色器中以精确的 **Windows Masked Color XOR** 公式 `(background.rgb & pixel.aaa) ^ pixel.rgb` 合成反色光标（解决普通 Alpha 混合把白色 I 型文本光标黑边弄没的问题）。
3. **自研两趟可分离面积平均降采样（`recording_resize.hlsl`）**：高分屏（如 4K → 1080p）使用双线性别采样容易导致小字发虚，Compute Shader 通过 `RGBA16F` 中间缓冲做 `horizontal` + `vertical` 盒式/覆盖面积加权降采样，并同步处理 `0°/90°/180°/270°` 旋转屏坐标。

### C. 反脆弱调度：输出独立时钟、有界背压、4 帧探测与分段恢复
1. **独立有理数输出时钟（`output_schedule.rs`）**：视频 PTS 不跟随屏幕实际刷新事件，也不依赖硬件时间戳，而是以 `u128` 纳秒精确除法驱动 `OutputSlot { pts, at }`。好处：① 桌面静止时照常按目标帧率推进光标动画/计时；② 编码卡顿时自动跳过已过时槽位（`missed_slots`），绝不产生“追赶式快进爆发”；③ `Pause` 冻结活动时钟，恢复后无缝衔接。
2. **严格有界队列防 OOM（`capture_queue.rs`）**：收帧信箱限深 **2 帧**，流队列限深 **2 帧**，硬件编码表面池限深 **`LIVE_CAPACITY = 5`**；DXGI 在调用 `AcquireNextFrame` 前先校验纹理池余量，避免取下更新帧却无处拷贝导致丢失最后一次桌面变更。
3. **4 帧真实发包启动探测（`gpu_startup.rs`）**：许多老旧集显或精简版系统上，“创建硬编上下文成功”不等于“真能编码出帧”。`snow-shot` 在启动阶段会先构造 4 帧合成画面走完整个管线并检查输出文件里**确实存在非空视频包（`packet_probe`）**，失败则透明退回软件编码并分别记录启动回退原因。
4. **运行时 GPU 故障分段自愈（`streaming/recovery.rs`）**：录屏途中若遇到显卡驱动重置（TDR）、显示器休眠或分辨率突变导致硬编/GPU 采集崩溃，立即封装当前已编码视频段 `video-0.mp4`（音频独立持续写入 `audio.mp4`），用纯软件编码器拉起 `video-1.mp4` 无缝续录，最终拼接重建时间戳——宁可多花一点 CPU，也绝不让用户录了 10 分钟的视频化为乌有。

### D. 令人惊艳的纯静态图像/GIF 编码细节
1. **预量化差分脏矩形 GIF（`gif_encoder.rs` + `gif_palette.rs`）**：先逐像素对比当前 RGB 帧与上一帧，仅将差异区写入 32³ 颜色直方图；仅当均方根误差超出阈值时才用 Median-Cut 重建最多 255 色调色板（索引 `255` 保留为透明）；每帧只裁剪最小脏边界框 `(left, top, right, bottom)` 配合 `DisposalMethod::Keep` 写入。这同时解决了普通帧内独立调色板导致的画面“闪烁噪点”和全画幅编码导致的 GIF 体积膨胀。
2. **极简容错与防卡死 UI（`recordingrecovery.h` + `ScreenRecordingAreaWindow`）**：
   - `Stop` 永不在 UI 线程 join 编码线程；通过原子状态文件（`.recovery` JSON）记录临时文件，若意外退出或渲染失败，下次启动提供“恢复未完成的录像”。
   - 录屏选框在 Window 区域上采用 **外框 + 中间镂空（`SetWindowRgn` / 事件穿透）+ `WDA_EXCLUDEFROMCAPTURE`**，并支持录制过程中切换「穿透底层操作 ↔ 暂停底层交互并在画面上实时涂鸦/白板画笔（`recordingDrawingMode`）」。
