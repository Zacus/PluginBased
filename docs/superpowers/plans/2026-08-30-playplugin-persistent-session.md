# PlayPlugin 进程内播放会话 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 返回主页时暂停播放，保留当前进程内的媒体、位置、倍率、音量、静音、播放列表、当前项和抽屉。新页面激活并绑定输出后仅恢复原本播放中的会话。

**Architecture:** PlayPlugin 独占 PlayPluginSession，PlaybackContext 只发布一个可空引用。宿主通过可选 QML 函数传递活动状态。稳定的 QtRhiVideoPresenter 仅在主线程使用当前输出对象，合并更新并保留一帧。

**Tech Stack:** Qt 6.8.3、CMake 3.24+、Ninja、CTest、Qt Test、FFmpeg、Python 3。宿主 C++17，SDK 及其依赖方沿用现有 C++20 编译要求。

**Spec:** [PlayPlugin 进程内播放会话设计](../specs/2026-08-30-playplugin-persistent-session-design.md)

修订于 2026-12-12 · 改造前代码基线 `05d5d78` · 实现提交 `2308f5e` · 任务 1–7 已完成，任务 8 的本地验收记录见文末，远端 CI 待验证。

## Global Constraints

- 不改 `plugin/IAppPlugin.h`、IID `com.pluginbased.IAppPlugin/1.0`、API 1、ABI 2、SDK 公共头及 `PlayPlugin 1.0` 现有可创建类型。保留独立引擎 `setSurface(nullptr)` 的解绑语义。
- 单进程、单会话。页面正常销毁，不缓存页面、不写磁盘、不做后台播放。普通导航的 SDK open、stop、seek 增量都为 0。
- Qt 对象和绑定操作在主线程。工作线程不读页面对象，不等待 GUI。锁内不调用 Qt 信号、输出、日志或 SDK 回调。主线程关闭时先停止生产者再销毁回调目标。
- 不手改 `build/`、`build-release/`、`dist/` 或基准产物。设计与实施计划一起提交，`docs/HANDOFF.md` 单独更新。分支同步、推送和发布与本计划解耦。
- 以行为失败为依据。新增接口可先提供可编译的拒绝实现，缺少构建文件、导入失败和环境异常均不算行为失败。已有行为通过就保留测试，不人为制造失败。
- 每项完成后运行 `git diff --check` 并审查差异。需要提交时仅暂存该项明确涉及的文件，先检查 `git diff --cached --check` 与 `git diff --cached --stat`。下列标题对应独立审查单位。

## Review Focus

| 容易遗漏的操作 | 可检查的结果 | 任务 |
|---|---|---|
| 已排队的 EOF 后连续 seek 到相同位置，再离开 | 旧 EOF 不取消续播，旧完成事件不解除新请求 | 1、5 |
| 暂停拖动后立刻离开，GUI 暂时不处理事件 | 新预览仍可重放，队列不持有历史帧 | 2、5 |
| 旧页面的渲染失败通知晚到，或在降级期间返回主页 | 新页面不误降级，暂停期间无音频恢复 | 2、4 |
| 打开失败时同步重入打开另一项 | 只有新媒体可进入 Playing，旧调用不覆盖新状态 | 3 |
| 进场中立即返回、Loader 延迟完成、关闭期间重新发布 | 未激活不播放，旧页面无权解绑新页面，关闭幂等 | 5、6、7 |

## 文件和验证约定

下文 `P` 代表 `plugins/PlayPlugin`，`B` 代表 `plugins/PlayPlugin/src/playback`，`V` 代表 `plugins/PlayPlugin/src/video`。`.{h,cpp}` 表示同名头文件和实现文件。所有命令在仓库根执行。

| 任务 | 交付边界 | 自动化证据 |
|---|---|---|
| 1 | SDK 适配器隔离打开失败与 Qt 队列的迟到事件 | 现有适配器测试 |
| 2 | 工作线程隔离与渲染故障来源校验 | 新 `PlayPluginPresenterTest` |
| 3 | 管线复用与引擎状态提交 | 新 `PlayPluginPlaybackTest` |
| 4 | 验证 SDK 暂停、音频恢复失败和在途命令 | 现有 Runtime / Session 模拟测试 |
| 5 | 插件拥有会话，页面可安全借用 | 新 `PlayPluginSessionTest` 和 `PlayPluginNavigationTest` |
| 6 | 宿主通用活动通知 | 新 `PluginPageLifecycleTest` |
| 7 | 生产 QML 接入、实际页面销毁和重进 | 扩展 `PlayPluginNavigationTest` |
| 8 | 文档、真机、发行验证 | 构建和验收记录 |

各新测试在根 `CMakeLists.txt` 的 `BUILD_TESTING` 分支使用 `add_test` 和 `pluginbased_enable_test_assertions`，并设置 CTest 超时。动态插件测试另加 `if(TARGET PlayPlugin)`，兼容插件未列入 manifest 的构建。任务 1–7 在写好测试后和实现后各执行一次所列聚焦命令，先记录指定断言失败或基线已覆盖，再要求全部通过。第 7 项的重复压力测试只在单次通过后执行。新目标和 CMake 变更后先执行 `cmake --preset debug`。

任务 1、2、4、6 可以分别验证。任务 3 依赖 1、2，任务 5 依赖 3。接入生产页面前，任务 4、5、6 均须通过。根 CMake 文件和测试夹具按任务顺序集成，避免覆盖其他改动。

开始时记录 `git status --short --branch`、`git rev-parse --short HEAD`，执行 `cmake --build build --parallel` 与 `ctest --preset debug`。无构建目录先配置。评审时 macOS arm64 基线为 58/58。若 Qt 报 `Incompatible processor ... neon`，在允许处理器能力查询的环境复核同一二进制，单独记录环境问题。不要锁定后续测试总数。

---

### Task 1  让适配器报告打开结果并拒绝已排队的过期事件

**Files** · 修改 `B/SdkPlaybackAdapter.{h,cpp}`、`tests/tst_playplugin_sdk_playback_adapter.cpp`。新增 `tests/fakes/playplugin/FakePlaybackSession.h`，从现有 FakeSession 提取可复用部分。

**Interfaces** · 保留 `void openFile(const QUrl&)` 的线程转发行为。新增所属线程专用 `bool tryOpenFile(const QUrl&)`、`bool hasOpenSession() const`。测试仍使用 `SdkPlaybackSessionFactory`，计数记录归测试持有，不能在 stop 后读取已销毁的 FakeSession。

- [x] **1.1** 在现有 main 中实际调用新增用例。`openFailureNeverPlays` 分别注入空工厂结果与 open 失败，断言 `!accepted && errors.count() == 1 && calls.play == 0`。成功时 `accepted && calls.open == 1 && calls.play == 1`。
- [x] **1.2** `queuedEofBeforeSeekIsStale` 先投递 EOF 但不处理事件，执行 seek 再处理，三个结束信号计数均为 0。`sameTargetQueuedCompletion` 先 seek(5000, 1)，入队第一次成功，再 seek(5000, 2)，处理旧事件仍无完成信号。投递第二次 `requestedPosition=5000ms, position=5010ms`，只收到 generation 2 一次。另测一条 EOF 的首个信号里重开媒体，新媒体不能收到余下两个结束信号。
- [x] **1.3** 运行下列命令，核对失败来自打开受理或旧事件。保留现有 stop 时旧事件、倍率回滚、音量和硬解配置测试。
- [x] **1.4** 将同步打开部分移入 `tryOpenFile`，工厂或 open 失败发一次错误后立即返回 false，不在发信号后操作可能已换掉的会话。成功先保存 session 和事件桥，再 play。跨线程 `openFile` 继续排队，GUI 管线只调用同步入口。
- [x] **1.5** 保留不可变的打开序号。在同一互斥策略下为 seek、切速分配递增命令序号，提交 SDK 前更新。`postSessionEvent` 入队时快照序号及已匹配的 Qt 请求身份，匹配 `requestedPosition`，不能在消费时用实际落点倒查后来请求。位置、EOF、seek 与切速确认在消费时校验两层身份，EOF 每个信号之间复查。错误、媒体信息、诊断仍按会话契约处理。无锁调用 SDK、发信号。保留 `SessionEventRouter` 的 requestId 校验，不把 Qt 序号当 SDK 编号。
- [x] **1.6** 复跑并审查 `[功能修改] 隔离播放打开结果与过期队列事件`。

```bash
cmake --build build --target PlayPluginSdkPlaybackAdapterTest PlayPluginPendingSeekRequestsTest --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^playplugin_(sdk_playback_adapter|pending_seek_requests|qt_playback_adapter_checks)$'
```

### Task 2  绑定可销毁的视频输出，限制缓存和队列

**Files** · 修改 `B/QtRhiVideoPresenter.{h,cpp}`、`V/FFmpegSurface.{h,cpp}`、`tests/playplugin_qt_rhi_presenter_architecture_checks.py`、根 `CMakeLists.txt`。新增 `tests/fakes/playplugin/video/FFmpegSurface.h`、`tests/tst_playplugin_presenter.cpp`。

**Interfaces** · `QtRhiVideoPresenter` 继承 QObject 和 `IVideoPresenter`，保留可传初始 surface 的构造函数，允许空初值。增加 `bool attachSurface(FFmpegSurface*)`、`bool detachSurface(FFmpegSurface*)`、`FFmpegSurface* surface() const`、`void beginClose()` 和信号 `surfaceLost()`、`nativeFailure()`。绑定方法和查询仅 GUI 调用。`attachSurface` 对同一有效目标返回 true 且无副作用，空目标为 false。

- [x] **2.1** 添加 `PlayPluginPresenterTest` → `playplugin_presenter`，使用 `QTEST_GUILESS_MAIN`。编译真实 presenter、`B/SdkVideoFrameBridge.cpp` 和带 Q_OBJECT 的记录型假 surface。测试目标将 `tests/fakes/playplugin` 放在 `P/src` 前，并加入 `sdk/media_core/src`。链接 `Qt6::Core`、`Qt6::Test`、`media_sdk::core`、`media_sdk::playback_runtime`、`FFmpeg::all`，Apple 加 CoreVideo。只在该类独立测试目标中替换头文件，不能与真实 surface 或动态插件混用。
- [x] **2.2** 沿用 `tests/tst_playplugin_video_frame_bridge.cpp` 的共享 AVFrame 夹具。`latestFrameWins` 让 GUI 暂不处理事件，worker 连发 1000 帧并结束。断言前 999 份 storage 的 weak_ptr 均已过期，事件处理后只交付最后一帧一次，线程为 GUI。`pausedPreviewWhileDetached` 验证 A 收帧 1，解绑后帧 2 返回 Skipped，绑定 B 只收到 2，旧 A 的 detach 返回 false。
- [x] **2.3** `clearAndRebind` 覆盖排队帧 → clear → 销毁当前目标 → 再绑无旧帧，以及 clear → 新帧 → 处理队列后新帧仍在。`lateNativeFailure` 覆盖旧绑定、同一输出换片前的失败和有效失败，计数依次为 0、0、1。`closeInFlight` 用条件变量控制在途提交、目标销毁、重复解绑和关闭，先结束 worker 再析构 presenter。用超时防死锁，不用 sleep 决定顺序。
- [x] **2.4** 运行下列测试，先确认旧实现存在直接跨线程投递、漏掉预览或未拒绝迟到通知的行为。
- [x] **2.5** 按设计第 5 节实现单一缓存。`present` 在锁外转换，锁内复核 contentId 并替换帧，锁外释放旧引用。主线程排队只捕获有 QObject 接收者保护的无参 drain 调用。用 `wakePosted` 合并通知，`bindingId` 与单调更新版本共同去重。无目标可缓存有效帧，clear 仅使内容失效，detach 仅使绑定失效。`destroyed` 连接捕获绑定编号，不能依赖销毁时仍可读取 QPointer。
- [x] **2.6** 真实和假输出增加 `void submitFrame(const VideoFrameDataPtr&, quint64 bindingId, quint64 contentId)` 和 `nativeFrameFailed(quint64, quint64)`。渲染线程从同一帧快照取出编号，主线程验证后再上报。保留旧槽和无参信号，新的管线不用无参信号。有效目标缺少 native 能力时沿用 SDK 的 UnsupportedNativeHandle，重放不兼容缓存走一次带身份的失败通知。两个故障入口共享受锁保护的本次媒体降级标记。新增 `void beginMedia()`，只能在旧生产者停止后、新 open 前重置标记。已降级的 native 迟到帧返回 Skipped，不覆盖 CPU 帧。测试首次故障 → clear → 换绑 → 重复故障，整个序列只报告一次，下一媒体重新检查能力。
- [x] **2.7** 调整现有架构检查中禁止 Skipped 和硬编码 `onFrameReady` 的断言，保留无复制、无阻塞、无 SDK Qt 依赖及场景图隔离检查。复跑并审查 `[功能修改] 安全重绑视频输出并合并主线程帧投递`。

```bash
cmake --build build --target PlayPluginPresenterTest PlayPluginVideoFrameBridgeTest PlayPlugin --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^playplugin_(presenter|video_frame_bridge|qt_rhi_presenter_architecture_checks|surface_decoupling_checks)$'
```

### Task 3  复用 Pipeline 并保证引擎只报告真实受理的播放

**Files** · 修改 `B/PlaybackPipeline.{h,cpp}`、`B/PlayerEngine.{h,cpp}`、`B/SdkPlaybackAdapter.{h,cpp}`、`tests/playplugin_qt_rhi_presenter_architecture_checks.py`、`tests/playplugin_regression_checks.py`、根 `CMakeLists.txt`。新增 `tests/tst_playplugin_playback.cpp`。

**Interfaces** · 保留默认构造与 QML API。新增 C++ 构造 `PlaybackPipeline(SdkPlaybackSessionFactory, QObject*)`、`PlayerEngine(std::unique_ptr<PlaybackPipeline>, QObject*)`。Pipeline 和 Engine 均提供内部 `bool attachSurface(FFmpegSurface*)`、`bool detachSurface(FFmpegSurface*)`、`FFmpegSurface* surface() const`、`bool hasOpenSession() const`，转发 `surfaceLost()`。Pipeline 的 `bool openFile(const QUrl&)` 返回任务 1 的受理结果。Engine 提供 `bool canResumeAfterNavigation() const`、只读可通知的 `bool canChangeRate` 属性。

- [x] **3.1** 注册 `PlayPluginPlaybackTest` → `playplugin_playback`。沿用任务 2 的替身和桥接编译设置，增加 B 下的 PlayerEngine、PlaybackPipeline、PlaybackSeek、PlaybackCompletionTracker、SdkPlaybackAdapter 源文件及 `P/src/model/MediaInfo.h` 供 AUTOMOC。链接 `Qt6::Qml`、`PluginBasedPlugin`、`PluginBasedLogger`、`media_sdk::playback_session`、`media_sdk::audio_ffmpeg`，Apple 加 `media_sdk::platform_audio_macos`。注入工厂的路径在所有平台可用，只替换 SDK 会话，测试不打开音频设备，不改变生产平台判断。
- [x] **3.2** `bindingKeepsSession` 在首绑前设音量 0.35、静音 true、倍率 1.5，绑定 A、打开一次、解绑、绑定 B、迟到解绑 A。断言传入配置正确，`open == 1 && stop == 0 && seek == 0`，适配器和 presenter 未替换。检查 B 的真实故障只通知 SDK 一次，旧 A 或旧媒体故障为 0。独立引擎调用 `setSurface(nullptr)` 后 surface 为空。
- [x] **3.3** `openFailureAndReentry` 覆盖首次无目标、同步错误、错误回调打开 B、停止通知中打开 B。失败时 `Stopped && !currentMedia && !hasOpenSession()`，重入后媒体与通知仅属于 B。`fatalErrorClearsFrameAndTitle` 在已有媒体后投递故障，断言位置、时长均为 0、旧标题和重放帧消失。运行下列命令记录失败。
- [x] **3.4** Pipeline 持有唯一 presenter，创建时只连一次 `surfaceLost` 和 `nativeFailure`。将目标查询和 detach 委托给它，移除 Pipeline 的重复弱引用和旧无参故障连接。首次创建适配器时应用已保存音量、静音、倍率和能力。新媒体打开前调用任务 2 的 `beginMedia()`，按当前窗口能力刷新新媒体的 native 偏好。目标绑定只代表输出就绪。生产路径打开媒体时无可用后端或无目标，`openFile` 返回 false 并报告一次错误。正常换页不拆链，析构显式调用 `destroySdkRuntimeChain()`。
- [x] **3.5** 用内部操作序号区分打开、停止、致命错误与关闭。`open` 先分配序号，再通过私有清理函数停止上一媒体，不能用对外 stop 自己使新序号失效。跨越直接信号和 `openFile` 后均检查序号。只在该次受理成功且仍有效时提交 Playing。`canResumeAfterNavigation()` 要求 Paused、存在 SDK 会话且未达最终 EOF，不要求媒体信息已到。错误与停止清理按设计第 6 节，保留已有 seek 重入保护。
- [x] **3.6** `pendingCommandsSurviveRebind` 验证空闲无会话时可预设倍率、打开已受理到媒体信息到达前禁切速、seek 待确认时可连续快进但不切速、倍率待确认时不再发 seek、确认或回滚后恢复可用。`canChangeRate` 由当前媒体、`m_seekState.acceptsPositionUpdate()` 与倍率等待状态派生。仅导航不重置任何等待。真实 fallback 接管命令时，适配器在收到对应降级通知后取消被替代的旧请求，按 `ISdkPlaybackSession::playbackRate()` 同步有效倍率并通知 Engine 解除旧等待。新命令不能被旧降级通知取消，增加延迟回调测试。
- [x] **3.7** 更新架构检查中直接引用 `m_surface`、旧失败信号、`openFile` 名称和清理函数体的断言。保持停止前状态提交、错误重入、SDK 解耦及 seek 代际检查。复跑并审查 `[功能修改] 保持 SDK 会话并校验播放命令结果`。

```bash
cmake --build build --target PlayPluginPlaybackTest PlayPlugin PlayPluginSdkPlaybackAdapterTest PlayPluginPlaybackSeekTest PlayPluginPlaybackCompletionTest --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^playplugin_(playback|playback_seek|playback_completion|sdk_playback_adapter|regression_checks|qt_rhi_presenter_architecture_checks|qt_playback_adapter_checks|architecture_decoupling_checks)$'
```

### Task 4  验证 SDK 的暂停、降级和在途命令

**Files** · 测试 `sdk/media_playback_runtime/tests/tst_runtime_player_mock.cpp`、`sdk/media_playback_session/tests/tst_playback_session_contract.cpp`、`sdk/media_playback_session/tests/tst_playback_session_fallback.cpp`、`sdk/media_playback_session/tests/tst_playback_session_event_router.cpp`。只在对应断言失败时修改 `sdk/media_playback_runtime/src/RuntimePlayer.cpp`、`sdk/media_playback_session/src/PlaybackSession.cpp` 或 `sdk/media_playback_session/src/SessionEventRouter.h`。

**Interfaces** · 复用 `pause()`、`resume()`、`completeSeek(SessionId, Generation)` 和现有 `onRuntimeError(MediaError)`。不传入页面状态或 Qt 对象。该项可与任务 1–3 独立验证。

- [x] **4.1** 扩展 `failedResumeKeepsSeekGapClockPaused`，断言音频恢复失败后时钟仍暂停，收到一次当前错误。`pausedFallbackDoesNotStartAudio` 分别在降级前 pause、降级中 pause，再确认 fallback seek，断言音频 resume 次数相对暂停后增量为 0，允许一帧 CPU 预览。显式 resume 后增量为 1。保留原本播放中降级完成后自动恢复的测试。
- [x] **4.2** 在 Session 测试中用现有 factories 模拟 runtime 恢复时同步回报错误，断言旧 play 不继续启动 core。用条件变量让媒体信息或 seek 完成与暂停交错，断言两个端点最终均暂停。检查关闭能唤醒并回收工作线程。
- [x] **4.3** `supersededDuringCompleteSeek` 在路由器测试的 `completeSeek` 回调中启动第二个相同目标、不同 requestId 的 seek，再让旧回调返回。断言旧完成未转发，旧时间线不可用，新完成仅转发一次。运行下列命令记录实际结果。
- [x] **4.4** 需要修复时，Runtime 内区分用户期望播放与降级暂时暂停。降级开始记住原意图，期间 pause/resume 即使物理输出已暂停也更新意图。完成时复核当前代和意图，暂停分支只允许一次预览，不先 resume 再 pause。音频恢复失败在锁外上报当前代错误，停止或换代后不回写旧结果。
- [x] **4.5** Session 的 play 和异步同步点在外部调用后复核 runtime 身份与最新命令，错误后不继续 play，过期操作不得覆盖后到的 pause。禁止在 worker 上获取由 stop 持有并等待 join 的锁。
- [x] **4.6** 若 4.3 失败，在 `PendingSeekState` 保存路由器的 `m_acceptanceEpoch`，对接受时间线和 `completeSeek` 返回后转发两个阶段分别复核，回调期间不持锁。复跑并单独审查 `[功能修改] 保护暂停状态与被取代的播放请求`。已满足的场景仅提交测试。

```bash
cmake --build build --target MediaSdkPlaybackRuntimePlayerMockTest MediaSdkPlaybackSessionContractTest MediaSdkPlaybackSessionFallbackTest MediaSdkPlaybackSessionEventRouterTest --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^media_sdk_playback_(runtime_player_mock|session_contract|session_fallback|session_event_router|runtime_architecture_checks|session_architecture_checks)$'
```

### Task 5  插件持有唯一的播放会话

**Files** · 新增 `B/PlayPluginSession.{h,cpp}`、`tests/tst_playplugin_session.cpp`、`tests/tst_playplugin_navigation.cpp`。修改 `P/PlayPlugin.{h,cpp}`、`P/CMakeLists.txt`、`B/PlaybackContext.{h,cpp}`、`B/PlayerEngine.{h,cpp}`、`B/PlaybackPipeline.{h,cpp}`、`tests/tst_playplugin_playback.cpp`、根 `CMakeLists.txt`。

**Interfaces** · `PlayPluginSession` 作为只读可引用的 QML 类型，构造时接收 `std::unique_ptr<PlayerEngine>`。公开 `PlayerEngine* engine() const`、`PlaylistModel* playlist() const`、`bool playlistOpen() const` 和 `void setPlaylistOpen(bool)`。另提供只读的 `activeSurface` 供页面核对绑定。前两项为 CONSTANT，后一项为有通知的可写属性。QML 可调用 `bool activateSurface(FFmpegSurface*)`、`bool deactivateSurface(FFmpegSurface*)`。C++ 专用 `void beginClose()` 与 `void shutdown()`。Context 提供只读 `PlayPluginSession* session`、`bool install(PlayPluginSession*)` 和 `void clear(PlayPluginSession*)`。

- [x] **5.1** 复用任务 3 的编译设置，新建 `PlayPluginSessionTest` → `playplugin_session`。加入 Session、PlaybackContext、PlayPlugin 和 PlaylistModel。`playingRoundTrip` 在 A 激活后追加两个 URL、选择第二项，投递有效的 MediaInfo 并处理队列。切到 1.5 倍并确认，设静音和抽屉。执行两次失活、两次激活 B、旧 A 迟到失活。断言 SDK 总计 `open == 1, play == 2, pause == 1, stop == 0, seek == 0`。手动暂停的独立用例重进后总 play 仍为 1。
- [x] **5.2** `terminalEventsCancelResume` 对 stop、drain 后 EOF、错误、shutdown 分别验证重进 play 增量为 0。`lostSurfacePausesOnce` 直接销毁当前输出而不调用解绑，仍只暂停一次。`lateMediaAndPreview` 覆盖信息晚到、暂停 seek 时离开、未绑定时提交目标帧、重进只收到该帧。`staleEofAcrossNavigation` 在旧 EOF 已入队时触发同目标连续 seek 并离开，处理队列后重进，验证仍可续播且最新目标正确。`shutdownIsReentrant` 在测试持有的 Session 上执行 beginClose、Context 清空和 shutdown。在清空通知里重入 shutdown，验证先见空值，最后 SDK stop 恰好一次。
- [x] **5.3** 新增独立 `PlayPluginNavigationTest` → `playplugin_navigation`。使用 QGuiApplication、Qt6 Core/Gui/Qml/Quick/QuickControls2/Test、PluginBasedPlugin、PluginBasedLogger、QtQuickComponents。依赖 PlayPlugin 和 `PluginBased_copy_themes`，编译定义传入 `$<TARGET_FILE:PlayPlugin>`、`${CMAKE_BINARY_DIR}` 与 `${CMAKE_SOURCE_DIR}`，CTest 设置 `QT_QPA_PLATFORM=offscreen`。不链接 MODULE，不编译测试替身或第二份 PlayPlugin。
- [x] **5.4** `pluginOwnsSession` 用 QPluginLoader 载入真实插件，调用 initialize 两次再建 QQmlEngine。添加构建根导入路径，读取 `PlaybackContext.session`。通过两个先后创建的 QtObject 观察者核对 Session、Engine、Playlist 的 QPointer 仍有效且指向相同对象。验证 C++ 所有权、外部创建独立 Engine 不替换会话、关闭后观察者读到 null、再初始化产生可用新实例。此用例不写 currentIndex，不以假 URL 模拟打开成功。通过 QObject 属性和 QML 观察者访问插件对象，不直接链接插件私有 C++ 符号。整个测试进程保持同一个加载器和 QML 引擎，销毁所有观察者及引擎后才卸载。运行下列测试记录失败。
- [x] **5.5** Session 注册到 `qt_add_qml_module(PlayPlugin ... SOURCES)`，使用 `QML_ELEMENT` 和 `QML_UNCREATABLE`。为指针属性和 invokable 提供完整类型或 `Q_MOC_INCLUDE`。插件和测试各创建一个有唯一所有权的 Engine 注入 Session。移除 Engine 全局登记和插件静态 engine 查找。列表请求仅在当前目标有效时转发。
- [x] **5.6** 实现设计第 4 节的转换。失活按当前目标身份处理，意外销毁经 `surfaceLost` 进入同一处理路径。意图绑定媒体，先登记再 pause，先消费再 play。终止事件取消意图。信号重入后复核当前目标。引擎和管线加入 `void beginClose()`，阻止新命令并下传 presenter 的关闭标志。关闭不依赖普通 stop 的 Stopped 早退路径。
- [x] **5.7** 安装和关闭按设计第 7 节执行。增加不同实例安装冲突、清除旧实例、安装通知中关闭、重复 shutdown 和释放后再安装测试。复跑并审查 `[功能新增] 由 PlayPlugin 持有跨页面播放会话`。

```bash
cmake --build build --target PlayPluginPlaybackTest PlayPluginSessionTest PlayPluginNavigationTest PlayPluginPresenterTest --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^playplugin_(playback|session|navigation|presenter)$'
```

### Task 6  用真实 StackView 和 Loader 验证通用页面协议

**Files** · 新增 `app/qml/PluginPage.qml`、`tests/tst_plugin_page_lifecycle.cpp`、`tests/qml/PluginNavigationHarness.qml`、`tests/qml/LifecycleProbe.qml`、`tests/qml/PlainPage.qml`。修改 `app/qml/main.qml`、`app/CMakeLists.txt`、根 `CMakeLists.txt`。

**Interfaces** · `PluginPage` 是直接入栈的 Item，公开 Loader 的 `source`、`status`、`item` 以及可控制加载的 `active`。`active` 只用于控制 Loader 加载，宿主页面激活由 StackView.status 决定。加载页可实现 `function setHostActive(active)`。没有该函数时跳过。测试外壳使用 `import "../../app/qml" as Host` 加载生产组件，不复制它的分发逻辑。

- [x] **6.1** 注册 `PluginPageLifecycleTest` → `plugin_page_lifecycle`。QGuiApplication + Qt6 Gui/Qml/Quick/QuickControls2/Test，在 offscreen 模式从源码目录加载测试外壳。外壳包含 Window、StackView、主页、入栈的 `Host.PluginPage` 和可读事件列表。探针在回调中写入带实例编号的事件，测试通过 QPointer 核对销毁。
- [x] **6.2** `readyBeforeActive` 和 `activeBeforeReady` 分别控制入栈动画、Loader.active，断言两个条件缺一时记录为空，齐备时仅 `[A:true]`，返回为 `[A:true, A:false]`。`cancelEntry` 在激活前弹出，不得出现 true。`replaceWhileActive` 更换加载项后只有新项活动。`failedLoadAndPlainPage` 验证无效 URL 的预期错误与无可选函数的页面，不得有 JS TypeError。运行下列命令，检查失败来自通知缺失。
- [x] **6.3** `PluginPage.qml` 在 StackView 状态、栈顶项、过渡状态、Loader 状态和 item 变化时重算活动项，使用 `typeof item.setHostActive === "function"` 判断支持。失活先清已通知对象，再发 false。激活先记录对象，再发 true。回调重入重新核对目标。不可在 Loader.ready 时无条件激活。销毁旧对象后无法再调用它时由输出销毁保护处理。
- [x] **6.4** 在 `app/CMakeLists.txt` 的 `QML_FILES` 中注册组件。`main.qml` 的 `pluginPageComponent` 根改为 PluginPage，保留 pluginIndex、页面标题、语言重译、提示层和日志，移除嵌套的重复 Loader。复跑并审查 `[功能修改] 按页面和加载状态通知插件激活与停用`。

```bash
cmake --build build --target PluginPageLifecycleTest PluginBasedApp --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^(plugin_page_lifecycle|i18n_architecture_checks|host_plugin_generator_decoupling_checks|ci_ctest_checks)$'
```

### Task 7  接通生产 QML 并验证页面往返

**Files** · 修改 `P/qml/PlayPluginView.qml`、`P/qml/PlayerView.qml`、`P/qml/ControlBar.qml`、`P/qml/PlaylistView.qml`、`tests/tst_playplugin_navigation.cpp`、`tests/qml/PluginNavigationHarness.qml`、`tests/playplugin_regression_checks.py`。新增用户可见文案时同步 `P/translations/PlayPlugin_zh_CN.ts`。

**Interfaces** · `PlayPluginView` 实现 `setHostActive(active)`，默认 false。`PlayerView` 接收 `required property bool hostActive`、`required property PlayPluginSession session`，提供只读 `playlistModel` 和 `interactive`。使用任务 5 的激活与失活方法。`ControlBar` 接收 `canChangeRate`，从引擎单向读取。

- [x] **7.1** 扩展动态插件测试。为播放器根、输出项、控制栏和抽屉分别设置稳定的 `objectName`（`playPluginView`、`videoSurface`、`controlBar`、`playlistDrawer`），用 QObject 查找实际控件。`realPageRoundTrip` 从 `IAppPlugin::qmlComponentUrl()` 加载真实 qrc 页面，使用任务 6 的外壳。等首个页面绑定，用引擎属性设音量 0.35、静音 true、倍率 1.5，追加两个条目但不触发打开，展开抽屉。pop 后等待原页面及 surface 的 QPointer 变空，再 push。验证新页面和新输出已绑定，旧 Session、Engine、Playlist 仍存活，逐项核对属性和列表。检查真实页面的抽屉及控制栏绑定，不能只断言 Context 中的值。
- [x] **7.2** `inactivePageCannotIssueCommands` 覆盖激活前取消、停用后的文件选择回调、拖动结束和旧列表项操作。`contextReplacement` 在保留页面时关闭插件，断言不可交互、引用为空，无空指针绑定警告。重新初始化后仅新 Session 绑定一次。收集 QQmlEngine 警告，未知属性、方法、所有权或模块导入问题均须解决。运行下列命令确认无实现时能发现重置。
- [x] **7.3** 移除 `PlayerView` 内创建的 PlayerEngine、PlaylistModel 和打开列表项连接。使用 `PlaybackContext.session`，将抽屉开关直接写入 Session，尺寸仍由窗口计算。空会话使用安全默认值，`Connections.target` 指向当前引擎或 null，保留错误提示和日志。重建时不得回写索引、触发播放或重置倍率。
- [x] **7.4** 页面实现一个 `syncSurface()`，由 `onHostActiveChanged`、`onSessionChanged`、组件完成、窗口变化和销毁驱动。增加先有窗口后激活、先激活后有窗口、失去窗口再恢复三组测试，断言每次有效变化各绑定或解绑一次。保存成功绑定的 Session、窗口及其页面身份，销毁先撤输入再解绑。监听 `videoSurface.Window.window` 的变化，失去窗口先撤销，取得窗口后按最新条件重试。没有窗口的片刻不报告硬件失败。
- [x] **7.5** `interactive` 要求当前页激活且实际绑定匹配。所有控件、列表以及延迟回调都检查该条件。文件对话框打开时记录发起会话，失活撤销，确认时复核。切速和 seek 互斥规则落实到控件与引擎两层。保留六档倍率、快进 `engine.seekBy(3000)` 和滑块松手提交一次的行为。
- [x] **7.6** 调整 `tests/playplugin_regression_checks.py` 中写死空格和直接属性读取的断言，保留快进、倍率、可用性和错误处理约束，增加禁止第一方页面重新创建引擎与列表的边界检查。复跑并审查 `[功能修改] 恢复播放器页面状态并按离开前意图续播`。

```bash
cmake --build build --target PlayPluginNavigationTest PluginPageLifecycleTest PlayPluginPlaybackTest PlayPluginSessionTest PlayPluginPresenterTest PluginBasedApp --parallel
ctest --test-dir build --output-on-failure --no-tests=error -R '^(plugin_page_lifecycle|playplugin_(navigation|session|playback|presenter|regression_checks)|i18n_architecture_checks)$'
ctest --test-dir build --output-on-failure --no-tests=error -R '^(plugin_page_lifecycle|playplugin_(navigation|session|playback|presenter))$' --repeat until-fail:20
```

### Task 8  端到端验收与发布前检查

**Files** · 在实现通过后更新 `plugins/PlayPlugin/PlayPluginExecutionFlow.md`、`README.md` 中的实际所有权、SDK 路径和验证方式。不要把当前评审基线写成新功能已通过。记录测试所用提交、平台、媒体、结果和未完成项。

**Interfaces** · 使用真实应用、现有 CMake preset、打包脚本和验证器。发行校验以真正的 staging bundle 为入口。

- [x] **8.1** 开发构建与全套测试均通过，`git diff --check` 无输出。macOS 启动下面的 bundle 内可执行文件。其他平台按对应生成器产物路径启动。

```bash
cmake --preset debug
cmake --build build --parallel
ctest --preset debug
git diff --check
./build/app/PluginBasedApp.app/Contents/MacOS/PluginBasedApp
```

- [x] **8.2** 已完成页面与媒体行为检查，静音环境下的证据边界详见末尾。复测空播放器，调低音量、展开列表，返回再进入，两项保持。正常往返的日志只出现一次引擎创建，直到插件关闭才出现销毁。然后用本机可用的 A/V、纯音频、纯视频样本执行下表。可用 `benchmark_media/` 下的现有夹具，不依赖个人下载路径或将大文件提交仓库。

| 操作 | 必须观察到的结果 |
|---|---|
| 播放中返回，停留数秒，打开 DummyPlugin 再回播放器 | 主页和其他插件无声，重进从离开处继续，不补播离开时间，无重复音轨 |
| 手动暂停，拖动后立刻返回，重进 | 仍暂停，显示目标附近的新预览，位置与画面一致 |
| 选择列表第 2 项、展开抽屉、1.5 倍、音量 0.35、静音，再往返 | 列表内容、索引、抽屉、倍率和静音保持，取消静音后音量仍为 0.35，无重复打开 |
| 连续快进 3 秒、切速确认中离开、接近 EOF 导航 | 最新请求生效，控件恢复可用，最终结束后不误续播 |
| 分别停止、打开失效路径、播放到结束后重进 | 均不自动播放，失败清旧标题及旧画面，EOF 可保留末帧 |
| 原生和 CPU 路径、纯音频和纯视频，连续往返至少 20 次 | 无持续增长的历史帧、重复音频、误降级、崩溃或死锁，纯音频无需视频首帧 |
| 播放器页和主页分别退出，检查生命周期日志 | 工作线程退出，关闭顺序正确，卸载后无回调。停留在主页也能直接退出。 |

- [x] **8.3** 验证 Release 和包依赖。`tools/deploy.py` 会把 .app 复制到 `_package_macos` 下，`tools/verify.py` 接收 bundle 路径，不接收 `--platform`。校验器退出码为 0，核对构建版本和产物，保留失败日志。

```bash
cmake --preset release
cmake --build --preset release --parallel
ctest --preset release
./package.sh --skip-build
python3 tools/verify.py --stage-dir build-release/_package_macos/PluginBasedApp.app
git status --short --branch
```

- [x] **8.4** 交叉核对任务 1–7 的行为证据与实测表，审查 `[文档更新] 记录播放会话生命周期与验收结果`。未验证的媒体或平台明确标注，不能以字符串检查替代运行时结果。
- [ ] **8.5** 若进入集成流程，依据 [CI 配置](../../../.github/workflows/ci.yml) 核对同一提交的三平台结果。PR 走 Debug，手工 dispatch 或 main、版本标签触发的发布流程走 Release。仅推送 feature 不触发 push 工作流。记录实际运行链接和结果，未触发就写未运行。合并、推送、创建 PR、打标签和发布均不属于本地实现步骤。

## 2026-12-12 本地验收记录

以下测试在 `2308f5e` 提交前的本地工作区执行，环境为 macOS 26.6 arm64、Qt 6.8.3、AppleClang 17。构建标识 `1.0.0+g17389d3b.dirty` 记录了当时的工作区状态。该归档仅供本地验证，正式发布需从匹配版本标签的干净检出重新构建。任务 8.5 的远端 CI 尚未运行。

### 导航与播放

- Debug 主程序分别从主页和播放器页退出，退出码均为 0。单次运行多次进入播放器，日志中引擎只创建一次、关闭时销毁一次。真实拖动后的音量 0.3125 和辅助功能直接设置的 0.35 均跨页保留，列表抽屉保持展开。自动化用例还验证静音再解除时恢复 0.35。
- `playplugin_session` 记录真实引擎到模拟 SDK 的调用次数。播放中一次往返累计 open 1、play 2、pause 1、stop 0、seek 0。手动暂停时 play 保持 1。`playplugin_navigation` 通过 QPluginLoader 加载真实模块和 qrc 页面，检查原页面及输出销毁、三个会话对象身份不变、窗口就绪顺序和旧页面输入失效。
- 真实媒体使用本地临时 Qt 驱动，加载 Debug 模块、DummyPlugin 和仓库的导航外壳。按下表运行共 320 次往返。核对了页面销毁、时钟暂停和恢复、播放到结束、停止、关闭。混合流额外核对在途倍率、暂停定位、两次连续快进、画面采样、错误清理及后续重新打开。

| 仓库本地样本 | 渲染路径 | 往返次数 | 结果 |
|---|---|---:|---|
| `tearsofsteel-1080p24-h264.mp4` | Metal 原生和 OpenGL 下的 CPU 帧 | 各 20 | 暂停定位 20027 ms，重进维持原位置和预览图像哈希，连续快进到 26027 ms |
| `tearsofsteel-4k24-hevc.mp4` | Metal 原生 | 20 + 100 | 跨片段播放正常，追加 100 次时无 CPU 降级 |
| `bbb-4k60-hevc-main10.mp4` | Metal 原生 | 20 + 100 | 暂停定位 40018 ms，连续快进到 46018 ms，追加 100 次时无 CPU 降级 |
| `playback-rate-440hz.wav` | 纯音频 | 20 | 无需视频首帧即可恢复，正常结束 |
| `playback-rate-video-only.mp4` | 纯视频 | 20 | 进度恢复并正常结束 |

4K24 与 4K60 两组第 80 次至第 100 次的驻留内存分别从 379.5 到 379.6 MiB、270.9 到 272.0 MiB，线程数分别保持 39、41。该抽样可用于排查整帧累积，不能排除所有泄漏。实机测试保持播放器静音，未人工听辨声道或重复音轨。音频暂停和恢复失败通过模拟输出及播放时钟验证。真实设备上未强制制造纹理故障，降级和竞争路径由受控测试覆盖。

### 实施中追加的回归

原始 MP4 开头有连续 25 个视频包，导致视频队列先填满，解码线程读不到音频。重新交错封装的对照文件可正常播放。修复限定在本地可定位 MOV 系列音视频输入，为压缩包增加有上限的两路排序。原文件在两条渲染路径上均通过，验证时连续推进超过 5 秒并检查画面变化。另补测切速后立刻暂停时的解码预滚、设备刷新失败、降级中更换定位目标、备用解码器打开时关闭和排空后仅改变倍率等场景。

### 构建、测试与分发

| 项目 | 实际结果 |
|---|---|
| Debug、Release 构建及 CTest | 两个配置各 63/63 通过，基线为 58 项 |
| Debug 重复运行 | 下列 12 项各连续通过 20 轮 |
| 本地发布包 | `./package.sh --skip-build` 成功，`tools/verify.py` 单独复核 169 个二进制，依赖均可在包内解析 |
| 归档与签名 | `hdiutil verify` 通过，`codesign --verify --deep --strict` 通过。使用本地 ad hoc 签名，未公证、未发布 |
| 打包应用实测 | 从 staging 启动，两个插件加载成功。播放器音量 0.35 和展开的列表在返回后保留。退出码 0，退出时 macOS 打印过一条 IMK 输入法端口消息 |
| 代码检查 | `git diff --check` 通过，插件接口与 SDK 公共头无变化 |

```sh
ctest --test-dir build --output-on-failure --no-tests=error \
  -R '^(plugin_page_lifecycle|playplugin_(navigation|session|playback|presenter|sdk_playback_adapter)|media_sdk_(core_(playback_worker|ffmpeg_integration)|playback_(runtime_player_mock|session_(event_router|contract|fallback))))$' \
  --repeat until-fail:20
```

重复测试期间暴露两处模拟输出与诊断采样的时序竞争。测试改为写完记录再增加计数，并等待运行时提交诊断后核对结果。上表列出修复后的复测结果。Debug 和 Release 套件均在允许 Qt 检测 ARM 处理器能力的本机环境执行。Windows、Linux 及远端 CI 均未运行。

产物 `dist/PluginBased-1.0.0-macOS.dmg` 的 SHA-256 为 `f1c3682d6daaa9fce70139d694a6b0f34cc3893ddf74a58b4ccae0b0d585cba5`。
