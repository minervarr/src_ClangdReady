"""Small, dependency-free terminal helpers."""

from __future__ import annotations

import os
import sys
from typing import Iterable, Sequence


_COLOR = sys.stderr.isatty() and os.environ.get("NO_COLOR") is None


def _paint(code: str, text: str) -> str:
    return f"\033[{code}m{text}\033[0m" if _COLOR else text


def info(message: str) -> None:
    print(message, file=sys.stderr)


def step(message: str) -> None:
    print(_paint("1;34", "==>") + " " + message, file=sys.stderr)


def ok(message: str) -> None:
    print(_paint("1;32", "ok") + " " + message, file=sys.stderr)


def warn(message: str) -> None:
    print(_paint("1;33", "warn") + " " + message, file=sys.stderr)


def error(message: str) -> None:
    print(_paint("1;31", "error") + " " + message, file=sys.stderr)


def table(headers: Sequence[str], rows: Iterable[Sequence[object]]) -> str:
    rows = [[str(cell) for cell in row] for row in rows]
    widths = [len(h) for h in headers]
    for row in rows:
        for index, cell in enumerate(row):
            widths[index] = max(widths[index], len(cell))
    lines = ["  ".join(h.ljust(width) for h, width in zip(headers, widths))]
    lines.append("  ".join("-" * width for width in widths))
    for row in rows:
        lines.append("  ".join(cell.ljust(width) for cell, width in zip(row, widths)))
    return "\n".join(lines)
