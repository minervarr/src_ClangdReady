// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/cli.hh"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <set>
#include <thread>

#include "clangd_ready/android.hh"
#include "clangd_ready/clangd.hh"
#include "clangd_ready/cmake.hh"
#include "clangd_ready/coverage.hh"
#include "clangd_ready/discovery.hh"
#include "clangd_ready/json.hh"
#include "clangd_ready/merge.hh"
#include "clangd_ready/model.hh"
#include "clangd_ready/state.hh"
#include "clangd_ready/ui.hh"
#include "clangd_ready/util.hh"
#include "clangd_ready/version.hh"

namespace cr::cli {
namespace {

struct Options {
  std::string workspace, cache_dir;
  int jobs = 4;
  bool json = false, dry_run = false, force = false, verbose = false, no_android = false;
  bool include_third_party = false, deep = false, no_synthesize = false, no_local_links = false, strict = false;
  std::optional<std::string> ndk;
  double wait = 30.0;

  std::string merged_dir() const { return cache_dir + "/merged"; }
  std::string merged_db() const { return merged_dir() + "/compile_commands.json"; }
  std::string dbs_dir() const { return cache_dir + "/dbs"; }
  std::string builds_dir() const { return cache_dir + "/builds"; }
};

struct Stage {
  std::string label;
  const Project* project;
  std::string build_dir;
  bool fresh = false;
  std::string build_type;
  std::vector<std::string> extra_args;
  std::string kind = "other";
};

struct StageResult {
  std::string label;
  std::optional<DbSource> source;
  std::optional<util::CommandResult> result;
  std::string note;
};

void print(const std::string& s) { std::printf("%s\n", s.c_str()); }
std::string dump2(const json::Value& v) {
  json::DumpOptions o;
  o.indent = 2;
  return json::dump(v, o);
}
std::string percent1(double ratio) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%.1f%%", ratio * 100.0);
  return buf;
}
double round_to(double v, int digits) {
  double f = std::pow(10.0, digits);
  return std::nearbyint(v * f) / f;
}

std::string default_cache(const std::string& workspace) {
  std::string local = workspace + "/.cache/bdc";
  if (!util::is_git_repo(workspace)) return local;
  if (util::git_ignored(workspace, ".cache/bdc")) return local;
  std::string home = util::expanduser("~");
  std::string base = util::env_or("XDG_CACHE_HOME", home + "/.cache") + "/builddb";
  std::string digest = util::sha256_hex(workspace).substr(0, 12);
  return base + "/" + util::slugify(util::name(workspace)) + "-" + digest;
}

Discovery do_discover(const Options& o) { return discover(o.workspace, o.include_third_party, false); }

std::string fresh_build_dir(const Options& o, const Project& p) {
  std::string name;
  if (util::is_within(util::resolve(p.root), o.workspace)) {
    std::string rel = util::relpath(p.root, o.workspace);
    name = rel == "." ? util::name(p.root) : rel;
  } else {
    name = p.root;
  }
  return o.builds_dir() + "/" + p.kind + "-" + util::slugify(name);
}

std::vector<std::string> fresh_extra_args(const Project& p) {
  std::string name = util::name(p.root);
  std::vector<std::string> args;
  if (name == "app_shell" || name == "App_shell") {
    for (const char* c : {"vk_canvas", "Vk_Canvas_Lb_LAW"}) {
      std::string sibling = util::parent(p.root) + "/" + c;
      if (util::is_file(sibling + "/core/CMakeLists.txt")) {
        args.push_back("-DVK_CANVAS_DIR=" + sibling);
        break;
      }
    }
  }
  if (name == "audio_engine") {
    args.push_back("-DAUDIO_ENGINE_BUILD_DECODERS=OFF");
    args.push_back("-DAUDIO_ENGINE_BUILD_TOOLS=OFF");
  }
  return args;
}

std::vector<const BuildDir*> valid_builds(const Project& p) {
  std::vector<const BuildDir*> v;
  for (const auto& b : p.build_dirs)
    if (b.valid && !b.tracked_build) v.push_back(&b);
  return v;
}

std::vector<Stage> make_stages(const Options& o, const Discovery& d) {
  std::vector<Stage> stages;
  for (const auto& project : d.projects) {
    bool top = project.kind == kTopLevel, first = project.kind == kFirstParty, third = project.kind == kThirdParty;
    if (!(top || first || (third && o.deep))) continue;
    auto builds = valid_builds(project);
    if (!builds.empty()) {
      for (const auto* b : builds) {
        Stage s;
        s.label = project.name() + ":" + util::name(b->path);
        s.project = &project;
        s.build_dir = b->path;
        s.kind = project.kind;
        stages.push_back(std::move(s));
      }
    } else if (top || (first && o.deep) || (third && o.deep)) {
      Stage s;
      s.label = project.name() + ":fresh";
      s.project = &project;
      s.build_dir = fresh_build_dir(o, project);
      s.fresh = true;
      s.build_type = "Debug";
      if (first) s.extra_args = fresh_extra_args(project);
      s.kind = project.kind;
      stages.push_back(std::move(s));
    }
  }
  return stages;
}

StageResult run_stage(const Options& o, const Stage& stage) {
  auto out = cmake::configure(*stage.project, stage.build_dir, o.dry_run, o.verbose, stage.extra_args,
                              stage.build_type, stage.fresh);
  if (out.source) {
    out.source->entries = cmake::verify_db(out.source->path);
    return {stage.label, std::move(out.source), out.result, ""};
  }
  if (util::is_file(stage.build_dir + "/build.ninja") && util::which("ninja")) {
    std::string output = o.dbs_dir() + "/" + util::slugify(stage.label) + ".json";
    auto h = cmake::harvest_compdb(stage.build_dir, output, o.dry_run, o.verbose, stage.project->configure_root(),
                                   stage.kind);
    if (h.source) {
      h.source->entries = cmake::verify_db(h.source->path);
      return {stage.label, std::move(h.source), h.result, "configure failed; harvested compdb"};
    }
  }
  return {stage.label, std::nullopt, out.result, "configure failed"};
}

std::vector<StageResult> run_stages(const Options& o, const std::vector<Stage>& stages) {
  std::vector<StageResult> results;
  if (stages.empty()) return results;
  if (o.jobs <= 1 || o.dry_run) {
    for (std::size_t i = 0; i < stages.size(); ++i) {
      ui::step("[" + std::to_string(i + 1) + "/" + std::to_string(stages.size()) + "] " + stages[i].label);
      results.push_back(run_stage(o, stages[i]));
    }
  } else {
    std::atomic<std::size_t> next{0};
    std::mutex mutex;
    std::size_t done = 0;
    auto worker = [&] {
      while (true) {
        std::size_t i = next.fetch_add(1);
        if (i >= stages.size()) return;
        StageResult r;
        try {
          r = run_stage(o, stages[i]);
        } catch (const std::exception& e) {
          r = StageResult{stages[i].label, std::nullopt, std::nullopt, std::string("unexpected error: ") + e.what()};
        }
        std::lock_guard<std::mutex> lock(mutex);
        ui::step("[" + std::to_string(++done) + "/" + std::to_string(stages.size()) + "] " + stages[i].label);
        results.push_back(std::move(r));
      }
    };
    std::vector<std::thread> pool;
    std::size_t n = std::min<std::size_t>(static_cast<std::size_t>(o.jobs), stages.size());
    for (std::size_t i = 0; i < n; ++i) pool.emplace_back(worker);
    for (auto& t : pool) t.join();
  }
  for (const auto& r : results) {
    if (r.source) {
      long long count = r.source->valid_entries ? r.source->valid_entries : r.source->entries;
      ui::ok(r.label + ": " + std::to_string(count) + " entries" + (r.note.empty() ? "" : " (" + r.note + ")"));
    } else if (o.dry_run) {
      ui::info(r.label + ": would configure");
    } else {
      std::string message = r.note.empty() ? "failed" : r.note;
      if (r.result && !r.result->err.empty()) {
        std::string err = util::strip(r.result->err);
        std::vector<std::string> lines;
        std::size_t pos = 0;
        while (pos <= err.size()) {
          std::size_t nl = err.find('\n', pos);
          lines.push_back(err.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos));
          if (nl == std::string::npos) break;
          pos = nl + 1;
        }
        std::size_t from = lines.size() > 3 ? lines.size() - 3 : 0;
        for (std::size_t i = from; i < lines.size(); ++i) message += "\n  " + lines[i];
      }
      ui::error(r.label + ": " + message);
    }
  }
  return results;
}

std::vector<DbSource> external_sources(const Options& o, const Discovery& d) {
  std::vector<DbSource> sources;
  for (const auto& build : d.external_builds) {
    if (build.has_db && build.db_path) {
      DbSource s;
      s.path = *build.db_path;
      s.project_root = build.home;
      s.build_dir = build.path;
      s.method = "existing";
      s.kind = "external";
      s.mtime = util::mtime_of(*build.db_path);
      sources.push_back(std::move(s));
      continue;
    }
    if (!util::which("ninja")) continue;
    std::string output = o.dbs_dir() + "/external-" + util::slugify(build.path) + ".json";
    auto h = cmake::harvest_compdb(build.path, output, o.dry_run, o.verbose, build.home, "external");
    if (h.source) sources.push_back(std::move(*h.source));
    else ui::warn("external build " + build.path + ": compdb failed");
  }
  return sources;
}

std::vector<DbSource> existing_sources(const Discovery& d) {
  std::vector<DbSource> sources;
  coverage::ProjectIndex index(d.projects);
  for (const auto& path : d.existing_dbs) {
    if (!util::is_file(path)) continue;
    const Project* project = index.nearest(util::parent(path));
    DbSource s;
    s.path = path;
    if (project) {
      s.project_root = project->configure_root();
      s.kind = project->kind;
    } else {
      s.project_root = util::parent(path);
      s.kind = "external";
    }
    s.build_dir = util::parent(path);
    s.method = "existing";
    s.mtime = util::mtime_of(path);
    sources.push_back(std::move(s));
  }
  return sources;
}

std::pair<std::vector<DbSource>, std::vector<std::string>> android_sources(const Options& o, const Discovery& d,
                                                                          const android::NdkInfo& ndk) {
  std::vector<DbSource> sources;
  std::vector<std::string> notes;
  if (!ndk.available() || o.no_android) return {sources, notes};
  std::vector<android::Recipe> recipes;
  for (const auto& project : d.android) {
    auto recipe = android::build_recipe(project, ndk, o.cache_dir);
    if (!recipe) continue;
    if (!recipe->note.empty()) {
      notes.push_back(project.name + ": " + recipe->note);
      continue;
    }
    recipes.push_back(std::move(*recipe));
  }
  for (const auto& recipe : recipes) {
    ui::step("android: " + recipe.project.name);
    auto out = android::configure(recipe, o.dry_run, o.verbose);
    if (out.source) {
      ui::ok("android: " + recipe.project.name + ": " + std::to_string(out.source->entries) + " entries");
      sources.push_back(std::move(*out.source));
    } else {
      notes.push_back(recipe.project.name + ": configure failed");
      std::string err = util::strip(out.result.err);
      if (!err.empty()) notes.push_back(err.substr(err.rfind('\n') == std::string::npos ? 0 : err.rfind('\n') + 1));
    }
  }
  return {sources, notes};
}

std::vector<DbSource> dedupe_sources(std::vector<DbSource> sources) {
  std::stable_sort(sources.begin(), sources.end(), [](const DbSource& a, const DbSource& b) { return a.path < b.path; });
  std::set<std::string> seen;
  std::vector<DbSource> out;
  for (auto& s : sources)
    if (seen.insert(util::resolve(s.path)).second) out.push_back(std::move(s));
  return out;
}

const DbSource* primary_source(const Project& project, const std::vector<DbSource>& sources) {
  if (const BuildDir* best = cmake::best_build_dir(project)) {
    std::string want = util::resolve(best->path);
    for (const auto& s : sources)
      if (s.build_dir && util::resolve(*s.build_dir) == want) return &s;
  }
  std::string root = util::resolve(project.configure_root());
  for (const auto& s : sources)
    if (s.project_root && util::resolve(*s.project_root) == root) return &s;
  return sources.empty() ? nullptr : &sources[0];
}

json::Array make_links(const Options& o, const Discovery& d, const std::vector<DbSource>& sources,
                       const MergeResult& result) {
  json::Array rows;
  if (o.dry_run) return rows;
  if (!o.no_local_links) {
    for (const auto& project : d.projects) {
      if (project.kind != kTopLevel) continue;
      const DbSource* primary = primary_source(project, sources);
      if (!primary) continue;
      auto [status, note] = clangd::write_local_link(project.root, primary->path, o.force, o.dry_run);
      rows.push_back(json::Object{{"path", project.root + "/compile_commands.json"}, {"status", status}, {"note", note}});
    }
  }
  std::string root_status = clangd::write_root_link(o.workspace, result.database, o.force, o.dry_run);
  rows.push_back(json::Object{{"path", o.workspace + "/compile_commands.json"},
                              {"status", root_status},
                              {"note", "merged database"}});
  return rows;
}

json::Value opt_str(const std::optional<std::string>& s) { return s ? json::Value(*s) : json::Value(nullptr); }

json::Value source_row(const DbSource& s) {
  return json::Object{{"path", s.path},
                      {"project_root", opt_str(s.project_root)},
                      {"build_dir", opt_str(s.build_dir)},
                      {"method", s.method},
                      {"kind", s.kind},
                      {"entries", s.entries},
                      {"valid_entries", s.valid_entries},
                      {"note", s.note}};
}

json::Value coverage_row(const CoverageStats& st) {
  json::Object by_project;
  for (const auto& [k, v] : st.by_project) by_project.emplace_back(k, v);
  json::Array examples;
  for (const auto& e : st.examples) examples.push_back(e);
  return json::Object{{"total", st.total},
                      {"covered", st.covered},
                      {"synthesized", st.synthesized},
                      {"uncovered", st.uncovered},
                      {"ratio", round_to(st.ratio(), 4)},
                      {"examples", std::move(examples)},
                      {"by_project", std::move(by_project)}};
}

int run_up_locked(const Options& o) {
  auto started = std::chrono::steady_clock::now();
  ui::step("workspace " + o.workspace);
  Discovery discovery = do_discover(o);
  android::NdkInfo ndk = android::detect_ndk(o.ndk);
  std::vector<Stage> stages = make_stages(o, discovery);
  std::vector<std::string> notes;
  if (discovery.projects.empty()) {
    ui::error("no CMake projects found");
    return 1;
  }
  ui::step(std::to_string(discovery.projects.size()) + " projects, " + std::to_string(stages.size()) +
           " configure jobs, " + std::to_string(discovery.android.size()) + " android projects");

  std::vector<StageResult> stage_results = run_stages(o, stages);
  if (o.dry_run) {
    ui::info("dry run: no files written");
    return 0;
  }
  std::vector<DbSource> sources;
  std::vector<const StageResult*> failed;
  for (auto& r : stage_results) {
    if (r.source) sources.push_back(*r.source);
    else failed.push_back(&r);
  }
  for (auto& s : external_sources(o, discovery)) sources.push_back(std::move(s));
  for (auto& s : existing_sources(discovery)) sources.push_back(std::move(s));
  auto [android_srcs, android_notes] = android_sources(o, discovery, ndk);
  for (auto& s : android_srcs) sources.push_back(std::move(s));
  for (auto& n : android_notes) notes.push_back(n);
  sources = dedupe_sources(std::move(sources));

  if (sources.empty()) {
    ui::error("no usable compilation databases were produced");
    return 1;
  }

  MergeResult merged = merge::merge(sources, o.workspace, discovery.projects, o.merged_db(), !o.no_synthesize);
  clangd::write_clangd(o.workspace, o.merged_dir(), o.force, o.dry_run);
  json::Array link_rows = make_links(o, discovery, sources, merged);

  std::set<std::string> top_names;
  for (const auto& p : discovery.projects)
    if (p.kind == kTopLevel) top_names.insert(p.name());
  bool required_failed = false;
  for (const auto* r : failed)
    if (top_names.count(r->label.substr(0, r->label.find(':')))) required_failed = true;

  double elapsed = round_to(std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count(), 2);
  json::Array android_notes_json, notes_json, checked_json, sources_json;
  for (const auto& n : android_notes) android_notes_json.push_back(n);
  for (const auto& n : notes) notes_json.push_back(n);
  for (const auto& n : ndk.checked) checked_json.push_back(n);
  for (const auto& s : merged.sources) sources_json.push_back(source_row(s));
  json::Value manifest = json::Object{
      {"tool_version", kVersion},
      {"workspace", o.workspace},
      {"generated_at", util::now_iso()},
      {"database", "merged/compile_commands.json"},
      {"complete", !required_failed},
      {"database_sha256", util::is_file(merged.database) ? util::sha256_file(merged.database) : std::string()},
      {"entries", merged.entries},
      {"coverage", coverage_row(merged.coverage)},
      {"inputs", state::collect_inputs(discovery)},
      {"projects", state::project_manifest(discovery.projects)},
      {"sources", std::move(sources_json)},
      {"android", json::Object{{"ndk", opt_str(ndk.path)},
                               {"version", ndk.version},
                               {"checked", std::move(checked_json)},
                               {"status", ndk.available() ? "ok" : "missing"},
                               {"notes", std::move(android_notes_json)}}},
      {"links", std::move(link_rows)},
      {"notes", std::move(notes_json)},
      {"elapsed_seconds", elapsed}};
  state::write_manifest(o.cache_dir, manifest);

  if (o.json) {
    print(dump2(manifest));
  } else {
    std::vector<std::vector<std::string>> rows;
    for (const auto& p : discovery.projects) {
      if (p.kind != kTopLevel && p.kind != kFirstParty) continue;
      rows.push_back({p.name(), p.kind, p.primary() ? p.primary()->path : "-",
                      primary_source(p, sources) ? "ok" : "no db"});
    }
    print(ui::table({"project", "kind", "primary build", "db"}, rows));
    print("");
    const CoverageStats& st = merged.coverage;
    print("database: " + merged.database + " (" + std::to_string(merged.entries) + " entries, " +
          percent1(st.ratio()) + " covered, " + std::to_string(st.synthesized) + " synthesized, " +
          std::to_string(st.uncovered) + " uncovered)");
    if (!ndk.available()) print("android: skipped (no NDK; run `clangd-ready doctor` for the paths checked)");
    else print("android: " + *ndk.path + " (" + ndk.version + ")");
    for (const auto& n : notes) ui::warn(n);
    ui::ok("done in " + json::python_float_repr(elapsed) + "s");
  }
  return required_failed ? 1 : 0;
}

int run_up(const Options& o) {
  util::make_dirs(o.cache_dir);
  state::Lock lock(o.cache_dir + "/.lock", o.wait);
  if (!lock.ok()) {
    ui::error("another clangd-ready process holds " + o.cache_dir + "/.lock");
    return 1;
  }
  return run_up_locked(o);
}

int run_ensure(const Options& o) {
  auto manifest = state::read_manifest(o.cache_dir);
  auto [current, reason] = state::is_current(manifest, o.workspace, o.cache_dir);
  if (current) {
    if (o.json) {
      json::DumpOptions c;
      print(json::dump(json::Object{{"status", "ok"}, {"reason", reason}, {"database", o.merged_db()}}, c));
    } else {
      ui::ok(o.merged_db() + " is up to date");
    }
    return 0;
  }
  if (o.verbose && !o.json) ui::info("regenerating: " + reason);
  return run_up(o);
}

std::string coverage_line(const json::Value& cov) {
  auto get = [&](const char* k) { const json::Value* v = cov.find(k); return v ? v->as_int() : 0; };
  return "coverage: " + std::to_string(get("covered")) + "/" + std::to_string(get("total")) + " covered, " +
         std::to_string(get("synthesized")) + " synthesized, " + std::to_string(get("uncovered")) + " uncovered";
}

int run_check(const Options& o) {
  auto manifest = state::read_manifest(o.cache_dir);
  if (!manifest) {
    ui::error("no manifest; run `clangd-ready up` first");
    return 1;
  }
  long long count = 0, missing_file = 0, missing_dir = 0, missing_compiler = 0;
  if (auto text = util::read_file(o.merged_db())) {
    if (auto data = json::parse(*text); data && data->is_array()) {
      count = static_cast<long long>(data->as_array().size());
      for (const auto& entry : data->as_array()) {
        if (!entry.is_object()) continue;
        const json::Value* file = entry.find("file");
        const json::Value* dir = entry.find("directory");
        if (!file || !file->is_string() || !util::is_file(file->as_string())) ++missing_file;
        if (!dir || !dir->is_string() || !util::is_dir(dir->as_string())) ++missing_dir;
        if (!merge::compiler_ok(merge::entry_argv(entry))) ++missing_compiler;
      }
    }
  }
  std::string clangd_text = util::read_file(o.workspace + "/.clangd").value_or("");
  bool clangd_points = util::contains(clangd_text, "CompilationDatabase:") && clangd::is_ours(clangd_text);
  std::string root_link = o.workspace + "/compile_commands.json";
  bool link_ok = util::is_symlink(root_link) && util::resolve(root_link) == util::resolve(o.merged_db());
  const json::Value* cov_p = manifest->find("coverage");
  json::Value coverage_data = cov_p ? *cov_p : json::Value(json::Object{});
  const json::Value* unc = coverage_data.find("uncovered");
  long long uncovered = unc ? unc->as_int() : 0;
  bool ok = missing_file == 0 && missing_dir == 0 && missing_compiler == 0 && clangd_points && link_ok;
  if (o.json) {
    print(dump2(json::Object{{"ok", ok},
                             {"entries", count},
                             {"missing_files", missing_file},
                             {"missing_directories", missing_dir},
                             {"missing_compilers", missing_compiler},
                             {"clangd", clangd_points},
                             {"root_link", link_ok},
                             {"coverage", coverage_data}}));
  } else {
    print("entries: " + std::to_string(count));
    print("missing files: " + std::to_string(missing_file));
    print("missing directories: " + std::to_string(missing_dir));
    print("missing compilers: " + std::to_string(missing_compiler));
    print(std::string(".clangd: ") + (clangd_points ? "ok" : "missing or not generated by clangd-ready"));
    print(std::string("root link: ") + (link_ok ? "ok" : "missing or wrong target"));
    if (coverage_data.truthy()) {
      print(coverage_line(coverage_data));
      if (const json::Value* ex = coverage_data.find("examples")) {
        const auto& arr = ex->as_array();
        for (std::size_t i = 0; i < arr.size() && i < 10; ++i) print("  uncovered: " + arr[i].as_string());
      }
    }
  }
  if (!ok) return 1;
  if (o.strict && uncovered) return 1;
  return 0;
}

int run_status(const Options& o) {
  auto manifest = state::read_manifest(o.cache_dir);
  if (!manifest) {
    if (o.json) {
      print(json::dump(json::Object{{"status", "missing"}, {"cache", o.cache_dir}}));
    } else {
      ui::warn("no manifest in " + o.cache_dir + "; run `clangd-ready up`");
    }
    return 1;
  }
  auto [current, reason] = state::is_current(manifest, o.workspace, o.cache_dir);
  if (o.json) {
    json::Object payload{{"current", current}, {"reason", reason}};
    for (const auto& [k, v] : manifest->as_object()) {
      bool replaced = false;
      for (auto& [pk, pv] : payload)
        if (pk == k) { pv = v; replaced = true; }
      if (!replaced) payload.emplace_back(k, v);
    }
    print(dump2(std::move(payload)));
    return 0;
  }
  std::vector<std::vector<std::string>> rows;
  const json::Value* projects = manifest->find("projects");
  const json::Value* sources = manifest->find("sources");
  if (projects) {
    for (const auto& project : projects->as_array()) {
      long long entries = 0;
      bool any = false;
      const json::Value* cr = project.find("configure_root");
      if (sources) {
        for (const auto& source : sources->as_array()) {
          const json::Value* pr = source.find("project_root");
          if (!pr || !cr || !pr->is_string() || !cr->is_string() || pr->as_string() != cr->as_string()) continue;
          any = true;
          const json::Value* v = source.find("valid_entries");
          if (!v) v = source.find("entries");
          entries += v ? v->as_int() : 0;
        }
      }
      const json::Value* root = project.find("root");
      const json::Value* kind = project.find("kind");
      const json::Value* primary = project.find("primary");
      rows.push_back({util::name(root ? root->as_string() : ""), kind ? kind->as_string() : "",
                      primary && primary->truthy() ? primary->as_string() : "-", std::to_string(entries),
                      any ? "ok" : "no db"});
    }
  }
  print(ui::table({"project", "kind", "primary build", "entries", "db"}, rows));
  const json::Value* cov = manifest->find("coverage");
  print("");
  print(coverage_line(cov ? *cov : json::Value(json::Object{})));
  const json::Value* android_data = manifest->find("android");
  std::string status = "unknown", ndk;
  if (android_data) {
    if (const json::Value* s = android_data->find("status")) status = s->as_string();
    if (const json::Value* n = android_data->find("ndk"); n && n->truthy()) ndk = n->as_string();
  }
  print("android: " + status + " " + ndk);
  print(std::string("current: ") + (current ? "yes" : "no") + " (" + reason + ")");
  return 0;
}

int run_doctor(const Options& o) {
  android::NdkInfo ndk = android::detect_ndk(o.ndk);
  std::string cmake_v = cmake::cmake_version(), clangd_v = clangd::clangd_version();
  auto manifest = state::read_manifest(o.cache_dir);
  auto [current, reason] = state::is_current(manifest, o.workspace, o.cache_dir);
  std::string slangc = util::is_file("/opt/shader-slang/bin/slangc") ? "/opt/shader-slang/bin/slangc"
                                                                      : util::which("slangc").value_or("missing");
  auto cp = clangd::clangd_path();
  bool clangd_file = util::is_file(o.workspace + "/.clangd");
  bool merged_db = util::is_file(o.merged_db());
  json::Object checks{{"cmake", cmake_v},
                      {"ninja", cmake::ninja_version()},
                      {"clangd", clangd_v},
                      {"slangc", slangc},
                      {"ndk", ndk.path ? *ndk.path : std::string("missing")},
                      {"ndk_version", ndk.version},
                      {"clangd_path", cp ? *cp : std::string("missing")},
                      {"manifest", manifest ? "ok" : "missing"},
                      {"current", current},
                      {"reason", reason},
                      {"clangd_file", clangd_file},
                      {"merged_db", merged_db}};
  if (!ndk.available()) {
    json::Array checked;
    for (const auto& c : ndk.checked) checked.push_back(c);
    checks.emplace_back("ndk_checked", std::move(checked));
  }
  if (o.json) {
    print(dump2(checks));
  } else {
    for (const auto& [k, v] : checks) {
      std::string text;
      if (v.is_string()) text = v.as_string();
      else if (v.is_bool()) text = v.as_bool() ? "True" : "False";
      else if (v.is_array()) {
        text = "[";
        bool first = true;
        for (const auto& item : v.as_array()) {
          text += (first ? "'" : ", '") + item.as_string() + "'";
          first = false;
        }
        text += "]";
      }
      print(k + ": " + text);
    }
    if (!ndk.available()) {
      print("");
      print("Android NDK not found. Install NDK 29.0.14206865 or pass --ndk PATH.");
      print("Checked:");
      for (const auto& p : ndk.checked) print("  " + p);
    }
    print("");
    print("OpenCode LSP is disabled by choice; use `clangd-ready diagnose <file>` for clangd diagnostics.");
  }
  return cmake_v != "unknown" && clangd_v != "missing" ? 0 : 1;
}

int run_diagnose(const Options& o, const std::string& file) {
  if (!o.json) ui::step("diagnosing " + file);
  if (o.dry_run) {
    print("+ clangd --check=" + file + " --log=error");
    return 0;
  }
  Options quiet = o;
  quiet.json = false;
  if (run_ensure(quiet) != 0) ui::warn("ensure failed; diagnosing with the existing database");
  android::NdkInfo ndk = android::detect_ndk(o.ndk);
  return clangd::diagnose(file, ndk.path, o.json);
}

void print_help() {
  std::printf(
      "usage: clangd-ready [options] [up|ensure|check|status|doctor|diagnose] [file]\n\n"
      "Create one merged clangd compilation database for a workspace of CMake projects.\n\n"
      "commands:\n"
      "  up        configure every project and write the merged database and .clangd\n"
      "  ensure    like up, but only when something changed\n"
      "  check     verify the merged database, .clangd and the root link\n"
      "  status    show the manifest of the last run\n"
      "  doctor    show the tools found (cmake, ninja, clangd, Android NDK)\n"
      "  diagnose FILE   run clangd --check on one file\n\n"
      "options:\n"
      "  -w, --workspace DIR    workspace root (default: current directory)\n"
      "      --cache-dir DIR    cache directory (default: <workspace>/.cache/bdc)\n"
      "  -j, --jobs N           parallel configure jobs\n"
      "      --json             machine-readable output\n"
      "      --dry-run          print commands without running them\n"
      "      --force            replace regular files, keeping a backup\n"
      "  -v, --verbose          print commands\n"
      "      --no-android       skip Android projects\n"
      "      --include-third-party\n"
      "      --deep             configure first/third-party projects without build dirs\n"
      "      --ndk PATH         Android NDK path\n"
      "      --no-synthesize    do not synthesize entries for uncovered files\n"
      "      --no-local-links   do not create per-project compile_commands.json links\n"
      "      --wait SECONDS     seconds to wait for the workspace lock\n"
      "      --strict           fail check when files are uncovered\n"
      "      --version\n");
}

}  // namespace

int main(const std::vector<std::string>& args) {
  Options o;
  std::string workspace_arg, cache_arg, command, file;
  unsigned hw = std::thread::hardware_concurrency();
  o.jobs = static_cast<int>(std::min(8u, hw ? hw : 4u));
  auto usage_error = [](const std::string& m) {
    ui::error(m);
    return 2;
  };
  for (std::size_t i = 0; i < args.size(); ++i) {
    std::string a = args[i], value;
    bool has_value = false;
    if (util::starts_with(a, "--")) {
      auto eq = a.find('=');
      if (eq != std::string::npos) { value = a.substr(eq + 1); a = a.substr(0, eq); has_value = true; }
    } else if (a.size() > 2 && a[0] == '-' && (a[1] == 'w' || a[1] == 'j')) {  // -j4, -wDIR
      value = a.substr(2);
      a = a.substr(0, 2);
      has_value = true;
    }
    auto take = [&](const char* flag) -> bool {
      if (has_value) return true;
      if (i + 1 >= args.size()) { ui::error(std::string("option ") + flag + " needs a value"); return false; }
      value = args[++i];
      return true;
    };
    if (a == "-h" || a == "--help") { print_help(); return 0; }
    else if (a == "--version") { std::printf("clangd-ready %s\n", kVersion); return 0; }
    else if (a == "--workspace" || a == "-w") { if (!take("--workspace")) return 2; workspace_arg = value; }
    else if (a == "--cache-dir") { if (!take("--cache-dir")) return 2; cache_arg = value; }
    else if (a == "--jobs" || a == "-j") { if (!take("--jobs")) return 2; o.jobs = std::atoi(value.c_str()); }
    else if (a == "--ndk") { if (!take("--ndk")) return 2; o.ndk = value; }
    else if (a == "--wait") { if (!take("--wait")) return 2; o.wait = std::atof(value.c_str()); }
    else if (a == "--json") o.json = true;
    else if (a == "--dry-run") o.dry_run = true;
    else if (a == "--force") o.force = true;
    else if (a == "--verbose" || a == "-v") o.verbose = true;
    else if (a == "--no-android") o.no_android = true;
    else if (a == "--include-third-party") o.include_third_party = true;
    else if (a == "--deep") o.deep = true;
    else if (a == "--no-synthesize") o.no_synthesize = true;
    else if (a == "--no-local-links") o.no_local_links = true;
    else if (a == "--strict") o.strict = true;
    else if (util::starts_with(a, "-") && a.size() > 1) return usage_error("unrecognized option: " + a);
    else if (command.empty()) command = a;
    else if (file.empty()) file = a;
    else return usage_error("unexpected argument: " + a);
  }
  static const char* const kCommands[] = {"up", "ensure", "check", "status", "doctor", "diagnose"};
  if (!command.empty() && std::find(std::begin(kCommands), std::end(kCommands), command) == std::end(kCommands))
    return usage_error("invalid command: " + command);

  o.workspace = util::resolve(util::expanduser(workspace_arg.empty() ? util::cwd() : workspace_arg));
  o.cache_dir = cache_arg.empty() ? default_cache(o.workspace) : util::resolve(util::expanduser(cache_arg));
  o.jobs = std::max(1, o.jobs);

  try {
    if (command.empty()) return util::is_file(o.cache_dir + "/manifest.json") ? run_status(o) : run_up(o);
    if (command == "up") return run_up(o);
    if (command == "ensure") return run_ensure(o);
    if (command == "check") return run_check(o);
    if (command == "status") return run_status(o);
    if (command == "doctor") return run_doctor(o);
    if (file.empty()) return usage_error("diagnose needs a file");
    return run_diagnose(o, file);
  } catch (const std::exception& e) {
    ui::error(e.what());
    return 1;
  }
}

}  // namespace cr::cli
