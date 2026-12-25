"""Project, build-directory and existing-database discovery."""

from __future__ import annotations

import os
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Iterable

from . import util

TOP_LEVEL = "top-level"
FIRST_PARTY = "first-party"
THIRD_PARTY = "third-party"
TEST_DUPLICATE = "test-duplicate"
ANDROID = "android"
OTHER = "other"

PRUNE_NAMES = {
    ".git",
    "node_modules",
    ".venv",
    "__pycache__",
    ".cache",
    ".ruff_cache",
    ".pytest_cache",
    ".mypy_cache",
    "dist",
    "packaging",
}
BUILD_PREFIXES = ("build", "cmake-build-", "out")


@dataclass
class BuildDir:
    path: Path
    home: str = ""
    valid: bool = False
    build_type: str = ""
    generator: str = ""
    toolchain: str = ""
    export_compile_commands: str = ""
    has_ninja: bool = False
    has_db: bool = False
    db_path: Path | None = None
    tracked_build: bool = False
    tracked_db: bool = False
    mtime: float = 0.0
    score: int = 0
    reason: str = ""

    @property
    def label(self) -> str:
        return os.fspath(self.path)


@dataclass
class Project:
    root: Path
    kind: str
    cmake_root: Path | None
    script: Path | None = None
    build_dirs: list[BuildDir] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)

    @property
    def name(self) -> str:
        return self.root.name

    @property
    def primary(self) -> BuildDir | None:
        return self.build_dirs[0] if self.build_dirs else None

    @property
    def configure_root(self) -> Path:
        return self.cmake_root or self.root


@dataclass
class AndroidProject:
    root: Path
    cmake_root: Path
    top_level: Path
    name: str
    script: Path | None = None
    kind: str = ANDROID


@dataclass
class ExternalBuild:
    path: Path
    home: str
    has_ninja: bool
    has_db: bool
    db_path: Path | None
    mtime: float


@dataclass
class Discovery:
    workspace: Path
    projects: list[Project]
    android: list[AndroidProject]
    external_builds: list[ExternalBuild]
    existing_dbs: list[Path]

    def project_by_root(self, root: Path) -> Project | None:
        for project in self.projects:
            if project.configure_root.resolve() == root.resolve():
                return project
        return None


def classify_relative(rel: str) -> str:
    parts = Path(rel).parts
    if "test" in parts and parts.index("test") == 0:
        return TEST_DUPLICATE
    joined = "/".join(parts)
    if any(part == "third_party" for part in parts) or "libs/thirdparty" in joined:
        return THIRD_PARTY
    if any(part in {"framework", "first_party"} for part in parts) or "libs/firstparty" in joined:
        return FIRST_PARTY
    if len(parts) == 1:
        return TOP_LEVEL
    return OTHER


def _is_git_root(path: Path) -> bool:
    return (path / ".git").exists()


def _has_cmake_entry(path: Path) -> bool:
    return (path / "CMakeLists.txt").is_file()


def _is_build_name(name: str) -> bool:
    return name == "build" or name.startswith(BUILD_PREFIXES[1:]) or name.startswith("build")


def _walk_pruned(root: Path, *, extra_prune: Iterable[str] = ()) -> Iterable[tuple[Path, list[str], list[str]]]:
    extra = set(extra_prune)
    for dirpath, dirnames, filenames in os.walk(root):
        dirnames[:] = [
            name
            for name in dirnames
            if name not in PRUNE_NAMES
            and name not in extra
            and not _is_build_name(name)
        ]
        yield Path(dirpath), dirnames, filenames


def _discover_top_level(workspace: Path, include_test: bool) -> list[Project]:
    projects: list[Project] = []
    for child in sorted(workspace.iterdir()):
        if not child.is_dir() or child.name.startswith("."):
            continue
        if not include_test and child.name == "test":
            continue
        if not _is_git_root(child) or not _has_cmake_entry(child):
            continue
        projects.append(Project(root=child, kind=TOP_LEVEL, cmake_root=child))
    return projects


def _discover_nested(top: Project, include_third_party: bool, include_test: bool) -> list[Project]:
    found: list[Project] = []
    for dirpath, _dirnames, filenames in _walk_pruned(top.root):
        if dirpath == top.root:
            continue
        rel = os.path.relpath(dirpath, top.root)
        kind = classify_relative(os.path.join(top.name, rel))
        if kind == TEST_DUPLICATE and not include_test:
            continue
        if kind == THIRD_PARTY and not include_third_party:
            continue
        if kind not in {FIRST_PARTY, THIRD_PARTY, TEST_DUPLICATE}:
            continue
        if not _is_git_root(dirpath):
            continue
        if not (_has_cmake_entry(dirpath) or (dirpath / "create_cmakeJSON.sh").is_file()):
            continue
        found.append(
            Project(
                root=dirpath,
                kind=kind,
                cmake_root=dirpath if _has_cmake_entry(dirpath) else None,
                script=(dirpath / "create_cmakeJSON.sh") if (dirpath / "create_cmakeJSON.sh").is_file() else None,
            )
        )
    return found


def _parse_build_dir(path: Path, project: Project) -> BuildDir:
    cache = path / "CMakeCache.txt"
    values = util.cmake_cache_values(cache)
    home = values.get("CMAKE_HOME_DIRECTORY", "")
    build = BuildDir(
        path=path,
        home=home,
        build_type=values.get("CMAKE_BUILD_TYPE", ""),
        generator=values.get("CMAKE_GENERATOR", ""),
        toolchain=values.get("CMAKE_TOOLCHAIN_FILE", ""),
        export_compile_commands=values.get("CMAKE_EXPORT_COMPILE_COMMANDS", ""),
        has_ninja=(path / "build.ninja").is_file(),
        has_db=(path / "compile_commands.json").is_file(),
        db_path=(path / "compile_commands.json") if (path / "compile_commands.json").is_file() else None,
        mtime=cache.stat().st_mtime if cache.exists() else 0.0,
    )
    expected = project.configure_root.resolve()
    try:
        actual = Path(home).resolve()
    except (OSError, RuntimeError):
        actual = Path("")
    build.valid = bool(home) and actual == expected
    if not home:
        build.reason = "no CMAKE_HOME_DIRECTORY"
    elif not build.valid:
        build.reason = f"cache belongs to {home}"
    build.tracked_build = util.git_tracked_any_under(project.root, os.path.relpath(path, project.root))
    build.tracked_db = util.git_tracked(project.root, "compile_commands.json")
    build.score = _build_score(build)
    return build


def _build_score(build: BuildDir) -> int:
    if not build.valid:
        return -1
    score = 0
    name = build.path.name.lower()
    if "debug" in name or "debug" in build.build_type.lower():
        score += 100
    if build.build_type.lower() in {"debug", "relwithdebinfo"}:
        score += 40
    if name == "build":
        score += 30
    if name == "linux":
        score += 20
    if name == "linux-debug":
        score += 10
    score += min(int(build.mtime), 10_000_000_000) // 10_000_000
    return score


def _build_candidates(project: Project) -> list[Path]:
    roots = [project.root]
    candidates: list[Path] = []
    for root in roots:
        if not root.is_dir():
            continue
        for child in sorted(root.iterdir()):
            if not child.is_dir():
                continue
            if child.name == "build" or _is_build_name(child.name):
                if (child / "CMakeCache.txt").is_file():
                    candidates.append(child)
                if child.name == "build":
                    for nested in sorted(child.iterdir()):
                        if nested.is_dir() and (nested / "CMakeCache.txt").is_file():
                            candidates.append(nested)
    unique: list[Path] = []
    seen: set[Path] = set()
    for path in candidates:
        resolved = path.resolve()
        if resolved not in seen:
            seen.add(resolved)
            unique.append(path)
    unique.sort(key=lambda p: (-_build_score(_parse_build_dir(p, project)), os.fspath(p)))
    return unique


def discover_build_dirs(project: Project) -> None:
    project.build_dirs = [_parse_build_dir(path, project) for path in _build_candidates(project)]
    project.build_dirs.sort(key=lambda item: (-item.score, item.path.name))
    if not project.build_dirs:
        project.notes.append("no build directory with CMakeCache.txt")


def _discover_external_builds(projects: list[Project]) -> list[ExternalBuild]:
    builds: list[ExternalBuild] = []
    seen: set[Path] = set()
    top_paths = {project.root.resolve() for project in projects if project.kind == TOP_LEVEL}
    top_builds = {
        build.path.resolve()
        for project in projects
        if project.kind == TOP_LEVEL
        for build in project.build_dirs
    }
    for top in [project.root for project in projects if project.kind == TOP_LEVEL]:
        for build_root in [top / "build", top / "build_release"]:
            if not build_root.is_dir():
                continue
            for dirpath, dirnames, filenames in os.walk(build_root):
                current = Path(dirpath)
                dirnames[:] = [
                    name
                    for name in dirnames
                    if name not in {".git", "CMakeFiles", "downloads", "tmp"}
                ]
                if "CMakeCache.txt" not in filenames:
                    continue
                if not (current / "build.ninja").is_file():
                    continue
                resolved = current.resolve()
                if resolved in seen or resolved in top_builds:
                    continue
                values = util.cmake_cache_values(current / "CMakeCache.txt")
                home = values.get("CMAKE_HOME_DIRECTORY", "")
                if not home or not Path(home).is_dir():
                    continue
                db = current / "compile_commands.json"
                builds.append(
                    ExternalBuild(
                        path=current,
                        home=home,
                        has_ninja=True,
                        has_db=db.is_file(),
                        db_path=db if db.is_file() else None,
                        mtime=(current / "CMakeCache.txt").stat().st_mtime,
                    )
                )
                seen.add(resolved)
                # Do not descend into this build tree; it has its own caches below.
                dirnames[:] = []
    builds.sort(key=lambda item: os.fspath(item.path))
    return builds


def _discover_android(
    workspace: Path,
    projects: list[Project],
    include_third_party: bool,
    include_test: bool,
) -> list[AndroidProject]:
    top_projects = [project for project in projects if project.kind == TOP_LEVEL]

    def top_for(path: Path) -> Path:
        matches = [project.root for project in top_projects if util.is_within(path, project.root)]
        return max(matches, key=lambda item: len(item.parts)) if matches else workspace

    found: list[AndroidProject] = []
    seen: set[Path] = set()
    for dirpath, dirnames, filenames in os.walk(workspace):
        current = Path(dirpath)
        rel = os.path.relpath(current, workspace)
        parts = Path(rel).parts
        if any(part in PRUNE_NAMES for part in parts) or any(_is_build_name(part) for part in parts):
            dirnames[:] = []
            continue
        if "test" in parts and not include_test:
            dirnames[:] = []
            continue
        if "third_party" in parts and not include_third_party:
            dirnames[:] = []
            continue
        if "CMakeLists.txt" not in filenames:
            continue
        has_script = (current / "create_cmakeJSON.sh").is_file()
        is_android_dir = (
            current.name == "android"
            or current.parent.name == "android"
            or "platform/android" in "/".join(parts)
        )
        if not has_script and not is_android_dir:
            continue
        # Only native CMake projects, not random nested source directories.
        if not (has_script or current.name == "android" or "platform/android" in "/".join(parts)):
            continue
        resolved = current.resolve()
        if resolved in seen:
            continue
        seen.add(resolved)
        found.append(
            AndroidProject(
                root=current,
                cmake_root=current,
                top_level=top_for(current),
                name=os.path.relpath(current, top_for(current)),
                script=(current / "create_cmakeJSON.sh") if has_script else None,
            )
        )
    found.sort(key=lambda item: os.fspath(item.root))
    return found


def _discover_existing_dbs(workspace: Path) -> list[Path]:
    found: list[Path] = []
    for dirpath, dirnames, filenames in os.walk(workspace):
        dirnames[:] = [
            name
            for name in dirnames
            if name not in PRUNE_NAMES and name not in {"CMakeFiles", "CMakeCache.txt"}
        ]
        if "compile_commands.json" in filenames:
            found.append(Path(dirpath) / "compile_commands.json")
    found.sort(key=lambda path: os.fspath(path))
    return found


def discover(
    workspace: Path,
    *,
    include_third_party: bool = False,
    include_test: bool = False,
) -> Discovery:
    workspace = workspace.resolve()
    projects = _discover_top_level(workspace, include_test)
    if _is_git_root(workspace) and _has_cmake_entry(workspace):
        projects.insert(0, Project(root=workspace, kind=TOP_LEVEL, cmake_root=workspace))
    deduped: list[Project] = []
    seen_roots: set[Path] = set()
    for project in projects:
        resolved = project.root.resolve()
        if resolved in seen_roots:
            continue
        seen_roots.add(resolved)
        deduped.append(project)
    projects = deduped
    nested: list[Project] = []
    for top in projects:
        nested.extend(_discover_nested(top, include_third_party, include_test))
    projects.extend(nested)
    for project in projects:
        discover_build_dirs(project)
    return Discovery(
        workspace=workspace,
        projects=projects,
        android=_discover_android(workspace, projects, include_third_party, include_test),
        external_builds=_discover_external_builds(projects),
        existing_dbs=_discover_existing_dbs(workspace),
    )
