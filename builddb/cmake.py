"""CMake configure and Ninja compilation-database helpers."""

from __future__ import annotations

import json
import os
from pathlib import Path
from typing import Sequence

from . import util
from .discovery import BuildDir, Project
from .model import DbSource


def cmake_version() -> str:
    result = util.run(["cmake", "--version"], timeout=20)
    return result.stdout.splitlines()[0].strip() if result.ok and result.stdout else "unknown"


def ninja_version() -> str:
    result = util.run(["ninja", "--version"], timeout=20)
    return result.stdout.strip() if result.ok else "unknown"


def configure(
    project: Project,
    build_dir: Path,
    *,
    dry_run: bool = False,
    verbose: bool = False,
    extra_args: Sequence[str] = (),
    build_type: str | None = None,
    fresh: bool = False,
    method: str = "cmake",
) -> tuple[DbSource | None, util.CommandResult]:
    source = project.configure_root
    args: list[str] = ["cmake", "-S", os.fspath(source), "-B", os.fspath(build_dir)]
    if fresh:
        if util.which("ninja"):
            args += ["-G", "Ninja"]
        if build_type:
            args += [f"-DCMAKE_BUILD_TYPE={build_type}"]
    args += ["-DCMAKE_EXPORT_COMPILE_COMMANDS=ON"]
    args += list(extra_args)
    result = util.run(args, dry_run=dry_run, verbose=verbose, timeout=None)
    db = build_dir / "compile_commands.json"
    if result.ok and db.is_file():
        return (
            DbSource(
                path=db,
                project_root=source,
                build_dir=build_dir,
                method=method,
                kind=project.kind,
                mtime=db.stat().st_mtime,
            ),
            result,
        )
    return None, result


def harvest_compdb(
    build_dir: Path,
    output: Path,
    *,
    dry_run: bool = False,
    verbose: bool = False,
    project_root: Path | None = None,
    kind: str = "other",
) -> tuple[DbSource | None, util.CommandResult]:
    result = util.run(
        ["ninja", "-C", os.fspath(build_dir), "-t", "compdb"],
        dry_run=dry_run,
        verbose=verbose,
        timeout=None,
    )
    if not result.ok:
        return None, result
    entries = filter_compdb(result.stdout)
    if dry_run:
        return (
            DbSource(
                path=output,
                project_root=project_root or build_dir,
                build_dir=build_dir,
                method="compdb",
                kind=kind,
            ),
            result,
        )
    output.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(entries, ensure_ascii=False, sort_keys=True, separators=(",", ":")) + "\n"
    util.atomic_write_text(output, text)
    return (
        DbSource(
            path=output,
            project_root=project_root or build_dir,
            build_dir=build_dir,
            method="compdb",
            kind=kind,
            entries=len(entries),
            mtime=output.stat().st_mtime,
        ),
        result,
    )


def filter_compdb(text: str) -> list[dict]:
    try:
        data = json.loads(text)
    except json.JSONDecodeError:
        return []
    if not isinstance(data, list):
        return []
    seen: set[tuple[str, str]] = set()
    entries: list[dict] = []
    for item in data:
        if not isinstance(item, dict):
            continue
        file = item.get("file")
        command = item.get("command") or item.get("arguments")
        if not file or not command or file == ".":
            continue
        try:
            if not Path(file).is_file():
                continue
        except OSError:
            continue
        key = (os.path.realpath(file), str(item.get("output", "")))
        if key in seen:
            continue
        seen.add(key)
        entries.append(item)
    entries.sort(key=lambda item: (str(item.get("file", "")), str(item.get("directory", ""))))
    return entries


def db_source_from_path(
    path: Path,
    *,
    project_root: Path | None = None,
    build_dir: Path | None = None,
    method: str = "existing",
    kind: str = "other",
) -> DbSource:
    return DbSource(
        path=path,
        project_root=project_root,
        build_dir=build_dir,
        method=method,
        kind=kind,
        mtime=path.stat().st_mtime if path.exists() else 0.0,
    )


def verify_db(path: Path) -> tuple[int, list[dict]]:
    try:
        data = util.read_json(path)
    except (OSError, json.JSONDecodeError):
        return 0, []
    if not isinstance(data, list):
        return 0, []
    return len(data), data


def best_build_dir(project: Project) -> BuildDir | None:
    for build in project.build_dirs:
        if build.valid and not build.tracked_build:
            return build
    return None
