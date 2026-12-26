// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/coverage.hh"

#include <algorithm>

#include "clangd_ready/util.hh"

namespace cr::coverage {
namespace {
const char* const kExt[] = {".c", ".cc", ".cpp", ".cxx", ".c++", ".m", ".mm", ".cu", ".cuh"};
const char* const kPrune[] = {".git", ".cache", ".venv", "__pycache__", "node_modules", "dist", "CMakeFiles", "packaging"};
bool prune_dir(const std::string& n) {
  for (const char* p : kPrune)
    if (n == p) return true;
  return false;
}
}  // namespace

bool is_source(const std::string& path) {
  std::string s = util::lower(util::suffix(path));
  for (const char* e : kExt)
    if (s == e) return true;
  return false;
}

std::vector<std::string> iter_source_files(const std::string& workspace_in) {
  std::string workspace = util::resolve(workspace_in);
  std::vector<std::string> out;
  util::walk(workspace, [&](const std::string& dir, std::vector<std::string>& dirnames,
                            std::vector<std::string>& filenames) {
    std::string rel = util::relpath(dir, workspace);
    auto p = util::parts(rel);
    if (rel == ".") p.clear();
    for (const auto& part : p) {
      if (prune_dir(part) || is_build_name(part)) {
        dirnames.clear();
        return;
      }
    }
    if (!p.empty() && p[0] == "test") {
      dirnames.clear();
      return;
    }
    dirnames.erase(std::remove_if(dirnames.begin(), dirnames.end(),
                                  [](const std::string& n) { return prune_dir(n) || is_build_name(n); }),
                   dirnames.end());
    for (const auto& f : filenames)
      if (is_source(f)) out.push_back(dir + "/" + f);
  });
  return out;
}

ProjectIndex::ProjectIndex(const std::vector<Project>& projects) : projects_(&projects) {
  for (std::size_t i = 0; i < projects.size(); ++i) {
    by_root_.emplace(util::resolve(projects[i].root), i);
    by_root_.emplace(util::resolve(projects[i].configure_root()), i);
  }
}

const Project* ProjectIndex::nearest_resolved(const std::string& resolved) const {
  // Walk from the file up to "/": the first hit is the deepest root. Among projects sharing that exact
  // root the earliest wins (emplace keeps the first), like the strict ">" of the original.
  std::string cur = resolved;
  while (true) {
    auto it = by_root_.find(cur);
    if (it != by_root_.end()) return &(*projects_)[it->second];
    if (cur.size() <= 1) return nullptr;
    cur = util::parent(cur);
  }
}

const Project* ProjectIndex::nearest(const std::string& file) const {
  auto it = memo_.find(file);
  if (it != memo_.end()) return it->second;
  const Project* best = nearest_resolved(util::resolve(file));
  memo_.emplace(file, best);
  return best;
}

}  // namespace cr::coverage
