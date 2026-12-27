// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/discovery.hh"

#include <filesystem>
#include <algorithm>
#include <set>

#include "clangd_ready/util.hh"

namespace cr {
namespace {
const char* const kPruneNames[] = {".git", "node_modules", ".venv", "__pycache__", ".cache", ".ruff_cache",
                                   ".pytest_cache", ".mypy_cache", "dist", "packaging"};

bool is_git_root(const std::string& p) { return util::exists(p + "/.git"); }
bool has_cmake_entry(const std::string& p) { return util::is_file(p + "/CMakeLists.txt"); }

std::vector<std::string> sorted_children(const std::string& dir) {
  auto v = util::list_dir(dir);
  std::sort(v.begin(), v.end());
  return v;
}
}  // namespace

std::string Project::name() const { return util::name(root); }

bool is_prune_name(const std::string& name) {
  for (const char* p : kPruneNames)
    if (name == p) return true;
  return false;
}

bool is_build_name(const std::string& name) {
  return name == "build" || util::starts_with(name, "cmake-build-") || util::starts_with(name, "out") ||
         util::starts_with(name, "build");
}

std::string classify_relative(const std::string& rel) {
  auto p = util::parts(rel);
  if (!p.empty() && p[0] == "test") return kTestDuplicate;
  std::string joined;
  for (std::size_t i = 0; i < p.size(); ++i) joined += (i ? "/" : "") + p[i];
  for (const auto& part : p)
    if (part == "third_party") return kThirdParty;
  if (util::contains(joined, "libs/thirdparty")) return kThirdParty;
  for (const auto& part : p)
    if (part == "framework" || part == "first_party") return kFirstParty;
  if (util::contains(joined, "libs/firstparty")) return kFirstParty;
  if (p.size() == 1) return kTopLevel;
  return kOther;
}

long long build_score(const BuildDir& build) {
  if (!build.valid) return -1;
  long long score = 0;
  std::string nm = util::lower(util::name(build.path));
  std::string bt = util::lower(build.build_type);
  if (util::contains(nm, "debug") || util::contains(bt, "debug")) score += 100;
  if (bt == "debug" || bt == "relwithdebinfo") score += 40;
  if (nm == "build") score += 30;
  if (nm == "linux") score += 20;
  if (nm == "linux-debug") score += 10;
  long long m = std::min<long long>(static_cast<long long>(build.mtime), 10000000000LL);
  score += m / 10000000;
  return score;
}

namespace {

// tracked_db is a property of the project, not of the build directory: ask git once.
struct TrackedDbCache {
  std::string root;
  bool known = false, value = false;
};

BuildDir parse_build_dir(const std::string& path, const Project& project, TrackedDbCache& db_cache,
                         const std::string& expected_root) {
  std::string cache = path + "/CMakeCache.txt";
  auto values = util::cmake_cache_values(cache);
  auto get = [&](const char* k) {
    auto it = values.find(k);
    return it == values.end() ? std::string() : it->second;
  };
  BuildDir b;
  b.path = path;
  b.home = get("CMAKE_HOME_DIRECTORY");
  b.build_type = get("CMAKE_BUILD_TYPE");
  b.generator = get("CMAKE_GENERATOR");
  b.toolchain = get("CMAKE_TOOLCHAIN_FILE");
  b.export_compile_commands = get("CMAKE_EXPORT_COMPILE_COMMANDS");
  b.has_ninja = util::is_file(path + "/build.ninja");
  b.has_db = util::is_file(path + "/compile_commands.json");
  if (b.has_db) b.db_path = path + "/compile_commands.json";
  b.mtime = util::exists(cache) ? util::mtime_of(cache) : 0.0;
  b.valid = !b.home.empty() && util::resolve(b.home) == expected_root;
  if (b.home.empty()) b.reason = "no CMAKE_HOME_DIRECTORY";
  else if (!b.valid) b.reason = "cache belongs to " + b.home;
  b.tracked_build = util::git_tracked_any_under(project.root, util::relpath(path, project.root));
  if (!db_cache.known || db_cache.root != project.root) {
    db_cache.root = project.root;
    db_cache.value = util::git_tracked(project.root, "compile_commands.json");
    db_cache.known = true;
  }
  b.tracked_db = db_cache.value;
  b.score = build_score(b);
  return b;
}

}  // namespace

void discover_build_dirs(Project& project) {
  std::vector<std::string> candidates;
  if (util::is_dir(project.root)) {
    for (const auto& child : sorted_children(project.root)) {
      std::string cp = project.root + "/" + child;
      if (!util::is_dir(cp)) continue;
      if (child == "build" || is_build_name(child)) {
        if (util::is_file(cp + "/CMakeCache.txt")) candidates.push_back(cp);
        if (child == "build") {
          for (const auto& nested : sorted_children(cp)) {
            std::string np = cp + "/" + nested;
            if (util::is_dir(np) && util::is_file(np + "/CMakeCache.txt")) candidates.push_back(np);
          }
        }
      }
    }
  }
  std::vector<std::string> unique;
  std::set<std::string> seen;
  for (const auto& c : candidates)
    if (seen.insert(util::resolve(c)).second) unique.push_back(c);

  std::string expected = util::resolve(project.configure_root());
  TrackedDbCache db_cache;
  std::vector<BuildDir> dirs;
  for (const auto& u : unique) dirs.push_back(parse_build_dir(u, project, db_cache, expected));
  // First ordering (score desc, path), then the final ordering (score desc, directory name), both stable.
  std::stable_sort(dirs.begin(), dirs.end(), [](const BuildDir& a, const BuildDir& b) {
    if (a.score != b.score) return a.score > b.score;
    return a.path < b.path;
  });
  std::stable_sort(dirs.begin(), dirs.end(), [](const BuildDir& a, const BuildDir& b) {
    if (a.score != b.score) return a.score > b.score;
    return util::name(a.path) < util::name(b.path);
  });
  project.build_dirs = std::move(dirs);
  if (project.build_dirs.empty()) project.notes.push_back("no build directory with CMakeCache.txt");
}

namespace {

std::vector<Project> discover_top_level(const std::string& workspace, bool include_test) {
  std::vector<Project> projects;
  for (const auto& child : sorted_children(workspace)) {
    std::string cp = workspace + "/" + child;
    if (!util::is_dir(cp) || child[0] == '.') continue;
    if (!include_test && child == "test") continue;
    auto add = [&](const std::string& root) {
      if (!is_git_root(root) || !has_cmake_entry(root)) return false;
      Project p;
      p.root = root;
      p.kind = kTopLevel;
      p.cmake_root = root;
      projects.push_back(std::move(p));
      return true;
    };
    if (add(cp)) continue;
    // A project folder <Name>/ groups the sibling repos src_*, src_<platform>_* and test_*. The links it holds
    // to repos of other project folders are skipped: those are found where they really live.
    for (const auto& part : sorted_children(cp)) {
      if (!util::starts_with(part, "src_") && !util::starts_with(part, "test_")) continue;
      std::string pp = cp + "/" + part;
      std::error_code ec;
      if (util::is_dir(pp) && !std::filesystem::is_symlink(pp, ec)) add(pp);
    }
  }
  return projects;
}

bool prunable_in_nested(const std::string& name) { return is_prune_name(name) || is_build_name(name); }

std::vector<Project> discover_nested(const Project& top, bool include_third_party, bool include_test) {
  std::vector<Project> found;
  std::string top_name = top.name();
  util::walk(top.root, [&](const std::string& dir, std::vector<std::string>& dirnames, std::vector<std::string>&) {
    dirnames.erase(std::remove_if(dirnames.begin(), dirnames.end(), prunable_in_nested), dirnames.end());
    if (dir == top.root) return;
    std::string rel = util::relpath(dir, top.root);
    std::string kind = classify_relative(top_name + "/" + rel);
    if (kind == kTestDuplicate && !include_test) return;
    if (kind == kThirdParty && !include_third_party) return;
    if (kind != kFirstParty && kind != kThirdParty && kind != kTestDuplicate) return;
    if (!is_git_root(dir)) return;
    bool script = util::is_file(dir + "/create_cmakeJSON.sh");
    if (!(has_cmake_entry(dir) || script)) return;
    Project p;
    p.root = dir;
    p.kind = kind;
    if (has_cmake_entry(dir)) p.cmake_root = dir;
    if (script) p.script = dir + "/create_cmakeJSON.sh";
    found.push_back(std::move(p));
  });
  return found;
}

std::vector<ExternalBuild> discover_external_builds(const std::vector<Project>& projects) {
  std::vector<ExternalBuild> builds;
  std::set<std::string> seen, top_builds;
  for (const auto& p : projects)
    if (p.kind == kTopLevel)
      for (const auto& b : p.build_dirs) top_builds.insert(util::resolve(b.path));
  for (const auto& p : projects) {
    if (p.kind != kTopLevel) continue;
    for (const char* sub : {"build", "build_release"}) {
      std::string build_root = p.root + "/" + sub;
      if (!util::is_dir(build_root)) continue;
      util::walk(build_root, [&](const std::string& dir, std::vector<std::string>& dirnames,
                                 std::vector<std::string>& filenames) {
        dirnames.erase(std::remove_if(dirnames.begin(), dirnames.end(),
                                      [](const std::string& n) {
                                        return n == ".git" || n == "CMakeFiles" || n == "downloads" || n == "tmp";
                                      }),
                       dirnames.end());
        if (std::find(filenames.begin(), filenames.end(), "CMakeCache.txt") == filenames.end()) return;
        if (!util::is_file(dir + "/build.ninja")) return;
        std::string resolved = util::resolve(dir);
        if (seen.count(resolved) || top_builds.count(resolved)) return;
        auto values = util::cmake_cache_values(dir + "/CMakeCache.txt");
        auto it = values.find("CMAKE_HOME_DIRECTORY");
        std::string home = it == values.end() ? "" : it->second;
        if (home.empty() || !util::is_dir(home)) return;
        ExternalBuild eb;
        eb.path = dir;
        eb.home = home;
        eb.has_ninja = true;
        eb.has_db = util::is_file(dir + "/compile_commands.json");
        if (eb.has_db) eb.db_path = dir + "/compile_commands.json";
        eb.mtime = util::mtime_of(dir + "/CMakeCache.txt");
        builds.push_back(std::move(eb));
        seen.insert(resolved);
        dirnames.clear();  // do not descend into this build tree
      });
    }
  }
  std::sort(builds.begin(), builds.end(), [](const ExternalBuild& a, const ExternalBuild& b) { return a.path < b.path; });
  return builds;
}

std::vector<AndroidProject> discover_android(const std::string& workspace, const std::vector<Project>& projects,
                                             bool include_third_party, bool include_test) {
  std::vector<std::pair<std::string, std::size_t>> tops;  // resolved root, depth
  for (const auto& p : projects)
    if (p.kind == kTopLevel) {
      std::string r = util::resolve(p.root);
      tops.emplace_back(p.root, util::parts(r).size());
    }
  std::vector<std::vector<std::string>> top_parts;
  for (const auto& t : tops) top_parts.push_back(util::parts(util::resolve(t.first)));
  auto top_for = [&](const std::string& path) {
    auto pp = util::parts(util::resolve(path));
    const std::string* best = nullptr;
    std::size_t best_len = 0;
    for (std::size_t i = 0; i < tops.size(); ++i) {
      if (util::parts_start_with(pp, top_parts[i]) && (!best || top_parts[i].size() > best_len)) {
        best = &tops[i].first;
        best_len = top_parts[i].size();
      }
    }
    return best ? *best : workspace;
  };

  std::vector<AndroidProject> found;
  std::set<std::string> seen;
  util::walk(workspace, [&](const std::string& dir, std::vector<std::string>& dirnames,
                            std::vector<std::string>& filenames) {
    std::string rel = util::relpath(dir, workspace);
    auto p = util::parts(rel);
    if (rel == ".") p.clear();
    bool prune = false, has_test = false, has_third = false;
    std::string joined;
    for (std::size_t i = 0; i < p.size(); ++i) {
      joined += (i ? "/" : "") + p[i];
      if (is_prune_name(p[i]) || is_build_name(p[i])) prune = true;
      if (p[i] == "test") has_test = true;
      if (p[i] == "third_party") has_third = true;
    }
    if (prune || (has_test && !include_test) || (has_third && !include_third_party)) {
      dirnames.clear();
      return;
    }
    if (std::find(filenames.begin(), filenames.end(), "CMakeLists.txt") == filenames.end()) return;
    bool has_script = util::is_file(dir + "/create_cmakeJSON.sh");
    std::string nm = util::name(dir);
    bool platform_android = util::contains(joined, "platform/android");
    bool is_android_dir = nm == "android" || util::name(util::parent(dir)) == "android" || platform_android;
    if (!has_script && !is_android_dir) return;
    if (!(has_script || nm == "android" || platform_android)) return;
    if (!seen.insert(util::resolve(dir)).second) return;
    AndroidProject ap;
    ap.root = dir;
    ap.cmake_root = dir;
    ap.top_level = top_for(dir);
    ap.name = util::relpath(dir, ap.top_level);
    if (has_script) ap.script = dir + "/create_cmakeJSON.sh";
    found.push_back(std::move(ap));
  });
  std::sort(found.begin(), found.end(), [](const AndroidProject& a, const AndroidProject& b) { return a.root < b.root; });
  return found;
}

std::vector<std::string> discover_existing_dbs(const std::string& workspace) {
  std::vector<std::string> found;
  util::walk(workspace, [&](const std::string& dir, std::vector<std::string>& dirnames,
                            std::vector<std::string>& filenames) {
    dirnames.erase(std::remove_if(dirnames.begin(), dirnames.end(),
                                  [](const std::string& n) { return is_prune_name(n) || n == "CMakeFiles" || n == "CMakeCache.txt"; }),
                   dirnames.end());
    if (std::find(filenames.begin(), filenames.end(), "compile_commands.json") != filenames.end())
      found.push_back(dir + "/compile_commands.json");
  });
  std::sort(found.begin(), found.end());
  return found;
}

}  // namespace

Discovery discover(const std::string& workspace_in, bool include_third_party, bool include_test) {
  std::string workspace = util::resolve(workspace_in);
  std::vector<Project> projects = discover_top_level(workspace, include_test);
  if (is_git_root(workspace) && has_cmake_entry(workspace)) {
    Project p;
    p.root = workspace;
    p.kind = kTopLevel;
    p.cmake_root = workspace;
    projects.insert(projects.begin(), std::move(p));
  }
  std::vector<Project> deduped;
  std::set<std::string> seen_roots;
  for (auto& p : projects)
    if (seen_roots.insert(util::resolve(p.root)).second) deduped.push_back(std::move(p));
  projects = std::move(deduped);
  std::vector<Project> nested;
  for (const auto& top : projects) {
    auto n = discover_nested(top, include_third_party, include_test);
    for (auto& x : n) nested.push_back(std::move(x));
  }
  for (auto& n : nested) projects.push_back(std::move(n));
  for (auto& p : projects) discover_build_dirs(p);
  Discovery d;
  d.workspace = workspace;
  d.android = discover_android(workspace, projects, include_third_party, include_test);
  d.external_builds = discover_external_builds(projects);
  d.existing_dbs = discover_existing_dbs(workspace);
  d.projects = std::move(projects);
  return d;
}

}  // namespace cr
