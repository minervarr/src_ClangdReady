// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/cmake.hh"

#include <algorithm>
#include <set>

namespace cr::cmake {

std::string cmake_version() {
  auto r = util::run({"cmake", "--version"}, "", false, false, 20);
  if (!r.ok() || r.out.empty()) return "unknown";
  return util::strip(r.out.substr(0, r.out.find('\n')));
}

std::string ninja_version() {
  auto r = util::run({"ninja", "--version"}, "", false, false, 20);
  return r.ok() ? util::strip(r.out) : "unknown";
}

Outcome configure(const Project& project, const std::string& build_dir, bool dry_run, bool verbose,
                  const std::vector<std::string>& extra_args, const std::string& build_type, bool fresh) {
  std::string source = project.configure_root();
  std::vector<std::string> args{"cmake", "-S", source, "-B", build_dir};
  if (fresh) {
    if (util::which("ninja")) { args.push_back("-G"); args.push_back("Ninja"); }
    if (!build_type.empty()) args.push_back("-DCMAKE_BUILD_TYPE=" + build_type);
  }
  args.push_back("-DCMAKE_EXPORT_COMPILE_COMMANDS=ON");
  args.insert(args.end(), extra_args.begin(), extra_args.end());
  Outcome out;
  out.result = util::run(args, "", dry_run, verbose, util::configure_timeout_seconds());
  std::string db = build_dir + "/compile_commands.json";
  if (out.result.ok() && util::is_file(db)) {
    DbSource s;
    s.path = db;
    s.project_root = source;
    s.build_dir = build_dir;
    s.method = "cmake";
    s.kind = project.kind;
    s.mtime = util::mtime_of(db);
    out.source = std::move(s);
  }
  return out;
}

json::Array filter_compdb(const std::string& text) {
  json::Array entries;
  auto data = json::parse(text);
  if (!data || !data->is_array()) return entries;
  std::set<std::pair<std::string, std::string>> seen;
  for (const auto& item : data->as_array()) {
    if (!item.is_object()) continue;
    const json::Value* file = item.find("file");
    const json::Value* command = item.find("command");
    if (!command || !command->truthy()) command = item.find("arguments");
    if (!file || !file->truthy() || !command || !command->truthy()) continue;
    if (!file->is_string() || file->as_string() == ".") continue;
    if (!util::is_file(file->as_string())) continue;
    const json::Value* output = item.find("output");
    std::string out_s = output ? (output->is_string() ? output->as_string() : json::dump(*output)) : "";
    if (!seen.emplace(util::realpath_of(file->as_string()), out_s).second) continue;
    entries.push_back(item);
  }
  auto str_of = [](const json::Value& v, const char* k) {
    const json::Value* f = v.find(k);
    return f && f->is_string() ? f->as_string() : std::string();
  };
  std::stable_sort(entries.begin(), entries.end(), [&](const json::Value& a, const json::Value& b) {
    std::string fa = str_of(a, "file"), fb = str_of(b, "file");
    if (fa != fb) return fa < fb;
    return str_of(a, "directory") < str_of(b, "directory");
  });
  return entries;
}

Outcome harvest_compdb(const std::string& build_dir, const std::string& output, bool dry_run, bool verbose,
                       const std::optional<std::string>& project_root, const std::string& kind) {
  Outcome out;
  out.result = util::run({"ninja", "-C", build_dir, "-t", "compdb"}, "", dry_run, verbose, 0);
  if (!out.result.ok()) return out;
  json::Array entries = filter_compdb(out.result.out);
  DbSource s;
  s.path = output;
  s.project_root = project_root ? project_root : std::optional<std::string>(build_dir);
  s.build_dir = build_dir;
  s.method = "compdb";
  s.kind = kind;
  if (!dry_run) {
    json::DumpOptions o;
    o.sort_keys = true;
    util::make_dirs(util::parent(output));
    util::atomic_write_text(output, json::dump(json::Value(entries), o) + "\n");
    s.entries = static_cast<long long>(entries.size());
    s.mtime = util::mtime_of(output);
  }
  out.source = std::move(s);
  return out;
}

long long verify_db(const std::string& path) {
  auto text = util::read_file(path);
  if (!text) return 0;
  auto data = json::parse(*text);
  return data && data->is_array() ? static_cast<long long>(data->as_array().size()) : 0;
}

const BuildDir* best_build_dir(const Project& project) {
  for (const auto& b : project.build_dirs)
    if (b.valid && !b.tracked_build) return &b;
  return nullptr;
}

}  // namespace cr::cmake
