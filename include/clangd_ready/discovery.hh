// SPDX-License-Identifier: AGPL-3.0-or-later
// Project, build-directory and existing-database discovery (port of builddb/discovery.py).
#pragma once
#include <optional>
#include <string>
#include <vector>

namespace cr {

inline constexpr const char* kTopLevel = "top-level";
inline constexpr const char* kFirstParty = "first-party";
inline constexpr const char* kThirdParty = "third-party";
inline constexpr const char* kTestDuplicate = "test-duplicate";
inline constexpr const char* kAndroid = "android";
inline constexpr const char* kOther = "other";

struct BuildDir {
  std::string path;
  std::string home;
  bool valid = false;
  std::string build_type, generator, toolchain, export_compile_commands;
  bool has_ninja = false, has_db = false;
  std::optional<std::string> db_path;
  bool tracked_build = false, tracked_db = false;
  double mtime = 0.0;
  long long score = 0;
  std::string reason;
};

struct Project {
  std::string root;
  std::string kind;
  std::optional<std::string> cmake_root;
  std::optional<std::string> script;
  std::vector<BuildDir> build_dirs;
  std::vector<std::string> notes;

  std::string name() const;
  const BuildDir* primary() const { return build_dirs.empty() ? nullptr : &build_dirs[0]; }
  std::string configure_root() const { return cmake_root ? *cmake_root : root; }
};

struct AndroidProject {
  std::string root, cmake_root, top_level, name;
  std::optional<std::string> script;
  std::string kind = kAndroid;
};

struct ExternalBuild {
  std::string path, home;
  bool has_ninja = false, has_db = false;
  std::optional<std::string> db_path;
  double mtime = 0.0;
};

struct Discovery {
  std::string workspace;
  std::vector<Project> projects;
  std::vector<AndroidProject> android;
  std::vector<ExternalBuild> external_builds;
  std::vector<std::string> existing_dbs;
};

std::string classify_relative(const std::string& rel);
bool is_build_name(const std::string& name);
bool is_prune_name(const std::string& name);
long long build_score(const BuildDir& build);
void discover_build_dirs(Project& project);
Discovery discover(const std::string& workspace, bool include_third_party = false, bool include_test = false);

}  // namespace cr
