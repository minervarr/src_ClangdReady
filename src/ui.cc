// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/ui.hh"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <mutex>

#include "clangd_ready/util.hh"

namespace cr::ui {
namespace {
std::mutex g_mutex;
bool color() {
  static const bool c = ::isatty(2) && std::getenv("NO_COLOR") == nullptr;
  return c;
}
std::string paint(const char* code, const std::string& text) {
  return color() ? std::string("\033[") + code + "m" + text + "\033[0m" : text;
}
void line(const std::string& s) {
  std::lock_guard<std::mutex> lock(g_mutex);
  std::fprintf(stderr, "%s\n", s.c_str());
}
}  // namespace

void info(const std::string& m) { line(m); }
void step(const std::string& m) { line(paint("1;34", "==>") + " " + m); }
void ok(const std::string& m) { line(paint("1;32", "ok") + " " + m); }
void warn(const std::string& m) { line(paint("1;33", "warn") + " " + m); }
void error(const std::string& m) { line(paint("1;31", "error") + " " + m); }

std::string table(const std::vector<std::string>& headers, const std::vector<std::vector<std::string>>& rows) {
  std::vector<std::size_t> widths;
  for (const auto& h : headers) widths.push_back(util::codepoint_count(h));
  for (const auto& row : rows)
    for (std::size_t i = 0; i < row.size() && i < widths.size(); ++i) widths[i] = std::max(widths[i], util::codepoint_count(row[i]));
  auto ljust = [](const std::string& s, std::size_t w) {
    std::size_t n = util::codepoint_count(s);
    return n >= w ? s : s + std::string(w - n, ' ');
  };
  auto join_row = [&](const std::vector<std::string>& cells) {
    std::string out;
    for (std::size_t i = 0; i < cells.size(); ++i) out += (i ? "  " : "") + ljust(cells[i], widths[i]);
    return out;
  };
  std::string out = join_row(headers) + "\n";
  std::vector<std::string> dashes;
  for (auto w : widths) dashes.push_back(std::string(w, '-'));
  out += join_row(dashes);
  for (const auto& row : rows) out += "\n" + join_row(row);
  return out;
}
}  // namespace cr::ui
