// SPDX-License-Identifier: AGPL-3.0-or-later
// Android NDK detection and CMake recipes (port of builddb/android.py).
#pragma once
#include <optional>
#include <string>
#include <vector>

#include "clangd_ready/cmake.hh"
#include "clangd_ready/discovery.hh"

namespace cr::android {

struct NdkInfo {
  std::optional<std::string> path;
  std::string version;
  std::vector<std::string> checked;
  bool available() const { return path.has_value(); }
};

struct Recipe {
  AndroidProject project;
  std::string build_dir;
  std::vector<std::string> args;
  std::string note;
};

NdkInfo detect_ndk(const std::optional<std::string>& explicit_path = std::nullopt);
std::optional<Recipe> build_recipe(const AndroidProject& project, const NdkInfo& ndk, const std::string& cache_dir);
cmake::Outcome configure(const Recipe& recipe, bool dry_run, bool verbose);

}  // namespace cr::android
