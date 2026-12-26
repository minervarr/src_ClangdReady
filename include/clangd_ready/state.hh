// SPDX-License-Identifier: AGPL-3.0-or-later
// Manifest, freshness checks and workspace locking (port of builddb/state.py).
#pragma once
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "clangd_ready/discovery.hh"
#include "clangd_ready/json.hh"

namespace cr::state {

// flock()-based lock on a file; construct, check ok(), released on destruction.
class Lock {
 public:
  Lock(const std::string& path, double timeout_seconds);
  ~Lock();
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
  bool ok() const { return fd_ >= 0; }

 private:
  int fd_ = -1;
};

json::Array collect_inputs(const Discovery& discovery);
std::string manifest_path(const std::string& cache_dir);
std::optional<json::Value> read_manifest(const std::string& cache_dir);
void write_manifest(const std::string& cache_dir, const json::Value& data);
std::pair<bool, std::string> is_current(const std::optional<json::Value>& manifest, const std::string& workspace,
                                        const std::string& cache_dir);
json::Array project_manifest(const std::vector<Project>& projects);

}  // namespace cr::state
