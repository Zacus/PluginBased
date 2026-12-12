add_library(PluginBasedBuildInfo STATIC
    BuildInfo.h
    BuildInfo.cpp
)
target_link_libraries(PluginBasedBuildInfo PUBLIC Qt6::Core)
target_include_directories(PluginBasedBuildInfo PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")

include("${CMAKE_SOURCE_DIR}/cmake/PluginBasedBuildInfo.cmake")
pluginbased_attach_build_info(PluginBasedBuildInfo)

qt_add_executable(PluginBasedApp
    main.cpp
    AppConfig.h
    AppConfig.cpp
    AppLanguageService.h
    AppLanguageService.cpp
    AppThemeService.h
    AppThemeService.cpp
    PluginPathResolver.h
    PluginPathResolver.cpp
    CrashHandler.h
    CrashHandler.cpp
)

if(WIN32)
    configure_file(version.rc.in "${CMAKE_CURRENT_BINARY_DIR}/version.rc" @ONLY)
    target_sources(PluginBasedApp PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/version.rc")
endif()

# ENABLE_EXPORTS 会在链接时加入 -rdynamic（Linux）/ -Wl,-export_dynamic（macOS）
# 将主程序所有非 static 符号导出到动态符号表，
# 使运行时 dlopen 的插件 .so 能直接解析 PluginManager 等宿主符号。
set_target_properties(PluginBasedApp PROPERTIES
    ENABLE_EXPORTS    ON
    WIN32_EXECUTABLE  TRUE
    MACOSX_BUNDLE     TRUE
    MACOSX_BUNDLE_GUI_IDENTIFIER "com.pluginbased.app"
    MACOSX_BUNDLE_BUNDLE_NAME "PluginBased"
    MACOSX_BUNDLE_SHORT_VERSION_STRING "${PROJECT_VERSION}"
    MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
)

# ── PluginBased 1.0 QML 模块（宿主基础设施层）────────────────────
# SOURCES 放入带 QML_ELEMENT/QML_SINGLETON 宏的类，让 qmltyperegistrar 生成类型注册代码。
# AppController 和 PluginManager 都是 QML_ELEMENT，放在这里编译一次即可。
qt_add_qml_module(PluginBasedApp
    URI     "PluginBased"
    VERSION 1.0
    RESOURCE_PREFIX "/"
    OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/PluginBased"
    QML_FILES
        qml/main.qml
        qml/PluginPage.qml
        qml/HomePanel.qml
        qml/AboutDialog.qml
    SOURCES
        AppController.h     AppController.cpp
        PluginPathResolver.h PluginPathResolver.cpp
        ../core/PluginManager.h  ../core/PluginManager.cpp
        ../core/PluginDiscovery.h  ../core/PluginDiscovery.cpp
        ../core/PluginMetadataValidator.h  ../core/PluginMetadataValidator.cpp
)

qt_add_translations(PluginBasedApp
    TS_FILES
        "${CMAKE_SOURCE_DIR}/translations/pluginbased_zh_CN.ts"
    RESOURCE_PREFIX "/i18n"
)

target_include_directories(PluginBasedApp PRIVATE
    ${CMAKE_SOURCE_DIR}/core        # PluginManager.h
    ${CMAKE_SOURCE_DIR}/plugin      # IAppPlugin.h
    # logger/ 头文件已由 PluginBasedLogger PUBLIC include_directories 传递，无需手动列出
)

target_link_libraries(PluginBasedApp PRIVATE
    Qt6::Core
    Qt6::Gui
    Qt6::Quick
    Qt6::QuickControls2
    Qt6::Multimedia
    PluginBasedLogger               # Logger 与 AppLog QML 模块
    PluginBasedPlugin               # IAppPlugin 接口（INTERFACE）
    PluginBasedCore                 # PluginManager.h 头文件路径（INTERFACE）
    PluginBasedBuildInfo
    QtQuickComponents
    ${DUMP_LIBS}
)

# CMAKE_BINARY_DIR 下同时存在：
#   PluginBased/qmldir   宿主模块 (PluginBased 1.0)
#   PlayPlugin/qmldir    插件模块 (PlayPlugin 1.0)
#   AppLog/qmldir        日志模块 (AppLog 1.0)
# addImportPath 一次覆盖所有模块。
target_compile_definitions(PluginBasedApp PRIVATE
    QML_IMPORT_PATH="${CMAKE_BINARY_DIR}"
)

if(WIN32)
    target_compile_definitions(PluginBasedApp PRIVATE PLATFORM_WINDOWS)
elseif(UNIX)
    target_compile_definitions(PluginBasedApp PRIVATE PLATFORM_POSIX)
endif()

# # ── 安装规则 ────────────────────────────────────────────────────────────────
# # cmake --install 时写入 CMAKE_INSTALL_RPATH，自动替换构建期 rpath，
# # 无需事后 install_name_tool（修改二进制会破坏代码签名）。
# if(APPLE)
#     # macOS：整个 .app bundle 安装到 prefix 根目录
#     install(TARGETS PluginBasedApp
#         BUNDLE DESTINATION .
#     )
#     # QML 模块目录 → Contents/Resources/qml/
#     # main.cpp 在 bundle 下搜索 Contents/Resources/qml/ 作为导入路径
#     foreach(mod AppLog PluginBased PlayPlugin)
#         install(DIRECTORY "${CMAKE_BINARY_DIR}/${mod}"
#             DESTINATION "$<TARGET_BUNDLE_DIR:PluginBasedApp>/Contents/Resources/qml"
#         )
#     endforeach()
#     # QuickUI（QtQuickComponents）QML 模块目录
#     install(DIRECTORY "${CMAKE_BINARY_DIR}/QuickUI"
#         DESTINATION "$<TARGET_BUNDLE_DIR:PluginBasedApp>/Contents/Resources/qml"
#     )
# else()
#     # Linux / Windows：可执行文件安装到 bin/
#     install(TARGETS PluginBasedApp
#         RUNTIME DESTINATION bin
#     )
#     # QML 模块目录 → bin/qml/（main.cpp 搜索 appDir + "/qml"）
#     foreach(mod AppLog PluginBased PlayPlugin)
#         install(DIRECTORY "${CMAKE_BINARY_DIR}/${mod}"
#             DESTINATION "bin/qml"
#         )
#     endforeach()
#     install(DIRECTORY "${CMAKE_BINARY_DIR}/QuickUI"
#         DESTINATION "bin/qml"
#     )
# endif()
