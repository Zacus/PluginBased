# PluginBased 开发交接

2026-12-12 · `feature` 分支 · 产品版本 `1.1.0` · 本地验收与发布准备 · 基线 `0602dab`

## 1. 接手摘要

**本轮只做本地验收。** 版本已定为 `1.1.0`，使用本地标签 `v1.1.0` 做正式构建检查。GitHub Actions 额度已用完，暂缓远端验证，不推送分支或标签。当前只有 macOS 测试机，Windows 和 Ubuntu 仍待原生验收。见第 5.8 节。

**前轮 PlayPlugin 复审发现的五项问题均已修复。** 播放中定位后立即暂停会显示目标帧，1.5 倍速快进到片尾可正常结束。明确跳到片尾后立即离页，重进会看到末帧并保持暂停。若只是流的起始时间戳让进度提前到顶，离页再返回仍可续播。故障处理和预览内存上限见第 2.6 节。

**Windows 和 Linux 的默认播放管线已接入 Qt Multimedia。** 本轮完成三轮审查，修复了片尾时钟、回退与定位并发、设备切换和打包校验等问题，详见第 5.7 节。已在 macOS 上通过独立测试目标运行 Qt 输出，应用仍使用 CoreAudio。下一步是在 Windows 和 Linux 原生系统上检查构建、播放及打包。远端运行 #51 的解析问题已在本地修复，尚未推送或触发新工作流。

| 接手事项 | 结论 | 入口 |
|---|---|---|
| 页面与播放会话 | 插件持有会话，页面可销毁。产品行为已确定并有回归测试 | [设计](superpowers/specs/2026-08-30-playplugin-persistent-session-design.md) · [实施计划](superpowers/plans/2026-08-30-playplugin-persistent-session.md) · [执行流程](../plugins/PlayPlugin/PlayPluginExecutionFlow.md) |
| macOS 本地验证 | Debug 和 Release 各通过 66/66 项，要求音频设备可用。第 9 节的五项重点回归各连续通过五轮 | 第 5.7、9 节 |
| 历史播放验收 | 前轮通过 22 组实际插件场景、48 次帧号检查和 572 组独立测试。更早有 320 次静音往返及 MP4、WAV 系统回录 | 第 5.4–5.6 节 |
| 跨平台 | 默认后端、构建和打包流程已调整。Windows、Linux 原生结果待验证 | 第 5.7–8 节 |
| 发布 | 本地目标包为 `PluginBased-1.1.0-macOS.dmg`。旧的 `PluginBased-Reviewed` 是带 `dirty` 标记的 1.0.0 验收包 | 第 5.7–5.8、6 节 |

### 上轮提交 `0602dab` 的 Git 快照

以下计数基于上轮提交时本地保存的远端跟踪引用。用 `git diff 416d74a..0602dab` 查看跨平台改动，`git diff 0602dab..v1.1.0` 查看本地验收及版本变更。

- 相对 `origin/feature`（`5d28d39`）领先 10 个提交、落后 0 个。
- 相对 `origin/develop`（`80801f3`）领先 84 个、落后 2 个。对方独有的 `261dfab` 和 `80801f3` 均为合并提交，各自文件树与第二父提交相同，未发现需要补入的独有源码。
- 合并前按第 9 节刷新引用并复核目标分支规则。本轮未推送、未改标签。

## 2. 已完成的功能与修复

### 2.1 快进 3 秒与连续定位

`05b53e1` 为控制栏增加“快进 3 秒”按钮，调用链为 `ControlBar.forwardRequested() → PlayerView → PlayerEngine.seekBy(3000) → PlaybackSeekState → PlaybackPipeline::seek()`。

- 没有打开媒体、时长未知或已到结尾时不发起快进。目标限制在 `[0, duration]`，处理极端 `qint64` 输入。
- 连续点击从最近目标累加。仅最新定位完成事件可解除等待，期间拒绝旧位置回调。新打开、停止和错误会重置等待状态。
- 逻辑 EOF 同时禁止按钮和引擎正向定位。内部状态先于通知更新，防止同步错误或通知重入将旧状态写回。
- `6a388b0` 修复了剩余时长不足 3 秒时的末帧预览和跨页续播。播放中定位会携带当前播放意图，避免旧 EOF 被过滤后界面一直显示播放中。暂停定位到已知片尾时只显示一次末帧。复现步骤和验收数据见第 5.5 节。

代码见 [PlaybackSeek.h](../plugins/PlayPlugin/src/playback/PlaybackSeek.h)、[PlaybackSeek.cpp](../plugins/PlayPlugin/src/playback/PlaybackSeek.cpp)和[定位测试](../tests/tst_playplugin_playback_seek.cpp)。

- 播放控件的[设计](superpowers/specs/2026-08-09-playback-control-polish-design.md)与[实施计划](superpowers/plans/2026-08-09-playback-control-polish.md)
- 前进定位安全处理的[设计](superpowers/specs/2026-08-09-forward-seek-safety-fixes-design.md)与[实施计划](superpowers/plans/2026-08-09-forward-seek-safety-fixes.md)

### 2.2 倍率选择器与 QuickUI 组件

收起宽度 76，弹层通过 `popupMinimumWidth` 保持最小宽度 112。已人工确认 `0.5x / 0.75x / 1.0x / 1.25x / 1.5x / 2.0x` 均完整显示。

上游 QtQuickComponents 的 `fix/combobox-font-popup-width` 分支修复了主题字体为空时的回退和选中项字距。仓库使用第 3.4 节的固定提交。变更背景见[组件设计](superpowers/specs/2026-08-09-quickui-combobox-font-popup-design.md)和[实施计划](superpowers/plans/2026-08-09-quickui-combobox-font-popup.md)。

### 2.3 Benchmark 测试修复

`5d28d39` 为[倍速 benchmark 测试夹具](../tests/video_benchmark_tool_checks.py)补齐报告模板依赖的 `runner` 和 `build_type` 字段。

### 2.4 PlayPlugin 跨页播放会话（已完成）

原先 `PlayerView` 创建并拥有引擎和列表。返回主页时，StackView 销毁弹出的页面及其 Loader，引擎和列表随之释放，导致重进时状态重置。插件动态库在此期间一直保持加载。旧版管线还会在切换视频输出时重建整个 SDK 播放链。

`2308f5e` 同时调整了对象所有权、输出绑定和回调处理。

| 层次 | 当前行为 | 代码入口 |
|---|---|---|
| 宿主 | Loader 就绪、过渡结束且仍在栈顶时调用可选的 `setHostActive(true)`，失活时撤销。其他插件可不实现该函数 | [PluginPage.qml](../app/qml/PluginPage.qml) |
| 插件 | 初始化时创建唯一会话，持有引擎、播放列表和抽屉开关。通过 `PlaybackContext.session` 发布弱引用，关闭时撤销 | [PlayPlugin.cpp](../plugins/PlayPlugin/PlayPlugin.cpp) · [PlayPluginSession.cpp](../plugins/PlayPlugin/src/playback/PlayPluginSession.cpp) |
| 页面 | 页面激活、组件就绪、窗口与会话有效后才绑定输出。离开时禁用输入并解绑自己的输出。重建时只读列表，避免重新打开当前项 | [PlayerView.qml](../plugins/PlayPlugin/qml/PlayerView.qml) |
| 管线 | 普通换页复用管线、适配器和 SDK 会话。只保留最新一帧和一次待处理的 GUI 唤醒。用绑定编号和内容编号过滤旧窗口的纹理故障 | [PlaybackPipeline.cpp](../plugins/PlayPlugin/src/playback/PlaybackPipeline.cpp) · [QtRhiVideoPresenter.cpp](../plugins/PlayPlugin/src/playback/QtRhiVideoPresenter.cpp) |

**恢复规则**

- 保留媒体、进度、已确认倍率、音量、静音、播放列表、当前项和抽屉开关。拖动中间值和文件对话框随页面释放。
- 只有正在播放时离开才记录一次续播意图。新输出成功绑定后，仍为同一媒体且可恢复时才调用播放。纯音频无需等待视频首帧。
- 手动暂停后换页仍暂停，可恢复最新预览。换片、停止、致命错误、最终 EOF 和关闭均取消旧意图。导航本身不会重新打开媒体、停止 SDK 或发起 seek。
- 定位、切速的确认可在离页期间到达。连续快进从最近请求的目标累加。定位与切速互斥，切速被拒绝时回滚，时间线已失效时终止播放。

**关联修复**

- [适配器](../plugins/PlayPlugin/src/playback/SdkPlaybackAdapter.cpp)仅在打开请求受理后允许引擎进入 Playing，按会话、命令和时间线过滤过期回调。
- SDK 修复切速后立即暂停导致定位确认丢失、音频恢复或刷新失败漏报、渲染降级覆盖更新命令等问题。插件 ABI 和 SDK 公共接口保持不变。
- [解封装器](../sdk/media_core/src/Demuxer.cpp)对可定位的本地 MOV/MP4 音视频文件按解码时间戳交错读取，避免视频队列先满导致音频时钟停滞。预读上限为 128 个压缩包和 8 MiB，当前输入包另计。单轨、网络输入及其他容器沿用原路径。

定位入口见[会话设计](superpowers/specs/2026-08-30-playplugin-persistent-session-design.md)、[用户可见行为](../README.md#播放器返回与恢复)和[播放执行流程](../plugins/PlayPlugin/PlayPluginExecutionFlow.md)。测试命令见第 9 节。

### 2.5 工作区与构建配置

`05d5d78` 清空 [.vscode/settings.json](../.vscode/settings.json) 中的 `cmake.buildArgs`，避免继承用户级 `-D` 参数，并补充了 [CI 契约测试](../tests/ci_ctest_checks.py)。`2308f5e` 复用组件库的主题复制目标，避免并行写入同一资源。

`342c5b8` 同时收录了[会话设计](superpowers/specs/2026-08-30-playplugin-persistent-session-design.md)和[实施计划](superpowers/plans/2026-08-30-playplugin-persistent-session.md)。逐项回归命令及实机验收记录见实施计划，尚待完成的工作见本文第 8 节。

### 2.6 播放复审修复（`f0fb8ca`）

| 触发条件 | 修复后的行为 | 代码入口 |
|---|---|---|
| TS 进度先到片长，实际仍在播放 | 导航续播依据真实结束状态和明确的片尾定位请求。末帧回调不会把片尾进度往回拉。新定位、手动播放或换片可覆盖旧请求 | [PlayerEngine](../plugins/PlayPlugin/src/playback/PlayerEngine.cpp) |
| 播放中定位后立即暂停，音频先确认请求 | 继续取出目标视频帧，暂存裁剪后的音频，恢复播放时先按原顺序交付。新定位或关闭媒体会清空暂存 | [DecodeWorker](../sdk/media_core/src/DecodeWorker.cpp) · [SeekPrerollGate](../sdk/media_core/src/SeekPrerollGate.h) |
| 推帧返回 `Cancelled` 或 `Closed` | 普通解码、暂停预滚和 EOF 排空均停止本轮交付，避免继续发送尾帧和 EOF。队列关闭只报告一次错误 | [解码回归](../sdk/media_core/tests/tst_media_core_playback_worker.cpp) |
| 倍速处理失败时仍有预览帧等待显示 | 撤销预览并暂停。旧时间线的呈现失败回调不能触发新定位的 CPU 降级 | [RuntimePlayer](../sdk/media_playback_runtime/src/RuntimePlayer.cpp) |
| 片尾音频过短，变速滤镜接受输入但没有输出样本 | 首个音频间隙只处理一次，定位目标继续作为当前时间线的时钟下限。暂停时回退到 CPU 呈现也保留有效位置 | [SeekClockAnchor](../sdk/media_playback_runtime/src/SeekClockAnchor.h) · [时钟回归](../sdk/media_playback_runtime/tests/tst_seek_clock_anchor.cpp) |

**音轨先结束时的处理。** 音频已排空，或解码线程因视频队列已满而阻塞、音频无积压且时钟等待后仍未前进时，运行时用视频时钟调度余帧。重新写入音频后清除临时时钟。队列重置时，即使新队列已经填满，旧时间线的写入者也会退出。见 [RuntimeFrameQueue](../sdk/media_playback_runtime/src/RuntimeFrameQueue.h) 和[队列回归](../sdk/media_playback_runtime/tests/tst_runtime_frame_queue.cpp)。

**暂停预览的内存边界。** 暂存的解码音频样本和帧对象合计约 8 MiB 时停止预滚。若视频极稀疏，此时仍未取到目标帧，定位请求会先完成，恢复播放后才继续取帧。此预算与第 2.4 节解封装器的压缩包预读预算分别计算。

## 3. 既有工程决策

### 3.1 视频帧对象池

`CpuVideoPicturePool` 管理 CPU 像素存储，最后一个引用释放后回池。`VideoFrameProcessor` 复用格式转换缓冲，SDK 和 Qt presenter 共享底层存储。容量、关闭、格式变更和延迟释放均有测试。

[设计](design/video-picture-pool-design.md) · [任务 A–E](tasks/video-picture-pool-tasks.md) · [分配与生命周期验证](performance/video-picture-pool-validation.md) · [基准结果](performance/video-picture-pool-benchmark-results.md)

### 3.2 Decoder Direct Rendering F1/F2

F1 的 `get_buffer2` 原型结论为 **NO-GO**。主场景无显著收益，ProRes 4K120 极限场景约 1.04%，低于 3% 门槛。

F2 按产品决策将 `DecoderBufferPool` 用于软件解码，硬解或不兼容条件下回退 FFmpeg 默认分配器。关闭 codec 时保持 pool 和 callback 存活，等待 worker 退出后清理。已有 H.264、HEVC 4K60、ProRes 422 10-bit 4K120 验证记录。

[F1 设计](design/video-decoder-direct-rendering-f1.md) · [F2 设计](design/video-decoder-direct-rendering-f2.md) · [F2 任务](tasks/video-decoder-direct-rendering-f2-tasks.md) · [F2 验证](performance/video-decoder-direct-rendering-f2-validation.md)

### 3.3 倍速播放

SDK 支持 0.5 到 2.0 倍速，FFmpeg 音频处理器负责保调。主时钟、音视频调度、定位间隙和 EOF 使用媒体时间。动态切速按时间线变化处理，QML 显示等待状态，切速被拒绝时回滚。真实媒体基准覆盖音视频、纯音频、纯视频和动态切速。

[设计](design/playback-rate.md) · [任务 R1–R6](tasks/playback-rate-tasks.md) · [基准结果](performance/playback-rate-benchmark-results.md)

### 3.4 构建和版本

- [CMake Presets](../CMakePresets.json) 使用 Ninja，Qt 6.8.3 来自官方 kit。vcpkg 固定至 `ea1a7396b05637a53bf23c078647ecc0edee4b80`，依赖版本见 [vcpkg.json](../vcpkg.json)。
- [CMakeLists.txt](../CMakeLists.txt) 通过 FetchContent 将 QtQuickComponents 固定至 `e91f737666f9cfc8472a40de01f660a0bd8019fb`。
- 配置和构建生成 `build-info.json` 和 `BuildInfoData.h`。命令行、关于窗口和发布包使用同一构建身份。
- `package.sh` 默认构建 Release，拒绝使用 Debug cache 打包。

[构建指南](../BUILD.md) · [构建身份](superpowers/specs/2026-08-09-build-identity-design.md) · [三平台工作流](superpowers/specs/2026-08-09-github-cross-platform-release-workflow-design.md) · [Release 打包](superpowers/specs/2026-08-09-package-release-preset-design.md)

## 4. 架构和代码入口

### 4.1 宿主与插件

| 模块 | 责任 | 首要入口 |
|---|---|---|
| `app/` | Qt/QML 主程序、导航、语言、主题、构建身份 | [main.cpp](../app/main.cpp) · [PluginPage.qml](../app/qml/PluginPage.qml) |
| `core/` | 插件发现、元数据验证、加载管理 | [PluginManager.cpp](../core/PluginManager.cpp) |
| `plugin/` | 通用插件 ABI 接口 | [IAppPlugin.h](../plugin/IAppPlugin.h) |
| `logger/` | spdlog 封装和 QML 日志桥 | [Logger.cpp](../logger/Logger.cpp) |
| `plugins/DummyPlugin/` | 最小插件示例 | [CMakeLists.txt](../plugins/DummyPlugin/CMakeLists.txt) |
| `plugins/PlayPlugin/` | 会话、播放界面和 Qt/SDK 适配 | [PlayPluginSession](../plugins/PlayPlugin/src/playback/PlayPluginSession.cpp) · [PlayerEngine](../plugins/PlayPlugin/src/playback/PlayerEngine.cpp) |

### 4.2 Media SDK

| 模块 | 责任 | 关键类型 |
|---|---|---|
| `sdk/media_core/` | FFmpeg demux/decode、seek gate、视频帧池、decoder buffer pool | `Player`, `DecodeWorker`, `VideoFrameProcessor` |
| `sdk/media_playback_runtime/` | 帧队列、主时钟、A/V 调度、音视频输出协调 | `RuntimePlayer`, `MasterClock`, `AvSyncScheduler` |
| `sdk/media_playback_session/` | core/runtime 编排、时间线和事件路由 | `PlaybackSession`, `SessionEventRouter` |
| `sdk/media_audio_ffmpeg/` | FFmpeg 保调音频变速 | `FfmpegAudioTempoProcessor` |
| `sdk/media_platform_audio_macos/` | macOS CoreAudio/AudioUnit 输出 | `CoreAudioAudioOutput` |
| `plugins/PlayPlugin/src/playback/QtAudioOutput.cpp` | Windows、Linux 默认音频输出，Qt 依赖留在插件层 | `QtAudioOutput` |

### 4.3 播放调用链

```text
PlayerView → PlaybackContext.session → PlayPluginSession
  → PlayerEngine → PlaybackPipeline → SdkPlaybackAdapter
    → SDK PlaybackSession
      ├─ media_core Player → demux / decode / seek
      └─ RuntimePlayer → clock / queue / A/V scheduling
          ├─ CoreAudioAudioOutput (macOS) / QtAudioOutput (Windows, Linux)
          └─ QtRhiVideoPresenter → FFmpegSurface → Qt 场景图
```

- `PlayerEngine` 的 QML 可见状态只在其 QObject 所属线程修改。工作线程不读取页面对象或窗口。
- 会话、定位和时间线各自有身份校验。以请求身份和请求目标匹配完成事件，不通过实际落点猜测新旧请求，也不直接比较不同层的代号。
- 跨队列的帧共享引用可在池关闭后存活。先停 FFmpeg 工作线程，再解绑回调并释放池状态。

## 5. 构建、运行和测试

### 5.1 首次准备环境

需要 CMake 3.24+、Ninja、Python 3、Qt 6.8.3（含 `qtmultimedia` 和 `qtshadertools`）以及第 3.4 节指定的 vcpkg。先检查现有依赖，首次准备可用第二条命令。

```bash
python3 tools/setup_build_environment.py --check-only
```

```bash
python3 tools/setup_build_environment.py --configure debug
```

### 5.2 Debug 开发循环

```bash
cmake --preset debug
cmake --build --preset debug --parallel
ctest --preset debug
```

在 macOS 上启动应用或查看构建身份。

```bash
./build/app/PluginBasedApp.app/Contents/MacOS/PluginBasedApp
./build/app/PluginBasedApp.app/Contents/MacOS/PluginBasedApp --version
./build/app/PluginBasedApp.app/Contents/MacOS/PluginBasedApp --build-info
```

### 5.3 Release 和打包

`./package.sh` 默认会清理并重建 Release 目录。需要先运行完整测试时，使用下列分步流程。正式标签构建还需按第 8 节启用身份校验。

```bash
cmake --preset release --fresh
cmake --build --preset release --parallel
ctest --preset release
./package.sh --skip-build

# macOS 上独立复核 staging 应用
python3 tools/verify.py --stage-dir build-release/_package_macos/PluginBasedApp.app
```

打包器在归档前自动运行 [tools/verify.py](../tools/verify.py)。配置见 [tools/package.json](../tools/package.json)。

### 5.4 跨页会话提交前的本地验收记录

以下为 `2308f5e` 代码提交前在 macOS arm64、Qt 6.8.3 上的验证记录。片尾和音频的后续验收见第 5.5 节。

| 检查 | 结果与范围 |
|---|---|
| Debug / Release | 两种配置各 63/63 项 CTest 通过。原基线为 58 项，新增宿主页面、动态插件导航、会话、播放管线和呈现器测试 |
| 重复回归 | 第 9 节列出的 12 项 Debug 测试各连续通过 20 轮 |
| 页面生命周期 | [导航测试](../tests/tst_playplugin_navigation.cpp)加载真实插件，确认旧页面销毁后引擎和列表仍为同一对象。[会话测试](../tests/tst_playplugin_session.cpp)通过模拟 SDK 检查暂停和续播次数，确认导航不重复打开或定位 |
| 应用检查 | 启动 Debug 和打包后的应用，核对插件加载、音量 0.35、列表展开状态及返回后恢复，正常退出 |
| 本地打包 | `./package.sh --skip-build` 成功，`tools/verify.py` 复核 169 个二进制文件。签名及 DMG 完整性校验通过，使用本地 ad hoc 签名，未公证、未发布 |

**真实媒体测试共完成 320 次页面往返。** 本地测试驱动通过实际插件加载媒体，驱动和样本未随仓库提交。下表的往返次数不计入 CTest。

| 样本 | 渲染路径 | 往返次数 |
|---|---|---:|
| `tearsofsteel-1080p24-h264.mp4` | Metal 原生和 OpenGL 下的 CPU 帧 | 各 20 |
| `tearsofsteel-4k24-hevc.mp4` | Metal 原生 | 20 + 100 |
| `bbb-4k60-hevc-main10.mp4` | Metal 原生 | 20 + 100 |
| `playback-rate-440hz.wav` | 纯音频 | 20 |
| `playback-rate-video-only.mp4` | 纯视频 | 20 |

- 音视频样本覆盖 1.5 倍速切换后立即离页、暂停定位、重进时的预览图像哈希和连续两次 `seekBy(3000)`。1080p 样本的位置由 20027 ms 前进到 26027 ms。
- 距结束 900 ms 处使用绝对定位，随后观察重进和自然结束。此项未覆盖临近片尾点击快进按钮，位置读数也无法证明目标帧内容精确。
- 所有实机往返均保持播放器静音，检查了时钟、画面和状态。音频设备异常及纹理故障由受控测试覆盖，未在真实设备上强制制造故障。

**本地归档仅供核对。** `dist/PluginBased-1.0.0-macOS.dmg` 的构建身份为 `1.0.0+g17389d3b.dirty`，来自提交前工作区，不能作为 `2308f5e` 或后续提交的正式发布包。该文件的 SHA-256 为 `f1c3682d6daaa9fce70139d694a6b0f34cc3893ddf74a58b4ccae0b0d585cba5`。

若 macOS ARM64 上 Qt 测试提示 `Incompatible processor ... neon`，先检查执行环境是否限制了 `sysctl`。此前同一二进制在允许查询处理器能力的本机终端通过。

### 5.5 2026-12-12 快进、末帧与音频恢复验收（`6a388b0`）

**快进落点。** 本地 Qt 驱动载入实际插件，用鼠标事件点击快进按钮、拖动进度条，从窗口画面读取二进制帧号。样本为 20 秒、25 fps 的 H.264 视频，共 500 帧，从 0 编号。普通定位取时间戳不早于目标的第一帧，片尾取第 499 帧。驱动和生成的样本位于本机临时目录，未纳入仓库。

| Metal 音视频样本 | 请求位置 | 期望帧与实测帧 |
|---|---:|---:|
| 正常播放中快进 | 3437 ms | 86 |
| 暂停拖动 | 5434 ms | 136 |
| 暂停快进 | 8434 ms | 211 |
| 连点两次并重进 | 14434 ms | 361 |
| 1.5 倍速快进 | 17722 ms | 444 |
| 剩余不足 3 秒快进 | 20000 ms | 499 |

Metal 音视频、OpenGL CPU 帧音视频和 Metal 纯视频各跑 5 组，共 15 组通过，30 次帧号核对全部一致。每种路径包含一组常规操作和四组片尾快进，分别覆盖播放中、已暂停、点击后立即离页和模拟旧 EOF 排队。最后一组先定位到距结束 500 ms 处，再阻塞 GUI 线程 950 ms，恢复事件处理前点击快进。到片尾后位置不超过时长，按钮禁用，重进保持暂停。播放中正常排空只通知一次结束，暂停预览不会额外发出结束事件。

- [解码工作线程](../sdk/media_core/src/DecodeWorker.cpp)在暂停定位到已知片长时保留末帧。AAC 填充样本先确认定位时仍交付视频末帧。普通暂停定位仍过滤目标前帧。见[真实 MOV 回归](../sdk/media_core/tests/tst_media_core_playback_worker.cpp)。
- [运行时](../sdk/media_playback_runtime/src/RuntimePlayer.cpp)允许播放中定位后立即暂停时预览一次，等待呈现器的后续帧保持挂起。纯视频预览建立暂停时钟，恢复后可立即切速。见[时序回归](../sdk/media_playback_runtime/tests/tst_runtime_player_mock.cpp)。
- [适配器](../plugins/PlayPlugin/src/playback/SdkPlaybackAdapter.cpp)在旧 EOF 排队期间按当前播放意图发起定位。[引擎](../plugins/PlayPlugin/src/playback/PlayerEngine.cpp)限制时钟读数，并在已到片尾时阻止导航续播。见[会话回归](../tests/tst_playplugin_session.cpp)。

**音频恢复。** 播放器音量 0.35，取消播放器静音，保持系统音量设置。分别播放带 AAC 的 MP4 和 PCM WAV，听辨系统输出回录并按 25 ms 窗口检查振幅。两者在主页均有约 0.8 秒静音，重进只恢复一次。离开前的 440、554、659 Hz 和恢复后的 880、740、587 Hz 顺序正确，未听到重叠或重复音轨。手动暂停、停止及自然结束后重进均保持无声。回录不覆盖扬声器的物理输出。

**构建与回归。** macOS arm64、Qt 6.8.3 下 Debug 和 Release 各 63/63 通过。`playplugin_session`、`playplugin_playback`、`playplugin_sdk_playback_adapter`、`media_sdk_core_playback_worker`、`media_sdk_playback_runtime_player_mock` 各连续通过 20 轮 Debug 测试。旧日志中的呈现计数断言已在 `2308f5e` 改为等待诊断更新。本轮手动启动 Debug 宿主，确认加载两个插件、可进入播放器并正常退出。

**验收包。** `dist/PluginBased-Local-1.0.0-macOS.dmg` 在 `6a388b0` 和 `467f5b4` 提交前生成，包内构建身份仍为 `1.0.0+gd248275d.dirty`，仅供本地验收。通过 `package.sh --skip-build --config` 指定临时配置，仅将归档名和卷标中的名称改为 `PluginBased-Local`，保留第 5.4 节的原归档。独立复核了 169 个二进制文件、本地 ad hoc 签名及 DMG 完整性。SHA-256 为 `b15057aef217f38344c94dc68cdd70b229e1e2905e4b7c822a3ad521b2661342`。未公证、未发布。

### 5.6 2026-12-12 复审后的回归验收（`f0fb8ca`）

**实际插件。** 在 macOS arm64、Qt 6.8.3 上，Metal 音视频、OpenGL CPU 帧音视频和 Metal 纯视频各跑 7 组，另跑 1 组 Metal TS 导航。共 22 组通过，48 次帧号检查全部一致。沿用第 5.5 节的 25 fps 帧号样本，本轮插件测试静音，未重复系统回录。

| 复测操作 | 观察结果 |
|---|---|
| 播放中分别定位到 5010、8510、11510、13010、15010 ms，发出定位请求后立即暂停 | 三种路径均显示第 126、213、288、326、376 帧，保持暂停 |
| 切到 1.5 倍速，在剩余不足 3 秒时点击快进 | 三种路径均停在 20000 ms、第 499 帧，快进禁用，EOF 恰好一次 |
| 播放起始时间戳非零的 TS，进度到顶但仍有画面时离页再返回 | 离页前第 74 帧，返回后第 89 帧。两次位置均为 4080/4080 ms，均在播放且未收到 EOF。此样本要核对帧号和状态，进度条仍可能提前到顶 |

**独立压力测试。** 使用真实 FFmpeg 解码和变速、CoreAudio 环形缓冲区，模拟设备读出和画面呈现。96 组队列压力、432 组片尾定位和 44 组立即暂停再恢复共 572 组通过，均检查末帧时间戳及单次 EOF。压力样本覆盖 0.5、1、1.5、2 倍速，视频队列容量 1、8、16 帧，以及音频仅 320 ms、视频长 1.6 秒的情况。部分 H.264 样本回退到软件解码。独立驱动及媒体留在临时目录，未纳入仓库或 CTest。

**构建与检测。** Debug 和 Release 各做了两轮全量回归，每轮 63/63 项 CTest 通过。第 9 节最后一组 5 项 Debug 测试各连续通过 20 轮。手动启动 Debug 宿主，确认两个插件成功加载，应用正常退出。解码工作线程、运行时播放器模拟测试和帧队列测试通过 UBSan 检查。ASan 超时和 TSan 初始化崩溃在最小程序上也能复现，未取得这两项检测结果。设备故障由模拟测试覆盖。

**本地验收包。** `dist/PluginBased-Playback-1.0.0-macOS.dmg` 由 `f0fb8ca` 提交前的工作区生成，包内身份为 `1.0.0+g23d9b922.dirty`。通过临时打包配置单独命名，保留前两份归档。已通过 169 个二进制文件的依赖检查、本地 ad hoc 签名及 DMG 完整性校验，未公证、未发布。SHA-256 为 `532b68167f841af16388d134ed6df37ba826a03b468b2da4e2152ac242d964db`。

### 5.7 2026-12-12 跨平台播放、打包与复审

**构建和部署。** 为静态 SDK 开启位置无关代码，限制 Apple 专用源文件与框架的使用范围，补上 MSVC UTF-8、DLL 符号和测试运行路径配置。基准测试按平台采集进程资源。Windows 打包查找 `windeployqt.exe`、主程序和发布版运行库，Linux 和 Windows 均补充 Qt 多媒体插件的部署检查。Linux CI 配置 PulseAudio 虚拟输出，要求设备用例实际执行。

**播放。** [PlaybackPipeline](../plugins/PlayPlugin/src/playback/PlaybackPipeline.cpp) 在 Windows 和 Linux 默认使用 [QtAudioOutput](../plugins/PlayPlugin/src/playback/QtAudioOutput.cpp)。独立线程管理 `QAudioSink`，暂停保留队列，定位丢弃旧时间线并重建设备。运行时对纯视频跳过音频初始化和排空，对写入或排空时的设备故障报告错误。Windows 路径通过原生宽字符传给文件系统，再以 UTF-8 交给 FFmpeg。

**三轮审查与修复。** 首轮用测试复现了纯视频在 EOF 后时钟继续推进、定位与渲染回退并发时音频代次落后等问题。第二轮补测设备尚未完成暂停或清空时发起定位，并检查旧构建和旧测试结果是否混入新产物。第三轮复核后未发现阻碍本地提交的问题。

| 范围 | 修复及回归依据 |
|---|---|
| 播放时序 | EOF 冻结纯视频时钟并停止后续进度通知。定位可立即替换旧时间线，返回前会等回退和定位各自完成设备操作。[运行时测试](../sdk/media_playback_runtime/tests/tst_runtime_player_mock.cpp) 分别阻塞暂停与清空，校验定位返回时的设备代次和后续帧入队。 |
| 音频设备 | 定位重建时重新选择默认输出。Windows 将 Float32 交给 Qt 启动时转换，设备空闲但无可写空间时继续检查排空。新增首次在工作线程查询设备、44.1 kHz 和单声道回归。 |
| 构建与工具 | [MSVC 配置](../cmake/QtQuickComponentsMsvc.cmake) 只在构建副本内给时间线模型与主题单例补齐 DLL 导出和导入。媒体测试在释放文件句柄后清理样本。新增 [基准工具实测](../tests/video_benchmark_native_checks.py)，覆盖中文与空格路径。Linux 读取实际 RSS，采样失败和上一轮多余结果不能使本轮报告误判通过。 |
| 打包与 CI | 缺 Qt 平台或多媒体插件、依赖工具失败、未解析的 Linux 依赖及放错目录的 Windows DLL 都会阻止验证通过。多配置 Windows 构建优先收集 Release 文件。仅推送版本标签可发布，手动运行只验证和打包。 |

**本机验证。** macOS arm64、Qt 6.8.3 上 Debug 和 Release 各通过 66/66 项 CTest。设置 `PLUGINBASED_REQUIRE_AUDIO_DEVICE=1`，第 9 节第一组五项测试各连续通过五轮。工作流通过 `actionlint` 和 CI 契约检查。手动启动 Debug 宿主，确认两个插件加载、播放页打开和正常退出。Qt 输出模拟测试覆盖部分写入、过期请求、暂停、关闭与设备断开。集成测试使用真实 SDK、默认音频设备和测试画面接收器，覆盖中文路径、纯视频、44.1/48 kHz 静音 WAV、单声道 MOV、5 ms 短音频、跨页恢复、1.5 倍速定位、单次 EOF 和播放中关闭。测试素材静音，实际音质和目标平台画面同步仍需实机验收。

**复审验收包。** `dist/PluginBased-Reviewed-1.0.0-macOS.dmg` 使用临时配置单独命名，保留之前四份归档。由本次提交前的工作区生成，身份为 `1.0.0+g416d74a0.dirty`。打包器从独立打包目录直接制作镜像，保留框架符号链接和插件签名属性。通过 169 个二进制文件的依赖检查和镜像校验，只读挂载后验证了 ad hoc 签名、框架链接、`build-info.json` 和程序的 `--build-info`。未公证、未发布。SHA-256 为 `ac782e058b9cd210932c6f5e409b6b4c5f178527a3d77c3bb490fd73531fec96`。

### 5.8 2026-12-12 本地 v1.1.0 验收准备

在 macOS arm64、Qt 6.8.3 上，提交前的 Debug 全量 CTest 通过 66/66 项。设置 `PLUGINBASED_REQUIRE_AUDIO_DEVICE=1`，第 9 节第一组五项测试各通过五轮。每轮 Qt 集成测试均报告 7 项通过、0 项跳过（含初始化和清理）。手动打开 1.1.0 宿主，确认两个插件加载、播放器页面打开、退出码为 0。

本地模拟覆盖 Windows 无 `python3` 别名时的 Qt 准备、Linux 系统 Qt 混入和三平台插件后缀错误。环境工具的 `--check-only` 不再安装依赖。Linux 从构建 kit 收集 Qt 6 库，验证时移除外部 `LD_LIBRARY_PATH`。强制音频测试时，设备在初始化后消失也会使对应测试失败。

本次使用独立目录 `build-v1.1.0/`，保留原来的 `build-release/`。复核本地包时使用 `python3 tools/verify.py --stage-dir build-v1.1.0/_package_macos/PluginBasedApp.app --expected-version 1.1.0`。检查镜像中的 `build-info.json`、程序的 `--build-info` 与 `git rev-parse 'v1.1.0^{commit}'` 一致。旧的 1.0.0 归档不参与本轮验证。

## 6. CI 与发布行为

[GitHub Actions 工作流](../.github/workflows/ci.yml)覆盖 macOS 15、Ubuntu 22.04、Windows Server 2022。**仅推送 `feature` 分支不会触发 push 工作流。** 如需验证该分支，可以创建或更新 PR，或在 Actions 中手动选择该分支运行。

| 触发条件 | 执行内容 |
|---|---|
| `pull_request` | Debug 构建和 CTest |
| 推送到 `main` 或手动 `workflow_dispatch` | Release 构建、CTest、打包和 SHA-256 校验文件。手动指定版本标签也不会创建 Release |
| 推送 `v*` 标签 | 校验标签格式和产品版本，启用正式构建检查。三平台包通过后，由独立任务校验归档和摘要并创建 GitHub Release |

[远端运行 #51](https://github.com/Zacus/PluginBased/actions/runs/32038919628) 对应 `5d28d39`，因任务级 `env` 引用了不可用的 `runner.temp` 而未启动任何作业。`467f5b4` 将四个依赖路径变量移到首个步骤写入 `GITHUB_ENV`，并按 [GitHub 的镜像退役公告](https://github.com/actions/runner-images/issues/13518) 将 macOS 运行器改为 `macos-15`。`actionlint` 和 CI 契约测试已通过，远端尚未运行修复版。

[远端 v1.0.0](https://github.com/Zacus/PluginBased/releases/tag/v1.0.0) 已指向 `61a07c6`。发布新代码时应选用新的产品版本和匹配标签。

## 7. 已知限制与注意事项

- **Windows 和 Linux 尚未原生验收。** Windows 由 Qt 在启动设备时处理格式转换，Linux 优先使用 Float32，必要时转换为 Int16。带音轨的媒体需要兼容的默认输出设备。无设备时相应集成用例默认跳过，可按 [BUILD.md](../BUILD.md#播放与音频设备验证) 要求设备可用。纯视频用例始终执行。
- **正式构建检查包括未跟踪文件。** [构建身份脚本](../cmake/GenerateBuildInfo.cmake)读取 `git status --porcelain --untracked-files=normal`。未提交的变更和未被忽略的未跟踪文件都会使构建标记为 `dirty`。发布时使用干净检出。
- 解码器直接渲染 F1 的实测结论仍为 NO-GO。F2 按产品决策启用，未证实性能收益，详见第 3.2 节。
- 不直接修改或提交 `build/`、`build-release/`、`dist/`、`benchmark_media/`、`benchmark_artifacts/` 下的生成内容。

## 8. 后续工作

1. **在目标系统验收。** 分别在 Windows MSVC 2022 和 Ubuntu 上构建 Debug、Release，执行 CTest 并核对实际执行的音频用例。在干净环境解压 zip 或 tar.gz，使用带声音的媒体复核画面、声音、音量、静音、离页恢复、变速、定位和 EOF。再测试更换默认输出后定位、片尾拔出音频设备和无设备时播放纯视频。
2. **三平台 CI 暂缓。** 额度恢复并确认可以推送后，再刷新引用、复核分支差异，按第 6 节验证 Debug 和 Release。推送版本标签会触发发布。
3. **对外发布前复核。** 按 [BUILD.md](../BUILD.md#产品版本与构建身份) 在各平台从干净的版本标签构建，检查测试、归档、依赖、摘要和包内构建身份。若后续修复改变源码，需重新确认发布提交和版本。

## 9. 常用定位命令

在仓库根目录检查本地状态。需要最新远端引用时先执行 `git fetch --all --prune`。以下计数左侧为 `feature` 独有，右侧为对比分支独有。

```bash
git status --short --branch
git rev-list --left-right --count feature...origin/develop
git rev-list --left-right --count feature...origin/feature
git log --oneline origin/feature..feature
git log --oneline feature..origin/develop
```

完成第 5.2 节的 Debug 构建后，可运行以下聚焦测试。复现时序问题时可将重复次数调到 20 轮。

```bash
# 第 5.7 节的 Qt 播放、解码、运行时和基准测试共 5 项，要求默认音频设备可用
PLUGINBASED_REQUIRE_AUDIO_DEVICE=1 ctest --test-dir build --output-on-failure --no-tests=error \
  --repeat until-fail:5 --parallel 3 \
  -R '^(playplugin_qt_audio_(output|integration)|media_sdk_(playback_runtime_player_mock|core_playback_worker)|video_benchmark_native_checks)$'

# 页面、播放管线及 SDK 共 12 项
ctest --test-dir build --output-on-failure --no-tests=error \
  -R '^(plugin_page_lifecycle|playplugin_(navigation|session|playback|presenter|sdk_playback_adapter)|media_sdk_(core_(playback_worker|ffmpeg_integration)|playback_(runtime_player_mock|session_(event_router|contract|fallback))))$'

# 快进、定位和适配器共 4 项
ctest --test-dir build --output-on-failure --no-tests=error \
  -R '^playplugin_(regression_checks|playback_seek|pending_seek_requests|sdk_playback_adapter)$'

# 复跑第 5.5 节的 5 项时序回归，每项连续 20 轮
ctest --test-dir build --output-on-failure --no-tests=error --repeat until-fail:20 \
  -R '^(playplugin_(session|playback|sdk_playback_adapter)|media_sdk_(core_playback_worker|playback_runtime_player_mock))$'

# 复跑第 5.6 节的会话、解码、播放时序、帧队列和定位时钟测试
ctest --test-dir build --output-on-failure --no-tests=error --repeat until-fail:20 --parallel 3 \
  -R '^(playplugin_session|media_sdk_core_playback_worker|media_sdk_playback_runtime_player_mock|media_sdk_playback_runtime_frame_queue|media_sdk_playback_runtime_seek_clock_anchor)$'
```

遇到离页或重进问题，先检查 `PluginPage` 的激活通知、`PlayPluginSession` 的续播意图及输出绑定。若媒体状态异常，再沿第 4.3 节的调用链核对会话、命令和时间线编号。画面异常时同时核对 presenter 的绑定编号与内容编号。
