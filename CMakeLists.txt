cmake_minimum_required(VERSION 3.24)
project(PluginBased VERSION 1.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

if(MSVC)
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
endif()

option(PLUGINBASED_OFFICIAL_BUILD "Require clean, matching tagged source" OFF)
set(PLUGINBASED_EXPECTED_TAG "" CACHE STRING "Expected vMAJOR.MINOR.PATCH release tag")

find_package(Qt6 6.8.3 EXACT REQUIRED COMPONENTS Core Gui Quick QuickControls2 Multimedia ShaderTools Test LinguistTools)
qt_standard_project_setup(REQUIRES 6.8)

find_package(spdlog REQUIRED)   # 可来自 vcpkg、conan 或系统安装

include(CTest)

if(BUILD_TESTING)
    add_library(PluginBasedTestConfig INTERFACE)
    target_compile_options(PluginBasedTestConfig INTERFACE
        $<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>
        $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-UNDEBUG>
    )

    function(pluginbased_enable_test_assertions)
        foreach(_test_target ${ARGN})
            target_link_libraries(${_test_target} PRIVATE PluginBasedTestConfig)
        endforeach()
    endfunction()
endif()

# ── FFmpeg（通过 vcpkg + pkg-config）─────────────────────────────────────────
# 安装：vcpkg install ffmpeg[avcodec,avformat,avutil,swresample,swscale] pkgconf
# 或直接在 vcpkg.json 中声明依赖后 cmake 自动安装（manifest 模式）
#
# pkg_check_modules 的 IMPORTED_TARGET 参数会自动创建 PkgConfig::<NAME> target，
# 包含正确的 include 路径、库链接、编译选项，无需手动维护 FindFFmpeg.cmake。
find_package(PkgConfig REQUIRED)

pkg_check_modules(AVFORMAT   REQUIRED IMPORTED_TARGET libavformat)
pkg_check_modules(AVCODEC    REQUIRED IMPORTED_TARGET libavcodec)
pkg_check_modules(AVFILTER   REQUIRED IMPORTED_TARGET libavfilter)
pkg_check_modules(AVUTIL     REQUIRED IMPORTED_TARGET libavutil)
pkg_check_modules(SWSCALE    REQUIRED IMPORTED_TARGET libswscale)
pkg_check_modules(SWRESAMPLE REQUIRED IMPORTED_TARGET libswresample)

if(APPLE)
    # macOS 上 pkgconf + 静态 FFmpeg 可能把裸 framework 名写入
    # INTERFACE_LINK_OPTIONS，导致 clang 把它们当作输入文件而不是
    # "-framework Foo" 参数。正确的 framework 依赖仍保留在导入库里，
    # 因此这里清空有问题的链接选项。
    foreach(_ffmpeg_target
            PkgConfig::AVFORMAT
            PkgConfig::AVCODEC
            PkgConfig::AVFILTER
            PkgConfig::AVUTIL
            PkgConfig::SWSCALE
            PkgConfig::SWRESAMPLE)
        set_property(TARGET ${_ffmpeg_target} PROPERTY INTERFACE_LINK_OPTIONS "")
    endforeach()
endif()

# 创建聚合 INTERFACE target FFmpeg::all，业务代码只需链接这一个
# 和 spdlog::spdlog、Qt6::Core 的使用风格保持一致
add_library(FFmpeg::all INTERFACE IMPORTED)
target_link_libraries(FFmpeg::all INTERFACE
    PkgConfig::AVFORMAT
    PkgConfig::AVCODEC
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
    PkgConfig::SWRESAMPLE
)

add_library(FFmpeg::avfilter INTERFACE IMPORTED)
target_link_libraries(FFmpeg::avfilter INTERFACE
    PkgConfig::AVFILTER
    PkgConfig::AVUTIL
)

message(STATUS "FFmpeg avformat : ${AVFORMAT_VERSION}")
message(STATUS "FFmpeg avcodec  : ${AVCODEC_VERSION}")
message(STATUS "FFmpeg avutil   : ${AVUTIL_VERSION}")

if(WIN32)
    set(DUMP_LIBS dbghelp)
endif()

# # ── macOS RPATH 设置 ──────────────────────────────────────────
# # 让所有 SHARED/MODULE 库在构建时就带上正确的 install_name，
# # macdeployqt 才能解析 @rpath/Qt*.framework 并正确打包。
# #
# # CMAKE_MACOSX_RPATH ON：
# #   每个 dylib/so 的 install_name 使用 @rpath/<libname>（相对路径），
# #   而非绝对的构建目录路径。
# #
# # CMAKE_BUILD_RPATH：
# #   构建期 rpath，指向 Qt 安装目录内的 lib/，让开发期直接运行 .app 有效。
# #   从 Qt6_DIR 推导（Qt6_DIR 通常是 .../Qt/6.x.x/macos/lib/cmake/Qt6）。
# #
# # CMAKE_INSTALL_RPATH：
# #   install/打包后的 rpath，使用 @executable_path/../Frameworks，
# #   让 macdeployqt 把 Qt.framework 拷进 bundle 后能被找到。
# if(APPLE)
#     set(CMAKE_MACOSX_RPATH ON)

#     # 从 Qt6_DIR 推导 Qt lib 目录（开发期 rpath）
#     if(DEFINED Qt6_DIR)
#         get_filename_component(_qt_lib_dir "${Qt6_DIR}/../../.." ABSOLUTE)
#         set(CMAKE_BUILD_RPATH "${_qt_lib_dir}")
#     endif()

#     # 发布期 rpath：@executable_path/../Frameworks（macdeployqt 标准位置）
#     set(CMAKE_INSTALL_RPATH "@executable_path/../Frameworks")
#     set(CMAKE_INSTALL_RPATH_USE_LINK_PATH OFF)
# endif()

add_subdirectory(logger)
add_subdirectory(plugin)
add_subdirectory(core)
add_subdirectory(sdk/media_core)
add_subdirectory(sdk/media_playback_runtime)
add_subdirectory(sdk/media_audio_ffmpeg)
add_subdirectory(sdk/media_playback_session)
# PlayPlugin links these static libraries into a loadable module.
set_target_properties(
    media_sdk_core media_sdk_playback_runtime media_sdk_audio_ffmpeg media_sdk_playback_session
    PROPERTIES POSITION_INDEPENDENT_CODE ON
)
add_subdirectory(tools/video_benchmark)
if(APPLE)
    add_subdirectory(sdk/media_platform_audio_macos)
endif()

# ── UI 组件库：独立仓库，通过 FetchContent 引入 ───────────────
# 告知组件库把 qmldir 和插件输出到本项目的构建目录，
# 确保运行时 QML 引擎能通过 QML_IMPORT_PATH 找到它们。
set(QTC_QML_OUTPUT_BASE "${CMAKE_BINARY_DIR}" CACHE PATH "" FORCE)
include(FetchContent)
if(MSVC)
    set_target_properties(PluginBasedLogger PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS ON)
    get_target_property(_qt_core_type Qt6::Core TYPE)
    if(_qt_core_type STREQUAL "SHARED_LIBRARY")
        # Populate only. Build the DLLs from a copy with explicit API exports.
        set(_qtc_fetch_only SOURCE_SUBDIR pluginbased-fetch-only)
    endif()
endif()
FetchContent_Declare(
    QtQuickComponents
    GIT_REPOSITORY https://github.com/Zacus/QtQuickComponents.git
    GIT_TAG e91f737666f9cfc8472a40de01f660a0bd8019fb
    ${_qtc_fetch_only}
)
# The host owns the Qt version/policy baseline. Prevent the embedded project
# from replacing it with qt_standard_project_setup()'s version-agnostic default.
set(QT_NO_STANDARD_PROJECT_SETUP ON)
FetchContent_MakeAvailable(QtQuickComponents)
FetchContent_GetProperties(QtQuickComponents
    SOURCE_DIR PLUGINBASED_QTC_SOURCE_DIR BINARY_DIR _qtc_binary_dir)
if(_qtc_fetch_only)
    include(cmake/QtQuickComponentsMsvc.cmake)
    pluginbased_add_qtc_dll("${PLUGINBASED_QTC_SOURCE_DIR}" "${_qtc_binary_dir}")
endif()
unset(QT_NO_STANDARD_PROJECT_SETUP)

set(PLUGINBASED_THEME_SOURCE_DIR "${PLUGINBASED_QTC_SOURCE_DIR}/themes")
set(PLUGINBASED_THEME_OUTPUT_DIR "${CMAKE_BINARY_DIR}/themes")
if(NOT IS_DIRECTORY "${PLUGINBASED_THEME_SOURCE_DIR}")
    message(FATAL_ERROR "QtQuickComponents theme directory not found: ${PLUGINBASED_THEME_SOURCE_DIR}")
endif()

file(MAKE_DIRECTORY "${PLUGINBASED_THEME_OUTPUT_DIR}")
# QtQuickComponents already copies the same JSON files into this directory.
# Keep the host target without letting two parallel commands overwrite them.
add_custom_target(PluginBased_copy_themes ALL)
add_dependencies(PluginBased_copy_themes QtQuickComponents_copy_themes)
install(DIRECTORY "${PLUGINBASED_THEME_OUTPUT_DIR}/"
    DESTINATION "themes"
    FILES_MATCHING PATTERN "*.json"
)

add_subdirectory(tools/plugin_generator)

set(PLUGIN_MANIFEST "${CMAKE_SOURCE_DIR}/plugins.json")
if(NOT EXISTS "${PLUGIN_MANIFEST}")
    message(FATAL_ERROR "Plugin manifest not found: ${PLUGIN_MANIFEST}")
endif()
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/plugins")
configure_file(${PLUGIN_MANIFEST} "${CMAKE_BINARY_DIR}/plugins.json" COPYONLY)
install(FILES "${PLUGIN_MANIFEST}" DESTINATION ".")

file(READ "${PLUGIN_MANIFEST}" PLUGIN_MANIFEST_CONTENT)
string(JSON PLUGIN_COUNT ERROR_VARIABLE PLUGIN_JSON_ERROR
    LENGTH "${PLUGIN_MANIFEST_CONTENT}" plugins)
if(PLUGIN_JSON_ERROR)
    message(FATAL_ERROR "Invalid plugin manifest ${PLUGIN_MANIFEST}: ${PLUGIN_JSON_ERROR}")
endif()

if(PLUGIN_COUNT GREATER 0)
    math(EXPR PLUGIN_LAST_INDEX "${PLUGIN_COUNT} - 1")
    foreach(_plugin_index RANGE 0 ${PLUGIN_LAST_INDEX})
        string(JSON _plugin_name ERROR_VARIABLE PLUGIN_JSON_ERROR
            GET "${PLUGIN_MANIFEST_CONTENT}" plugins ${_plugin_index})
        if(PLUGIN_JSON_ERROR)
            message(FATAL_ERROR "Invalid plugin entry at index ${_plugin_index}: ${PLUGIN_JSON_ERROR}")
        endif()
        if(_plugin_name STREQUAL "" OR _plugin_name MATCHES "[/\\\\]" OR _plugin_name MATCHES "\\.\\.")
            message(FATAL_ERROR "Invalid plugin name in manifest: '${_plugin_name}'")
        endif()

        set(_plugin_dir "${CMAKE_SOURCE_DIR}/plugins/${_plugin_name}")
        if(NOT IS_DIRECTORY "${_plugin_dir}")
            message(FATAL_ERROR "Plugin directory listed in manifest does not exist: ${_plugin_dir}")
        endif()
        if(NOT EXISTS "${_plugin_dir}/CMakeLists.txt")
            message(FATAL_ERROR "Plugin listed in manifest has no CMakeLists.txt: ${_plugin_dir}")
        endif()
        if(NOT EXISTS "${_plugin_dir}/${_plugin_name}.json")
            message(FATAL_ERROR "Plugin listed in manifest has no metadata JSON: ${_plugin_dir}/${_plugin_name}.json")
        endif()

        add_subdirectory("${_plugin_dir}")
        configure_file("${_plugin_dir}/${_plugin_name}.json"
            "${CMAKE_BINARY_DIR}/plugins/${_plugin_name}.json"
            COPYONLY)
        if(APPLE)
            install(FILES "${_plugin_dir}/${_plugin_name}.json"
                DESTINATION "$<TARGET_BUNDLE_DIR:PluginBasedApp>/Contents/PlugIns")
        else()
            install(FILES "${_plugin_dir}/${_plugin_name}.json"
                DESTINATION plugins)
        endif()
    endforeach()
endif()

add_subdirectory(app)
add_dependencies(PluginBasedApp PluginBased_copy_themes)

if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)

    add_test(NAME playplugin_regression_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_regression_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME playplugin_architecture_decoupling_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_architecture_decoupling_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME playplugin_surface_decoupling_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_surface_decoupling_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME playplugin_video_renderer_scheduler_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_video_renderer_scheduler_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME playplugin_qt_playback_adapter_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_qt_playback_adapter_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME playplugin_bplus_completion_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_bplus_completion_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME media_sdk_core_architecture_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/media_sdk_core_architecture_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME video_benchmark_tool_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/video_benchmark_tool_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME media_sdk_playback_runtime_architecture_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/media_sdk_playback_runtime_architecture_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME media_sdk_playback_session_architecture_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/media_sdk_playback_session_architecture_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME playplugin_qt_rhi_presenter_architecture_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/playplugin_qt_rhi_presenter_architecture_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME plugin_generator_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/plugin_generator_checks.py" --source-only
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME host_plugin_generator_decoupling_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/host_plugin_generator_decoupling_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME ci_ctest_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/ci_ctest_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME i18n_architecture_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/i18n_architecture_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME deploy_packaging_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/deploy_packaging_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME build_info_generation_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/build_info_generation_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_executable(BuildInfoTest
        tests/tst_build_info.cpp
    )
    target_compile_definitions(BuildInfoTest PRIVATE
        PLUGINBASED_TEST_VERSION="${PROJECT_VERSION}"
    )
    target_link_libraries(BuildInfoTest PRIVATE
        Qt6::Core
        Qt6::Test
        PluginBasedBuildInfo
    )
    add_test(NAME build_info
        COMMAND $<TARGET_FILE:BuildInfoTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    pluginbased_enable_test_assertions(BuildInfoTest)
    add_test(NAME build_info_cli
        COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_SOURCE_DIR}/tests/build_info_cli_checks.py"
                --app $<TARGET_FILE:PluginBasedApp>
                --json "${CMAKE_BINARY_DIR}/build-info.json"
                --version "${PROJECT_VERSION}"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    if(APPLE)
        add_test(NAME native_version_metadata
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_SOURCE_DIR}/tests/native_version_metadata_checks.py"
                    --app-bundle $<TARGET_BUNDLE_DIR:PluginBasedApp>
                    --version "${PROJECT_VERSION}"
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
        )
    endif()
    add_executable(PluginMetadataValidatorTest
        tests/tst_plugin_metadata_validator.cpp
        core/PluginMetadataValidator.cpp
    )
    target_include_directories(PluginMetadataValidatorTest PRIVATE
        "${CMAKE_SOURCE_DIR}/core"
        "${CMAKE_SOURCE_DIR}/plugin"
    )
    target_link_libraries(PluginMetadataValidatorTest PRIVATE
        Qt6::Core
        Qt6::Test
        PluginBasedPlugin
    )
    add_test(NAME plugin_metadata_validator
        COMMAND $<TARGET_FILE:PluginMetadataValidatorTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_executable(PluginDiscoveryTest
        tests/tst_plugin_discovery.cpp
        core/PluginDiscovery.cpp
    )
    target_include_directories(PluginDiscoveryTest PRIVATE
        "${CMAKE_SOURCE_DIR}/core"
    )
    target_link_libraries(PluginDiscoveryTest PRIVATE
        Qt6::Core
        Qt6::Test
    )
    add_test(NAME plugin_discovery
        COMMAND $<TARGET_FILE:PluginDiscoveryTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set(PLAYPLUGIN_TEST_PLUGIN_ROOT "${CMAKE_SOURCE_DIR}/plugins")
    add_executable(PlayPluginPresenterTest
        tests/tst_playplugin_presenter.cpp
        tests/fakes/playplugin/video/FFmpegSurface.h
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src/playback/QtRhiVideoPresenter.cpp"
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src/playback/SdkVideoFrameBridge.cpp"
    )
    target_include_directories(PlayPluginPresenterTest PRIVATE
        "${CMAKE_SOURCE_DIR}/tests/fakes/playplugin"
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src"
        "${CMAKE_SOURCE_DIR}/sdk/media_core/src"
    )
    target_link_libraries(PlayPluginPresenterTest PRIVATE
        Qt6::Core
        Qt6::Test
        media_sdk::playback_runtime
        media_sdk::core
        FFmpeg::all
    )
    if(APPLE)
        target_link_libraries(PlayPluginPresenterTest PRIVATE "-framework CoreVideo")
    endif()
    pluginbased_enable_test_assertions(PlayPluginPresenterTest)
    add_test(NAME playplugin_presenter COMMAND PlayPluginPresenterTest)
    set_tests_properties(playplugin_presenter PROPERTIES TIMEOUT 30)

    add_executable(PlayPluginPlaybackCompletionTest
        tests/tst_playplugin_playback_completion.cpp
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src/playback/PlaybackCompletionTracker.cpp"
    )
    target_include_directories(PlayPluginPlaybackCompletionTest PRIVATE
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src"
    )
    target_link_libraries(PlayPluginPlaybackCompletionTest PRIVATE
        Qt6::Core
        Qt6::Test
    )
    add_test(NAME playplugin_playback_completion
        COMMAND $<TARGET_FILE:PlayPluginPlaybackCompletionTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_executable(PlayPluginPlaybackSeekTest
        tests/tst_playplugin_playback_seek.cpp
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src/playback/PlaybackSeek.cpp"
    )
    target_include_directories(PlayPluginPlaybackSeekTest PRIVATE
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src"
    )
    target_link_libraries(PlayPluginPlaybackSeekTest PRIVATE
        Qt6::Core
        Qt6::Test
    )
    add_test(NAME playplugin_playback_seek
        COMMAND $<TARGET_FILE:PlayPluginPlaybackSeekTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    pluginbased_enable_test_assertions(PlayPluginPlaybackSeekTest)
    add_executable(PlayPluginPendingSeekRequestsTest
        tests/tst_playplugin_pending_seek_requests.cpp
    )
    target_include_directories(PlayPluginPendingSeekRequestsTest PRIVATE
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src"
    )
    target_link_libraries(PlayPluginPendingSeekRequestsTest PRIVATE
        Qt6::Core
        Qt6::Test
    )
    add_test(NAME playplugin_pending_seek_requests
        COMMAND $<TARGET_FILE:PlayPluginPendingSeekRequestsTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_executable(PlayPluginSdkPlaybackAdapterTest
        tests/tst_playplugin_sdk_playback_adapter.cpp
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src/playback/SdkPlaybackAdapter.cpp"
    )
    target_include_directories(PlayPluginSdkPlaybackAdapterTest PRIVATE
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src"
        "${CMAKE_SOURCE_DIR}/logger"
    )
    target_link_libraries(PlayPluginSdkPlaybackAdapterTest PRIVATE
        Qt6::Core
        Qt6::Test
        media_sdk::playback_session
        media_sdk::playback_runtime
        PluginBasedLogger
        FFmpeg::all
    )
    add_test(NAME playplugin_sdk_playback_adapter
        COMMAND $<TARGET_FILE:PlayPluginSdkPlaybackAdapterTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_executable(PlayPluginVideoFrameBridgeTest
        tests/tst_playplugin_video_frame_bridge.cpp
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src/playback/SdkVideoFrameBridge.cpp"
    )
    target_include_directories(PlayPluginVideoFrameBridgeTest PRIVATE
        "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src"
        "${CMAKE_SOURCE_DIR}/sdk/media_core/src"
    )
    target_link_libraries(PlayPluginVideoFrameBridgeTest PRIVATE
        Qt6::Core
        media_sdk::core
        FFmpeg::all
    )
    if(APPLE)
        target_link_libraries(PlayPluginVideoFrameBridgeTest PRIVATE
            "-framework CoreVideo"
        )
    endif()
    add_test(NAME playplugin_video_frame_bridge
        COMMAND $<TARGET_FILE:PlayPluginVideoFrameBridgeTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    set(PLAYPLUGIN_TEST_SRC "${PLAYPLUGIN_TEST_PLUGIN_ROOT}/PlayPlugin/src")
    add_library(PlayPluginQtAudioTestSupport STATIC "${PLAYPLUGIN_TEST_SRC}/playback/QtAudioOutput.cpp")
    target_include_directories(PlayPluginQtAudioTestSupport PUBLIC "${PLAYPLUGIN_TEST_SRC}")
    target_link_libraries(PlayPluginQtAudioTestSupport PUBLIC Qt6::Multimedia media_sdk::playback_runtime)

    add_executable(PlayPluginQtAudioOutputTest tests/tst_playplugin_qt_audio_output.cpp)
    target_link_libraries(PlayPluginQtAudioOutputTest PRIVATE PlayPluginQtAudioTestSupport Qt6::Test)
    pluginbased_enable_test_assertions(PlayPluginQtAudioOutputTest)
    add_test(NAME playplugin_qt_audio_output COMMAND PlayPluginQtAudioOutputTest)
    set_tests_properties(playplugin_qt_audio_output PROPERTIES TIMEOUT 30)

    function(add_playplugin_playback_test target test_name source)
        add_executable(${target}
            ${source}
            tests/fakes/playplugin/video/FFmpegSurface.h
            "${PLAYPLUGIN_TEST_SRC}/model/MediaInfo.h"
            "${PLAYPLUGIN_TEST_SRC}/playback/PlayerEngine.cpp"
            "${PLAYPLUGIN_TEST_SRC}/playback/PlaybackPipeline.cpp"
            "${PLAYPLUGIN_TEST_SRC}/playback/PlaybackSeek.cpp"
            "${PLAYPLUGIN_TEST_SRC}/playback/PlaybackCompletionTracker.cpp"
            "${PLAYPLUGIN_TEST_SRC}/playback/SdkPlaybackAdapter.cpp"
            "${PLAYPLUGIN_TEST_SRC}/playback/QtRhiVideoPresenter.cpp"
            "${PLAYPLUGIN_TEST_SRC}/playback/SdkVideoFrameBridge.cpp"
        )
        target_include_directories(${target} PRIVATE
            "${CMAKE_SOURCE_DIR}/tests/fakes/playplugin"
            "${PLAYPLUGIN_TEST_SRC}"
            "${CMAKE_SOURCE_DIR}/sdk/media_core/src"
        )
        target_link_libraries(${target} PRIVATE
            Qt6::Core Qt6::Test Qt6::Qml PluginBasedPlugin PluginBasedLogger
            media_sdk::playback_session media_sdk::audio_ffmpeg FFmpeg::all
        )
        if(APPLE)
            target_link_libraries(${target} PRIVATE
                media_sdk::platform_audio_macos "-framework CoreVideo")
        else()
            target_link_libraries(${target} PRIVATE PlayPluginQtAudioTestSupport)
        endif()
        pluginbased_enable_test_assertions(${target})
        add_test(NAME ${test_name} COMMAND ${target})
        set_tests_properties(${test_name} PROPERTIES TIMEOUT 30)
    endfunction()
    add_playplugin_playback_test(PlayPluginPlaybackTest playplugin_playback tests/tst_playplugin_playback.cpp)

    add_playplugin_playback_test(PlayPluginQtAudioIntegrationTest playplugin_qt_audio_integration
        tests/tst_playplugin_qt_audio_integration.cpp)
    target_sources(PlayPluginQtAudioIntegrationTest PRIVATE
        "${PLAYPLUGIN_TEST_SRC}/playback/PlayPluginSession.cpp"
        "${PLAYPLUGIN_TEST_SRC}/model/PlaylistModel.cpp")
    target_compile_definitions(PlayPluginQtAudioIntegrationTest PRIVATE PLAYPLUGIN_TEST_QT_AUDIO)
    if(APPLE)
        target_link_libraries(PlayPluginQtAudioIntegrationTest PRIVATE PlayPluginQtAudioTestSupport)
    endif()
    set_tests_properties(playplugin_qt_audio_integration PROPERTIES TIMEOUT 45)

    add_playplugin_playback_test(PlayPluginSessionTest playplugin_session tests/tst_playplugin_session.cpp)
    target_sources(PlayPluginSessionTest PRIVATE
        "${PLAYPLUGIN_TEST_SRC}/../PlayPlugin.cpp"
        "${PLAYPLUGIN_TEST_SRC}/playback/PlaybackContext.cpp"
        "${PLAYPLUGIN_TEST_SRC}/playback/PlayPluginSession.cpp"
        "${PLAYPLUGIN_TEST_SRC}/model/PlaylistModel.cpp"
    )

    add_executable(PluginPageLifecycleTest tests/tst_plugin_page_lifecycle.cpp)
    target_compile_definitions(PluginPageLifecycleTest PRIVATE
        TEST_QML_DIR="${CMAKE_SOURCE_DIR}/tests/qml"
    )
    target_link_libraries(PluginPageLifecycleTest PRIVATE
        Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::Test
    )
    pluginbased_enable_test_assertions(PluginPageLifecycleTest)
    add_test(NAME plugin_page_lifecycle COMMAND PluginPageLifecycleTest)
    set_tests_properties(plugin_page_lifecycle PROPERTIES
        ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45
    )

    if(TARGET PlayPlugin)
        add_executable(PlayPluginNavigationTest tests/tst_playplugin_navigation.cpp)
        target_compile_definitions(PlayPluginNavigationTest PRIVATE
            PLAYPLUGIN_LIBRARY="$<TARGET_FILE:PlayPlugin>"
            TEST_BUILD_DIR="${CMAKE_BINARY_DIR}"
            TEST_SOURCE_DIR="${CMAKE_SOURCE_DIR}"
        )
        target_link_libraries(PlayPluginNavigationTest PRIVATE
            Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2 Qt6::Test
            PluginBasedPlugin PluginBasedLogger QtQuickComponents
        )
        add_dependencies(PlayPluginNavigationTest PlayPlugin PluginBased_copy_themes)
        pluginbased_enable_test_assertions(PlayPluginNavigationTest)
        add_test(NAME playplugin_navigation COMMAND PlayPluginNavigationTest)
        set_tests_properties(playplugin_navigation PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 45
        )
    endif()

    add_test(NAME app_theme_service_checks
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_SOURCE_DIR}/tests/app_theme_service_checks.py"
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    add_test(NAME plugin_generator_backend_smoke
        COMMAND $<TARGET_FILE:PluginGeneratorBackendSmokeTest>
        WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
    )
    pluginbased_enable_test_assertions(
        PluginMetadataValidatorTest
        PluginDiscoveryTest
        PlayPluginPlaybackCompletionTest
        PlayPluginPendingSeekRequestsTest
        PlayPluginSdkPlaybackAdapterTest
        PlayPluginVideoFrameBridgeTest
    )
    if(WIN32)
        # A plain Qt kit is not on PATH. Resolve the DLL directories per configuration.
        get_property(_host_tests DIRECTORY PROPERTY TESTS)
        set_property(TEST ${_host_tests} APPEND PROPERTY ENVIRONMENT_MODIFICATION
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:Qt6::Core>"
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:PluginBasedLogger>"
            "PATH=path_list_prepend:$<TARGET_FILE_DIR:QtQuickComponents>"
        )
    endif()
endif()
