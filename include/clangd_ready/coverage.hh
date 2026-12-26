// SPDX-License-Identifier: AGPL-3.0-or-later
// Source-file scanning and project attribution (port of builddb/coverage.py).
#pragma once
#include <string>
#include <unordered_map>
#include <vector>

#include "clangd_ready/discovery.hh"

namespace cr::coverage {

bool is_source(const std::string& path);
// Every C/C++/Obj-C/CUDA source of the workspace, in directory-listing order (like os.walk).
std::vector<std::string> iter_source_files(const std::string& workspace);

// Resolves every project root exactly once; answers are memoised per file and looked up through
// the ancestors of the path (O(depth), not O(projects)). This is the "nearest_project cache"
// performance fix of the original, kept on purpose.
class ProjectIndex {
 public:
  explicit ProjectIndex(const std::vector<Project>& projects);
  // Deepest project whose root or configure_root contains `file` (first project wins a tie); nullptr if none.
  const Project* nearest(const std::string& file) const;
  // nearest() for a path that is already resolved.
  const Project* nearest_resolved(const std::string& resolved) const;

 private:
  const std::vector<Project>* projects_;
  std::unordered_map<std::string, std::size_t> by_root_;  // resolved root -> first project index
  mutable std::unordered_map<std::string, const Project*> memo_;
};

}  // namespace cr::coverage
