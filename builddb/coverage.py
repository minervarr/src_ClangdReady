"""Source-file scanning and project attribution."""

from __future__ import annotations

import os
from pathlib import Path
from typing import Iterable

from . import util
from .discovery import Project, _is_build_name

SOURCE_EXTENSIONS = {
    ".c",
    ".cc",
    ".cpp",
    ".cxx",
    ".c++",
    ".m",
    ".mm",
    ".cu",
    ".cuh",
}
PRUNE_DIRS = {
    ".git",
    ".cache",
    ".venv",
    "__pycache__",
    "node_modules",
    "dist",
    "CMakeFiles",
    "packaging",
}


def is_source(path: Path) -> bool:
    return path.suffix.lower() in SOURCE_EXTENSIONS


def iter_source_files(workspace: Path) -> Iterable[Path]:
    workspace = workspace.resolve()
    for dirpath, dirnames, filenames in os.walk(workspace):
        current = Path(dirpath)
        rel = os.path.relpath(current, workspace)
        parts = Path(rel).parts
        if any(part in PRUNE_DIRS for part in parts):
            dirnames[:] = []
            continue
        if any(_is_build_name(part) for part in parts):
            dirnames[:] = []
            continue
        if parts and parts[0] == "test":
            dirnames[:] = []
            continue
        dirnames[:] = [name for name in dirnames if name not in PRUNE_DIRS and not _is_build_name(name)]
        for filename in filenames:
            path = current / filename
            if is_source(path):
                yield path


_ROOT_CACHE: dict[int, tuple[object, list[tuple[Path, int, Project]], dict[str, Project | None]]] = {}


def _roots_for(projects: Iterable[Project]):
    """Resolve every project root once per project list and memoize the answers per file."""
    key = id(projects)
    hit = _ROOT_CACHE.get(key)
    if hit is not None and hit[0] is projects:
        return hit
    items = projects if isinstance(projects, (list, tuple)) else list(projects)
    roots: list[tuple[Path, int, Project]] = []
    for project in items:
        for root in {project.root.resolve(), project.configure_root.resolve()}:
            roots.append((root, len(root.parts), project))
    entry = (projects if isinstance(projects, (list, tuple)) else items, roots, {})
    if isinstance(projects, (list, tuple)):
        _ROOT_CACHE[key] = entry
    return entry


def nearest_project(file: Path, projects: Iterable[Project]) -> Project | None:
    _owner, roots, memo = _roots_for(projects)
    cached = memo.get(str(file), memo)
    if cached is not memo:
        return cached
    resolved = file.resolve()
    best: Project | None = None
    best_depth = -1
    for root, depth, project in roots:
        if depth > best_depth and resolved.is_relative_to(root):
            best = project
            best_depth = depth
    memo[str(file)] = best
    return best


def project_root_for(file: Path, projects: Iterable[Project]) -> Path | None:
    project = nearest_project(file, projects)
    if project is None:
        return None
    return project.configure_root.resolve()
