// SPDX-License-Identifier: AGPL-3.0-or-later
// CMake configure and Ninja compilation-database helpers (port of builddb/cmake.py).
#pragma once
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "clangd_ready/discovery.hh"
#include "clangd_ready/json.hh"
#include "clangd_ready/model.hh"
#include "clangd_ready/util.hh"

namespace cr::cmake {

std::string cmake_version();
std::string ninja_version();

struct Outcome {
  std::optional<DbSource> source;
  util::CommandResult result;
};

Outcome configure(const Project& project, const std::string& build_dir, bool dry_run, bool verbose,
                  const std::vector<std::string>& extra_args, const std::string& build_type, bool fresh);
Outcome harvest_compdb(const std::string& build_dir, const std::string& output, bool dry_run, bool verbose,
                       const std::optional<std::string>& project_root, const std::string& kind);
// Drops entries without file/command, missing files and duplicates; sorted by (file, directory).
json::Array filter_compdb(const std::string& text);
// Number of entries of a compilation database (0 when unreadable).
long long verify_db(const std::string& path);
const BuildDir* best_build_dir(const Project& project);

}  // namespace cr::cmake
