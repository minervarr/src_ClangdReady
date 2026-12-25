"""Shared data structures."""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path


@dataclass
class DbSource:
    path: Path
    project_root: Path | None
    build_dir: Path | None
    method: str
    kind: str = "other"
    entries: int = 0
    valid_entries: int = 0
    mtime: float = 0.0
    note: str = ""


@dataclass
class CoverageStats:
    total: int = 0
    covered: int = 0
    synthesized: int = 0
    uncovered: int = 0
    by_project: dict[str, int] = field(default_factory=dict)
    examples: list[str] = field(default_factory=list)

    @property
    def ratio(self) -> float:
        if not self.total:
            return 1.0
        return self.covered / self.total


@dataclass
class MergeResult:
    database: Path
    entries: int
    sources: list[DbSource]
    coverage: CoverageStats
    synthesized_files: list[str] = field(default_factory=list)
    uncovered_files: list[str] = field(default_factory=list)
    changed: bool = False
