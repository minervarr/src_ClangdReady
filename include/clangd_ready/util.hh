// SPDX-License-Identifier: AGPL-3.0-or-later
// Filesystem, hashing, git and subprocess helpers (port of builddb/util.py).
// Paths are plain std::string so that every rule matches Python's pathlib exactly.
#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace cr::util {

struct CommandResult {
  std::vector<std::string> args;
  int returncode = 0;
  std::string out;
  std::string err;
  bool ok() const { return returncode == 0; }
};

// ---- paths
std::string cwd();
std::string expanduser(const std::string& path);
std::string absolute(const std::string& path);                // absolute, lexically normalised (no symlinks)
std::string resolve(const std::string& path);                 // Path.resolve(): symlinks followed, missing tail kept
std::string realpath_of(const std::string& path);             // os.path.realpath
std::vector<std::string> parts(const std::string& path);      // components without the root
std::string join(const std::string& a, const std::string& b);
std::string parent(const std::string& path);
std::string name(const std::string& path);
std::string suffix(const std::string& path);                  // PurePath.suffix
std::string relpath(const std::string& path, const std::string& start);
bool is_within(const std::string& resolved_child, const std::string& resolved_parent);
bool parts_start_with(const std::vector<std::string>& p, const std::vector<std::string>& prefix);
bool exists(const std::string& path);
bool is_file(const std::string& path);
bool is_dir(const std::string& path);
bool is_symlink(const std::string& path);
double mtime_of(const std::string& path);                     // st_mtime as Python float, 0 when missing
long long size_of(const std::string& path);
std::optional<std::string> read_file(const std::string& path);
bool make_dirs(const std::string& path);

// ---- directory walk (os.walk, top-down, in-place pruning, readdir order, symlinked dirs not entered)
using WalkFn = std::function<void(const std::string& dir, std::vector<std::string>& dirnames,
                                  std::vector<std::string>& filenames)>;
void walk(const std::string& top, const WalkFn& fn);
// os.scandir children (names only), readdir order.
std::vector<std::string> list_dir(const std::string& path);

// ---- strings
std::vector<std::string> shlex_split(const std::string& command);  // POSIX shlex; falls back to whitespace split
std::string shlex_quote(const std::string& s);
std::string slugify(const std::string& value, std::size_t max_length = 80);
std::string strip(const std::string& s);
bool starts_with(std::string_view s, std::string_view prefix);
bool ends_with(std::string_view s, std::string_view suffix);
bool contains(std::string_view s, std::string_view part);
std::size_t codepoint_count(const std::string& s);
std::string lower(std::string s);

// ---- hashing
std::string sha256_hex(const std::string& data);
std::string sha256_file(const std::string& path);

// ---- processes
CommandResult run(const std::vector<std::string>& args, const std::string& cwd = "", bool dry_run = false,
                  bool verbose = false, double timeout_seconds = 0 /* 0 = none */);

// Seconds a single cmake configure may run before it is killed and the project counts as a failed
// configure. 300 by default; CLANGD_READY_CONFIGURE_TIMEOUT overrides it (0 disables the limit).
double configure_timeout_seconds();
std::optional<std::string> which(const std::string& program);

// ---- git (through the git executable, like the original)
bool is_git_repo(const std::string& path);
bool git_tracked(const std::string& path, const std::string& relative);
bool git_tracked_any_under(const std::string& path, const std::string& relative);
bool git_ignored(const std::string& path, const std::string& relative);

// ---- misc
std::string now_iso();
std::string unique_backup(const std::string& path);
bool atomic_write_text(const std::string& path, const std::string& text);
std::unordered_map<std::string, std::string> cmake_cache_values(const std::string& path);
std::string env_or(const char* name, const std::string& fallback);

}  // namespace cr::util
