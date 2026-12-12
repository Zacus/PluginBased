#!/usr/bin/env python3

import argparse
import json
from pathlib import Path
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[1]
BUILD_DIR = ROOT / "build"


def require(condition, message):
    if not condition:
        raise AssertionError(message)


def run(command):
    result = subprocess.run(
        command,
        cwd=ROOT,
        text=True,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
    )
    require(
        result.returncode == 0,
        f"command failed: {' '.join(command)}\nSTDOUT:\n{result.stdout}\nSTDERR:\n{result.stderr}",
    )
    return result


def find_smoke_test_binary():
    name = "PluginGeneratorBackendSmokeTest"
    if sys.platform == "win32":
        name += ".exe"
    # qt_standard_project_setup places Windows executables in the build root.
    for directory in (BUILD_DIR / "tools" / "plugin_generator", BUILD_DIR):
        for config in ("", "Debug", "Release"):
            candidate = directory / config / name
            if candidate.is_file():
                return candidate
    raise AssertionError("PluginGeneratorBackendSmokeTest binary was not produced")


def generator_template_text():
    return (ROOT / "tools" / "plugin_generator" / "PluginTemplateRenderer.cpp").read_text(encoding="utf-8")


def test_backend_smoke_test_passes():
    run(["cmake", "--build", "build", "--target", "PluginGeneratorBackendSmokeTest", "--parallel"])
    smoke_test = find_smoke_test_binary()
    run([str(smoke_test)])


def test_top_level_cmake_uses_plugin_manifest():
    cmake = (ROOT / "CMakeLists.txt").read_text(encoding="utf-8")
    manifest_path = ROOT / "plugins.json"
    require("add_subdirectory(tools/plugin_generator)" in cmake,
            "top-level CMake should build the visual plugin generator")
    require(manifest_path.exists(),
            "top-level CMake should be driven by root plugins.json")
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    require(manifest.get("plugins") == ["DummyPlugin", "PlayPlugin"],
            "default plugin manifest should list only supported project plugins")
    require("file(GLOB PLUGIN_CMAKELISTS" not in cmake,
            "top-level CMake should not auto-discover every plugin directory")
    require("PLUGIN_MANIFEST" in cmake and "string(JSON" in cmake,
            "top-level CMake should parse the plugin manifest")
    require("add_subdirectory(\"${_plugin_dir}\")" in cmake,
            "top-level CMake should add plugin directories from the manifest")
    require("plugins/DummyPlugin" not in cmake and "plugins/PlayPlugin" not in cmake,
            "top-level CMake should not require manual plugin entries")


def test_visual_qml_exposes_plugin_type_choice():
    qml = ROOT / "tools" / "plugin_generator" / "qml" / "Main.qml"
    require(qml.exists(), "visual generator QML should exist")
    text = qml.read_text(encoding="utf-8")
    require("带 QML 页面" in text and "No-QML 后台插件" in text,
            "QML UI should expose QML and No-QML plugin type choices")
    require("PluginTemplateGenerator" in text,
            "QML UI should call the C++ generator backend")
    require("FileDialog" in text and "选择图片" in text,
            "QML UI should let users choose an image file for the card icon")


def test_generated_qml_uses_component_theme():
    text = generator_template_text()
    require("import QuickUI.Components 1.0" in text,
            "generated QML plugins should import QuickUI.Components")
    require("ComponentTheme.surface" in text,
            "generated QML plugins should use ComponentTheme surface tokens")
    require("ComponentTheme.textPrimary" in text and "ComponentTheme.textSecondary" in text,
            "generated QML plugins should use ComponentTheme text tokens")
    require('property string pageTitle: qsTr("%1")' in text,
            "generated QML plugins should translate page titles with qsTr")
    require('text: qsTr("%2")' in text,
            "generated QML plugins should translate description text with qsTr")


def test_generated_metadata_uses_plugin_schema():
    text = generator_template_text()
    require('"schemaVersion": 1' in text,
            "generated plugins should declare metadata schemaVersion")
    require('"apiVersion": 1' in text,
            "generated plugins should declare plugin API version")
    require('"abiVersion": 2' in text,
            "generated plugins should declare plugin ABI version")
    require('"id": "%2"' in text,
            "generated plugins should declare stable kebab-case plugin id")
    require('"hasQml": %3' in text,
            "generated plugins should declare whether they provide QML UI")


def test_generated_plugins_embed_their_own_translations():
    text = generator_template_text()
    require("translationResourcePaths(const QString& languageName) const override" in text,
            "generated plugins should declare plugin-owned translation resources")
    require("translationResourcePaths(const QString& languageName) const" in text,
            "generated plugins should implement plugin-owned translation resources")
    require(':/%1/i18n/%1_zh_CN.qm' in text,
            "generated plugins should return their own zh_CN qm resource path")
    require("qt_add_translations(%1" in text,
            "generated plugin CMake should compile translations into the plugin target")
    require('RESOURCE_PREFIX "/%1/i18n"' in text,
            "generated plugin translations should use a plugin-local resource namespace")
    require("translations/%1_zh_CN.ts" in text,
            "generated plugins should create a plugin-local Chinese TS file")
    require('tr("%3")' in text and 'tr("%5")' in text,
            "generated plugin card text should be translated through QObject::tr")


def test_host_supports_image_card_icons():
    interface = (ROOT / "plugin" / "IAppPlugin.h").read_text(encoding="utf-8")
    manager_h = (ROOT / "core" / "PluginManager.h").read_text(encoding="utf-8")
    manager_cpp = (ROOT / "core" / "PluginManager.cpp").read_text(encoding="utf-8")
    home_panel = (ROOT / "app" / "qml" / "HomePanel.qml").read_text(encoding="utf-8")

    require("virtual QUrl cardIconUrl() const" in interface,
            "IAppPlugin should expose an optional image icon URL")
    require("pluginCardIconUrl" in manager_h and "pluginCardIconUrl" in manager_cpp,
            "PluginManager should expose plugin image icon URLs to QML")
    require("property url iconUrl" in home_panel and "Image {" in home_panel,
            "HomePanel PluginCard should render image icons")
    require("iconUrl.toString().length === 0" in home_panel,
            "HomePanel should keep text icon fallback when no image URL is provided")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--source-only", action="store_true",
                        help="Check sources only when CTest runs the backend smoke test separately")
    if not parser.parse_args().source_only:
        test_backend_smoke_test_passes()
    test_top_level_cmake_uses_plugin_manifest()
    test_visual_qml_exposes_plugin_type_choice()
    test_generated_qml_uses_component_theme()
    test_generated_metadata_uses_plugin_schema()
    test_generated_plugins_embed_their_own_translations()
    test_host_supports_image_card_icons()


if __name__ == "__main__":
    main()
