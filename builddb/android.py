"""Android NDK detection and CMake recipes."""

from __future__ import annotations

import os
import shutil
from dataclasses import dataclass, field
from pathlib import Path
from typing import Sequence

from . import ui, util
from .discovery import AndroidProject, THIRD_PARTY
from .model import DbSource


@dataclass
class NdkInfo:
    path: Path | None
    version: str = ""
    checked: list[str] = field(default_factory=list)

    @property
    def available(self) -> bool:
        return self.path is not None


@dataclass
class AndroidRecipe:
    project: AndroidProject
    build_dir: Path
    args: list[str]
    note: str = ""


def _valid_ndk(path: Path) -> bool:
    toolchain = path / "build" / "cmake" / "android-legacy.toolchain.cmake"
    clang = path / "toolchains" / "llvm" / "prebuilt" / "linux-x86_64" / "bin" / "clang++"
    return toolchain.is_file() and clang.is_file()


def _ndk_version(path: Path) -> str:
    source = path / "source.properties"
    try:
        for line in source.read_text(encoding="utf-8", errors="ignore").splitlines():
            if line.startswith("Pkg.Revision"):
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return path.name


def detect_ndk(explicit: Path | None = None) -> NdkInfo:
    checked: list[str] = []

    def candidates() -> list[Path]:
        if explicit is not None:
            yield explicit
        for env in ("ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "NDK_HOME", "NDK_ROOT"):
            value = os.environ.get(env)
            if value:
                yield Path(value)
        for env in ("ANDROID_HOME", "ANDROID_SDK_ROOT"):
            value = os.environ.get(env)
            if value:
                ndk_root = Path(value) / "ndk"
                if ndk_root.is_dir():
                    for child in sorted(ndk_root.iterdir(), reverse=True):
                        if child.is_dir():
                            yield child
        home = Path.home()
        for base in [home / "Android" / "Sdk" / "ndk", Path("/opt/android-sdk/ndk")]:
            if base.is_dir():
                for child in sorted(base.iterdir(), reverse=True):
                    if child.is_dir():
                        yield child
        yield Path("/opt/android-ndk")
        yield Path("/usr/lib/android-ndk")
        yield Path("/usr/local/android-ndk")

    seen: set[Path] = set()
    for candidate in candidates():
        try:
            resolved = candidate.expanduser().resolve()
        except OSError:
            continue
        if resolved in seen:
            continue
        seen.add(resolved)
        checked.append(os.fspath(resolved))
        if _valid_ndk(resolved):
            return NdkInfo(path=resolved, version=_ndk_version(resolved), checked=checked)
    return NdkInfo(path=None, checked=checked)


def _find_sibling_vk_canvas(project: AndroidProject) -> Path | None:
    parent = project.project.root.parent if hasattr(project, "project") else project.root.parent
    for name in ("vk_canvas", "Vk_Canvas_Lb_LAW"):
        candidate = parent / name
        if (candidate / "core" / "CMakeLists.txt").is_file():
            return candidate
    return None


def _android_platform(project: AndroidProject) -> str:
    name = project.name.replace(os.sep, "/")
    if name.endswith("archive_engine/platform/android"):
        return "30"
    if name.endswith("audio_engine/platform/android"):
        return "26"
    if name.endswith("android") and "framework" not in name:
        return "26"
    if "vulkan_font_engine" in name:
        return "26"
    return "24"


def _is_matrix_soxr_patch_applied(top_level: Path) -> bool:
    soxr = top_level / "third_party" / "soxr"
    patch = top_level / "patches" / "soxr-modern-cmake.patch"
    if not soxr.is_dir() or not patch.is_file():
        return True
    result = util.run(["git", "-C", soxr, "apply", "--reverse", "--check", os.fspath(patch)], timeout=15)
    return result.ok


def _ensure_whisper_generated_header(top_level: Path) -> bool:
    target = top_level / "build" / "linux" / "generated" / "ui_min_text_size.gen.h"
    if target.is_file():
        return True
    for candidate in [
        top_level / "build" / "linux-debug" / "generated" / "ui_min_text_size.gen.h",
        top_level / "build" / "linux_native" / "generated" / "ui_min_text_size.gen.h",
    ]:
        if candidate.is_file():
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(candidate, target)
            ui.warn(f"copied generated header {candidate} -> {target}")
            return True
    return False


def _audio_engine_ready(project: AndroidProject) -> bool:
    root = project.root
    # platform/android/src/main/cpp -> audio_engine root is four levels up
    engine = root.parents[3] if len(root.parents) > 3 else root
    return (
        (engine / "third_party" / "mpg123" / "src" / "libmpg123" / "libmpg123.c").is_file()
        and (engine / "third_party" / "lame" / "libmp3lame" / "lame.c").is_file()
    )


def build_recipe(project: AndroidProject, ndk: NdkInfo, cache_dir: Path) -> AndroidRecipe | None:
    assert ndk.path is not None
    top = project.top_level
    name = project.name.replace(os.sep, "/")
    build_dir = cache_dir / "builds" / ("android-" + util.slugify(name))
    args = [
        "-DCMAKE_TOOLCHAIN_FILE=" + os.fspath(ndk.path / "build" / "cmake" / "android-legacy.toolchain.cmake"),
        "-DANDROID_NDK=" + os.fspath(ndk.path),
        "-DANDROID_ABI=arm64-v8a",
        "-DANDROID_PLATFORM=android-" + _android_platform(project),
        "-DANDROID_STL=c++_shared",
        "-DCMAKE_BUILD_TYPE=Release",
        "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON",
        "-DCMAKE_POLICY_VERSION_MINIMUM=3.5",
    ]
    if "app_shell" in name:
        args.append("-DAPP_SHELL_NATIVE_APP_GLUE_DIR=" + os.fspath(ndk.path / "sources" / "android" / "native_app_glue"))
        sibling = _find_sibling_vk_canvas(project)
        if sibling is not None:
            args.append("-DVK_CANVAS_DIR=" + os.fspath(sibling))
    if "vk_canvas" in name or "vulkan_font_engine" in name or name.endswith("/android"):
        args.append("-DVCE_SLANGC=/opt/shader-slang/bin/slangc")
        args.append("-DVFE_SLANGC=/opt/shader-slang/bin/slangc")
    if "audio_engine" in name and not _audio_engine_ready(project):
        return AndroidRecipe(
            project=project,
            build_dir=build_dir,
            args=args,
            note="skipped: audio_engine mpg123/lame are not initialised",
        )
    if name.endswith("android") and "Matrix_Player" in os.fspath(project.root):
        if not _is_matrix_soxr_patch_applied(top):
            return AndroidRecipe(
                project=project,
                build_dir=build_dir,
                args=args,
                note="skipped: Matrix soxr patch is not applied (would modify the submodule)",
            )
    if name.endswith("android") and "whisper_ui_cpp" in os.fspath(project.root):
        if not _ensure_whisper_generated_header(top):
            return AndroidRecipe(
                project=project,
                build_dir=build_dir,
                args=args,
                note="skipped: missing build/linux/generated/ui_min_text_size.gen.h",
            )
    return AndroidRecipe(project=project, build_dir=build_dir, args=args)


def configure(
    recipe: AndroidRecipe,
    *,
    dry_run: bool = False,
    verbose: bool = False,
) -> tuple[DbSource | None, util.CommandResult]:
    if recipe.note.startswith("skipped"):
        return None, util.CommandResult(["cmake"], 0, "", recipe.note)
    command = [
        "cmake",
        "-S",
        os.fspath(recipe.project.cmake_root),
        "-B",
        os.fspath(recipe.build_dir),
        *recipe.args,
    ]
    result = util.run(command, dry_run=dry_run, verbose=verbose, timeout=None)
    db = recipe.build_dir / "compile_commands.json"
    if result.ok and db.is_file():
        return (
            DbSource(
                path=db,
                project_root=recipe.project.cmake_root,
                build_dir=recipe.build_dir,
                method="android-cmake",
                kind="android",
                mtime=db.stat().st_mtime,
            ),
            result,
        )
    return None, result
