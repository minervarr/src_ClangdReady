// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/util.hh"

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

extern char** environ;

namespace cr::util {

// ------------------------------------------------------------------ paths

std::string cwd() {
  char buf[PATH_MAX];
  return ::getcwd(buf, sizeof buf) ? std::string(buf) : std::string(".");
}

std::string expanduser(const std::string& path) {
  if (path.empty() || path[0] != '~') return path;
  if (path.size() > 1 && path[1] != '/') return path;
  const char* home = std::getenv("HOME");
  if (!home) return path;
  return std::string(home) + path.substr(1);
}

std::vector<std::string> parts(const std::string& path) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < path.size()) {
    while (i < path.size() && path[i] == '/') ++i;
    std::size_t j = i;
    while (j < path.size() && path[j] != '/') ++j;
    if (j > i) {
      std::string comp = path.substr(i, j - i);
      if (comp != ".") out.push_back(std::move(comp));
    }
    i = j;
  }
  return out;
}

static std::string from_parts(const std::vector<std::string>& p) {
  std::string out;
  for (const auto& c : p) out += "/" + c;
  return out.empty() ? "/" : out;
}

std::string absolute(const std::string& path) {
  std::string full = (!path.empty() && path[0] == '/') ? path : cwd() + "/" + path;
  std::vector<std::string> out;
  for (auto& c : parts(full)) {
    if (c == "..") {
      if (!out.empty()) out.pop_back();
    } else {
      out.push_back(c);
    }
  }
  return from_parts(out);
}

std::string realpath_of(const std::string& path) { return resolve(path); }

std::string resolve(const std::string& path) {
  std::string full = (!path.empty() && path[0] == '/') ? path : cwd() + "/" + path;
  char buf[PATH_MAX];
  if (::realpath(full.c_str(), buf)) return buf;
  // Missing tail: resolve the longest existing prefix, keep the rest lexically.
  std::vector<std::string> comps = parts(full);
  std::vector<std::string> tail;
  while (!comps.empty()) {
    std::string prefix = from_parts(comps);
    if (::realpath(prefix.c_str(), buf)) {
      std::vector<std::string> base = parts(buf);
      for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
        if (*it == "..") {
          if (!base.empty()) base.pop_back();
        } else {
          base.push_back(*it);
        }
      }
      return from_parts(base);
    }
    tail.push_back(comps.back());
    comps.pop_back();
  }
  std::vector<std::string> base;
  for (auto it = tail.rbegin(); it != tail.rend(); ++it) {
    if (*it == "..") {
      if (!base.empty()) base.pop_back();
    } else {
      base.push_back(*it);
    }
  }
  return from_parts(base);
}

std::string join(const std::string& a, const std::string& b) {
  if (!b.empty() && b[0] == '/') return b;
  if (a.empty()) return b;
  if (a.back() == '/') return a + b;
  return a + "/" + b;
}

std::string parent(const std::string& path) {
  std::string p = path;
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  auto pos = p.rfind('/');
  if (pos == std::string::npos) return ".";
  if (pos == 0) return "/";
  return p.substr(0, pos);
}

std::string name(const std::string& path) {
  std::string p = path;
  while (p.size() > 1 && p.back() == '/') p.pop_back();
  auto pos = p.rfind('/');
  return pos == std::string::npos ? p : p.substr(pos + 1);
}

std::string suffix(const std::string& path) {
  std::string n = name(path);
  auto i = n.rfind('.');
  if (i != std::string::npos && i > 0 && i + 1 < n.size()) return n.substr(i);
  return "";
}

std::string relpath(const std::string& path, const std::string& start) {
  auto a = parts(absolute(path));
  auto b = parts(absolute(start));
  std::size_t common = 0;
  while (common < a.size() && common < b.size() && a[common] == b[common]) ++common;
  std::string out;
  for (std::size_t i = common; i < b.size(); ++i) out += out.empty() ? ".." : "/..";
  for (std::size_t i = common; i < a.size(); ++i) {
    if (!out.empty()) out += "/";
    out += a[i];
  }
  return out.empty() ? "." : out;
}

bool parts_start_with(const std::vector<std::string>& p, const std::vector<std::string>& prefix) {
  if (prefix.size() > p.size()) return false;
  return std::equal(prefix.begin(), prefix.end(), p.begin());
}

bool is_within(const std::string& child, const std::string& parent_path) {
  return parts_start_with(parts(child), parts(parent_path));
}

bool exists(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0;
}
bool is_file(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
bool is_dir(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
bool is_symlink(const std::string& path) {
  struct stat st;
  return ::lstat(path.c_str(), &st) == 0 && S_ISLNK(st.st_mode);
}
double mtime_of(const std::string& path) {
  struct stat st;
  if (::stat(path.c_str(), &st) != 0) return 0.0;
  // Same formula as CPython: seconds + nanoseconds * 1e-9.
  return static_cast<double>(st.st_mtim.tv_sec) + static_cast<double>(st.st_mtim.tv_nsec) * 1e-9;
}
long long size_of(const std::string& path) {
  struct stat st;
  return ::stat(path.c_str(), &st) == 0 ? static_cast<long long>(st.st_size) : 0;
}

std::optional<std::string> read_file(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return std::nullopt;
  std::ostringstream ss;
  ss << in.rdbuf();
  if (in.bad()) return std::nullopt;
  return ss.str();
}

bool make_dirs(const std::string& path) {
  std::error_code ec;
  std::filesystem::create_directories(path, ec);
  return !ec || is_dir(path);
}

// ------------------------------------------------------------------ walking

std::vector<std::string> list_dir(const std::string& path) {
  std::vector<std::string> out;
  DIR* d = ::opendir(path.c_str());
  if (!d) return out;
  while (dirent* e = ::readdir(d)) {
    if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
    out.emplace_back(e->d_name);
  }
  ::closedir(d);
  return out;
}

static void walk_rec(const std::string& dir, const WalkFn& fn) {
  DIR* d = ::opendir(dir.c_str());
  if (!d) return;
  std::vector<std::string> dirnames, filenames;
  while (dirent* e = ::readdir(d)) {
    if (!std::strcmp(e->d_name, ".") || !std::strcmp(e->d_name, "..")) continue;
    bool isdir = false;
    if (e->d_type == DT_DIR) {
      isdir = true;
    } else if (e->d_type == DT_REG) {
      isdir = false;
    } else {  // symlink, unknown: follow like Path.is_dir()
      struct stat st;
      isdir = ::stat((dir + "/" + e->d_name).c_str(), &st) == 0 && S_ISDIR(st.st_mode);
    }
    (isdir ? dirnames : filenames).emplace_back(e->d_name);
  }
  ::closedir(d);
  fn(dir, dirnames, filenames);
  for (const auto& dn : dirnames) {
    std::string child = dir == "/" ? "/" + dn : dir + "/" + dn;
    if (!is_symlink(child)) walk_rec(child, fn);
  }
}

void walk(const std::string& top, const WalkFn& fn) {
  std::string t = top;
  while (t.size() > 1 && t.back() == '/') t.pop_back();
  walk_rec(t, fn);
}

// ------------------------------------------------------------------ strings

static bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

static std::vector<std::string> whitespace_split(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  for (char c : s) {
    if (is_ws(c) || c == '\f' || c == '\v') {
      if (!cur.empty()) out.push_back(std::move(cur)), cur.clear();
    } else {
      cur += c;
    }
  }
  if (!cur.empty()) out.push_back(cur);
  return out;
}

std::vector<std::string> shlex_split(const std::string& s) {
  std::vector<std::string> out;
  std::string cur;
  bool have = false;
  for (std::size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (is_ws(c)) {
      if (have) out.push_back(std::move(cur)), cur.clear(), have = false;
    } else if (c == '\\') {
      if (i + 1 >= s.size()) return whitespace_split(s);  // "No escaped character"
      cur += s[++i];
      have = true;
    } else if (c == '\'') {
      std::size_t end = s.find('\'', i + 1);
      if (end == std::string::npos) return whitespace_split(s);
      cur.append(s, i + 1, end - i - 1);
      i = end;
      have = true;
    } else if (c == '"') {
      std::size_t j = i + 1;
      bool closed = false;
      for (; j < s.size(); ++j) {
        if (s[j] == '"') { closed = true; break; }
        if (s[j] == '\\') {
          if (j + 1 >= s.size()) return whitespace_split(s);
          char n = s[j + 1];
          if (n == '"' || n == '\\') {
            cur += n;
          } else {
            cur += '\\';
            cur += n;
          }
          ++j;
        } else {
          cur += s[j];
        }
      }
      if (!closed) return whitespace_split(s);
      i = j;
      have = true;
    } else {
      cur += c;
      have = true;
    }
  }
  if (have) out.push_back(std::move(cur));
  return out;
}

std::string shlex_quote(const std::string& s) {
  if (s.empty()) return "''";
  bool safe = true;
  for (unsigned char c : s) {
    if (!(std::isalnum(c) || std::strchr("@%+=:,./-_", c))) { safe = false; break; }
  }
  if (safe) return s;
  std::string out = "'";
  for (char c : s) out += c == '\'' ? std::string("'\"'\"'") : std::string(1, c);
  return out + "'";
}

std::size_t codepoint_count(const std::string& s) {
  std::size_t n = 0;
  for (unsigned char c : s)
    if ((c & 0xC0) != 0x80) ++n;
  return n;
}

std::string slugify(const std::string& value, std::size_t max_length) {
  std::string cleaned;
  for (std::size_t i = 0; i < value.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(value[i]);
    if (c >= 0x80 || std::isalnum(c) || c == '.' || c == '_' || c == '-') cleaned += static_cast<char>(c);
    else cleaned += '-';
  }
  std::size_t b = cleaned.find_first_not_of('-');
  std::string slug = b == std::string::npos ? "" : cleaned.substr(b, cleaned.find_last_not_of('-') - b + 1);
  if (slug.empty()) slug = sha256_hex(value).substr(0, 12);
  // Truncate on code point boundaries.
  std::size_t count = 0, i = 0;
  while (i < slug.size() && count < max_length) {
    ++i;
    while (i < slug.size() && (static_cast<unsigned char>(slug[i]) & 0xC0) == 0x80) ++i;
    ++count;
  }
  return slug.substr(0, i);
}

std::string strip(const std::string& s) {
  std::size_t b = 0, e = s.size();
  while (b < e && (is_ws(s[b]) || s[b] == '\f' || s[b] == '\v')) ++b;
  while (e > b && (is_ws(s[e - 1]) || s[e - 1] == '\f' || s[e - 1] == '\v')) --e;
  return s.substr(b, e - b);
}
bool starts_with(std::string_view s, std::string_view p) { return s.substr(0, p.size()) == p; }
bool ends_with(std::string_view s, std::string_view p) { return s.size() >= p.size() && s.substr(s.size() - p.size()) == p; }
bool contains(std::string_view s, std::string_view p) { return s.find(p) != std::string_view::npos; }
std::string lower(std::string s) {
  for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// ------------------------------------------------------------------ sha256

namespace {
struct Sha256 {
  std::uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  unsigned char buf[64];
  std::size_t fill = 0;
  std::uint64_t total = 0;
  static std::uint32_t rotr(std::uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }
  void block(const unsigned char* p) {
    static const std::uint32_t k[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
        0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
        0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
        0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
        0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
        0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
        0xc67178f2};
    std::uint32_t w[64];
    for (int i = 0; i < 16; ++i)
      w[i] = (std::uint32_t(p[4 * i]) << 24) | (std::uint32_t(p[4 * i + 1]) << 16) | (std::uint32_t(p[4 * i + 2]) << 8) | p[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
      std::uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      std::uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4], f = h[5], g = h[6], hh = h[7];
    for (int i = 0; i < 64; ++i) {
      std::uint32_t t1 = hh + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + k[i] + w[i];
      std::uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
      hh = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d; h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
  }
  void update(const unsigned char* p, std::size_t n) {
    total += n;
    while (n) {
      std::size_t take = std::min(n, 64 - fill);
      std::memcpy(buf + fill, p, take);
      fill += take; p += take; n -= take;
      if (fill == 64) { block(buf); fill = 0; }
    }
  }
  std::string finish() {
    std::uint64_t bits = total * 8;
    unsigned char pad = 0x80;
    update(&pad, 1);
    unsigned char zero = 0;
    while (fill != 56) update(&zero, 1);
    unsigned char len[8];
    for (int i = 0; i < 8; ++i) len[i] = static_cast<unsigned char>(bits >> (56 - 8 * i));
    update(len, 8);
    char hex[65];
    for (int i = 0; i < 8; ++i) std::snprintf(hex + 8 * i, 9, "%08x", h[i]);
    return std::string(hex, 64);
  }
};
}  // namespace

std::string sha256_hex(const std::string& data) {
  Sha256 s;
  s.update(reinterpret_cast<const unsigned char*>(data.data()), data.size());
  return s.finish();
}

std::string sha256_file(const std::string& path) {
  Sha256 s;
  std::ifstream in(path, std::ios::binary);
  std::vector<char> chunk(1 << 20);
  while (in) {
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    s.update(reinterpret_cast<const unsigned char*>(chunk.data()), static_cast<std::size_t>(in.gcount()));
  }
  return s.finish();
}

// ------------------------------------------------------------------ processes

static std::mutex g_print_mutex;

double configure_timeout_seconds() {
  const char* v = std::getenv("CLANGD_READY_CONFIGURE_TIMEOUT");
  if (v && *v) {
    char* end = nullptr;
    double d = std::strtod(v, &end);
    if (end != v && d >= 0) return d;
  }
  return 300.0;
}

CommandResult run(const std::vector<std::string>& args, const std::string& cwd_dir, bool dry_run, bool verbose,
                  double timeout_seconds) {
  CommandResult res;
  res.args = args;
  if (dry_run || verbose) {
    std::string line = "+";
    for (const auto& a : args) line += " " + shlex_quote(a);
    std::lock_guard<std::mutex> lock(g_print_mutex);
    std::fprintf(stderr, "%s\n", line.c_str());
  }
  if (dry_run) return res;
  if (args.empty()) { res.returncode = 127; return res; }

  int out_pipe[2], err_pipe[2];
  if (::pipe2(out_pipe, O_CLOEXEC) != 0) { res.returncode = 127; res.err = std::strerror(errno); return res; }
  if (::pipe2(err_pipe, O_CLOEXEC) != 0) {
    ::close(out_pipe[0]); ::close(out_pipe[1]);
    res.returncode = 127; res.err = std::strerror(errno); return res;
  }
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
  posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
  if (!cwd_dir.empty()) posix_spawn_file_actions_addchdir_np(&fa, cwd_dir.c_str());

  std::vector<char*> argv;
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  pid_t pid = 0;
  int rc = ::posix_spawnp(&pid, args[0].c_str(), &fa, nullptr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  ::close(out_pipe[1]);
  ::close(err_pipe[1]);
  if (rc != 0) {
    ::close(out_pipe[0]); ::close(err_pipe[0]);
    res.returncode = 127;
    res.err = std::strerror(rc);
    return res;
  }

  auto start = std::chrono::steady_clock::now();
  struct pollfd fds[2] = {{out_pipe[0], POLLIN, 0}, {err_pipe[0], POLLIN, 0}};
  bool open_[2] = {true, true};
  bool timed_out = false;
  char buf[65536];
  while (open_[0] || open_[1]) {
    int wait_ms = -1;
    if (timeout_seconds > 0) {
      double left = timeout_seconds - std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
      if (left <= 0) { timed_out = true; break; }
      wait_ms = static_cast<int>(left * 1000) + 1;
    }
    struct pollfd active[2];
    int idx[2], n = 0;
    for (int i = 0; i < 2; ++i)
      if (open_[i]) { active[n] = fds[i]; idx[n++] = i; }
    int pr = ::poll(active, static_cast<nfds_t>(n), wait_ms);
    if (pr < 0) { if (errno == EINTR) continue; break; }
    for (int k = 0; k < n; ++k) {
      if (!(active[k].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      ssize_t got = ::read(fds[idx[k]].fd, buf, sizeof buf);
      if (got > 0) (idx[k] == 0 ? res.out : res.err).append(buf, static_cast<std::size_t>(got));
      else if (got == 0 || (got < 0 && errno != EINTR && errno != EAGAIN)) open_[idx[k]] = false;
    }
  }
  if (timed_out) ::kill(pid, SIGKILL);
  ::close(out_pipe[0]);
  ::close(err_pipe[0]);
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
  if (timed_out) {
    res.returncode = 124;
    char msg[64];
    std::snprintf(msg, sizeof msg, "timeout after %gs", timeout_seconds);
    res.err = msg;
  } else if (WIFEXITED(status)) {
    res.returncode = WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    res.returncode = -WTERMSIG(status);
  }
  return res;
}

std::optional<std::string> which(const std::string& program) {
  if (program.empty()) return std::nullopt;
  auto executable = [](const std::string& p) { return is_file(p) && ::access(p.c_str(), X_OK) == 0; };
  if (program.find('/') != std::string::npos) {
    if (executable(program)) return program;
    return std::nullopt;
  }
  const char* path = std::getenv("PATH");
  std::string paths = path ? path : "/usr/local/bin:/usr/bin:/bin";
  std::size_t i = 0;
  while (i <= paths.size()) {
    std::size_t j = paths.find(':', i);
    if (j == std::string::npos) j = paths.size();
    std::string dir = paths.substr(i, j - i);
    if (dir.empty()) dir = ".";
    std::string cand = dir + "/" + program;
    if (executable(cand)) return cand;
    i = j + 1;
  }
  return std::nullopt;
}

// ------------------------------------------------------------------ git

bool is_git_repo(const std::string& path) { return run({"git", "-C", path, "rev-parse", "--show-toplevel"}, "", false, false, 10).ok(); }
bool git_tracked(const std::string& path, const std::string& relative) {
  return run({"git", "-C", path, "ls-files", "--error-unmatch", relative}, "", false, false, 15).ok();
}
bool git_tracked_any_under(const std::string& path, const std::string& relative) {
  auto r = run({"git", "-C", path, "ls-files", "--", relative}, "", false, false, 20);
  return r.ok() && !strip(r.out).empty();
}
bool git_ignored(const std::string& path, const std::string& relative) {
  return run({"git", "-C", path, "check-ignore", "-q", relative}, "", false, false, 10).returncode == 0;
}

// ------------------------------------------------------------------ misc

std::string now_iso() {
  std::time_t t = std::time(nullptr);
  std::tm tm;
  ::gmtime_r(&t, &tm);
  char buf[40];
  std::strftime(buf, sizeof buf, "%Y-%m-%dT%H:%M:%S+00:00", &tm);
  return buf;
}

std::string unique_backup(const std::string& path) {
  std::time_t t = std::time(nullptr);
  std::tm tm;
  ::localtime_r(&t, &tm);
  char stamp[32];
  std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", &tm);
  std::string base = parent(path) + "/" + name(path) + ".bak." + stamp;
  std::string candidate = base;
  int counter = 1;
  struct stat st;
  while (::lstat(candidate.c_str(), &st) == 0) candidate = base + "." + std::to_string(counter++);
  return candidate;
}

bool atomic_write_text(const std::string& path, const std::string& text) {
  std::string dir = parent(path);
  make_dirs(dir);
  std::string tmpl = dir + "/" + name(path) + ".XXXXXX.tmp";
  std::vector<char> buf(tmpl.begin(), tmpl.end());
  buf.push_back('\0');
  int fd = ::mkstemps(buf.data(), 4);
  if (fd < 0) return false;
  bool ok = true;
  const char* p = text.data();
  std::size_t left = text.size();
  while (left) {
    ssize_t n = ::write(fd, p, left);
    if (n < 0) { if (errno == EINTR) continue; ok = false; break; }
    p += n; left -= static_cast<std::size_t>(n);
  }
  if (ok) ::fsync(fd);
  ::close(fd);
  if (ok) ok = ::rename(buf.data(), path.c_str()) == 0;
  if (ok) ::chmod(path.c_str(), 0644);
  else ::unlink(buf.data());
  return ok;
}

std::unordered_map<std::string, std::string> cmake_cache_values(const std::string& path) {
  std::unordered_map<std::string, std::string> values;
  std::ifstream in(path);
  std::string line;
  while (std::getline(in, line)) {
    if (line.empty() || line[0] == '#' || starts_with(line, "//")) continue;
    auto eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string key = line.substr(0, eq);
    auto colon = key.find(':');
    if (colon == std::string::npos) continue;
    values[key.substr(0, colon)] = strip(line.substr(eq + 1));
  }
  return values;
}

std::string env_or(const char* n, const std::string& fallback) {
  const char* v = std::getenv(n);
  return v ? std::string(v) : fallback;
}

}  // namespace cr::util
