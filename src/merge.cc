// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/merge.hh"

#include <algorithm>
#include <unordered_set>

#include "clangd_ready/util.hh"

namespace cr::merge {
namespace {

int kind_rank(const std::string& kind) {
  if (kind == "top-level") return 4;
  if (kind == "first-party") return 3;
  if (kind == "android") return 2;
  if (kind == "third-party" || kind == "external") return 1;
  return 0;
}

bool is_wrapper(const std::string& base) {
  return base == "ccache" || base == "sccache" || base == "distcc" || base == "icecc";
}

}  // namespace

bool Score::operator>(const Score& o) const {
  if (depth != o.depth) return depth > o.depth;
  if (kind != o.kind) return kind > o.kind;
  if (config != o.config) return config > o.config;
  return mtime > o.mtime;
}

std::vector<std::string> entry_argv(const json::Value& entry) {
  std::vector<std::string> out;
  if (const auto* a = entry.find("arguments"); a && a->is_array()) {
    for (const auto& item : a->as_array())
      out.push_back(item.is_string() ? item.as_string() : json::dump(item));
    return out;
  }
  if (const auto* c = entry.find("command"); c && c->is_string() && !util::strip(c->as_string()).empty())
    return util::shlex_split(c->as_string());
  return out;
}

bool compiler_ok(const std::vector<std::string>& argv) {
  if (argv.empty()) return false;
  std::size_t i = 0;
  while (i < argv.size() && is_wrapper(util::name(argv[i]))) ++i;
  if (i >= argv.size()) return false;
  const std::string& compiler = argv[i];
  // The answer only depends on the filesystem and PATH: remember it (a database repeats few compilers).
  static thread_local std::unordered_map<std::string, bool> memo;
  auto it = memo.find(compiler);
  if (it != memo.end()) return it->second;
  bool ok = !compiler.empty() && compiler[0] == '/' ? util::is_file(compiler) : util::which(compiler).has_value();
  memo.emplace(compiler, ok);
  return ok;
}

std::optional<Entry> normalize_entry(const json::Value& raw, const std::string& workspace) {
  if (!raw.is_object()) return std::nullopt;
  const auto* d = raw.find("directory");
  const auto* f = raw.find("file");
  if (!d || !f || !d->is_string() || !f->is_string()) return std::nullopt;
  const std::string& directory = d->as_string();
  std::string file = f->as_string();
  if (file.empty() || file[0] != '/') file = util::join(directory, file);
  std::string file_path = util::resolve(file);
  if (!util::is_dir(directory) || !util::is_file(file_path)) return std::nullopt;
  if (!util::is_within(file_path, workspace)) return std::nullopt;
  std::vector<std::string> argv = entry_argv(raw);
  if (!compiler_ok(argv)) return std::nullopt;
  return Entry{util::resolve(directory), std::move(file_path), std::move(argv)};
}

int config_rank(const Entry& entry) {
  auto has = [&](const char* a) { return std::find(entry.arguments.begin(), entry.arguments.end(), a) != entry.arguments.end(); };
  if (has("-DNDEBUG") || has("-O2") || has("-O3")) return 0;
  if (has("-g") || has("-O0") || has("-Og")) return 2;
  return 1;
}

long long ancestor_depth(const std::optional<std::string>& project_root, const std::string& file) {
  if (!project_root) return 0;
  std::string root = util::resolve(*project_root);
  if (!util::is_within(util::resolve(file), root)) return 0;
  return static_cast<long long>(util::parts(root).size()) + 1;  // Path.parts includes the root "/"
}

Score entry_score(const Entry& entry, const DbSource& source) {
  const std::optional<std::string>& root = source.project_root ? source.project_root : source.build_dir;
  return Score{ancestor_depth(root, entry.file), kind_rank(source.kind), config_rank(entry), source.mtime};
}

Entry clone_entry(const Entry& entry, const std::string& target) {
  Entry out;
  out.directory = entry.directory;
  out.file = target;
  const auto& argv = entry.arguments;
  std::size_t i = 0;
  while (i < argv.size()) {
    const std::string& arg = argv[i];
    if (arg == "-o" || arg == "-MF" || arg == "-MT" || arg == "-MQ") { i += 2; continue; }
    if (arg == "-MD" || arg == "-MMD" || arg == "-MP") { i += 1; continue; }
    out.arguments.push_back(arg == entry.file ? target : arg);
    ++i;
  }
  if (std::find(out.arguments.begin(), out.arguments.end(), target) == out.arguments.end()) out.arguments.push_back(target);
  return out;
}

bool is_android_path(const std::string& path) {
  for (const auto& p : util::parts(path))
    if (p == "android") return true;
  return util::contains(path, "platform/android");
}

// ------------------------------------------------------------------ DonorIndex

std::optional<std::vector<std::string>> DonorIndex::root_parts(const std::string& path) const {
  const Project* project = projects_.nearest(path);
  if (!project) return std::nullopt;
  auto it = root_parts_.find(project);
  if (it == root_parts_.end()) it = root_parts_.emplace(project, util::parts(util::resolve(project->configure_root()))).first;
  return it->second;
}

std::string DonorIndex::key_of(bool android, const std::optional<std::vector<std::string>>& root) {
  std::string key = android ? "A" : "B";
  if (!root) return key + '\0';
  key += '\1';
  for (const auto& p : *root) key += "/" + p;
  return key;
}

void DonorIndex::add(const Entry& entry, const DbSource& source) {
  bool android = is_android_path(entry.file);
  auto root = root_parts(entry.file);
  std::string key = key_of(android, root);
  auto it = bucket_of_.find(key);
  if (it == bucket_of_.end()) {
    it = bucket_of_.emplace(key, buckets_.size()).first;
    buckets_.push_back(Bucket{android, root, {}});
  }
  buckets_[it->second].donors.push_back(
      Stored{util::parts(util::parent(entry.file)), util::lower(util::suffix(entry.file)), entry, &source});
}

const DonorIndex::Stored* DonorIndex::best(const std::vector<Stored>& donors, const std::vector<std::string>& parent,
                                           const std::string& suffix, std::pair<int, std::size_t>& key) {
  const Stored* found = nullptr;
  bool have = false;
  for (const auto& d : donors) {
    std::size_t common = 0;
    std::size_t n = std::min(parent.size(), d.parent.size());
    while (common < n && parent[common] == d.parent[common]) ++common;
    std::pair<int, std::size_t> k{d.suffix == suffix ? 1 : 0, common};
    if (!have || k > key) {
      found = &d;
      key = k;
      have = true;
    }
  }
  return found;
}

std::optional<std::pair<Entry, const DbSource*>> DonorIndex::find(const std::string& target) const {
  bool android = is_android_path(target);
  auto root = root_parts(target);
  auto parent = util::parts(util::parent(target));
  std::string suffix = util::lower(util::suffix(target));
  std::pair<int, std::size_t> key{0, 0};
  if (root) {
    // A donor of the same project always beats any other (same_project is the first sort key).
    auto it = bucket_of_.find(key_of(android, root));
    if (it != bucket_of_.end() && !buckets_[it->second].donors.empty()) {
      if (const Stored* s = best(buckets_[it->second].donors, parent, suffix, key)) return std::make_pair(s->entry, s->source);
    }
  }
  const Stored* chosen = nullptr;
  std::pair<int, std::size_t> chosen_key{0, 0};
  for (const auto& bucket : buckets_) {
    if (bucket.android != android) continue;
    if (root && bucket.root) {
      if (*bucket.root == *root) continue;
      bool nested = util::parts_start_with(*bucket.root, *root) || util::parts_start_with(*root, *bucket.root);
      if (!nested) continue;
    }
    std::pair<int, std::size_t> k{0, 0};
    const Stored* s = best(bucket.donors, parent, suffix, k);
    if (s && (!chosen || k > chosen_key)) {
      chosen = s;
      chosen_key = k;
    }
  }
  if (!chosen) return std::nullopt;
  return std::make_pair(chosen->entry, chosen->source);
}

// ------------------------------------------------------------------ merge

namespace {

struct Chosen {
  Score score;
  Entry entry;
  std::size_t source;
};

void append_entry_json(std::string& out, const Entry& e) {
  out += "{\"arguments\":[";
  for (std::size_t i = 0; i < e.arguments.size(); ++i) {
    if (i) out += ',';
    json::append_string(out, e.arguments[i]);
  }
  out += "],\"directory\":";
  json::append_string(out, e.directory);
  out += ",\"file\":";
  json::append_string(out, e.file);
  out += '}';
}

}  // namespace

MergeResult merge(std::vector<DbSource>& sources, const std::string& workspace_in, const std::vector<Project>& projects,
                  const std::string& database, bool synthesize) {
  const std::string workspace = util::resolve(workspace_in);
  std::vector<Chosen> chosen;                              // insertion order, like the Python dict
  std::unordered_map<std::string, std::size_t> chosen_at;  // realpath key -> index in `chosen`
  std::vector<std::size_t> loaded;

  for (std::size_t si = 0; si < sources.size(); ++si) {
    DbSource& source = sources[si];
    auto text = util::read_file(source.path);
    if (!text) continue;
    auto data = json::parse(*text);
    if (!data || !data->is_array()) continue;
    text.reset();
    source.entries = static_cast<long long>(data->as_array().size());
    source.valid_entries = 0;
    const std::optional<std::string>& root_opt = source.project_root ? source.project_root : source.build_dir;
    std::string root_resolved = root_opt ? util::resolve(*root_opt) : std::string();
    std::vector<std::string> root_parts_v = root_opt ? util::parts(root_resolved) : std::vector<std::string>();
    for (const auto& raw : data->as_array()) {
      auto entry = normalize_entry(raw, workspace);
      if (!entry) continue;
      source.valid_entries++;
      Score score{0, kind_rank(source.kind), config_rank(*entry), source.mtime};
      if (root_opt && util::parts_start_with(util::parts(entry->file), root_parts_v))
        score.depth = static_cast<long long>(root_parts_v.size()) + 1;
      std::string key = entry->file;  // already resolved, so realpath(file) == file
      auto it = chosen_at.find(key);
      if (it == chosen_at.end()) {
        chosen_at.emplace(std::move(key), chosen.size());
        chosen.push_back(Chosen{score, std::move(*entry), si});
      } else if (score > chosen[it->second].score) {
        chosen[it->second] = Chosen{score, std::move(*entry), si};
      }
    }
    loaded.push_back(si);
  }

  std::vector<std::string> source_files = coverage::iter_source_files(workspace);
  std::vector<std::string> keys;
  keys.reserve(source_files.size());
  for (const auto& f : source_files) keys.push_back(util::realpath_of(f));

  std::vector<std::string> synthesized, uncovered;
  std::unordered_set<std::string> synthesized_set;
  coverage::ProjectIndex index(projects);

  if (synthesize) {
    DonorIndex donors(index);
    for (const auto& c : chosen) donors.add(c.entry, sources[c.source]);
    for (std::size_t i = 0; i < source_files.size(); ++i) {
      const std::string& file = source_files[i];
      const std::string& key = keys[i];
      if (chosen_at.count(key)) continue;
      auto donor = donors.find(file);
      if (!donor) {
        uncovered.push_back(file);
        continue;
      }
      Entry cloned = clone_entry(donor->first, util::resolve(file));
      const DbSource& src = *donor->second;
      Score score = entry_score(cloned, src);
      std::size_t src_index = static_cast<std::size_t>(&src - sources.data());
      donors.add(cloned, src);
      chosen_at.emplace(key, chosen.size());
      chosen.push_back(Chosen{score, std::move(cloned), src_index});
      synthesized.push_back(file);
      synthesized_set.insert(file);
    }
  }

  CoverageStats stats;
  stats.total = static_cast<long long>(source_files.size());
  long long covered = 0, syn = 0;
  std::unordered_map<std::string, std::size_t> project_pos;
  for (std::size_t i = 0; i < source_files.size(); ++i) {
    const std::string& file = source_files[i];
    const Project* project = index.nearest(file);
    std::string pname = project ? project->name() : "(workspace)";
    auto p = project_pos.find(pname);
    if (p == project_pos.end()) {
      project_pos.emplace(pname, stats.by_project.size());
      stats.by_project.emplace_back(pname, 1);
    } else {
      stats.by_project[p->second].second++;
    }
    if (chosen_at.count(keys[i])) {
      if (synthesized_set.count(file)) ++syn;
      else ++covered;
    }
  }
  stats.covered = covered;
  stats.synthesized = syn;
  stats.uncovered = std::max<long long>(0, stats.total - covered - syn);
  for (std::size_t i = 0; i < uncovered.size() && i < 20; ++i) stats.examples.push_back(uncovered[i]);

  std::vector<const Entry*> ordered;
  ordered.reserve(chosen.size());
  for (const auto& c : chosen) ordered.push_back(&c.entry);
  std::stable_sort(ordered.begin(), ordered.end(), [](const Entry* a, const Entry* b) {
    if (a->file != b->file) return a->file < b->file;
    return a->directory < b->directory;
  });
  std::string text = "[";
  for (std::size_t i = 0; i < ordered.size(); ++i) {
    if (i) text += ',';
    append_entry_json(text, *ordered[i]);
  }
  text += "]\n";

  util::make_dirs(util::parent(database));
  bool changed = true;
  if (util::exists(database)) {
    auto old = util::read_file(database);
    if (old) changed = *old != text;
  }
  if (changed) util::atomic_write_text(database, text);

  MergeResult result;
  result.database = database;
  result.entries = static_cast<long long>(ordered.size());
  for (auto si : loaded) result.sources.push_back(sources[si]);
  result.coverage = std::move(stats);
  result.synthesized_files = std::move(synthesized);
  result.uncovered_files = std::move(uncovered);
  result.changed = changed;
  return result;
}

}  // namespace cr::merge
