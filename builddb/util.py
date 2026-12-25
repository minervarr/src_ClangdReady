"""Filesystem, hashing, git and subprocess helpers."""

from __future__ import annotations

import hashlib
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass
from datetime import datetime, timezone
from pathlib import Path
from typing import Any, Sequence


@dataclass
class CommandResult:
    args: Sequence[str]
    returncode: int
    stdout: str
    stderr: str

    @property
    def ok(self) -> bool:
        return self.returncode == 0


def now_iso() -> str:
    return datetime.now(timezone.utc).isoformat(timespec="seconds")


def which(name: str) -> str | None:
    return shutil.which(name)


def run(
    args: Sequence[str | os.PathLike[str]],
    *,
    cwd: Path | str | None = None,
    dry_run: bool = False,
    verbose: bool = False,
    timeout: float | None = None,
    env: dict[str, str] | None = None,
) -> CommandResult:
    argv = [os.fspath(a) for a in args]
    if dry_run or verbose:
        print("+ " + " ".join(shlex.quote(a) for a in argv), file=sys.stderr)
    if dry_run:
        return CommandResult(argv, 0, "", "")
    try:
        completed = subprocess.run(
            argv,
            cwd=os.fspath(cwd) if cwd is not None else None,
            capture_output=True,
            text=True,
            timeout=timeout,
            env=env,
        )
    except FileNotFoundError as exc:
        return CommandResult(argv, 127, "", str(exc))
    except subprocess.TimeoutExpired as exc:
        return CommandResult(argv, 124, exc.stdout or "", f"timeout after {timeout}s")
    return CommandResult(argv, completed.returncode, completed.stdout, completed.stderr)


def read_json(path: Path | str) -> Any:
    with open(path, "r", encoding="utf-8") as handle:
        return json.load(handle)


def atomic_write_text(path: Path | str, text: str) -> None:
    target = Path(path)
    target.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=target.name + ".", suffix=".tmp", dir=target.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as handle:
            handle.write(text)
            handle.flush()
            os.fsync(handle.fileno())
        os.replace(tmp_name, target)
        try:
            os.chmod(target, 0o644)
        except OSError:
            pass
    finally:
        try:
            os.unlink(tmp_name)
        except FileNotFoundError:
            pass


def atomic_write_json(path: Path | str, data: Any) -> str:
    text = json.dumps(data, ensure_ascii=False, sort_keys=True, separators=(",", ":")) + "\n"
    atomic_write_text(path, text)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def sha256_file(path: Path | str) -> str:
    digest = hashlib.sha256()
    with open(path, "rb") as handle:
        for block in iter(lambda: handle.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def sha256_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def is_git_repo(path: Path | str) -> bool:
    result = run(["git", "-C", path, "rev-parse", "--show-toplevel"], timeout=10)
    return result.ok


def git_tracked(path: Path | str, relative: str) -> bool:
    result = run(
        ["git", "-C", path, "ls-files", "--error-unmatch", relative],
        timeout=15,
    )
    return result.ok


def git_tracked_any_under(path: Path | str, relative: str) -> bool:
    result = run(["git", "-C", path, "ls-files", "--", relative], timeout=20)
    return result.ok and bool(result.stdout.strip())


def git_ignored(path: Path | str, relative: str) -> bool:
    result = run(["git", "-C", path, "check-ignore", "-q", relative], timeout=10)
    return result.returncode == 0


def git_root(path: Path | str) -> Path | None:
    result = run(["git", "-C", path, "rev-parse", "--show-toplevel"], timeout=10)
    if not result.ok:
        return None
    line = result.stdout.strip().splitlines()
    return Path(line[0]).resolve() if line else None


def rel_to(path: Path, root: Path) -> str:
    try:
        return os.path.relpath(path, root)
    except ValueError:
        return os.fspath(path)


def slugify(value: str, max_length: int = 80) -> str:
    cleaned = []
    for char in value:
        cleaned.append(char if char.isalnum() or char in "._-" else "-")
    slug = "".join(cleaned).strip("-")
    if not slug:
        slug = hashlib.sha1(value.encode("utf-8")).hexdigest()[:12]
    return slug[:max_length]


def unique_backup(path: Path) -> Path:
    stamp = time.strftime("%Y%m%d-%H%M%S")
    candidate = path.with_name(f"{path.name}.bak.{stamp}")
    counter = 1
    while candidate.exists():
        candidate = path.with_name(f"{path.name}.bak.{stamp}.{counter}")
        counter += 1
    return candidate


def cmake_cache_values(path: Path | str) -> dict[str, str]:
    values: dict[str, str] = {}
    try:
        with open(path, "r", encoding="utf-8", errors="ignore") as handle:
            for line in handle:
                if not line or line.startswith(("#", "//")):
                    continue
                key, sep, value = line.partition("=")
                if not sep or ":" not in key:
                    continue
                name = key.split(":", 1)[0]
                values[name] = value.strip()
    except OSError:
        pass
    return values


def is_within(child: Path, parent: Path) -> bool:
    try:
        child.resolve().relative_to(parent.resolve())
        return True
    except ValueError:
        return False


def parse_command(command: str) -> list[str]:
    try:
        return shlex.split(command)
    except ValueError:
        return command.split()
