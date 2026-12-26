// SPDX-License-Identifier: AGPL-3.0-or-later
// Load, validate, deduplicate and merge compilation databases (port of builddb/merge.py).
#pragma once
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "clangd_ready/coverage.hh"
#include "clangd_ready/discovery.hh"
#include "clangd_ready/json.hh"
#include "clangd_ready/model.hh"

namespace cr::merge {

struct Entry {
  std::string directory;
  std::string file;
  std::vector<std::string> arguments;
};

struct Score {
  long long depth = 0;
  int kind = 0, config = 0;
  double mtime = 0.0;
  bool operator>(const Score& o) const;
};

std::vector<std::string> entry_argv(const json::Value& entry);  // "arguments" list or shlex of "command"
bool compiler_ok(const std::vector<std::string>& argv);
std::optional<Entry> normalize_entry(const json::Value& raw, const std::string& workspace_resolved);
int config_rank(const Entry& entry);
long long ancestor_depth(const std::optional<std::string>& project_root, const std::string& file);
Score entry_score(const Entry& entry, const DbSource& source);
Entry clone_entry(const Entry& entry, const std::string& target);
bool is_android_path(const std::string& path);

// Donor entries grouped by (android, project root); every path is resolved once and never inside
// the search loop. This is the "DonorIndex bucketing" performance fix of the original.
class DonorIndex {
 public:
  struct Donor {
    const Entry* entry;
    const DbSource* source;
  };
  explicit DonorIndex(const coverage::ProjectIndex& projects) : projects_(projects) {}
  // The index keeps its own copy of the entry; `source` must outlive the index.
  void add(const Entry& entry, const DbSource& source);
  std::optional<std::pair<Entry, const DbSource*>> find(const std::string& target) const;

 private:
  struct Stored {
    std::vector<std::string> parent;
    std::string suffix;
    Entry entry;
    const DbSource* source;
  };
  struct Bucket {
    bool android;
    std::optional<std::vector<std::string>> root;
    std::vector<Stored> donors;
  };
  const coverage::ProjectIndex& projects_;
  std::vector<Bucket> buckets_;  // insertion order matters for ties
  std::unordered_map<std::string, std::size_t> bucket_of_;
  mutable std::unordered_map<const Project*, std::vector<std::string>> root_parts_;

  std::optional<std::vector<std::string>> root_parts(const std::string& path) const;
  static std::string key_of(bool android, const std::optional<std::vector<std::string>>& root);
  static const Stored* best(const std::vector<Stored>& donors, const std::vector<std::string>& parent,
                            const std::string& suffix, std::pair<int, std::size_t>& key);
};

MergeResult merge(std::vector<DbSource>& sources, const std::string& workspace, const std::vector<Project>& projects,
                  const std::string& database, bool synthesize = true);

}  // namespace cr::merge
