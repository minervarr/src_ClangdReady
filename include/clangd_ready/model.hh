// SPDX-License-Identifier: AGPL-3.0-or-later
// Shared data structures (port of builddb/model.py).
#pragma once
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace cr {

struct DbSource {
  std::string path;
  std::optional<std::string> project_root;
  std::optional<std::string> build_dir;
  std::string method;
  std::string kind = "other";
  long long entries = 0;
  long long valid_entries = 0;
  double mtime = 0.0;
  std::string note;
};

struct CoverageStats {
  long long total = 0, covered = 0, synthesized = 0, uncovered = 0;
  std::vector<std::pair<std::string, long long>> by_project;  // first-appearance order
  std::vector<std::string> examples;
  double ratio() const { return total ? static_cast<double>(covered) / static_cast<double>(total) : 1.0; }
};

struct MergeResult {
  std::string database;
  long long entries = 0;
  std::vector<DbSource> sources;
  CoverageStats coverage;
  std::vector<std::string> synthesized_files, uncovered_files;
  bool changed = false;
};

}  // namespace cr
