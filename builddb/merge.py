"""Load, validate, deduplicate and merge compilation databases."""

from __future__ import annotations

import json
import os
import shlex
import shutil
from pathlib import Path
from typing import Iterable, Sequence

from . import coverage, util
from .discovery import Project
from .model import CoverageStats, DbSource, MergeResult

_KIND_RANK = {
    "top-level": 4,
    "first-party": 3,
    "android": 2,
    "third-party": 1,
    "external": 1,
    "other": 0,
}
_COMPILER_WRAPPERS = {"ccache", "sccache", "distcc", "icecc"}


def _entry_argv(entry: dict) -> list[str]:
    arguments = entry.get("arguments")
    if isinstance(arguments, list):
        return [str(item) for item in arguments]
    command = entry.get("command")
    if isinstance(command, str) and command.strip():
        try:
            return shlex.split(command)
        except ValueError:
            return command.split()
    return []


def _compiler_ok(argv: Sequence[str]) -> bool:
    if not argv:
        return False
    index = 0
    while index < len(argv) and os.path.basename(argv[index]) in _COMPILER_WRAPPERS:
        index += 1
    if index >= len(argv):
        return False
    compiler = argv[index]
    if os.path.isabs(compiler):
        return Path(compiler).is_file()
    return shutil.which(compiler) is not None


def normalize_entry(entry: dict, workspace: Path) -> dict | None:
    if not isinstance(entry, dict):
        return None
    directory = entry.get("directory")
    file = entry.get("file")
    if not isinstance(directory, str) or not isinstance(file, str):
        return None
    directory_path = Path(directory)
    file_path = Path(file)
    if not file_path.is_absolute():
        file_path = (directory_path / file_path).resolve()
    else:
        file_path = file_path.resolve()
    if not directory_path.is_dir() or not file_path.is_file():
        return None
    if not util.is_within(file_path, workspace):
        return None
    argv = _entry_argv(entry)
    if not _compiler_ok(argv):
        return None
    normalized = {
        "directory": os.fspath(directory_path.resolve()),
        "file": os.fspath(file_path),
        "arguments": argv,
    }
    return normalized


def config_rank(entry: dict) -> int:
    argv = _entry_argv(entry)
    joined = " ".join(argv)
    if "-DNDEBUG" in argv or "-O2" in argv or "-O3" in argv:
        return 0
    if "-g" in argv or "-O0" in argv or "-Og" in argv:
        return 2
    return 1


def ancestor_depth(project_root: Path | None, file: Path) -> int:
    if project_root is None:
        return 0
    try:
        file.resolve().relative_to(project_root.resolve())
    except ValueError:
        return 0
    return len(project_root.resolve().parts)


def _source_root(source: DbSource) -> Path | None:
    return source.project_root or source.build_dir


def entry_score(entry: dict, source: DbSource) -> tuple[int, int, int, float]:
    file = Path(entry["file"])
    depth = ancestor_depth(_source_root(source), file)
    kind = _KIND_RANK.get(source.kind, 0)
    return (depth, kind, config_rank(entry), source.mtime)


def clone_entry(entry: dict, target: Path) -> dict:
    old_file = entry["file"]
    argv = list(entry.get("arguments") or _entry_argv(entry))
    cleaned: list[str] = []
    index = 0
    while index < len(argv):
        arg = argv[index]
        if arg in {"-o", "-MF", "-MT", "-MQ"}:
            index += 2
            continue
        if arg in {"-MD", "-MMD", "-MP"}:
            index += 1
            continue
        if arg == old_file:
            cleaned.append(os.fspath(target))
        else:
            cleaned.append(arg)
        index += 1
    if os.fspath(target) not in cleaned:
        cleaned.append(os.fspath(target))
    result = {
        "directory": entry["directory"],
        "file": os.fspath(target),
        "arguments": cleaned,
    }
    return result


class _DonorIndex:
    """Donor entries grouped by (android, project root); every path is resolved once, never in the search loop."""

    def __init__(self, projects: Sequence[Project]) -> None:
        self.projects = projects
        self.buckets: dict[tuple[bool, tuple[str, ...] | None], list[tuple[tuple[str, ...], str, dict, DbSource]]] = {}

    def _root_parts(self, path: Path) -> tuple[str, ...] | None:
        project = coverage.nearest_project(path, self.projects)
        return project.configure_root.resolve().parts if project else None

    def add(self, entry: dict, source: DbSource) -> None:
        donor = Path(entry["file"])
        key = (_is_android_path(donor), self._root_parts(donor))
        self.buckets.setdefault(key, []).append((donor.parent.parts, donor.suffix.lower(), entry, source))

    @staticmethod
    def _best(donors, target_parent: tuple[str, ...], suffix: str):
        best = None
        best_key: tuple[int, int] | None = None
        for parent, donor_suffix, entry, source in donors:
            common = 0
            for left, right in zip(target_parent, parent):
                if left != right:
                    break
                common += 1
            key = (1 if donor_suffix == suffix else 0, common)
            if best_key is None or key > best_key:
                best, best_key = (entry, source), key
        return best, best_key

    def find(self, target: Path) -> tuple[dict, DbSource] | None:
        android = _is_android_path(target)
        root = self._root_parts(target)
        parent = target.parent.parts
        suffix = target.suffix.lower()
        if root is not None:
            # A donor of the same project always beats any other (same_project is the first sort key).
            donors = self.buckets.get((android, root))
            if donors:
                found, _key = self._best(donors, parent, suffix)
                if found is not None:
                    return found
        best = None
        best_key: tuple[int, int] | None = None
        for (donor_android, donor_root), donors in self.buckets.items():
            if donor_android != android:
                continue
            if root is not None and donor_root is not None:
                if donor_root == root:
                    continue
                nested = donor_root[: len(root)] == root or root[: len(donor_root)] == donor_root
                if not nested:
                    continue
            found, key = self._best(donors, parent, suffix)
            if found is not None and (best_key is None or key > best_key):
                best, best_key = found, key
        return best


def _is_android_path(path: Path) -> bool:
    parts = path.parts
    return "android" in parts or "platform/android" in "/".join(parts)


def load_sources(sources: Sequence[DbSource], workspace: Path) -> tuple[dict[str, tuple[tuple[int, int, int, float], dict, DbSource]], list[DbSource]]:
    chosen: dict[str, tuple[tuple[int, int, int, float], dict, DbSource]] = {}
    loaded: list[DbSource] = []
    for source in sources:
        try:
            data = util.read_json(source.path)
        except (OSError, json.JSONDecodeError):
            continue
        if not isinstance(data, list):
            continue
        source.entries = len(data)
        source.valid_entries = 0
        for raw in data:
            entry = normalize_entry(raw, workspace)
            if entry is None:
                continue
            source.valid_entries += 1
            key = os.path.realpath(entry["file"])
            score = entry_score(entry, source)
            current = chosen.get(key)
            if current is None or score > current[0]:
                chosen[key] = (score, entry, source)
        loaded.append(source)
    return chosen, loaded


def merge(
    sources: Sequence[DbSource],
    workspace: Path,
    projects: Sequence[Project],
    database: Path,
    *,
    synthesize: bool = True,
) -> MergeResult:
    chosen, loaded = load_sources(sources, workspace)
    covered_keys = set(chosen)
    source_files = list(coverage.iter_source_files(workspace))
    synthesized: list[str] = []
    uncovered: list[str] = []

    if synthesize:
        donors = _DonorIndex(projects)
        for _score, entry, source in chosen.values():
            donors.add(entry, source)
        for file in source_files:
            key = os.path.realpath(file)
            if key in covered_keys:
                continue
            donor = donors.find(file)
            if donor is None:
                uncovered.append(os.fspath(file))
                continue
            entry, source = donor
            cloned = clone_entry(entry, file.resolve())
            score = entry_score(cloned, source)
            chosen[key] = (score, cloned, source)
            donors.add(cloned, source)
            covered_keys.add(key)
            synthesized.append(os.fspath(file))

    total = len(source_files)
    stats = CoverageStats(total=total)
    synthesized_set = set(synthesized)
    covered = 0
    syn = 0
    by_project: dict[str, int] = {}
    for file in source_files:
        key = os.path.realpath(file)
        project = coverage.nearest_project(file, projects)
        name = project.name if project else "(workspace)"
        by_project[name] = by_project.get(name, 0) + 1
        if key in covered_keys:
            if os.fspath(file) in synthesized_set:
                syn += 1
            else:
                covered += 1
    stats.covered = covered
    stats.synthesized = syn
    stats.uncovered = max(0, total - covered - syn)
    stats.by_project = by_project
    stats.examples = uncovered[:20]

    entries = [entry for _score, entry, _source in chosen.values()]
    entries.sort(key=lambda item: (item["file"], item["directory"]))
    database.parent.mkdir(parents=True, exist_ok=True)
    text = json.dumps(entries, ensure_ascii=False, sort_keys=True, separators=(",", ":")) + "\n"
    changed = True
    if database.exists():
        try:
            changed = database.read_text(encoding="utf-8") != text
        except OSError:
            changed = True
    if changed:
        util.atomic_write_text(database, text)
    return MergeResult(
        database=database,
        entries=len(entries),
        sources=loaded,
        coverage=stats,
        synthesized_files=synthesized,
        uncovered_files=uncovered,
        changed=changed,
    )
