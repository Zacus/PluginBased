# PluginBased

基于 Qt 6 / QML 的通用插件化应用宿主。以**应用面板**为主页，插件以卡片形式展示，点击进入；业务能力由插件提供，支持运行时动态加载 `.dll/.so` 插件。

仓库同时包含 Media SDK。`PlayPlugin` 在当前进程内保留播放会话，页面负责交互和视频输出。详见[播放器返回与恢复](#播放器返回与恢复)。

---

## 目录结构

```
PluginBased/
├── CMakeLists.txt               # 顶层构建
├── README.md
├── BUILD.md                     # 详细构建 & 打包说明
├── package.sh                   # 一键打包脚本（macOS/Linux/Windows）
│
├── app/                         # 主程序
│   ├── main.cpp                 # 入口：读配置 → 初始化日志 → 加载插件 → 启动 QML
│   ├── AppConfig.h/.cpp         # INI 配置管理（QSettings，零额外依赖）
│   ├── AppController.h/.cpp     # 应用级单例，QML_SINGLETON
│   ├── AppLanguageService.h/.cpp # 语言切换与宿主翻译安装
│   ├── CrashHandler.h/.cpp      # Crash 捕获（Windows MiniDump / Unix signal）
│   └── qml/
│       ├── main.qml             # 根窗口 + StackView 导航
│       ├── PluginPage.qml       # 加载插件页面，按栈顶状态通知活动项
│       └── HomePanel.qml        # 应用主页（插件卡片面板）
│
├── core/                        # 宿主核心接口
│   ├── PluginManager.h/.cpp     # 插件管理器，QML_SINGLETON
│   └── CMakeLists.txt           # PluginBasedCore 接口目标
│
├── logger/                      # 共享日志库（PluginBasedLogger）
│   ├── Logger.h/.cpp            # spdlog 封装，供 core/plugin 使用
│   ├── QmlLogger.h/.cpp         # QML 日志桥接
│   └── CMakeLists.txt
│
├── plugin/                      # 插件接口定义
│   └── IAppPlugin.h             # 通用插件接口
│
├── plugins/                     # 插件实现
│   ├── DummyPlugin/             # 最小示例插件
│   │   ├── qml/                 # 示例插件界面
│   │   └── translations/        # 插件自带翻译 TS
│   └── PlayPlugin/              # 自包含视频播放器插件
│       ├── PlayPlugin.h/.cpp    # IAppPlugin 实现
│       ├── qml/                 # 播放器界面、控制栏、播放列表
│       ├── shaders/             # YUV 视频渲染 shader
│       ├── translations/        # 插件自带翻译 TS
│       └── src/                 # Qt 播放桥、渲染器、Presenter、QML-facing 模型
│
├── sdk/                         # 播放领域 SDK
│   ├── media_core/              # FFmpeg demux/decode、硬解后端、帧推送接口
│   ├── media_playback_runtime/  # A/V 时钟、渲染队列背压、runtime 播放调度
│   └── media_platform_audio_macos/ # macOS AudioUnit/CoreAudio 音频输出
│
├── docs/                        # 设计文档与阶段任务记录
├── translations/                # 宿主应用翻译 TS
├── tests/                       # 架构约束、回归检查和 CTest 脚本
└── tools/                       # 打包、部署、依赖验证工具
```

---

## 依赖

| 库 | 版本 | 用途 |
|---|---|---|
| Qt | 6.8.3 | 官方预编译框架：Core / Gui / Quick / QuickControls2 / Multimedia / ShaderTools |
| spdlog | 1.17.0#0 | 结构化日志 |
| fmt | 由固定 baseline 解析 | 格式化（spdlog 依赖） |
| FFmpeg | 8.0.1#2 | Media SDK demux/decode、重采样、像素转换 |
| pkgconf/pkg-config | 2.5.1#4 | CMake 查找 FFmpeg pkg-config 模块 |
| CoreAudio / AudioUnit | macOS 系统框架 | SDK runtime 的 macOS 音频输出 |

项目顶层通过 `FetchContent` 自动获取 `QtQuickComponents`，并固定到提交
`e91f737666f9cfc8472a40de01f660a0bd8019fb`，新 clone 不需要准备相邻仓库。

Qt 不由 vcpkg 提供。请通过 Qt 官方安装器安装 Desktop Qt 6.8.3，并选择
`qtmultimedia` 与 `qtshadertools` 模块；项目会在配置时拒绝其他 Qt 版本。

vcpkg manifest 当前固定在 baseline
`ea1a7396b05637a53bf23c078647ecc0edee4b80`，直接依赖锁定为
`spdlog 1.17.0#0`、`ffmpeg 8.0.1#2` 和 `pkgconf 2.5.1#4`。本地 vcpkg checkout
应使用同一提交；升级流程见 [BUILD.md](BUILD.md)。

---

## 快速构建

```bash
# 首次执行：检查 Ninja，准备固定版本的 vcpkg/Qt，并配置 Debug
python3 tools/setup_build_environment.py --configure debug

# 配置与构建（manifest 会自动安装 spdlog、fmt、pkgconf、ffmpeg）
cmake --build --preset debug --parallel

# 运行
./build/app/PluginBasedApp

# 轻量回归检查
python3 tests/playplugin_regression_checks.py
python3 tests/plugin_generator_checks.py

# CTest 汇总验证
ctest --preset debug
```

`debug`/`release` Preset 不包含个人路径，默认使用
`~/vcpkg/vcpkg-master` 和当前平台的 `~/Qt/6.8.3/<kit>`。如果依赖在其他
位置，可用 `VCPKG_ROOT` 和 `QT_ROOT` 覆盖；所有配置统一采用 Ninja。

详细说明、Release 构建、打包步骤见 [BUILD.md](BUILD.md)。

---

## 自动化验证

项目通过 CTest 验证宿主、插件、播放 SDK、平台音频输出和架构约束。各平台启用的测试有所不同，可用 `ctest --preset debug -N` 查看本机构建的测试清单。

| 范围 | 代表性测试 |
|---|---|
| PlayPlugin 架构与回归 | `playplugin_regression_checks`、`playplugin_qt_playback_adapter_checks`、`playplugin_bplus_completion_checks` |
| 播放队列与 seek | `playplugin_frame_queue`、`playplugin_playback_data_bridge`、`playplugin_pending_seek_requests` |
| Media SDK core | `media_sdk_core_frame_contract`、`media_sdk_core_ffmpeg_integration`、`media_sdk_core_playback_worker` |
| SDK runtime | `media_sdk_playback_runtime_frame_queue`、`media_sdk_playback_runtime_av_sync_scheduler`、`media_sdk_playback_runtime_player_mock` |
| Qt 音频与播放集成 | `playplugin_qt_audio_output`、`playplugin_qt_audio_integration` |
| macOS 音频平台层 | `media_sdk_platform_audio_macos_engine`、`media_sdk_platform_audio_macos_ring_buffer` |
| 宿主与插件基础能力 | `plugin_metadata_validator`、`plugin_discovery`、`plugin_generator_backend_smoke`、`i18n_architecture_checks` |

本地运行：

```bash
ctest --test-dir build --output-on-failure
```

[GitHub Actions](.github/workflows/ci.yml) 配置了 macOS、Ubuntu 和 Windows 三个平台。PR 执行 Debug 构建和 CTest。推送到 `main` 或手动触发工作流会执行 Release 构建、CTest、打包和校验，分别生成 DMG、tar.gz 和 zip。版本标签会额外触发发布检查。

---

## 版本与问题诊断

“关于”窗口只显示产品版本和八位构建号，不暴露编译器、源码状态或机器信息。
报告问题时可点击“复制诊断信息”；也可以运行 `PluginBasedApp --version` 查看简要
版本，运行 `PluginBasedApp --build-info` 或读取发布包内的 `build-info.json` 获取
完整且经过隐私约束的构建身份。

---

## 主要设计

### 导航模型

主页 `HomePanel` 作为 `StackView` 的初始页，卡片点击后 `push` 通用插件页面容器。插件若声明 `hasQmlUI()`，宿主会通过 `Loader` 加载插件返回的 `qmlComponentUrl()`；顶部栏根据 `StackView` 深度自动显示返回按钮。

### 配置文件

首次运行自动生成 `<AppLocalDataLocation>/config/pluginbased.ini`，支持运行时热重载（调用 `AppController.reloadConfig()`）：

```ini
[log]
level            = debug    ; trace | debug | info | warn | error | critical | off
dir              = logs
max_file_size_mb = 5
max_files        = 3
flush_on         = warn

[ui]
theme            = dark     ; themes/<id>.json，内置支持 dark / light
language         = en_US    ; 默认 en_US，当前支持 en_US / zh_CN
```

### 皮肤切换

宿主和插件统一使用 `QuickUI.Components 1.0` 的 `ComponentTheme`。当前主题 ID 保存到 `pluginbased.ini` 的 `[ui] theme`，启动时会从 `themes/<id>.json` 加载主题并启用文件热加载；修改当前主题 JSON 后，绑定到 `ComponentTheme` token 的 QML 会即时刷新。插件 QML 应避免写死宿主级颜色，优先使用 `ComponentTheme.surface`、`ComponentTheme.textPrimary`、`ComponentTheme.textSecondary`、`ComponentTheme.accent` 等 token。

运行时主题目录约定：

- 开发构建：`<build>/themes`
- 普通发布：`<app>/themes`
- macOS bundle：`PluginBasedApp.app/Contents/Resources/themes`

宿主优先加载运行时目录中的 `themes/<id>.json`，找不到时由 QtQuickComponents 内置 `dark` / `light` JSON 作为 fallback。

### 多语言

应用默认语言为英文 `en_US`，当前内置中文 `zh_CN`。语言选择保存到 `pluginbased.ini` 的 `[ui] language`，运行时切换语言时会更新宿主 translator、插件 translator，并调用 `QQmlEngine::retranslate()` 刷新已加载页面。

翻译资源按归属拆分：

- 宿主文本维护在 `translations/pluginbased_zh_CN.ts`，由 `app/CMakeLists.txt` 编译为 `:/i18n/pluginbased_zh_CN.qm`
- 插件文本维护在各自目录，例如 `plugins/PlayPlugin/translations/PlayPlugin_zh_CN.ts`
- 插件通过 `IAppPlugin::translationResourcePaths(languageName)` 返回自己的 `.qm` 资源路径
- `PluginManager` 负责安装和卸载插件 translator，插件不直接依赖宿主 QML 模块

插件 QML 中的可见文本应使用普通 `qsTr(...)`；插件 C++ 中显示到主页卡片的文本应使用 `tr(...)`。不要为了刷新语言在插件 QML 中导入 `PluginBased 1.0` 或绑定 `AppController.currentLanguage`。

### 插件系统

实现 `IAppPlugin` 通用插件接口，编译为动态库并在根目录 `plugins.json` 中启用后，即可从构建或发布包的 `plugins/` 目录加载。卡片面板会在 `pluginsReady` 信号触发后动态渲染插件卡片。

宿主负责加载插件和页面导航。提供 QML 界面的插件可以在页面根对象实现 `function setHostActive(active)`。页面加载完毕、入栈过渡结束且仍在栈顶时，`PluginPage` 通知一次 `true`。离开或替换时通知已激活的页面 `false`。未实现该函数的插件沿用原有行为。插件仍需处理输出对象被直接销毁的情况。

### 播放器返回与恢复

`PlayPlugin` 在初始化时创建一个 `PlayPluginSession`。返回主页会销毁播放器页面，播放列表、当前项、媒体、进度、音量、静音、已确认倍率和列表抽屉开关由插件保留到关闭。应用重启后从默认状态开始。

- 播放中返回主页会暂停。重新进入且新窗口的输出项绑定成功后，从暂停处继续，不补播离开时间。
- 已手动暂停时保持暂停。离开前的定位请求完成后，新页面可显示对应预览。停止、播放失败或播放到结尾后不会自动播放。
- 页面切换复用现有 SDK 会话。列表项由用户选择时才发起打开请求，页面重建只读取列表。连续快进以最近一次请求的位置为基准，定位与切速互斥。

### Media SDK 与播放链路

- `sdk/media_core` 负责 FFmpeg 解封装、解码和帧存储。`sdk/media_playback_session` 编排打开、播放、暂停、定位、降级和结束。
- `sdk/media_playback_runtime` 管理时钟、音视频同步、队列及排空。macOS 使用 `CoreAudioAudioOutput`，Windows 和 Linux 通过 [QtAudioOutput](plugins/PlayPlugin/src/playback/QtAudioOutput.cpp) 使用系统默认音频输出。无音轨的视频可在没有音频设备时播放。带音轨的媒体需要可用的音频设备，详见 [构建与验证说明](BUILD.md#播放与音频设备验证)。
- `PlayerEngine` 和 `PlaybackPipeline` 通过 `SdkPlaybackAdapter` 调用 SDK。`QtRhiVideoPresenter` 缓存最新一帧，在 GUI 线程向当前 `FFmpegSurface` 提交，场景图负责绘制。

会话生命周期、线程边界和回归测试命令见[播放执行流程](plugins/PlayPlugin/PlayPluginExecutionFlow.md)。

### QML 类型注册

| 类型 | 所属模块 | 注册方式 | QML 用法 |
|---|---|---|---|
| `AppController` | `PluginBased 1.0` | `QML_SINGLETON` | `AppController.quit()` |
| `PluginManager` | `PluginBased 1.0` | `QML_SINGLETON` | `PluginManager.pluginCount` |
| `PlayerEngine` | `PlayPlugin 1.0` | `QML_ELEMENT` | `PlaybackContext.session.engine` |
| `PlaylistModel` | `PlayPlugin 1.0` | `QML_ELEMENT` | `PlaybackContext.session.playlist` |
| `FFmpegSurface` | `PlayPlugin 1.0` | `QML_ELEMENT` | 播放器视频输出项 |
| `PlaybackContext` | `PlayPlugin 1.0` | `QML_SINGLETON` | `session` 在初始化前和关闭时为空 |
| `PlayPluginSession` | `PlayPlugin 1.0` | `QML_UNCREATABLE` | `PlaybackContext.session`，由插件创建 |
| `MediaInfo` | `PlayPlugin 1.0` | `QML_UNCREATABLE` | 只读，由 C++ 创建 |

### Crash 捕获

| 平台 | 机制 | 产物 |
|---|---|---|
| Windows | `SetUnhandledExceptionFilter` + `MiniDumpWriteDump` | `dumps/crash_YYYYMMDD_HHMMSS.dmp` |
| Linux / macOS | `signal(SIGSEGV/SIGABRT)` + backtrace | `dumps/crash_YYYYMMDD_HHMMSS.log` |

---

## 开发插件

`IAppPlugin` 是宿主加载插件的唯一接口，负责元信息、生命周期、主页卡片和可选 QML 页面。插件可以在内部实现自己的业务能力；宿主不会为播放器、转码器或其他具体领域定义专用插件接口。

推荐使用可视化生成器创建插件骨架：

```bash
cmake --build build --target PluginGeneratorApp --parallel
./build/tools/plugin_generator/PluginGeneratorApp
```

在界面中填写插件名、显示名、描述、文字图标、可选图片图标和输出目录，并选择插件类型。选择图片图标时，生成器会把图片复制到插件 `assets/` 目录并嵌入 Qt resource；未选择图片时会使用文字图标作为卡片 fallback。

生成器会默认生成插件内置多语言结构：

- `translations/<PluginName>_zh_CN.ts`
- `qt_add_translations(<PluginName> ... RESOURCE_PREFIX "/<PluginName>/i18n")`
- `translationResourcePaths()` override
- C++ 卡片标题/描述使用 `tr(...)`
- QML 可见文本使用 `qsTr(...)`

| 类型 | 说明 |
|---|---|
| 带 QML 页面 | 生成 `qml/<PluginName>View.qml`，首页卡片点击后会打开插件页面 |
| No-QML 后台插件 | 只生成 C++ 插件骨架，不提供可打开页面 |

生成后的目录复制或直接生成到 `plugins/` 下即可。项目通过根目录 `plugins.json` 控制哪些插件参与构建和运行时加载；新增插件默认不会被编译或加载，确认要启用后把插件目录名加入清单，再重新配置/构建。

```json
{
    "plugins": [
        "DummyPlugin",
        "PlayPlugin",
        "MyPlugin"
    ]
}
```

手工创建插件时需要保持以下约定：

1. 在 `plugins/` 下新建目录，`CMakeLists.txt` 使用 `add_library(MyPlugin MODULE ...)`
2. 将插件目录名加入根目录 `plugins.json`
3. 插件继承 `IAppPlugin`，在类声明中加入：
   ```cpp
   Q_OBJECT
   Q_INTERFACES(IAppPlugin)
   Q_PLUGIN_METADATA(IID IAppPlugin_IID FILE "MyPlugin.json")
   ```
4. 插件实现元信息、生命周期和可选 QML 页面：
   ```cpp
   QString id() const override { return "my-plugin"; }
   QString name() const override { return "MyPlugin"; }
   QString version() const override { return "1.0.0"; }
   QString description() const override { return tr("我的插件"); }

   bool initialize() override;
   void shutdown() override;

   bool hasQmlUI() const override { return true; }
   QUrl qmlComponentUrl() const override {
       return QUrl(QStringLiteral("qrc:/MyPlugin/qml/MyPluginView.qml"));
   }

   QStringList translationResourcePaths(const QString& languageName) const override;
   ```
   ```cpp
   QStringList MyPlugin::translationResourcePaths(const QString& languageName) const
   {
       if (languageName == QStringLiteral("zh_CN"))
           return { QStringLiteral(":/MyPlugin/i18n/MyPlugin_zh_CN.qm") };

       return {};
   }
   ```
5. 编写插件元数据文件：
   ```json
   {
     "IID": "com.pluginbased.IAppPlugin/1.0",
     "MetaData": {
       "schemaVersion": 1,
       "apiVersion": 1,
       "abiVersion": 2,
       "id": "my-plugin",
       "name": "MyPlugin",
       "version": "1.0.0",
       "description": "我的插件",
       "hasQml": true
     }
   }
   ```
6. 在插件 `CMakeLists.txt` 中编译插件自己的翻译资源：
   ```cmake
   qt_add_translations(MyPlugin
       TS_FILES
           "${CMAKE_CURRENT_SOURCE_DIR}/translations/MyPlugin_zh_CN.ts"
       RESOURCE_PREFIX "/MyPlugin/i18n"
   )
   ```
7. 编译后插件产物和同名 JSON 放入 `build/plugins/`，`PluginManager::loadAll()` 启动时只加载根目录 `plugins.json` 中列出的插件。

宿主会在实例化动态库前校验插件 JSON：`IID`、`schemaVersion`、`apiVersion`、`abiVersion`、`id`、`name`、`version`、`description`、`hasQml` 都必须有效；`name` 必须与 `plugins.json` 中的插件名一致。`apiVersion` 或 `abiVersion` 与宿主不匹配时，插件会被拒绝加载，但不会影响其他插件。

参考实现：`plugins/DummyPlugin/`
