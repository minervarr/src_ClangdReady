"""Command line entry point for the build database creator."""

from __future__ import annotations

import argparse
import json
import os
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Iterable, Sequence

from . import __version__, android, clangd, cmake, coverage, merge, state, ui, util
from .discovery import (
    ANDROID,
    FIRST_PARTY,
    THIRD_PARTY,
    TOP_LEVEL,
    AndroidProject,
    BuildDir,
    Discovery,
    Project,
    discover,
)
from .model import CoverageStats, DbSource, MergeResult


@dataclass
class Options:
    workspace: Path
    cache_dir: Path
    jobs: int = 4
    json: bool = False
    dry_run: bool = False
    force: bool = False
    verbose: bool = False
    no_android: bool = False
    include_third_party: bool = False
    deep: bool = False
    ndk: Path | None = None
    no_synthesize: bool = False
    no_local_links: bool = False
    wait: float = 30.0
    strict: bool = False

    @property
    def merged_dir(self) -> Path:
        return self.cache_dir / "merged"

    @property
    def merged_db(self) -> Path:
        return self.merged_dir / "compile_commands.json"

    @property
    def dbs_dir(self) -> Path:
        return self.cache_dir / "dbs"

    @property
    def builds_dir(self) -> Path:
        return self.cache_dir / "builds"


@dataclass
class Stage:
    label: str
    project: Project
    build_dir: Path
    fresh: bool = False
    build_type: str | None = None
    extra_args: list[str] = field(default_factory=list)
    kind: str = "other"


@dataclass
class StageResult:
    label: str
    source: DbSource | None
    result: util.CommandResult | None
    note: str = ""


def _common_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(add_help=False)
    parser.add_argument("--workspace", "-w", type=Path, default=Path.cwd(), help="workspace root (default: current directory)")
    parser.add_argument("--cache-dir", type=Path, help="cache directory (default: <workspace>/.cache/bdc)")
    parser.add_argument("--jobs", "-j", type=int, default=min(8, os.cpu_count() or 4), help="parallel configure jobs")
    parser.add_argument("--json", action="store_true", help="machine-readable output")
    parser.add_argument("--dry-run", action="store_true", help="print commands without running them")
    parser.add_argument("--force", action="store_true", help="replace regular files, keeping a backup")
    parser.add_argument("--verbose", "-v", action="store_true", help="print commands")
    parser.add_argument("--no-android", action="store_true", help="skip Android projects")
    parser.add_argument("--include-third-party", action="store_true", help="include third-party CMake roots in discovery")
    parser.add_argument("--deep", action="store_true", help="configure first-party/third-party projects without build dirs")
    parser.add_argument("--ndk", type=Path, help="Android NDK path")
    parser.add_argument("--no-synthesize", action="store_true", help="do not synthesize entries for uncovered files")
    parser.add_argument("--no-local-links", action="store_true", help="do not create per-project compile_commands.json links")
    parser.add_argument("--wait", type=float, default=30.0, help="seconds to wait for the workspace lock")
    parser.add_argument("--strict", action="store_true", help="fail check when files are uncovered")
    return parser


def _default_cache(workspace: Path) -> Path:
    local = workspace / ".cache" / "bdc"
    if not util.is_git_repo(workspace):
        return local
    if util.git_ignored(workspace, ".cache/bdc"):
        return local
    base = Path(os.environ.get("XDG_CACHE_HOME", Path.home() / ".cache")) / "builddb"
    digest = util.sha256_text(os.fspath(workspace))[:12]
    return base / (util.slugify(workspace.name) + "-" + digest)


def _options(args: argparse.Namespace) -> Options:
    workspace = args.workspace.expanduser().resolve()
    cache = args.cache_dir.expanduser().resolve() if args.cache_dir else _default_cache(workspace)
    return Options(
        workspace=workspace,
        cache_dir=cache,
        jobs=max(1, args.jobs),
        json=args.json,
        dry_run=args.dry_run,
        force=args.force,
        verbose=args.verbose,
        no_android=args.no_android,
        include_third_party=args.include_third_party,
        deep=args.deep,
        ndk=args.ndk,
        no_synthesize=args.no_synthesize,
        no_local_links=args.no_local_links,
        wait=args.wait,
        strict=args.strict,
    )


def _discover(options: Options) -> Discovery:
    return discover(
        options.workspace,
        include_third_party=options.include_third_party,
        include_test=False,
    )


def _fresh_build_dir(options: Options, project: Project) -> Path:
    try:
        rel = project.root.relative_to(options.workspace)
        name = project.root.name if os.fspath(rel) == "." else os.fspath(rel)
    except ValueError:
        name = os.fspath(project.root)
    return options.builds_dir / (project.kind + "-" + util.slugify(name))


def _fresh_extra_args(project: Project) -> list[str]:
    name = project.root.name
    args: list[str] = []
    if name in {"app_shell", "App_shell"}:
        for candidate in ("vk_canvas", "Vk_Canvas_Lb_LAW"):
            sibling = project.root.parent / candidate
            if (sibling / "core" / "CMakeLists.txt").is_file():
                args.append("-DVK_CANVAS_DIR=" + os.fspath(sibling))
                break
    if name == "audio_engine":
        args += [
            "-DAUDIO_ENGINE_BUILD_DECODERS=OFF",
            "-DAUDIO_ENGINE_BUILD_TOOLS=OFF",
        ]
    return args


def _valid_builds(project: Project) -> list[BuildDir]:
    return [build for build in project.build_dirs if build.valid and not build.tracked_build]


def _stages(options: Options, discovery: Discovery) -> list[Stage]:
    stages: list[Stage] = []
    for project in discovery.projects:
        if project.kind == TOP_LEVEL:
            builds = _valid_builds(project)
            if builds:
                for build in builds:
                    stages.append(Stage(project.name + ":" + build.path.name, project, build.path, kind=project.kind))
            else:
                stages.append(
                    Stage(
                        project.name + ":fresh",
                        project,
                        _fresh_build_dir(options, project),
                        fresh=True,
                        build_type="Debug",
                        kind=project.kind,
                    )
                )
        elif project.kind == FIRST_PARTY:
            builds = _valid_builds(project)
            if builds:
                for build in builds:
                    stages.append(Stage(project.name + ":" + build.path.name, project, build.path, kind=project.kind))
            elif options.deep:
                stages.append(
                    Stage(
                        project.name + ":fresh",
                        project,
                        _fresh_build_dir(options, project),
                        fresh=True,
                        build_type="Debug",
                        extra_args=_fresh_extra_args(project),
                        kind=project.kind,
                    )
                )
        elif project.kind == THIRD_PARTY and options.deep:
            builds = _valid_builds(project)
            if builds:
                for build in builds:
                    stages.append(Stage(project.name + ":" + build.path.name, project, build.path, kind=project.kind))
            else:
                stages.append(
                    Stage(
                        project.name + ":fresh",
                        project,
                        _fresh_build_dir(options, project),
                        fresh=True,
                        build_type="Debug",
                        kind=project.kind,
                    )
                )
    return stages


def _run_stage(options: Options, stage: Stage) -> StageResult:
    source, result = cmake.configure(
        stage.project,
        stage.build_dir,
        dry_run=options.dry_run,
        verbose=options.verbose,
        extra_args=stage.extra_args,
        build_type=stage.build_type,
        fresh=stage.fresh,
    )
    if source is not None:
        total, _entries = cmake.verify_db(source.path)
        source.entries = total
        return StageResult(stage.label, source, result)
    if (stage.build_dir / "build.ninja").is_file() and util.which("ninja"):
        output = options.dbs_dir / (util.slugify(stage.label) + ".json")
        source, compdb_result = cmake.harvest_compdb(
            stage.build_dir,
            output,
            dry_run=options.dry_run,
            verbose=options.verbose,
            project_root=stage.project.configure_root,
            kind=stage.kind,
        )
        if source is not None:
            total, _entries = cmake.verify_db(source.path)
            source.entries = total
            return StageResult(stage.label, source, compdb_result, "configure failed; harvested compdb")
    return StageResult(stage.label, None, result, "configure failed")


def _run_stages(options: Options, stages: Sequence[Stage]) -> list[StageResult]:
    results: list[StageResult] = []
    if not stages:
        return results
    if options.jobs <= 1 or options.dry_run:
        for index, stage in enumerate(stages, 1):
            ui.step(f"[{index}/{len(stages)}] {stage.label}")
            results.append(_run_stage(options, stage))
    else:
        with ThreadPoolExecutor(max_workers=options.jobs) as pool:
            futures = {pool.submit(_run_stage, options, stage): stage for stage in stages}
            for index, future in enumerate(as_completed(futures), 1):
                stage = futures[future]
                ui.step(f"[{index}/{len(stages)}] {stage.label}")
                try:
                    results.append(future.result())
                except Exception as exc:  # pragma: no cover - defensive
                    results.append(StageResult(stage.label, None, None, f"unexpected error: {exc}"))
    for result in results:
        if result.source is not None:
            count = result.source.valid_entries or result.source.entries
            ui.ok(f"{result.label}: {count} entries" + (f" ({result.note})" if result.note else ""))
        elif options.dry_run:
            ui.info(f"{result.label}: would configure")
        else:
            message = result.note or "failed"
            if result.result is not None and result.result.stderr:
                tail = result.result.stderr.strip().splitlines()[-3:]
                message += "\n  " + "\n  ".join(tail)
            ui.error(f"{result.label}: {message}")
    return results


def _external_sources(options: Options, discovery: Discovery) -> list[DbSource]:
    sources: list[DbSource] = []
    for build in discovery.external_builds:
        if build.has_db and build.db_path is not None:
            sources.append(
                DbSource(
                    path=build.db_path,
                    project_root=Path(build.home),
                    build_dir=build.path,
                    method="existing",
                    kind="external",
                    mtime=build.db_path.stat().st_mtime,
                )
            )
            continue
        if not util.which("ninja"):
            continue
        output = options.dbs_dir / ("external-" + util.slugify(os.fspath(build.path)) + ".json")
        source, result = cmake.harvest_compdb(
            build.path,
            output,
            dry_run=options.dry_run,
            verbose=options.verbose,
            project_root=Path(build.home),
            kind="external",
        )
        if source is not None:
            sources.append(source)
        else:
            ui.warn(f"external build {build.path}: compdb failed")
    return sources


def _existing_sources(options: Options, discovery: Discovery) -> list[DbSource]:
    sources: list[DbSource] = []
    for path in discovery.existing_dbs:
        try:
            resolved = path.resolve()
        except OSError:
            continue
        if not path.is_file():
            continue
        project = coverage.nearest_project(path.parent, discovery.projects)
        if project is not None:
            root = project.configure_root
            kind = project.kind
        else:
            root = path.parent
            kind = "external"
        sources.append(
            DbSource(
                path=path,
                project_root=root,
                build_dir=path.parent,
                method="existing",
                kind=kind,
                mtime=path.stat().st_mtime,
            )
        )
    return sources


def _android_sources(
    options: Options,
    discovery: Discovery,
    ndk: android.NdkInfo,
) -> tuple[list[DbSource], list[str]]:
    if not ndk.available or options.no_android:
        return [], []
    sources: list[DbSource] = []
    notes: list[str] = []
    recipes: list[android.AndroidRecipe] = []
    for project in discovery.android:
        recipe = android.build_recipe(project, ndk, options.cache_dir)
        if recipe is None:
            continue
        if recipe.note:
            notes.append(f"{project.name}: {recipe.note}")
            continue
        recipes.append(recipe)
    for recipe in recipes:
        ui.step(f"android: {recipe.project.name}")
        source, result = android.configure(recipe, dry_run=options.dry_run, verbose=options.verbose)
        if source is not None:
            sources.append(source)
            ui.ok(f"android: {recipe.project.name}: {source.entries} entries")
        else:
            notes.append(f"{recipe.project.name}: configure failed")
            if result.stderr:
                notes.append(result.stderr.strip().splitlines()[-1])
    return sources, notes


def _dedupe_sources(sources: Iterable[DbSource]) -> list[DbSource]:
    seen: set[Path] = set()
    result: list[DbSource] = []
    for source in sorted(sources, key=lambda item: os.fspath(item.path)):
        try:
            resolved = source.path.resolve()
        except OSError:
            resolved = source.path
        if resolved in seen:
            continue
        seen.add(resolved)
        result.append(source)
    return result


def _primary_source(project: Project, sources: list[DbSource]) -> DbSource | None:
    best = cmake.best_build_dir(project)
    if best is not None:
        for source in sources:
            if source.build_dir is not None and source.build_dir.resolve() == best.path.resolve():
                return source
    for source in sources:
        if source.project_root is not None and source.project_root.resolve() == project.configure_root.resolve():
            return source
    return sources[0] if sources else None


def _links(options: Options, discovery: Discovery, sources: list[DbSource], result: MergeResult) -> list[dict]:
    rows: list[dict] = []
    if options.dry_run:
        return rows
    if not options.no_local_links:
        for project in discovery.projects:
            if project.kind != TOP_LEVEL:
                continue
            primary = _primary_source(project, sources)
            if primary is None:
                continue
            status, note = clangd.write_local_link(
                project.root,
                primary.path,
                force=options.force,
                dry_run=options.dry_run,
            )
            rows.append({"path": os.fspath(project.root / "compile_commands.json"), "status": status, "note": note})
    root_status = clangd.write_root_link(
        options.workspace,
        result.database,
        force=options.force,
        dry_run=options.dry_run,
    )
    rows.append({"path": os.fspath(options.workspace / "compile_commands.json"), "status": root_status, "note": "merged database"})
    return rows


def _source_row(source: DbSource) -> dict:
    return {
        "path": os.fspath(source.path),
        "project_root": os.fspath(source.project_root) if source.project_root else None,
        "build_dir": os.fspath(source.build_dir) if source.build_dir else None,
        "method": source.method,
        "kind": source.kind,
        "entries": source.entries,
        "valid_entries": source.valid_entries,
        "note": source.note,
    }


def _coverage_row(stats: CoverageStats) -> dict:
    return {
        "total": stats.total,
        "covered": stats.covered,
        "synthesized": stats.synthesized,
        "uncovered": stats.uncovered,
        "ratio": round(stats.ratio, 4),
        "examples": stats.examples,
        "by_project": stats.by_project,
    }


def _write_status(options: Options, discovery: Discovery, ndk: android.NdkInfo, notes: list[str], link_rows: list[dict]) -> None:
    if not options.json:
        return
    # The full status is written by run_up; this helper only exists for symmetry.
    _ = (discovery, ndk, notes, link_rows)


def run_up(options: Options) -> int:
    options.cache_dir.mkdir(parents=True, exist_ok=True)
    try:
        with state.Lock(options.cache_dir / ".lock", timeout=options.wait):
            return _run_up_locked(options)
    except TimeoutError as exc:
        ui.error(str(exc))
        return 1


def _run_up_locked(options: Options) -> int:
    started = time.time()
    ui.step(f"workspace {options.workspace}")
    discovery = _discover(options)
    ndk = android.detect_ndk(options.ndk)
    stages = _stages(options, discovery)
    notes: list[str] = []
    if not discovery.projects:
        ui.error("no CMake projects found")
        return 1
    ui.step(f"{len(discovery.projects)} projects, {len(stages)} configure jobs, {len(discovery.android)} android projects")

    stage_results = _run_stages(options, stages)
    if options.dry_run:
        ui.info("dry run: no files written")
        return 0
    sources = [result.source for result in stage_results if result.source is not None]
    failed = [result for result in stage_results if result.source is None]
    sources += _external_sources(options, discovery)
    sources += _existing_sources(options, discovery)
    android_sources, android_notes = _android_sources(options, discovery, ndk)
    sources += android_sources
    notes.extend(android_notes)
    sources = _dedupe_sources(sources)

    if not sources and not options.dry_run:
        ui.error("no usable compilation databases were produced")
        return 1

    merge_result = merge.merge(
        sources,
        options.workspace,
        discovery.projects,
        options.merged_db,
        synthesize=not options.no_synthesize and not options.dry_run,
    )
    clangd_ok = clangd.write_clangd(
        options.workspace,
        options.merged_dir,
        force=options.force,
        dry_run=options.dry_run,
    )
    link_rows = _links(options, discovery, sources, merge_result)

    top_names = {project.name for project in discovery.projects if project.kind == TOP_LEVEL}
    required_failed = [result for result in failed if result.label.split(":", 1)[0] in top_names]

    manifest = {
        "tool_version": __version__,
        "workspace": os.fspath(options.workspace),
        "generated_at": util.now_iso(),
        "database": "merged/compile_commands.json",
        "complete": not required_failed,
        "database_sha256": util.sha256_file(merge_result.database) if merge_result.database.is_file() else "",
        "entries": merge_result.entries,
        "coverage": _coverage_row(merge_result.coverage),
        "inputs": state.collect_inputs(discovery),
        "projects": state.project_manifest(discovery.projects),
        "sources": [_source_row(source) for source in merge_result.sources],
        "android": {
            "ndk": os.fspath(ndk.path) if ndk.path else None,
            "version": ndk.version,
            "checked": ndk.checked,
            "status": "ok" if ndk.available else "missing",
            "notes": android_notes,
        },
        "links": link_rows,
        "notes": notes,
        "elapsed_seconds": round(time.time() - started, 2),
    }
    if not options.dry_run:
        state.write_manifest(options.cache_dir, manifest)

    if options.json:
        print(json.dumps(manifest, indent=2, ensure_ascii=False))
    else:
        rows = [
            [project.name, project.kind, os.fspath(project.primary.path) if project.primary else "-", "ok" if _primary_source(project, sources) else "no db"]
            for project in discovery.projects
            if project.kind in {TOP_LEVEL, FIRST_PARTY}
        ]
        print(ui.table(["project", "kind", "primary build", "db"], rows))
        print()
        stats = merge_result.coverage
        print(
            f"database: {merge_result.database} ({merge_result.entries} entries, {stats.ratio:.1%} covered, "
            f"{stats.synthesized} synthesized, {stats.uncovered} uncovered)"
        )
        if not ndk.available:
            print("android: skipped (no NDK; run `clangd-ready doctor` for the paths checked)")
        else:
            print(f"android: {ndk.path} ({ndk.version})")
        if notes:
            for note in notes:
                ui.warn(note)
        ui.ok(f"done in {manifest['elapsed_seconds']}s")
    return 1 if required_failed else 0


def run_ensure(options: Options) -> int:
    manifest = state.read_manifest(options.cache_dir)
    current, reason = state.is_current(manifest, options.workspace, options.cache_dir)
    if current:
        if options.json:
            print(json.dumps({"status": "ok", "reason": reason, "database": os.fspath(options.merged_db)}))
        else:
            ui.ok(f"{options.merged_db} is up to date")
        return 0
    if options.verbose and not options.json:
        ui.info(f"regenerating: {reason}")
    return run_up(options)


def _load_merged(options: Options) -> tuple[list[dict], int]:
    path = options.merged_db
    if not path.is_file():
        return [], 0
    try:
        data = util.read_json(path)
    except (OSError, json.JSONDecodeError):
        return [], 0
    return (data, len(data)) if isinstance(data, list) else ([], 0)


def run_check(options: Options) -> int:
    manifest = state.read_manifest(options.cache_dir)
    if manifest is None:
        ui.error("no manifest; run `clangd-ready up` first")
        return 1
    entries, count = _load_merged(options)
    missing_file = 0
    missing_dir = 0
    missing_compiler = 0
    for entry in entries:
        if not isinstance(entry, dict):
            continue
        file = entry.get("file")
        directory = entry.get("directory")
        if not isinstance(file, str) or not Path(file).is_file():
            missing_file += 1
        if not isinstance(directory, str) or not Path(directory).is_dir():
            missing_dir += 1
        argv = entry.get("arguments") or merge._entry_argv(entry)
        if not merge._compiler_ok(argv):
            missing_compiler += 1
    clangd_file = options.workspace / ".clangd"
    clangd_text = ""
    try:
        clangd_text = clangd_file.read_text(encoding="utf-8")
    except OSError:
        pass
    clangd_points = "CompilationDatabase:" in clangd_text and clangd.is_ours(clangd_text)
    root_link = options.workspace / "compile_commands.json"
    link_ok = root_link.is_symlink() and root_link.resolve() == options.merged_db.resolve()
    coverage_data = manifest.get("coverage", {})
    uncovered = int(coverage_data.get("uncovered", 0) or 0)
    ok = missing_file == 0 and missing_dir == 0 and missing_compiler == 0 and clangd_points and link_ok
    payload = {
        "ok": ok,
        "entries": count,
        "missing_files": missing_file,
        "missing_directories": missing_dir,
        "missing_compilers": missing_compiler,
        "clangd": clangd_points,
        "root_link": link_ok,
        "coverage": coverage_data,
    }
    if options.json:
        print(json.dumps(payload, indent=2, ensure_ascii=False))
    else:
        print(f"entries: {count}")
        print(f"missing files: {missing_file}")
        print(f"missing directories: {missing_dir}")
        print(f"missing compilers: {missing_compiler}")
        print(f".clangd: {'ok' if clangd_points else 'missing or not generated by clangd-ready'}")
        print(f"root link: {'ok' if link_ok else 'missing or wrong target'}")
        if coverage_data:
            print(
                "coverage: {covered}/{total} covered, {synthesized} synthesized, {uncovered} uncovered".format(
                    covered=coverage_data.get("covered", 0),
                    total=coverage_data.get("total", 0),
                    synthesized=coverage_data.get("synthesized", 0),
                    uncovered=coverage_data.get("uncovered", 0),
                )
            )
            for example in coverage_data.get("examples", [])[:10]:
                print(f"  uncovered: {example}")
    if not ok:
        return 1
    if options.strict and uncovered:
        return 1
    return 0


def run_status(options: Options) -> int:
    manifest = state.read_manifest(options.cache_dir)
    if manifest is None:
        if options.json:
            print(json.dumps({"status": "missing", "cache": os.fspath(options.cache_dir)}))
        else:
            ui.warn(f"no manifest in {options.cache_dir}; run `clangd-ready up`")
        return 1
    current, reason = state.is_current(manifest, options.workspace, options.cache_dir)
    payload = {"current": current, "reason": reason, **manifest}
    if options.json:
        print(json.dumps(payload, indent=2, ensure_ascii=False))
        return 0
    rows = []
    for project in manifest.get("projects", []):
        sources = [
            source
            for source in manifest.get("sources", [])
            if source.get("project_root") == project.get("configure_root")
        ]
        entries = sum(int(source.get("valid_entries", source.get("entries", 0)) or 0) for source in sources)
        rows.append(
            [
                Path(project.get("root", "")).name,
                project.get("kind", ""),
                project.get("primary") or "-",
                entries,
                "ok" if sources else "no db",
            ]
        )
    print(ui.table(["project", "kind", "primary build", "entries", "db"], rows))
    coverage_data = manifest.get("coverage", {})
    print()
    print(
        "coverage: {covered}/{total} covered, {synthesized} synthesized, {uncovered} uncovered".format(
            covered=coverage_data.get("covered", 0),
            total=coverage_data.get("total", 0),
            synthesized=coverage_data.get("synthesized", 0),
            uncovered=coverage_data.get("uncovered", 0),
        )
    )
    android_data = manifest.get("android", {})
    print(f"android: {android_data.get('status', 'unknown')} {android_data.get('ndk') or ''}")
    print(f"current: {'yes' if current else 'no'} ({reason})")
    return 0


def run_doctor(options: Options) -> int:
    ndk = android.detect_ndk(options.ndk)
    checks = {
        "cmake": cmake.cmake_version(),
        "ninja": cmake.ninja_version(),
        "clangd": clangd.clangd_version(),
        "slangc": os.fspath(Path("/opt/shader-slang/bin/slangc")) if Path("/opt/shader-slang/bin/slangc").is_file() else (util.which("slangc") or "missing"),
        "ndk": os.fspath(ndk.path) if ndk.path else "missing",
        "ndk_version": ndk.version,
        "clangd_path": clangd.clangd_path() or "missing",
    }
    manifest = state.read_manifest(options.cache_dir)
    current, reason = state.is_current(manifest, options.workspace, options.cache_dir)
    checks["manifest"] = "ok" if manifest else "missing"
    checks["current"] = current
    checks["reason"] = reason
    checks["clangd_file"] = (options.workspace / ".clangd").is_file()
    checks["merged_db"] = options.merged_db.is_file()
    if not ndk.available:
        checks["ndk_checked"] = ndk.checked
    if options.json:
        print(json.dumps(checks, indent=2, ensure_ascii=False))
    else:
        for key, value in checks.items():
            print(f"{key}: {value}")
        if not ndk.available:
            print()
            print("Android NDK not found. Install NDK 29.0.14206865 or pass --ndk PATH.")
            print("Checked:")
            for path in ndk.checked:
                print(f"  {path}")
        print()
        print("OpenCode LSP is disabled by choice; use `clangd-ready diagnose <file>` for clangd diagnostics.")
    return 0 if checks["cmake"] != "unknown" and checks["clangd"] != "missing" else 1


def run_diagnose(options: Options, file: Path) -> int:
    if not options.json:
        ui.step(f"diagnosing {file}")
    if options.dry_run:
        print(f"+ clangd --check={file} --log=error")
        return 0
    ensure_options = replace(options, json=False)
    ensure_code = run_ensure(ensure_options)
    if ensure_code != 0:
        ui.warn("ensure failed; diagnosing with the existing database")
    ndk = android.detect_ndk(options.ndk)
    return clangd.diagnose(file, ndk=ndk.path, json_mode=options.json)


def build_parser() -> argparse.ArgumentParser:
    common = _common_parser()
    parser = argparse.ArgumentParser(
        prog="clangd-ready",
        description="Create clangd compilation databases for the minervarr workspace.",
        parents=[common],
    )
    parser.add_argument("--version", action="version", version=f"clangd-ready {__version__}")
    parser.add_argument("command", nargs="?", choices=["up", "ensure", "check", "status", "doctor", "diagnose"], default=None)
    parser.add_argument("file", nargs="?", help="file for `diagnose`")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    options = _options(args)
    if args.command is None:
        if (options.cache_dir / "manifest.json").is_file():
            return run_status(options)
        return run_up(options)
    try:
        if args.command == "up":
            return run_up(options)
        if args.command == "ensure":
            return run_ensure(options)
        if args.command == "check":
            return run_check(options)
        if args.command == "status":
            return run_status(options)
        if args.command == "doctor":
            return run_doctor(options)
        if args.command == "diagnose":
            if not args.file:
                ui.error("diagnose needs a file")
                return 2
            return run_diagnose(options, Path(args.file))
        raise AssertionError(args.command)
    except KeyboardInterrupt:
        ui.error("interrupted")
        return 130
    except TimeoutError as exc:
        ui.error(str(exc))
        return 1
    except Exception as exc:  # pragma: no cover - top-level safety net
        if options.verbose:
            raise
        ui.error(str(exc))
        return 1
