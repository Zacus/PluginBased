#!/usr/bin/env python3

import os
import importlib.util
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest import mock


ROOT = Path(__file__).resolve().parents[1]
DEPLOY_PATH = ROOT / "tools" / "deploy.py"
VERIFY_PATH = ROOT / "tools" / "verify.py"
SETUP_PATH = ROOT / "tools" / "setup_build_environment.py"
PACKAGE_SCRIPT = ROOT / "package.sh"

BUILD_INFO = {
    "schemaVersion": 1,
    "productName": "PluginBased",
    "productVersion": "1.0.0",
    "displayVersion": "1.0.0+g12345678",
    "gitCommit": "1234567890abcdef1234567890abcdef12345678",
    "gitShortCommit": "12345678",
    "gitTag": "",
    "gitTreeState": "clean",
    "buildType": "Release",
    "platform": "Linux",
    "architecture": "x86_64",
    "compiler": "GNU 13.2.0",
    "qtVersion": "6.8.3",
}


def load_deploy_module():
    spec = importlib.util.spec_from_file_location("pluginbased_deploy", DEPLOY_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {DEPLOY_PATH}")
    module = importlib.util.module_from_spec(spec)
    with mock.patch.object(sys, "path", [str(DEPLOY_PATH.parent), *sys.path]):
        spec.loader.exec_module(module)
    return module


def load_verify_module():
    spec = importlib.util.spec_from_file_location("pluginbased_verify", VERIFY_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {VERIFY_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load_setup_module():
    spec = importlib.util.spec_from_file_location("pluginbased_setup", SETUP_PATH)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {SETUP_PATH}")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write(path: Path, contents: str = "fixture") -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    # Git Bash reads these fixtures as shell scripts and CMake caches.
    with path.open("w", encoding="utf-8", newline="\n") as stream:
        stream.write(contents)


def make_package_fixture(root: Path) -> Path:
    script = root / "package.sh"
    write(script, PACKAGE_SCRIPT.read_text(encoding="utf-8"))
    write(root / "tools" / "package.json", "{}\n")
    return script


def package_environment(fake_bin=None):
    environment = os.environ.copy()
    environment["PYTHONUTF8"] = "1"
    if fake_bin:
        environment["PATH"] = f"{fake_bin}{os.pathsep}{environment['PATH']}"
    environment.pop("QT_DIR", None)
    environment.pop("QT_ROOT", None)
    return environment


def run_package_script(script: Path, *args, environment=None):
    bash = "bash"
    if os.name == "nt":
        # Prefer Git Bash over the Windows Subsystem for Linux launcher.
        git = shutil.which("git")
        if git:
            git_bash = Path(git).parent.parent / "bin" / "bash.exe"
            if git_bash.is_file():
                bash = str(git_bash)
    return subprocess.run(
        [bash, bash_path(script), *args], cwd=script.parent,
        encoding="utf-8", capture_output=True,
        env=environment or package_environment())


def bash_path(path: Path) -> str:
    if os.name == "nt":
        return f"/{path.drive[0].lower()}{path.as_posix()[2:]}"
    return str(path)


def make_fake_cmake(root: Path):
    fake_bin = root / "fake-bin"
    log = root / "cmake.log"
    fake = fake_bin / "cmake"
    write(fake, """#!/usr/bin/env bash
set -euo pipefail
printf '%s\\n' "$*" >> "${PACKAGE_TEST_CMAKE_LOG}"
if [[ "${1:-}" == "-E" && "${2:-}" == "remove_directory" ]]; then
    rm -rf -- "${3}"
    exit 0
fi
if [[ "${1:-}" == "--preset" ]]; then
    mkdir -p build-release
    {
        printf 'CMAKE_BUILD_TYPE:STRING=Release\\n'
        printf 'CMAKE_GENERATOR:INTERNAL=Ninja\\n'
        printf 'CMAKE_TOOLCHAIN_FILE:FILEPATH=%s/cmake/PluginBasedToolchain.cmake\\n' "$PWD"
        printf 'PLUGINBASED_QT_ROOT:PATH=%s/Qt/6.8.3/macos\\n' "$PWD"
    } > build-release/CMakeCache.txt
fi
""")
    fake.chmod(0o755)
    return fake_bin, log


def test_package_script_uses_release_preset_by_default() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        script = make_package_fixture(root)
        fake_bin, log = make_fake_cmake(root)
        environment = package_environment(fake_bin)
        environment["PACKAGE_TEST_CMAKE_LOG"] = log.as_posix()
        write(root / "build-release" / "_deps" / "stale-subbuild" / "CMakeCache.txt")

        result = run_package_script(script, "--build-only", environment=environment)

        assert result.returncode == 0, result.stderr
        calls = log.read_text(encoding="utf-8").splitlines()
        assert calls[0] == f"-E remove_directory {bash_path(root / 'build-release')}"
        assert calls[1] == "--preset release --fresh"
        assert calls[2].startswith("--build --preset release --parallel ")
        assert not (root / "build-release" / "_deps" / "stale-subbuild").exists()


def test_deploy_help_has_no_third_party_python_dependency() -> None:
    result = subprocess.run(
        [sys.executable, "-S", str(DEPLOY_PATH), "--help"],
        text=True, capture_output=True)

    assert result.returncode == 0, result.stderr
    assert "PluginBased" in result.stdout


def test_package_script_rejects_stale_generator_when_skipping_build() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        script = make_package_fixture(root)
        write(root / "build-release" / "CMakeCache.txt", "\n".join([
            "CMAKE_BUILD_TYPE:STRING=Release",
            "CMAKE_GENERATOR:INTERNAL=Unix Makefiles",
            f"CMAKE_TOOLCHAIN_FILE:FILEPATH={root}/cmake/PluginBasedToolchain.cmake",
            "",
        ]))

        result = run_package_script(script, "--skip-build")

        assert result.returncode != 0
        assert "Ninja" in result.stderr


def test_package_script_rejects_debug_cache_when_skipping_build() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        script = make_package_fixture(root)
        write(root / "build-release" / "CMakeCache.txt",
              "CMAKE_BUILD_TYPE:STRING=Debug\n")

        result = run_package_script(script, "--skip-build")

        assert result.returncode != 0
        assert "Release" in result.stderr


def test_package_script_keeps_custom_multiconfig_build_support() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        script = make_package_fixture(root)
        custom = root / "custom-build"
        write(custom / "CMakeCache.txt",
              "CMAKE_CONFIGURATION_TYPES:STRING=Debug;Release\n")
        fake_bin, log = make_fake_cmake(root)
        environment = package_environment(fake_bin)
        environment["PACKAGE_TEST_CMAKE_LOG"] = log.as_posix()

        result = run_package_script(
            script, "--build-only", bash_path(custom), environment=environment)

        assert result.returncode == 0, result.stderr
        call = log.read_text(encoding="utf-8").strip()
        assert call.startswith(f"--build {bash_path(custom)} --config Release --parallel ")


def test_package_script_uses_cached_qt_root_for_deployment() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        script = make_package_fixture(root)
        qt_root = root / "Qt" / "6.8.3" / "kit"
        write(root / "build-release" / "CMakeCache.txt", "\n".join([
            "CMAKE_BUILD_TYPE:STRING=Release",
            "CMAKE_GENERATOR:INTERNAL=Ninja",
            f"CMAKE_TOOLCHAIN_FILE:FILEPATH={root.as_posix()}/cmake/PluginBasedToolchain.cmake",
            f"PLUGINBASED_QT_ROOT:PATH={qt_root.as_posix()}",
            "",
        ]))
        write(root / "tools" / "deploy.py",
              "import sys\nprint('\\n'.join(sys.argv[1:]))\n")
        result = run_package_script(script, "--skip-build", "--no-verify")

        assert result.returncode == 0, result.stderr
        assert f"--qt-dir\n{qt_root.as_posix()}" in result.stdout
        assert "--skip-verify" in result.stdout

        # A Windows app execution alias can exist without a working python3.
        fake_bin = root / "fake-bin"
        write(fake_bin / "python3", "#!/usr/bin/env bash\nexit 127\n")
        write(fake_bin / "python", """#!/usr/bin/env bash
echo "using python fallback"
exec "$PACKAGE_TEST_PYTHON" "$@"
""")
        for name in ("python3", "python"):
            (fake_bin / name).chmod(0o755)
        environment = package_environment(fake_bin)
        environment["PACKAGE_TEST_PYTHON"] = Path(sys.executable).as_posix()
        result = run_package_script(
            script, "--skip-build", "--no-verify", environment=environment)
        assert result.returncode == 0, result.stderr
        assert "using python fallback" in result.stdout
        assert f"--qt-dir\n{qt_root.as_posix()}" in result.stdout


def test_package_script_normalizes_windows_style_cached_paths() -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        script = make_package_fixture(root)
        fake_bin = root / "fake-bin"
        cygpath = fake_bin / "cygpath"
        write(cygpath, """#!/usr/bin/env bash
value="${!#}"
printf '%s\\n' "$value" | tr '\\\\' '/'
""")
        cygpath.chmod(0o755)

        toolchain = root / "cmake" / "PluginBasedToolchain.cmake"
        qt_root = root / "Qt" / "6.8.3" / "msvc2022_64"
        windows_toolchain = str(toolchain).replace("/", "\\")
        windows_qt_root = str(qt_root).replace("/", "\\")
        write(root / "build-release" / "CMakeCache.txt", "\n".join([
            "CMAKE_BUILD_TYPE:STRING=Release",
            "CMAKE_GENERATOR:INTERNAL=Ninja",
            f"CMAKE_TOOLCHAIN_FILE:FILEPATH={windows_toolchain}",
            f"PLUGINBASED_QT_ROOT:PATH={windows_qt_root}",
            "",
        ]))
        write(root / "tools" / "deploy.py",
              "import sys\nprint('\\n'.join(sys.argv[1:]))\n")
        # Use the real cygpath on Windows to handle drive letters as well.
        environment = package_environment(None if os.name == "nt" else fake_bin)
        environment["QT_ROOT"] = windows_qt_root

        result = run_package_script(
            script, "--skip-build", "--no-verify", environment=environment)

        assert result.returncode == 0, result.stderr
        assert f"--qt-dir\n{qt_root.as_posix()}" in result.stdout


def test_qt_install_paths_use_build_qt_instead_of_path(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        build = root / "build"
        official_qt = root / "official-qt"
        path_qt = root / "path-qt"
        write(build / "CMakeCache.txt",
              f"PLUGINBASED_QT_ROOT:PATH={official_qt}\n")

        qtpaths_name = "qtpaths.exe" if os.name == "nt" else "qtpaths"
        for qt_root in (official_qt, path_qt):
            qtpaths = qt_root / "bin" / qtpaths_name
            write(qtpaths)
            qtpaths.chmod(0o755)

        with mock.patch.dict(os.environ, {
                "PATH": f"{path_qt / 'bin'}{os.pathsep}{os.environ['PATH']}"}), \
             mock.patch.object(deploy, "run", return_value=subprocess.CompletedProcess(
                 [], 0, stdout=f"QT_INSTALL_PREFIX:{official_qt}")) as run:
            paths = deploy.detect_qt_install_paths(build)

        assert Path(run.call_args.args[0][0]) == official_qt.resolve() / "bin" / qtpaths_name
        assert paths.root == official_qt.resolve()
        assert paths.prefix == official_qt.resolve()
        assert paths.plugins == official_qt.resolve() / "plugins"


def test_qt_override_must_match_build_qt(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        build = root / "build"
        write(build / "CMakeCache.txt",
              f"PLUGINBASED_QT_ROOT:PATH={root / 'build-qt'}\n")

        try:
            deploy.resolve_qt_root(build, root / "other-qt")
        except ValueError as error:
            assert "does not match" in str(error)
        else:
            raise AssertionError("a deployment Qt override must match the build Qt")


def test_windows_packaging_uses_kit_executables_and_release_dlls(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        qt = root / "Qt"
        stage = root / "stage"
        paths = deploy.QtInstallPaths(qt, qt, qt / "plugins", qt / "qml", qt / "lib")
        for name in ("qtpaths", "windeployqt"):
            tool = qt / "bin" / f"{name}.exe"
            write(tool)
            tool.chmod(0o755)
            with mock.patch.object(deploy, "IS_WINDOWS", True):
                assert deploy.find_qt_tool(name, qt, allow_path_fallback=False) == tool

        module = Path("qml/QtQuick/Controls")
        for name in ("qmldir", "plugin.dll", "plugind.dll", "keyboard.dll"):
            write(qt / module / name)
        deploy.copy_qt_runtime_plugins(paths, stage, {}, ["qml/QtQuick"], "windows")
        assert sorted(path.name for path in (stage / module).iterdir()) == [
            "keyboard.dll", "plugin.dll", "qmldir"]


def test_windows_runtime_locations(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        build = root / "build"
        name = "PluginBasedApp"
        for directory in (build, build / "Release", build / "app", build / "app/Release"):
            binary = directory / f"{name}.exe"
            write(binary)
            assert deploy.windows_app_binary(build, name) == binary
            binary.unlink()

        write(build / "plugins/Release/PlayPlugin.dll", "release")
        write(build / "plugins/Debug/PlayPlugin.dll", "debug")
        write(build / "QuickUI/Components/impl/qmldir")
        write(build / "QuickUI/Components/impl/Release/Implplugin.dll", "release")
        write(build / "QuickUI/Components/impl/Debug/Implplugind.dll", "debug")
        target = root / "multi"
        deploy.copy_windows_plugins(build, target / "plugins", target / "qml", ["QuickUI"])
        assert (target / "plugins/PlayPlugin.dll").read_text() == "release"
        assert (target / "qml/QuickUI/Components/impl/Implplugin.dll").read_text() == "release"
        assert not list(target.rglob("Debug"))
        assert not list(target.rglob("Release"))
        write(build / "plugins/Release/codec.dll", "release")
        write(build / "plugins/Debug/codec.dll", "debug")
        deployed = target / "plugins/PlayPlugin.dll"
        deploy.copy_runtime_dependency_closure(
            [deployed], target,
            lambda path: ["codec.dll"] if path.name == deployed.name else [],
            [build / "plugins"], deploy.is_windows_system_dependency)
        assert (target / "codec.dll").read_text() == "release"

        redist = root / "VC/Redist/MSVC/14.42"
        crt = redist / "x64/Microsoft.VC143.CRT"
        write(crt / "vcruntime140.dll")
        write(redist / "x86/Microsoft.VC143.CRT/vcruntime140.dll")
        write(redist / "debug_nonredist/x64/Microsoft.VC143.DebugCRT/vcruntime140d.dll")
        with mock.patch.dict(os.environ, {"VCToolsRedistDir": str(redist)}):
            assert deploy.windows_crt_directories() == [crt]
        with mock.patch.dict(os.environ, {"VCINSTALLDIR": str(root / "VC")}):
            os.environ.pop("VCToolsRedistDir", None)
            assert deploy.windows_crt_directories() == [crt]

        executable = build / f"{name}.exe"
        write(executable)
        write(build / "debug/bin/avcodec.dll", "debug")
        release_bin = build / "vcpkg_installed/x64-windows/bin"
        write(release_bin / "avcodec.dll", "release")
        stage = root / "stage"
        deploy.copy_runtime_dependency_closure(
            [executable], stage,
            lambda path: ["DBGHELP.dll", "avcodec.dll", "vcruntime140.dll"]
            if path.name == executable.name else [],
            [build, crt, release_bin], deploy.is_windows_system_dependency)
        assert (stage / "avcodec.dll").read_text(encoding="utf-8") == "release"
        assert (stage / "vcruntime140.dll").is_file()
        assert not (stage / "DBGHELP.dll").exists()


def test_runtime_resources_are_self_contained(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        build = root / "build"
        bundle = root / "PluginBasedApp.app"
        write(build / "plugins.json", '{"plugins":["DummyPlugin","PlayPlugin"]}')
        write(build / "plugins" / "DummyPlugin.json")
        write(build / "plugins" / "PlayPlugin.json")
        write(build / "themes" / "dark.json")
        write(build / "themes" / "light.json")
        write(build / "build-info.json", json.dumps(BUILD_INFO))

        layout = {
            "plugins": "Contents/PlugIns",
            "qml": "Contents/Resources/qml",
            "frameworks": "Contents/Frameworks",
        }
        copied = deploy.copy_runtime_resources(build, bundle, layout, "macos")

        assert copied == 6
        assert (bundle / "Contents" / "plugins.json").is_file()
        assert (bundle / "Contents" / "PlugIns" / "DummyPlugin.json").is_file()
        assert (bundle / "Contents" / "PlugIns" / "PlayPlugin.json").is_file()
        assert (bundle / "Contents" / "Resources" / "themes" / "dark.json").is_file()
        assert (bundle / "Contents" / "Resources" / "themes" / "light.json").is_file()
        assert (bundle / "Contents" / "Resources" / "build-info.json").is_file()

        for platform_name, platform_layout in (
            ("linux", {"plugins": "bin/plugins"}),
            ("windows", {"plugins": "plugins"}),
        ):
            stage = root / platform_name
            copied = deploy.copy_runtime_resources(
                build, stage, platform_layout, platform_name)
            assert copied == 6
            assert (stage / "build-info.json").is_file()


def test_build_info_verifier_enforces_schema_privacy_and_version(verifier) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        stage = Path(temporary) / "stage"
        path = stage / "build-info.json"

        write(path, json.dumps(BUILD_INFO))
        assert verifier.scan_build_info(stage, expected_version="1.0.0") == []

        path.unlink()
        assert any("缺失构建信息" in issue
                   for issue in verifier.scan_build_info(stage))

        write(path, "{")
        assert any("无效构建信息" in issue
                   for issue in verifier.scan_build_info(stage))

        document = dict(BUILD_INFO)
        document["schemaVersion"] = 2
        write(path, json.dumps(document))
        assert any("schemaVersion" in issue
                   for issue in verifier.scan_build_info(stage))

        document = dict(BUILD_INFO)
        document["productVersion"] = "2.0.0"
        write(path, json.dumps(document))
        assert any("2.0.0" in issue and "1.0.0" in issue
                   for issue in verifier.scan_build_info(
                       stage, expected_version="1.0.0"))

        document = dict(BUILD_INFO)
        document["gitCommit"] = "not-a-commit"
        write(path, json.dumps(document))
        assert any("gitCommit" in issue
                   for issue in verifier.scan_build_info(stage))

        for forbidden_key in ("gitRef", "sourceDir"):
            document = dict(BUILD_INFO)
            document[forbidden_key] = "private-context"
            write(path, json.dumps(document))
            assert any(forbidden_key in issue
                       for issue in verifier.scan_build_info(stage))


def test_qt_query_paths_and_plugin_category_are_preserved(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        qt_root = root / "qt-link"
        qt_plugins = root / "qt-install" / "plugins"
        qt_qml = root / "qt-install" / "qml"
        qt_libs = root / "qt-install" / "lib"
        stage = root / "stage"
        query_output = "\n".join([
            f"QT_INSTALL_PREFIX:{root / 'qt-install'}",
            f"QT_INSTALL_PLUGINS:{qt_plugins}",
            f"QT_INSTALL_QML:{qt_qml}",
            f"QT_INSTALL_LIBS:{qt_libs}",
        ])
        write(qt_plugins / "platforms" / "libqcocoa.dylib")
        write(qt_qml / "Qt" / "labs" / "folderlistmodel" / "qmldir")
        write(qt_libs / "QtDBus.framework" / "QtDBus")

        completed = subprocess.CompletedProcess(
            ["qtpaths", "--query"], 0, stdout=query_output, stderr="")
        with mock.patch.object(deploy, "find_qt_tool", return_value=qt_root / "bin" / "qtpaths"), \
             mock.patch.object(deploy, "detect_qt_dir", return_value=qt_root), \
             mock.patch.object(deploy, "run", return_value=completed):
            paths = deploy.detect_qt_install_paths(root / "build")

        assert paths.root == qt_root.resolve()
        assert paths.plugins == qt_plugins.resolve()
        assert paths.qml == qt_qml.resolve()
        assert paths.libraries == qt_libs.resolve()

        layout = {
            "qt_plugins": "Contents/PlugIns",
            "qml": "Contents/Resources/qml",
            "frameworks": "Contents/Frameworks",
        }
        copied = deploy.copy_qt_runtime_plugins(
            paths,
            stage,
            layout,
            [
                "plugins/platforms/libqcocoa.dylib",
                "qml/Qt/labs/folderlistmodel",
                "frameworks/QtDBus.framework",
            ],
            "macos",
        )

        assert copied == 3
        assert (stage / "Contents" / "PlugIns" / "platforms" / "libqcocoa.dylib").is_file()
        assert (stage / "Contents" / "Resources" / "qml" / "Qt" / "labs" /
                "folderlistmodel" / "qmldir").is_file()
        assert (stage / "Contents" / "Frameworks" / "QtDBus.framework" /
                "QtDBus").is_file()


def test_existing_framework_rpath_is_not_added_twice(deploy) -> None:
    otool_output = """
Load command 1
          cmd LC_RPATH
      cmdsize 48
         path @executable_path/../Frameworks (offset 12)
"""
    calls = []

    def fake_run(command, **kwargs):
        calls.append(command)
        return subprocess.CompletedProcess(command, 0, stdout=otool_output, stderr="")

    with mock.patch.object(deploy, "run", side_effect=fake_run):
        deploy.fix_rpath_macos(Path("/tmp/PluginBasedApp"))

    assert not any(command[:2] == ["install_name_tool", "-add_rpath"]
                   for command in calls)


def test_runtime_resource_verifier_rejects_incomplete_bundle(verifier) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        bundle = Path(temporary) / "PluginBasedApp.app"
        write(bundle / "Contents/MacOS/PluginBasedApp")
        write(bundle / "Contents/PlugIns/platforms/libqcocoa.dylib")
        write(bundle / "Contents/PlugIns/multimedia/libdarwinmediaplugin.dylib")
        write(bundle / "Contents" / "plugins.json",
              '{"plugins":["DummyPlugin","PlayPlugin"]}')
        write(bundle / "Contents" / "PlugIns" / "DummyPlugin.json")
        write(bundle / "Contents" / "PlugIns" / "PlayPlugin.json")
        write(bundle / "Contents" / "PlugIns" / "libDummyPlugin.so")
        write(bundle / "Contents" / "PlugIns" / "libPlayPlugin.dylib")
        write(bundle / "Contents" / "Resources" / "themes" / "dark.json")

        assert any("PlayPlugin" in issue for issue in verifier.scan_runtime_resources(bundle))
        write(bundle / "Contents" / "PlugIns" / "libPlayPlugin.so")
        assert verifier.scan_runtime_resources(bundle) == []

        (bundle / "Contents" / "PlugIns" / "PlayPlugin.json").unlink()
        issues = verifier.scan_runtime_resources(bundle)
        assert any("PlayPlugin.json" in issue for issue in issues)


def test_verifier_rejects_existing_host_absolute_dependency(verifier) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        stage = root / "stage"
        binary = stage / "libPlugin.dylib"
        host_dependency = root / "host" / "libQtLeak.dylib"
        write(binary)
        write(host_dependency)

        with mock.patch.object(verifier.platform, "system", return_value="Darwin"), \
             mock.patch.object(verifier, "get_direct_deps", return_value=[str(host_dependency)]):
            issues, checked = verifier.scan_bundle(stage)

        assert checked == 1
        assert any(str(host_dependency) in issue for issue in issues)


def test_universal_macho_architecture_headers_are_not_dependencies(deploy, verifier) -> None:
    binary = "/tmp/libUniversal.dylib"
    output = f"""{binary} (architecture x86_64):
\t@rpath/libUniversal.dylib (compatibility version 1.0.0, current version 1.0.0)
\t/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit (compatibility version 45.0.0, current version 2575.0.0)
{binary} (architecture arm64):
\t@rpath/libUniversal.dylib (compatibility version 1.0.0, current version 1.0.0)
\t/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit (compatibility version 45.0.0, current version 2575.0.0)
"""
    expected = [
        "@rpath/libUniversal.dylib",
        "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
        "@rpath/libUniversal.dylib",
        "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit",
    ]

    assert deploy.parse_otool_dependencies(output) == expected
    assert verifier.parse_otool_dependencies(output) == expected


def test_linux_verifier_accepts_bundle_resolution_and_rejects_host_resolution(verifier) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        stage = root / "stage"
        binary = stage / "bin" / "PluginBasedApp"
        bundled = stage / "lib" / "libQt6Core.so.6"
        host = root / "host" / "libavcodec.so.61"
        for path in (binary, bundled, host):
            write(path)
        binary.chmod(0o755)
        write(stage / "elsewhere/libMissing.so")

        system_qt = "/usr/lib/x86_64-linux-gnu/libQt6Multimedia.so.6"
        libc = "/lib/x86_64-linux-gnu/libc.so.6"
        with mock.patch.object(verifier.platform, "system", return_value="Linux"), \
             mock.patch.object(
                 verifier,
                 "get_direct_deps",
                 side_effect=lambda path: (
                     [str(bundled), str(host), "libMissing.so", system_qt, libc]
                     if path == binary else []
                 ),
             ):
            issues, checked = verifier.scan_bundle(stage)

        assert checked == 1
        assert not any(str(bundled) in issue for issue in issues)
        assert any(str(host) in issue for issue in issues)
        assert any("libMissing.so" in issue for issue in issues)
        assert any(system_qt in issue for issue in issues)
        assert not any(libc in issue for issue in issues)


def test_linux_deploy_uses_build_kit_even_if_ldd_finds_host_qt(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        kit = root / "kit/lib"
        soname = "libQt6Multimedia.so.6"
        write(kit / soname, "kit")
        binary = root / "bin/PluginBasedApp"
        write(binary)
        output = f"{soname} => /usr/lib/x86_64-linux-gnu/{soname} (0x1234)\n"
        with mock.patch.object(deploy, "run", return_value=subprocess.CompletedProcess(
                ["ldd"], 0, stdout=output)):
            dependencies = deploy.read_linux_runtime_dependencies(binary, kit)
            try:
                deploy.read_linux_runtime_dependencies(binary, root / "empty-kit")
            except RuntimeError as error:
                assert soname in str(error)
            else:
                raise AssertionError("A host Qt must not replace a missing kit library")
        assert dependencies == [str(kit / soname)]
        assert not deploy.is_linux_system_dependency(f"/usr/lib/{soname}")
        assert deploy.is_linux_system_dependency("/lib/x86_64-linux-gnu/libc.so.6")


def test_linux_verifier_checks_packaged_rpath(verifier) -> None:
    with mock.patch.dict(os.environ, {"LD_LIBRARY_PATH": "/opt/Qt/lib"}), \
         mock.patch.object(subprocess, "check_output", return_value="") as run:
        verifier._deps_linux(Path("PluginBasedApp"))
    environment = run.call_args.kwargs["env"]
    assert "LD_LIBRARY_PATH" not in environment
    assert environment["LC_ALL"] == "C"


def test_windows_verifier_resolves_packaged_dll_names(verifier) -> None:
    for dependency in ("DbgHelp.DLL", "api-ms-win-core-file-l1-1-0.dll",
                       "ext-ms-win-ntuser-window-l1-1-0.dll"):
        assert verifier.is_windows_system_dependency(dependency)
    for dependency in ("vcruntime140.dll", "missing-third-party.dll"):
        assert not verifier.is_windows_system_dependency(dependency)

    with tempfile.TemporaryDirectory() as temporary:
        stage = Path(temporary) / "stage"
        executable = stage / "PluginBasedApp.exe"
        packaged = stage / "Qt6Core.dll"
        write(executable)
        write(packaged)
        write(stage / "unrelated/Missing.dll")

        with mock.patch.object(verifier.platform, "system", return_value="Windows"), \
             mock.patch.object(
                 verifier,
                 "get_direct_deps",
                 side_effect=lambda path: (
                     ["Qt6Core.dll", "KERNEL32.dll", "Missing.dll"]
                     if path == executable else []
                 ),
             ):
            issues, checked = verifier.scan_bundle(stage)

        assert checked == 1
        assert not any("Qt6Core.dll" in issue for issue in issues)
        assert not any("KERNEL32.dll" in issue for issue in issues)
        assert any("Missing.dll" in issue for issue in issues)


def test_verifier_requires_working_tools_and_loadable_plugins(verifier) -> None:
    for system, main, platform, backend in (
        ("Windows", "PluginBasedApp.exe", "qwindows.dll", "windowsmediaplugin.dll"),
        ("Linux", "bin/PluginBasedApp", "libqxcb.so", "libffmpegmediaplugin.so"),
    ):
        with tempfile.TemporaryDirectory() as temporary, \
             mock.patch.object(verifier.platform, "system", return_value=system):
            stage = Path(temporary)
            assert verifier.scan_bundle(stage)[0]
            binary = stage / main
            write(binary)
            binary.chmod(0o755)
            with mock.patch.object(subprocess, "check_output", side_effect=FileNotFoundError):
                issues, checked = verifier.scan_bundle(stage)
            assert checked == 0 and any(binary.name in issue for issue in issues)
            plugins = binary.parent / "plugins"
            write(binary.parent / "plugins.json", '{"plugins":[]}')
            write(binary.parent / "themes/dark.json")
            write(plugins / "unrelated" / backend)
            issues = verifier.scan_runtime_resources(stage)
            assert any("multimedia" in issue for issue in issues)
            assert any("platforms" in issue for issue in issues)
            write(plugins / "platforms" / platform)
            write(plugins / "multimedia" / backend)
            assert verifier.scan_runtime_resources(stage) == []
            write(binary.parent / "plugins.json", '{"plugins":["PlayPlugin"]}')
            write(plugins / "PlayPlugin.json")
            correct, wrong = "PlayPlugin.dll", "libPlayPlugin.so"
            if system == "Linux":
                correct, wrong = wrong, correct
            write(plugins / wrong)
            assert any("PlayPlugin" in issue for issue in verifier.scan_runtime_resources(stage))
            write(plugins / correct)
            assert verifier.scan_runtime_resources(stage) == []


def test_windows_setup_uses_current_python_without_python3_alias(setup) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        home = Path(temporary)
        kit = home / "Qt" / setup.QT_VERSION / "msvc2022_64"
        python = home / ".cache/pluginbased" / f"aqtinstall-{setup.AQTINSTALL_VERSION}/Scripts/python.exe"
        write(python)
        with mock.patch.object(setup.platform, "system", return_value="Windows"), \
             mock.patch.object(Path, "home", return_value=home), \
             mock.patch.object(shutil, "which", return_value=None), \
             mock.patch.object(setup, "qt_is_ready", side_effect=[False, True]), \
             mock.patch.object(setup, "run") as run:
            setup.ensure_qt(kit, install=True)
        assert run.call_args.args[0][:4] == [str(python), "-m", "aqt", "install-qt"]


def test_environment_check_never_installs_dependencies(setup) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        with mock.patch.object(sys, "argv", ["setup", "--check-only"]), \
             mock.patch.object(setup, "default_roots", return_value=(root / "vcpkg", root / "qt")), \
             mock.patch.object(setup, "require_command"), \
             mock.patch.object(sys, "stderr"), \
             mock.patch.object(setup, "run") as run:
            assert setup.main() == 1
            run.assert_not_called()
        assert not list(root.iterdir())


def test_partial_qt_install_is_not_ready(setup) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        qt_root = Path(temporary) / "Qt" / "6.8.3" / "macos"
        write(qt_root / "lib" / "cmake" / "Qt6" / "Qt6Config.cmake")

        assert not setup.qt_is_ready(qt_root)

        write(qt_root / "lib" / "cmake" / "Qt6Multimedia" /
              "Qt6MultimediaConfig.cmake")
        write(qt_root / "lib" / "cmake" / "Qt6ShaderTools" /
              "Qt6ShaderToolsConfig.cmake")
        assert setup.qt_is_ready(qt_root)


def test_old_macos_deployment_is_cleaned_before_repackaging(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        bundle = Path(temporary) / "PluginBasedApp.app"
        write(bundle / "Contents" / "Frameworks" / "libStale.dylib")
        write(bundle / "Contents" / "PlugIns" / "stale.plugin")
        write(bundle / "Contents" / "Resources" / "qml" / "stale.qml")
        write(bundle / "Contents" / "Resources" / "qt.conf")
        write(bundle / "Contents" / "_CodeSignature" / "CodeResources")
        write(bundle / "Contents" / "Resources" / "themes" / "keep.json")

        deploy.clean_macos_deployment(bundle, {
            "plugins": "Contents/PlugIns",
            "qml": "Contents/Resources/qml",
            "frameworks": "Contents/Frameworks",
        })

        assert not (bundle / "Contents" / "Frameworks").exists()
        assert not (bundle / "Contents" / "PlugIns").exists()
        assert not (bundle / "Contents" / "Resources" / "qml").exists()
        assert not (bundle / "Contents" / "Resources" / "qt.conf").exists()
        assert not (bundle / "Contents" / "_CodeSignature").exists()
        assert (bundle / "Contents" / "Resources" / "themes" / "keep.json").is_file()


def test_macos_packaging_uses_isolated_staging_bundle(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        build = Path(temporary) / "build"
        source_bundle = build / "app" / "PluginBasedApp.app"
        write(source_bundle / "Contents" / "MacOS" / "PluginBasedApp")
        write(source_bundle / "Contents" / "Frameworks" / "libStale.dylib")
        layout = {
            "plugins": "Contents/PlugIns",
            "qml": "Contents/Resources/qml",
            "frameworks": "Contents/Frameworks",
        }

        staged_bundle = deploy.prepare_macos_bundle(
            build, "PluginBasedApp", layout)

        assert staged_bundle == build / "_package_macos" / "PluginBasedApp.app"
        assert (staged_bundle / "Contents" / "MacOS" / "PluginBasedApp").is_file()
        assert not (staged_bundle / "Contents" / "Frameworks").exists()
        assert (source_bundle / "Contents" / "Frameworks" / "libStale.dylib").is_file()


def test_dmg_source_preserves_signed_framework_links(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        bundle = root / "PluginBasedApp.app"
        framework = Path("Contents/Frameworks/QtCore.framework")
        source = bundle / framework
        write(source / "Versions/A/QtCore")
        (source / "Versions/Current").symlink_to("A", target_is_directory=True)
        (source / "QtCore").symlink_to("Versions/Current/QtCore")

        # macOS signs loose files under PlugIns via extended attributes.
        # A Python copytree on macOS loses them even with symlinks=True.
        metadata = bundle / "Contents/PlugIns/PlayPlugin.json"
        write(metadata, "{}")
        dmg_root = deploy.prepare_dmg_source(bundle)
        assert (dmg_root / bundle.name / metadata.relative_to(bundle)).samefile(metadata)
        assert (source / "Versions/Current").is_symlink()
        assert (source / "QtCore").is_symlink()
        assert (source / "QtCore").samefile(source / "Versions/A/QtCore")
        assert (dmg_root / "Applications").is_symlink()
        assert (dmg_root / "Applications").readlink() == Path("/Applications")
        write(root / "unrelated.txt")
        try:
            deploy.prepare_dmg_source(bundle)
        except ValueError:
            pass
        else:
            raise AssertionError("Unexpected files must not be included in the DMG")


def test_platform_staging_directory_is_persistent_and_clean(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        build = Path(temporary) / "build"
        stale = build / "_package_linux" / "PluginBased-1.0.0-linux-x86_64" / "stale"
        write(stale)

        stage = deploy.prepare_platform_staging(
            build, "linux", "PluginBased-1.0.0-linux-x86_64")

        assert stage == build / "_package_linux" / "PluginBased-1.0.0-linux-x86_64"
        assert stage.is_dir()
        assert not stale.exists()


def test_macdeployqt_scans_build_modules_not_deployment_output(deploy) -> None:
    build = Path("/tmp/build")
    bundle = build / "_package_macos" / "PluginBasedApp.app"
    command = deploy.macdeployqt_command(
        Path("/opt/qt/bin/macdeployqt"),
        bundle,
        build,
        [Path("/src/app/qml"), build / "QuickUI"],
    )

    assert f"-qmlimport={build}" in command
    assert "-always-overwrite" in command
    assert "-no-plugins" in command
    assert "-verbose=0" in command
    assert f"-qmldir={bundle / 'Contents' / 'Resources' / 'qml'}" not in command
    assert f"-qmldir={Path('/src/app/qml')}" in command
    assert f"-qmldir={build / 'QuickUI'}" in command


def test_missing_qml_framework_dependencies_are_copied(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        bundle = root / "PluginBasedApp.app"
        executable = bundle / "Contents" / "MacOS" / "PluginBasedApp"
        qt_libraries = root / "qt" / "lib"
        third_party = root / "third-party" / "libExtra.1.dylib"
        write(executable)
        write(qt_libraries / "QtExtra.framework" / "Versions" / "A" / "QtExtra")
        write(third_party)

        def fake_run(command, **kwargs):
            if command[:2] == ["otool", "-L"] and Path(command[2]) == executable:
                output = (
                    f"{executable}:\n"
                    "\t@rpath/QtExtra.framework/Versions/A/QtExtra "
                    "(compatibility version 6.0.0, current version 6.9.0)\n"
                    f"\t{third_party} "
                    "(compatibility version 1.0.0, current version 1.0.0)\n"
                )
            else:
                output = f"{command[-1]}:\n"
            return subprocess.CompletedProcess(command, 0, stdout=output, stderr="")

        with mock.patch.object(deploy, "run", side_effect=fake_run):
            copied = deploy.copy_missing_macos_runtime_dependencies(
                bundle, qt_libraries)

        assert copied == 2
        assert (bundle / "Contents" / "Frameworks" / "QtExtra.framework" /
                "Versions" / "A" / "QtExtra").is_file()
        assert (bundle / "Contents" / "Frameworks" / "libExtra.1.dylib").is_file()


def test_runtime_dependency_closure_includes_plugin_transitive_dependencies(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        stage = root / "stage"
        main_binary = stage / "bin" / "PluginBasedApp"
        plugin_binary = stage / "bin" / "plugins" / "libPlayPlugin.so"
        dependency_root = root / "dependencies"
        logger = dependency_root / "libPluginBasedLogger.so"
        ffmpeg = dependency_root / "libavcodec.so"
        destination = stage / "lib"
        for path in (main_binary, plugin_binary, logger, ffmpeg):
            write(path)

        graph = {
            "PluginBasedApp": [],
            "libPlayPlugin.so": ["libPluginBasedLogger.so"],
            "libPluginBasedLogger.so": ["libavcodec.so"],
            "libavcodec.so": [],
        }

        copied = deploy.copy_runtime_dependency_closure(
            [main_binary, plugin_binary],
            destination,
            lambda binary: graph[binary.name],
            [dependency_root],
            lambda dependency: False,
        )

        assert copied == [
            destination / "libPluginBasedLogger.so",
            destination / "libavcodec.so",
        ]
        assert all(path.is_file() for path in copied)


def test_runtime_dependency_closure_rejects_unresolved_dependency(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        binary = root / "stage" / "PluginBasedApp.exe"
        write(binary)

        try:
            deploy.copy_runtime_dependency_closure(
                [binary],
                root / "stage",
                lambda _: ["missing-runtime.dll"],
                [],
                lambda dependency: False,
            )
        except RuntimeError as error:
            assert "missing-runtime.dll" in str(error)
        else:
            raise AssertionError("unresolved runtime dependencies must fail packaging")


def test_runtime_dependency_closure_preserves_soname_symlink_name(deploy) -> None:
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        binary = root / "stage" / "PluginBasedApp"
        destination = root / "stage" / "lib"
        real_library = root / "qt" / "libQt6Core.so.6.8.3"
        soname_link = root / "qt" / "libQt6Core.so.6"
        write(binary)
        write(real_library)
        soname_link.symlink_to(real_library.name)

        copied = deploy.copy_runtime_dependency_closure(
            [binary],
            destination,
            lambda path: [str(soname_link)] if path == binary.resolve() else [],
            [root / "qt"],
            lambda dependency: False,
        )

        assert copied == [destination / "libQt6Core.so.6"]
        assert (destination / "libQt6Core.so.6").is_file()


def test_linux_dependency_parser_preserves_unresolved_names(deploy) -> None:
    dependencies = deploy.parse_ldd_dependencies("""
        linux-vdso.so.1 (0x00007fff)
        libQt6Core.so.6 => /opt/Qt/lib/libQt6Core.so.6 (0x00007f00)
        libQt6Gui.so.6 => /opt/Qt Kits/lib/libQt6Gui.so.6 (0x00007f01)
        libavcodec.so.61 => not found
        /lib64/ld-linux-x86-64.so.2 (0x00007f01)
    """)

    assert dependencies == [
        "/opt/Qt/lib/libQt6Core.so.6",
        "/opt/Qt Kits/lib/libQt6Gui.so.6",
        "libavcodec.so.61",
        "/lib64/ld-linux-x86-64.so.2",
    ]


def test_windows_dependency_parser_extracts_dll_names(deploy) -> None:
    dependencies = deploy.parse_dumpbin_dependencies("""
        Image has the following dependencies:

            Qt6Core.dll
            avcodec-61.dll
            KERNEL32.dll

        Summary
    """)

    assert dependencies == ["Qt6Core.dll", "avcodec-61.dll", "KERNEL32.dll"]


def test_staging_verification_is_an_explicit_packaging_gate(deploy) -> None:
    stage = Path("/tmp/package-stage")
    build = Path("/tmp/package-build")
    with mock.patch.object(deploy, "run") as run_mock:
        with mock.patch.object(deploy, "_read_version", return_value="1.0.0"):
            deploy.verify_staging(stage, build, enabled=True)

    command = run_mock.call_args.args[0]
    assert command == [
        sys.executable,
        str(Path(deploy.__file__).parent / "verify.py"),
        "--stage-dir",
        str(stage),
        "--expected-version",
        "1.0.0",
    ]
    assert run_mock.call_args.kwargs["check"] is True

    with mock.patch.object(deploy, "run") as run_mock:
        deploy.verify_staging(stage, build, enabled=False)
    run_mock.assert_not_called()


def main() -> None:
    deploy = load_deploy_module()
    verifier = load_verify_module()
    setup = load_setup_module()
    test_deploy_help_has_no_third_party_python_dependency()
    test_package_script_uses_release_preset_by_default()
    test_package_script_rejects_stale_generator_when_skipping_build()
    test_package_script_rejects_debug_cache_when_skipping_build()
    test_package_script_keeps_custom_multiconfig_build_support()
    test_package_script_uses_cached_qt_root_for_deployment()
    test_package_script_normalizes_windows_style_cached_paths()
    test_qt_install_paths_use_build_qt_instead_of_path(deploy)
    test_qt_override_must_match_build_qt(deploy)
    test_windows_packaging_uses_kit_executables_and_release_dlls(deploy)
    test_windows_runtime_locations(deploy)
    test_runtime_resources_are_self_contained(deploy)
    test_build_info_verifier_enforces_schema_privacy_and_version(verifier)
    test_qt_query_paths_and_plugin_category_are_preserved(deploy)
    test_existing_framework_rpath_is_not_added_twice(deploy)
    test_runtime_resource_verifier_rejects_incomplete_bundle(verifier)
    test_verifier_rejects_existing_host_absolute_dependency(verifier)
    test_universal_macho_architecture_headers_are_not_dependencies(deploy, verifier)
    test_linux_verifier_accepts_bundle_resolution_and_rejects_host_resolution(verifier)
    test_linux_deploy_uses_build_kit_even_if_ldd_finds_host_qt(deploy)
    test_linux_verifier_checks_packaged_rpath(verifier)
    test_windows_verifier_resolves_packaged_dll_names(verifier)
    test_verifier_requires_working_tools_and_loadable_plugins(verifier)
    test_partial_qt_install_is_not_ready(setup)
    test_windows_setup_uses_current_python_without_python3_alias(setup)
    test_environment_check_never_installs_dependencies(setup)
    test_old_macos_deployment_is_cleaned_before_repackaging(deploy)
    test_macos_packaging_uses_isolated_staging_bundle(deploy)
    test_platform_staging_directory_is_persistent_and_clean(deploy)
    test_macdeployqt_scans_build_modules_not_deployment_output(deploy)
    test_missing_qml_framework_dependencies_are_copied(deploy)
    test_runtime_dependency_closure_includes_plugin_transitive_dependencies(deploy)
    test_runtime_dependency_closure_rejects_unresolved_dependency(deploy)
    # These Unix layouts require real symlinks, a privileged operation on Windows.
    if os.name != "nt":
        test_dmg_source_preserves_signed_framework_links(deploy)
        test_runtime_dependency_closure_preserves_soname_symlink_name(deploy)
    test_linux_dependency_parser_preserves_unresolved_names(deploy)
    test_windows_dependency_parser_extracts_dll_names(deploy)
    test_staging_verification_is_an_explicit_packaging_gate(deploy)


if __name__ == "__main__":
    main()
