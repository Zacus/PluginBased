# PlayPlugin 进程内播放会话设计

修订于 2026-12-12 · 改造前代码基线 `05d5d78` · 实现提交 `2308f5e` · [实施计划与验收记录](../plans/2026-08-30-playplugin-persistent-session.md) · [播放执行流程](../../../plugins/PlayPlugin/PlayPluginExecutionFlow.md)

## 1. 结论与依据

保留宿主弹栈销毁页面的行为。**插件持有会话，页面只在激活期间借用它。** 普通返回只暂停并解除视频输出绑定。重进时重新绑定当前页面，按离开前的意图决定是否播放。这样可以沿用 SDK 的时钟、解码队列、未完成的 seek 和倍速确认，不必重开媒体或按记录的位置猜测恢复点。

### 改造前的复现与设计约束

在改造前的 macOS arm64、Qt 6.8.3 Debug 应用中，无需打开文件即可复现。将音量滑块调到 0.35，展开列表，返回主页并重进，滑块回到 1，抽屉收起。日志按顺序出现 `PlayerEngine created → destroyed → created`，中间没有再次初始化插件。退出时管理器和插件析构都会调用 `shutdown()`。当时 Debug CTest 的 58 项测试均通过，未覆盖页面往返。改造后的验收范围见第 8 节。

| 代码入口 | 对设计的约束 |
|---|---|
| [宿主入口](../../../app/main.cpp) 与 [插件管理器](../../../core/PluginManager.cpp) | 先加载插件再建 QML 引擎，正常退出先销毁 QML 引擎再逆序关闭、卸载插件。插件拥有的对象可跨页面存活。 |
| [宿主插件页](../../../app/qml/PluginPage.qml) 与 [PlayerView](../../../plugins/PlayPlugin/qml/PlayerView.qml) | StackView 有过渡动画。Loader 完成、页面激活和窗口就绪可能错开。页面原先直接创建引擎和列表，弹栈时会一并销毁它们。 |
| [播放管线](../../../plugins/PlayPlugin/src/playback/PlaybackPipeline.cpp) | 旧版 `setSurface()` 会重建 SDK 链。跨页时必须让引擎和底层播放链一起存活。 |
| [播放器](../../../plugins/PlayPlugin/src/playback/PlayerEngine.cpp) 与 [适配器](../../../plugins/PlayPlugin/src/playback/SdkPlaybackAdapter.cpp) | 打开可能同步失败，也可能没有适配器。只有 SDK 受理请求后，引擎才可进入 Playing。 |
| [列表模型](../../../plugins/PlayPlugin/src/model/PlaylistModel.cpp) | 给 `currentIndex` 写回相同索引也会请求打开。重建页面只能读取模型。 |
| [Runtime 提交帧](../../../sdk/media_playback_runtime/src/RuntimePlayer.cpp) | 仅 Queued 进入反压跟踪。Skipped 也会消耗暂停 seek 的一次预览机会。每帧排一个持帧事件会绕过容量限制，离页即丢帧又会丢掉暂停预览。 |
| [视频输出](../../../plugins/PlayPlugin/src/video/FFmpegSurface.cpp) 与 [presenter](../../../plugins/PlayPlugin/src/playback/QtRhiVideoPresenter.cpp) | 能力查询依赖窗口，渲染失败来自场景图线程。仅 GUI 线程可访问页面对象，迟到的故障必须校验绑定和内容编号。 |

### 相对初稿的取舍

- 一个 `PlayPluginSession` 同时暴露引擎、列表和唯一需保留的 UI 属性 `playlistOpen`。取消单独的 UiState 对象及双指针安装过程。SDK 的 `PlaybackSession` 仍只负责单次媒体播放。
- 通用 QML 容器直接通知页面激活状态。取消 C++ 反射分发单例和独立的布尔状态机。宿主只知道页面，插件只接收符合条件的输出绑定。
- 页面变化影响输出目标，媒体失效影响缓存。两者各有独立的编号。一个无帧的主线程通知足以交付最新画面。
- 缓存完整页面会同时保留图形资源并把播放器策略带进宿主。保存 URL 后重新 open/seek 会中断解码和未完成命令。两种方式都不满足上述约束。

## 2. 用户可见行为

每个已初始化的 PlayPlugin 只有一个会话。只在本次应用进程内保留，无后台播放、磁盘快照、多窗口或跨重启恢复。此处“离开”指宿主停用页面或当前视频输出丢失。最小化、切换应用和打开对话框沿用原有行为。

| 场景 | 离开时 | 再进入且新输出可用后 |
|---|---|---|
| 正在播放，包括已受理但媒体信息尚未到达 | 记录一次续播意图，暂停 | 有可用缓存先提交画面，仍处于同一媒体的 Paused 才调用一次 play |
| 用户已暂停 | 只解绑 | 重放最新有效帧，保持暂停 |
| 暂停拖动或切速，预览仍在途中 | 不取消命令，允许当前媒体的新预览替换缓存 | 已到达则显示目标帧，未到达先保留原画面，目标帧到达后替换 |
| 空闲、停止、播放失败 | 取消续播，停止或致命错误清空媒体信息及画面 | 保留列表和用户设置，不自动打开文件 |
| 已播放完毕 | SDK drain 完成后保持原有 Paused 语义，取消续播 | 保留末帧，用户仍可显式 seek |
| 加载失败、尚未激活、窗口暂不可用 | 不启动播放，不消费已有意图 | 仅在成功激活和绑定后恢复 |
| 退出应用 | 永久取消该会话的续播，关闭所有输出 | 下次启动从默认状态开始 |

会话保留媒体、播放位置、已确认倍率、音量、静音、列表内容与当前项、抽屉开关。抽屉尺寸、拖动中间值、文件对话框及提示条属于页面。没有视频帧的纯音频媒体按同一激活条件恢复，不等待首帧。提交缓存指送达新输出项，真实绘制时机由 Qt 场景图决定。

## 3. 所有权、模块边界与兼容性

```text
PluginManager → QPluginLoader → PlayPlugin
                                 └─ PlayPluginSession
                                    ├─ PlaylistModel
                                    ├─ playlistOpen、续播意图
                                    └─ PlayerEngine → PlaybackPipeline
                                                       ├─ QtRhiVideoPresenter
                                                       ├─ 平台音频输出、变速处理器
                                                       └─ SdkPlaybackAdapter → SDK PlaybackSession
PlaybackContext.session ──只读观察──→ PlayPluginSession
StackView → PluginPage → Loader → PlayPluginView → PlayerView → FFmpegSurface
QtRhiVideoPresenter ──仅 GUI 线程弱引用──→ 当前 FFmpegSurface
```

- `PlayPlugin` 用 `std::unique_ptr` 独占 Session，其内部的 Engine、Playlist 由 Session 唯一持有。均在 Qt 主线程创建、修改和销毁。使用 C++ 所有权，禁止 QML 接管或并列建立另一条删除路径。
- `PlaybackContext` 保留 `QML_SINGLETON` 和 `CppOwnership`，只发布一个可空、非拥有的 `session`。同对象重复安装成功，不同对象冲突时不覆盖，清空必须匹配当前对象。先改指针再通知。移除 Engine 构造和析构中的全局登记，外部 QML 创建的引擎不会替换插件会话。
- Session 是 `QML_UNCREATABLE` 类型，`engine` 和 `playlist` 为 CONSTANT 指针属性，`playlistOpen` 只在值变化时通知。列表请求只连接一次，在当前页面可操作且未关闭时转发给 `open`。
- 保持 `plugin/IAppPlugin.h` 的虚函数、IID `com.pluginbased.IAppPlugin/1.0`、API 1、ABI 2 和 `PlayPlugin 1.0`。保留外部创建 `PlayerEngine`、`PlaylistModel` 及调用 `setSurface()` 的能力。独立引擎的 `setSurface(nullptr)` 解除当前绑定。会话的带身份解绑接口拒绝空指针。
- 宿主沿用 C++17，SDK 目标通过 `PUBLIC cxx_std_20` 传递给 PlayPlugin。保持 Qt 6.8.3、CMake 3.24+、现有 MODULE + NO_PLUGIN 注册、翻译与主题机制。无 SDK 公共接口变化，Qt 和场景图依赖留在插件侧。
- 平台音频实现当前仅有 macOS。无可用后端时可以进入页面和查看列表，打开失败需有可见错误，不能显示为正在播放。跨平台构建和模拟测试不能替代 macOS 真机播放。

## 4. 宿主到播放器的协议

### 4.1 宿主仅发布当前活动项

抽出 `app/qml/PluginPage.qml` 作为实际入栈的 Item，内部持有 Loader。`main.qml` 保留标题、语言刷新、加载与错误覆盖层和日志。容器根据 `StackView.status`、`Loader.status` 和 `Loader.item` 计算目标项。

```text
desired = (StackView.Active && currentItem === page && !busy && Loader.Ready) ? loader.item : null
desired 与已通知项相同 → 无动作
变化 → 先撤销旧项，再激活仍满足条件的新项
```

通知使用可选函数 `setHostActive(active)`。调用前检查对象和函数，未实现的 DummyPlugin 等继续工作。同步加载、异步加载、停用、替换和销毁都走同一逻辑。失活立即通知。激活通过 Qt.callLater 再核对目标，避开立即返回时同步结束的过渡。通知前先记录目标，回调触发 pop 时可以同步撤销。Loader 先销毁旧对象时，插件自己的销毁保护负责解绑。宿主不引用播放器类型、插件 ID 或媒体状态。

### 4.2 页面合并就绪条件

`PlayPluginView` 默认 `hostActive=false`，传给 `PlayerView`。页面仅在以下条件同时成立时请求 `session.activateSurface(videoSurface)`。

1. 收到当前页面的活动通知，组件已完成创建且尚未开始销毁。
2. `PlaybackContext.session` 有效。
3. 当前 `videoSurface.Window.window` 非空。

活动通知、组件完成、会话或窗口变化均重新计算。记录实际绑定成功的 Session 和窗口。条件失效或目标变化先撤销旧绑定，再尝试新绑定。销毁回调只操作自己绑定过的对象，C++ 端另有 `destroyed` 兜底。页面不会在 `Component.onCompleted` 中单独触发 play。过渡中立即返回，即使画面组件曾创建，也不会产生播放。

只有活动页且 `session.activeSurface` 与当前页面的输出项一致时才能操作控件。失活先关输入，再处理暂停和解绑。文件选择结果、拖动结束、倍速弹层、列表项双击等延迟操作重新验证原页面和会话。Context 为空时所有绑定有默认值，禁用交互，不访问旧对象。新 Session 安装后可在存活页面重新绑定。

### 4.3 Session 的一次性恢复

| 事件 | 主线程处理 |
|---|---|
| 首次绑定或重复绑定当前目标 | 首次绑定只准备输出。重复绑定返回已就绪，不重复播放、重放或建立连接。 |
| 当前目标失活或意外销毁 | 先使当前绑定失效并禁止输入，记录离开前是否 Playing。若是，登记当前媒体的续播意图后调用一次 pause。重复通知保留原意图。 |
| 新目标就绪 | 绑定成功后先提交兼容的缓存，再复查目标、会话和媒体。仅在意图有效且 Engine 仍 Paused、未结束、已有受理的媒体时消费意图。先清意图再 play。 |
| 新目标替换仍存活的旧目标 | 同一主线程依次执行旧目标失活、新目标绑定。旧目标迟到的解绑、销毁和故障均无效。 |
| stop、新 open、最终 EOF、播放错误、关闭 | 立即取消旧媒体的意图。停止不要求先有媒体。终止事件不改变活动页面身份，页面仍可操作下一次打开。 |

不从 `Paused` 单独推断是否需要续播。恢复不调用 `open`、`seek`、`setCurrentIndex` 或重设倍率。所有会触发直接连接回调的操作，先提交内部状态，返回后复核操作身份再做后续写入。

## 5. 视频投递与资源上限

### 5.1 一个稳定的 presenter

`PlaybackPipeline` 持有主线程创建的 `QtRhiVideoPresenter`。首次需要时建立适配器、音频输出和变速处理器。以后普通绑定、解绑及意外销毁均不调用 `destroySdkRuntimeChain()` 或 `stopDecoding()`。首次建立适配器时补齐引擎已保存的音量、静音、倍率和 native 偏好。换片和停止沿用适配器的 SDK 会话边界。

让 presenter 同时作为 QObject 队列接收者和 `IVideoPresenter`。唯一的 `QPointer<FFmpegSurface>`、窗口能力查询、连接和调用都在主线程。Pipeline 通过 presenter 观察绑定变化，避免多处持有互相矛盾的当前目标。SDK 工作者只访问受同步保护的数据。对象生命期由 Pipeline 保证到 SDK 停止并回收工作线程之后。

| 身份 | 何时变化 | 用途 |
|---|---|---|
| 绑定编号 `bindingId` | 成功换绑、解绑、当前目标销毁 | 过滤旧目标的销毁和渲染失败。clear 不改变此编号。 |
| 内容编号 `contentId` | presenter 的 clear、媒体替换、终止或失效 | 否决清空前开始转换的帧、旧媒体的故障和过期清屏。换页不改变此编号。 |
| SDK 时间线、Qt 请求序号 | SDK 管理播放时间线，适配器和引擎管理命令 | 保持 seek、变速和 EOF 的原有含义。页面编号不能判定媒体帧是否属于当前 seek。 |

`present(VideoFrame, PresentTiming)` 没有 SDK generation 入参。不能根据 PTS、页面编号或回调到达时查询的 generation 猜测帧来源。普通 seek 保留上一帧直至新帧提交，沿用 SDK 单视频消费线程的提交顺序。跨媒体先停止并回收旧生产者，再允许新媒体提交。

### 5.2 一帧缓存与一次唤醒

1. `present()` 记录内容编号，在锁外调用 `makeVideoFrameDataFromSdk` 共享底层存储。提交时在短锁内复核内容编号和关闭状态。已经失效则返回 Skipped，不能污染缓存。同一媒体换页不丢掉新预览。
2. 保留一个最新的 `VideoFrameDataPtr`，覆盖时将旧引用移到锁外释放。没有目标时仍可更新有效帧，返回 Skipped。已绑定且接受投递时返回 Presented。保留 `asyncPresent=true`、`maxPendingFrames=1` 和非零 PresentId，不依赖 Qt 绘制完成回调。
3. 锁内更新“最新画面或清空”及 `wakePosted`。仅第一次从未排队变为已排队时，在锁外向 presenter 发送一个无帧、无页面指针的队列调用。新帧只替换缓存。接收时取当前目标和最新状态，同一临界区解除排队标记，解锁后交给 surface。提交失败要恢复可唤醒状态。禁止逐帧排队捕获共享帧。
4. 新目标绑定时在主线程直接提交最新兼容缓存，记录已交付的绑定编号和内容版本，已有唤醒不能重复交付。`clear()` 递增内容编号、清缓存并合并清屏请求。新帧可覆盖待清屏，旧清屏不能擦掉新片首帧。清空后再销毁当前页面，原绑定的销毁保护仍有效。
5. `FFmpegSurface` 继续同步主线程写入和场景图取帧。新提交入口在 GUI 线程直接请求 `update()`，避免再引入一层逐帧排队。先释放互斥锁，再调用 Qt 方法、发信号和执行 SDK 回调。禁止工作线程读取 QPointer、等待 GUI 或访问窗口。析构不依赖事件循环继续运行。

资源上限限于 presenter 的一份缓存和一个待处理唤醒。正在转换的帧、surface 正在消费的帧、GPU 纹理和 SDK 队列各有自身生命周期。保持已有 CPU 共享存储与 VideoToolbox 零额外像素复制路径，不承诺性能提升。

### 5.3 原生渲染与降级

- 区分未绑定、已绑定支持 Metal 和已绑定不支持。没有窗口时保持暂停，不当作设备失败。`capabilities()` 读取缓存的能力，不能从 worker 查询窗口。
- 真正不支持的 native 新帧沿用 `UnsupportedNativeHandle`。重绑时不能把不兼容的 native 缓存投递给新窗口。缓存不兼容和真实纹理失败通过主线程通知当前适配器。两个入口共享本次媒体的降级标记，仅下一次打开时重置。降级本身也会 clear，不能用 contentId 代替该标记。
- 在提交给 `FFmpegSurface` 时将 `bindingId` 和 `contentId` 与帧一同保存，在 `updatePaintNode` 取出并原样回传。接收失败时检查两个编号。只 disconnect 不能撤回已排队通知。保留现有无参信号供旧观察者使用，管线只订阅带身份的内部故障信号。
- `setVideoToolboxDirectRenderingEnabled` 只影响下一次打开的配置。当前会话的真实故障走 `notifyNativeRenderingFailed()`，SDK 可按现有策略切 CPU、重新创建 core 并 seek。SDK 的失败通知只更新本地状态，不回送。换页不能重新开启该媒体已失败的路径。

## 6. 播放命令和异步边界

### 打开、停止与错误

适配器与管线增加在所属线程同步返回是否受理的内部打开入口。仅当 SDK 会话建立且打开已受理，引擎才进入 Playing。异步媒体信息仍由 SDK 负责。无后端、工厂返回空、同步打开失败各产生一次可观察错误，不能随后被旧调用写回 Playing。保留既有对外 QML 方法和适配器跨线程投递入口。

打开、停止、致命错误与关闭使旧操作失效。清除旧媒体、时长、位置、seek 与变速等待、缓存和自动续播，两次 stop 幂等。先提交状态，再对外发信号。在任一同步通知中再次打开 B 或停止，旧 A 的后续通知和状态写入均不得覆盖 B。无效倍率等非致命输入只拒绝并回滚。切速内部的定位若失败且 SDK 已经撤销时间线，按致命错误清理。

### 跨页仍有效的请求

- `SdkPlaybackAdapter` 的每次打开仍使用独立 `SessionEventBridge` 与不可变 `eventSerial`。对已进入 Qt 队列的位置、完成和 EOF，再校验入队时的命令序号。停用页面不增加此序号。新 seek 或切速提交前推进序号，过滤上一命令已经排队的回调。对 EOF 还区分是否更换了时间线。排空后仅改倍率偏好或切速被拒绝时不会再产生一次 EOF，因此要保留原来的结束通知。EOF 连续转发三条信号时，每次发出后复核身份。
- SDK 在 `SessionEventRouter` 校验 `requestId` 和 `requestedPosition`。适配器在回调入队时保存对应的 Qt seek 请求身份，匹配使用请求目标，不把实际落点当作唯一身份。仅最新请求可解除等待。SDK 时间线和 core 事件编号不可直接互比。入队快照只保护已排队事件。若旧完成事件在 SDK 内执行 `completeSeek` 时被新请求抢占，路由器还需在发出事件前复核受理版本。
- 支持连续 seek 和快进 3 秒累加。没有 SDK 会话时保留代码预设倍率的能力。媒体打开已受理但信息尚未就绪，或 seek 待确认时，控件与引擎均不发起新切速。切速待确认时暂禁新的 seek。这样避免覆盖 SDK 内唯一的 pending 操作。失败、取消与停止必须解除等待，重新绑定不重发命令。真实降级取代未完成的命令时，以 SDK 的降级结果重新同步，不能让控件永久禁用。
- 离开期间继续处理当前媒体的确认、错误和最终 EOF。错误及结束取消意图。已有的音视频 drain、时间基准、对象池及平台输出策略仍属于 SDK。

### SDK 音频恢复与降级

[RuntimePlayer](../../../sdk/media_playback_runtime/src/RuntimePlayer.cpp) 在请求恢复音频前后都检查当前时间线和播放意图。若暂停抢先生效，已恢复的设备会再次暂停。当前恢复请求失败时，运行时保持暂停并向上报告错误。[PlaybackSession](../../../sdk/media_playback_session/src/PlaybackSession.cpp) 负责同步降级期间的命令状态。SDK 只处理播放命令，页面逻辑留在插件。恢复失败和降级期间暂停由[模拟音频测试](../../../sdk/media_playback_runtime/tests/tst_runtime_player_mock.cpp)和[会话降级测试](../../../sdk/media_playback_session/tests/tst_playback_session_fallback.cpp)覆盖。

### 实测补充

- 切速或定位后紧接着离开，暂停命令可能先于目标帧到达。解码线程在该次定位尚未确认时继续有限预滚，完成后保持暂停，不新增播放命令。
- 降级切换与 seek 或停止并发时，队列和时间线一起换代。备用解码器打开后再校验会话、请求与当前对象。旧任务不能取代更新的请求。
- 宿主控件在鼠标拖动和辅助功能直接修改音量时都更新引擎。静音显示的零值不写回。

### 本地音视频文件的读取顺序

实测原始 H.264 MP4 在首个音频包前连续出现 25 个视频包。单个解码线程等待最多容纳 8 帧的运行时视频队列腾出空间，视频时钟同时等待音频，导致播放停顿。同一音视频流重新交错封装后能正常播放，说明问题发生在包的交付顺序。

对于可定位、同时含音视频的本地 MOV/MP4，解封装时按两路 DTS 比较已读包，保持每路内部顺序。预读队列最多存放 128 个压缩包且至多 8 MiB，当前输入包单独持有。超过上限时按已有顺序排出，成功定位后丢弃旧预读。此限制不保证能处理任意长度的单轨突发。单轨、网络输入及其他容器继续直接读取。该处理不扩大解码帧队列，不改变主时钟。

## 7. 关闭与重入

1. 插件在安装前进入初始化状态，完成后发布 Session。重复初始化不替换实例，安装冲突只释放自己的候选对象。关闭重入时先置关闭标志，拒绝新安装、绑定、列表请求和播放命令。
2. `beginClose()` 取消续播、禁止 presenter 接收新帧并解绑当前输出。若在初次发布时收到关闭请求，由外层初始化操作在通知返回后完成清理。
3. 清空 `PlaybackContext.session`，发出通知时原会话仍存活。观察者可同步查询空值或重复关闭。随后会话停止播放，适配器使旧事件失效、停止 SDK、唤醒队列并回收工作线程，最后销毁事件桥。不能持有 presenter 锁等待线程，不能等待 GUI 消费最后一个事件。
4. 销毁适配器，再销毁 presenter、平台输出及变速处理器。释放 Engine、Playlist 和 Session。已排队调用依靠接收者生命期和身份检查取消。重复 shutdown 与析构均无副作用。
5. 正常宿主先销毁 QML 引擎，后执行 `PluginManager::unloadAll()`。测试额外覆盖观察者存活时 shutdown 和重新初始化。卸载前清空所有 QML 对象及引擎，不以动态库实际从地址空间移除作为资源释放证据。

## 8. 验收边界

| 要证明的结果 | 证据 |
|---|---|
| 打开、停止、异常、队列迟到均不伪造 Playing | 适配器和真实 Engine → Pipeline → 假 SDK 的命令次数、顺序与状态测试 |
| 无后台播放、暂停预览不丢、无旧窗口回调 | SDK 模拟音频、真实 presenter 与可记录输出的绑定测试，含阻塞 GUI 和并发关闭 |
| 组件确实销毁，会话确实保留 | 真实 StackView、Loader、动态插件、qrc 入口，核对旧页面被销毁和同一 Engine/Playlist 仍存活 |
| 实机跨页恢复、暂停预览、快进、倍率与结束状态 | macOS 六组真实媒体场景共 320 次往返，检查画面、时钟、状态和日志。播放器保持静音，听感待验收。 |
| 本地集成 | 提交前 macOS Debug 和 Release 的 CTest 各 63/63 通过，另验证本地打包和实际 .app。Windows、Linux 及远端 CI 尚未验证。 |

回归命令见[播放执行流程](../../../plugins/PlayPlugin/PlayPluginExecutionFlow.md#shutdown-and-checks)。[导航测试](../../../tests/tst_playplugin_navigation.cpp)加载实际插件并检查页面销毁后的对象身份，[会话测试](../../../tests/tst_playplugin_session.cpp)检查打开、暂停和恢复的调用次数。
