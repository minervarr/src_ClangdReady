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


def nearest_project(file: Path, projects: Iterable[Project]) -> Project | None:
    resolved = file.resolve()
    best: Project | None = None
    best_depth = -1
    for project in projects:
        for root in {project.root.resolve(), project.configure_root.resolve()}:
            try:
                resolved.relative_to(root)
            except ValueError:
                continue
            depth = len(root.parts)
            if depth > best_depth:
                best = project
                best_depth = depth
    return best


def project_root_for(file: Path, projects: Iterable[Project]) -> Path | None:
    project = nearest_project(file, projects)
    if project is None:
        return None
    return project.configure_root.resolve()
