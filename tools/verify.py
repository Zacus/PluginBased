#!/usr/bin/env python3
"""
verify.py — 发布包完整性验证

扫描 staging 目录内所有二进制，递归解析其动态库依赖，
确保每个依赖要么在包内可找到、要么是系统库（/usr/lib、/System 等）。

找到问题立即报告，CI 友好（非零退出码）。

用法：
  python3 tools/verify.py --stage-dir /path/to/staging
  python3 tools/verify.py --stage-dir PluginBasedApp.app
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import re
import subprocess
import sys
from pathlib import Path
from typing import Optional

# ── 日志 ─────────────────────────────────────────────────────────────────────
_USE_COLOR = sys.stdout.isatty() and os.environ.get("NO_COLOR") != "1"
def _c(code: str, t: str) -> str: return f"\033[{code}m{t}\033[0m" if _USE_COLOR else t
def info(m: str)  -> None: print(_c("36", f"[INFO]  {m}"))
def ok(m: str)    -> None: print(_c("32", f"[ OK ]  {m}"))
def warn(m: str)  -> None: print(_c("33", f"[WARN]  {m}"))
def fail(m: str)  -> None: print(_c("31", f"[FAIL]  {m}"), file=sys.stderr)
def step(m: str)  -> None: print(_c("1",  f"\n── {m} ──"))

SYSTEM = platform.system()

# 系统库前缀：这些路径下的依赖无需打包，由操作系统提供
SYSTEM_LIB_PREFIXES = {
    "Darwin": ["/System/", "/usr/lib/", "/usr/local/lib/libSystem"],
    "Linux":  ["/lib/", "/lib64/", "/usr/lib/", "/usr/lib64/"],
}

# Keep this list independent of the build machine's installed redistributables.
# In particular, MSVC and Qt runtime DLLs must still be found in the package.
WINDOWS_SYSTEM_DLLS = {
    "advapi32.dll", "avrt.dll", "bcrypt.dll", "cabinet.dll", "cfgmgr32.dll",
    "combase.dll", "comctl32.dll", "comdlg32.dll", "crypt32.dll", "cryptui.dll",
    "d2d1.dll", "d3d9.dll", "d3d11.dll", "d3d12.dll", "d3dcompiler_47.dll",
    "dbghelp.dll", "dcomp.dll", "dnsapi.dll", "dsound.dll", "dwmapi.dll",
    "dwrite.dll", "dxgi.dll", "dxva2.dll", "evr.dll", "gdi32.dll", "hid.dll",
    "imm32.dll", "iphlpapi.dll", "kernel32.dll", "kernelbase.dll", "ksuser.dll",
    "mf.dll", "mfplat.dll", "mfreadwrite.dll", "mmdevapi.dll", "mpr.dll",
    "msimg32.dll", "msvcrt.dll", "ncrypt.dll", "netapi32.dll", "normaliz.dll",
    "ntdll.dll", "ole32.dll", "oleaut32.dll", "opengl32.dll", "powrprof.dll",
    "propsys.dll", "psapi.dll", "rpcrt4.dll", "secur32.dll", "setupapi.dll",
    "shcore.dll", "shell32.dll", "shlwapi.dll", "ucrtbase.dll",
    "urlmon.dll", "user32.dll", "userenv.dll", "usp10.dll", "uxtheme.dll",
    "version.dll", "windowscodecs.dll", "winhttp.dll", "wininet.dll", "winmm.dll",
    "winspool.drv", "wintrust.dll", "winusb.dll", "wldap32.dll", "ws2_32.dll",
    "wtsapi32.dll",
}


def is_windows_system_dependency(dependency: str) -> bool:
    name = Path(dependency.replace("\\", "/")).name.casefold()
    return name in WINDOWS_SYSTEM_DLLS or name.startswith(("api-ms-win-", "ext-ms-win-"))


def is_linux_qt_library(dependency: str) -> bool:
    return re.fullmatch(r"libQt6[^/]+\.so(?:\.\d+)*", Path(dependency).name) is not None


def is_linux_system_dependency(dependency: str) -> bool:
    # A distro Qt must not mask a missing library from the pinned Qt kit.
    return not is_linux_qt_library(dependency) and (
        dependency.startswith(tuple(SYSTEM_LIB_PREFIXES["Linux"]))
        or Path(dependency).name.startswith(("linux-vdso", "ld-linux"))
    )


def get_direct_deps(binary: Path) -> list[str]:
    """获取二进制的直接动态库依赖名称列表。"""
    sys_name = platform.system()
    if sys_name == "Darwin":
        return _deps_macos(binary)
    if sys_name == "Linux":
        return _deps_linux(binary)
    if sys_name == "Windows":
        return _deps_windows(binary)
    return []

def _deps_macos(binary: Path) -> list[str]:
    out = subprocess.check_output(["otool", "-L", str(binary)],
                                  stderr=subprocess.PIPE, text=True, errors="replace")
    return parse_otool_dependencies(out)


def parse_otool_dependencies(output: str) -> list[str]:
    """Parse fat or thin Mach-O dependencies without treating arch headers as deps."""
    dependencies: list[str] = []
    for raw_line in output.splitlines():
        if not raw_line.startswith(("\t", " ")):
            continue
        dependency = raw_line.strip().split("(", 1)[0].strip()
        if dependency:
            dependencies.append(dependency)
    return dependencies

def _deps_linux(binary: Path) -> list[str]:
    # Verify the packaged RPATH without fallback to a developer's Qt installation.
    environment = {**os.environ, "LC_ALL": "C"}
    environment.pop("LD_LIBRARY_PATH", None)
    out = subprocess.check_output(["ldd", str(binary)],
                                  stderr=subprocess.PIPE, text=True, errors="replace",
                                  env=environment)
    return parse_ldd_dependencies(out)


def parse_ldd_dependencies(output: str) -> list[str]:
    """Keep unresolved names and absolute paths, including spaces in directory names."""
    dependencies = []
    for raw_line in output.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("linux-vdso"):
            continue
        name, separator, location = line.partition(" => ")
        if separator and location.strip() == "not found":
            dependencies.append(name.strip())
            continue
        resolved = re.match(r"(.+)\s+\(0x[0-9a-fA-F]+\)$", location.strip() if separator else line)
        if resolved:
            dependencies.append(resolved.group(1).strip())
    return dependencies


def _deps_windows(binary: Path) -> list[str]:
    out = subprocess.check_output(["dumpbin", "/dependents", str(binary)],
                                  stderr=subprocess.PIPE, text=True, errors="replace")
    result = []
    for line in out.splitlines():
        line = line.strip()
        if line.lower().endswith(".dll") and " " not in line:
            result.append(line)
    return result


def is_system_lib(dep: str) -> bool:
    """判断依赖是否是操作系统提供的系统库（无需打包）。"""
    sys_name = platform.system()
    if sys_name == "Linux":
        return is_linux_system_dependency(dep)
    prefixes = SYSTEM_LIB_PREFIXES.get(sys_name, [])
    # @rpath / @executable_path / @loader_path 都是相对引用，由包内文件提供
    if dep.startswith("@"):
        return False
    for prefix in prefixes:
        if dep.startswith(prefix):
            return True
    if sys_name == "Windows":
        return is_windows_system_dependency(dep)
    return False


def find_in_bundle(dep_name: str, bundle_files: dict[str, Path]) -> Optional[Path]:
    """在 bundle_files 字典中查找依赖库（按文件名匹配）。"""
    name = Path(dep_name).name
    return bundle_files.get(name)


def scan_bundle(stage_dir: Path) -> tuple[list[str], int]:
    """
    扫描 staging 目录内所有二进制，验证依赖完整性。
    返回 (问题数, 已检查二进制数)。
    """
    sys_name = platform.system()

    # 收集包内所有二进制文件；Linux 版本化 SONAME 的后缀不是 .so。
    all_bundle_files = [path for path in stage_dir.rglob("*") if path.is_file()]
    bundle_binaries: list[Path] = []
    for f in all_bundle_files:
        is_binary = False
        if sys_name == "Darwin":
            is_binary = f.suffix in {".so", ".dylib"} or os.access(f, os.X_OK)
        elif sys_name == "Linux":
            is_binary = ".so" in f.name or f.name == "PluginBasedApp"
        elif sys_name == "Windows":
            is_binary = f.suffix.casefold() in {".dll", ".exe"}
        if is_binary:
            bundle_binaries.append(f)

    # 建立包内文件名 → 路径的快速查找表
    bundle_files: dict[str, Path] = {f.name.casefold(): f for f in all_bundle_files}

    issues: list[str] = []
    checked = 0

    windows_dlls = {f.name.casefold() for f in bundle_binaries if f.parent == stage_dir}
    for binary in bundle_binaries:
        try:
            deps = get_direct_deps(binary)
        except (OSError, subprocess.CalledProcessError) as error:
            issues.append(f"  依赖检查失败: {binary.relative_to(stage_dir)} ({error})")
            continue
        if not deps:
            continue
        checked += 1

        for dep in deps:
            dep_name = Path(dep.replace("\\", "/")).name

            # 系统库，跳过
            if is_system_lib(dep):
                continue

            if sys_name == "Linux":
                dependency_path = Path(dep)
                if dependency_path.is_absolute():
                    try:
                        dependency_path.resolve().relative_to(stage_dir.resolve())
                    except ValueError:
                        issues.append(
                            f"  不可重定位依赖: {binary.relative_to(stage_dir)}\n"
                            f"    → {dep}"
                        )
                    continue
                # A bare SONAME here means ldd could not resolve it with the
                # packaged RPATH. A namesake elsewhere cannot satisfy the loader.
                issues.append(f"  未解析依赖: {binary.relative_to(stage_dir)} → {dep}")
                continue

            if sys_name == "Windows":
                if dep_name.casefold() not in windows_dlls:
                    issues.append(
                        f"  缺失: {binary.relative_to(stage_dir)}\n"
                        f"    → {dep}  (包内未找到 {dep_name})"
                    )
                continue

            # macOS 相对引用（@rpath 等），检查包内是否有对应文件
            if dep.startswith("@"):
                if dep_name.casefold() not in bundle_files:
                    issues.append(
                        f"  缺失: {binary.relative_to(stage_dir)}\n"
                        f"    → {dep}  (包内未找到 {dep_name})"
                    )
                continue

            # 任何非系统绝对路径都会把发布包绑定到构建机。
            issues.append(
                f"  不可重定位依赖: {binary.relative_to(stage_dir)}\n"
                f"    → {dep}"
            )

    if not checked:
        issues.append("  没有成功解析任何二进制依赖")
    return issues, checked


def scan_runtime_resources(stage_dir: Path) -> list[str]:
    """验证运行时插件清单、元数据、插件二进制和主题资源。"""
    if (stage_dir / "Contents").is_dir():
        runtime_root = stage_dir / "Contents"
        plugin_dir = runtime_root / "PlugIns"
        theme_dir = runtime_root / "Resources" / "themes"
    elif (stage_dir / "bin").is_dir():
        runtime_root = stage_dir / "bin"
        plugin_dir = runtime_root / "plugins"
        theme_dir = runtime_root / "themes"
    else:
        runtime_root = stage_dir
        plugin_dir = runtime_root / "plugins"
        theme_dir = runtime_root / "themes"

    issues: list[str] = []
    # Platform and multimedia backends are loaded dynamically, so neither
    # ldd nor dumpbin will report their absence from the package.
    if (stage_dir / "Contents").is_dir():
        executable = runtime_root / "MacOS/PluginBasedApp"
        gui = "libqcocoa.dylib"
        backends = ("libdarwinmediaplugin.dylib", "libffmpegmediaplugin.dylib")
    elif (stage_dir / "bin").is_dir():
        executable = runtime_root / "PluginBasedApp"
        gui = "libqxcb.so"
        backends = ("libgstreamermediaplugin.so", "libffmpegmediaplugin.so")
    else:
        executable = runtime_root / "PluginBasedApp.exe"
        gui = "qwindows.dll"
        backends = ("windowsmediaplugin.dll", "ffmpegmediaplugin.dll")
    if not executable.is_file():
        issues.append(f"  缺失主程序: {executable.relative_to(stage_dir)}")
    if not (plugin_dir / "platforms" / gui).is_file():
        issues.append(f"  缺失 Qt 平台插件: platforms/{gui}")
    if not any((plugin_dir / "multimedia" / name).is_file() for name in backends):
        issues.append(f"  缺失 Qt multimedia 插件: {' 或 '.join(backends)}")

    manifest = runtime_root / "plugins.json"
    if not manifest.is_file():
        return [f"  缺失运行时插件清单: {manifest.relative_to(stage_dir)}"]

    try:
        document = json.loads(manifest.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        return [f"  无效运行时插件清单: {manifest.relative_to(stage_dir)} ({error})"]

    plugin_names = document.get("plugins") if isinstance(document, dict) else None
    if (not isinstance(plugin_names, list)
            or not all(isinstance(name, str) and name for name in plugin_names)):
        return [f"  无效运行时插件列表: {manifest.relative_to(stage_dir)}"]

    for plugin_name in plugin_names:
        metadata = plugin_dir / f"{plugin_name}.json"
        if not metadata.is_file():
            issues.append(f"  缺失插件元数据: {metadata.relative_to(stage_dir)}")

        # Match PluginDiscovery's filters. macOS MODULE targets also use .so.
        suffix = ".dll" if executable.suffix == ".exe" else ".so"
        library = f"{plugin_name}{suffix}"
        if not any((plugin_dir / name).is_file() for name in (library, f"lib{library}")):
            issues.append(
                f"  缺失插件二进制: {plugin_dir.relative_to(stage_dir)}/{library} 或 lib{library}"
            )

    if not theme_dir.is_dir() or not any(theme_dir.glob("*.json")):
        issues.append(f"  缺失主题资源: {theme_dir.relative_to(stage_dir)}/*.json")

    return issues


def build_info_path(stage_dir: Path) -> Path:
    if (stage_dir / "Contents").is_dir():
        return stage_dir / "Contents" / "Resources" / "build-info.json"
    return stage_dir / "build-info.json"


def scan_build_info(
    stage_dir: Path,
    expected_version: Optional[str] = None,
) -> list[str]:
    """Validate packaged build identity, provenance, and privacy boundaries."""
    path = build_info_path(stage_dir)
    if not path.is_file():
        return [f"  缺失构建信息: {path.relative_to(stage_dir)}"]

    try:
        document = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeDecodeError, json.JSONDecodeError) as error:
        return [f"  无效构建信息: {path.relative_to(stage_dir)} ({error})"]

    if not isinstance(document, dict):
        return [f"  无效构建信息: {path.relative_to(stage_dir)} (根节点必须为 object)"]

    issues: list[str] = []
    required_strings = (
        "productName", "productVersion", "displayVersion", "gitCommit",
        "gitShortCommit", "gitTag", "gitTreeState", "buildType",
        "platform", "architecture", "compiler", "qtVersion",
    )
    if document.get("schemaVersion") != 1:
        issues.append("  build-info.json schemaVersion 必须为 1")
    for key in required_strings:
        if not isinstance(document.get(key), str):
            issues.append(f"  build-info.json 字段必须为字符串: {key}")
    for key in ("gitRef", "branch", "hostname", "sourceDir", "remoteUrl"):
        if key in document:
            issues.append(f"  build-info.json 包含禁止字段: {key}")
    if issues:
        return issues

    version = document["productVersion"]
    commit = document["gitCommit"]
    short_commit = document["gitShortCommit"]
    tree_state = document["gitTreeState"]
    display_version = document["displayVersion"]

    if expected_version is not None and version != expected_version:
        issues.append(f"  构建版本不一致: {version} != {expected_version}")
    if tree_state not in {"clean", "dirty", "unknown"}:
        issues.append(f"  无效源码状态: {tree_state}")
    if commit:
        if (len(commit) not in {40, 64}
                or any(char not in "0123456789abcdefABCDEF" for char in commit)):
            issues.append("  gitCommit 必须为 40 或 64 位十六进制提交")
        elif short_commit != commit[:8]:
            issues.append("  gitShortCommit 与 gitCommit 不一致")
    elif tree_state != "unknown" or short_commit != "unknown":
        issues.append("  未知 Git 提交必须同时使用 unknown 状态和构建号")
    if not (display_version == version
            or display_version.startswith(version + "+")):
        issues.append("  displayVersion 与 productVersion 不一致")
    return issues


def main() -> None:
    parser = argparse.ArgumentParser(description="发布包完整性验证")
    parser.add_argument("--stage-dir", type=Path, required=True, help="staging 目录或 .app bundle")
    parser.add_argument("--expected-version", help="预期产品版本（例如 1.0.0）")
    parser.add_argument("--strict",    action="store_true",       help="警告也视为失败")
    args = parser.parse_args()

    stage = args.stage_dir.resolve()
    if not stage.exists():
        fail(f"目录不存在: {stage}")
        sys.exit(1)

    step("扫描发布包依赖")
    info(f"目录: {stage}")

    dependency_issues, checked = scan_bundle(stage)
    resource_issues = scan_runtime_resources(stage)
    build_info_issues = scan_build_info(stage, args.expected_version)
    issues = dependency_issues + resource_issues + build_info_issues

    print()
    info(f"已检查二进制: {checked}")

    if not issues:
        ok("所有依赖均可在包内解析，发布包完整")
        sys.exit(0)
    else:
        fail(f"发现 {len(issues)} 个依赖问题：")
        for issue in issues:
            print(issue)
        print()
        fail("发布包不完整，请根据上述路径补齐依赖或运行时资源")
        sys.exit(1)


if __name__ == "__main__":
    main()
