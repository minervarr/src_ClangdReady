// SPDX-License-Identifier: AGPL-3.0-or-later
#include "clangd_ready/json.hh"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace cr::json {

namespace {
const std::string kEmptyString;
const Array kEmptyArray;
const Object kEmptyObject;
}  // namespace

bool Value::as_bool(bool fallback) const {
  if (auto* p = std::get_if<bool>(&v)) return *p;
  return fallback;
}
std::int64_t Value::as_int(std::int64_t fallback) const {
  if (auto* p = std::get_if<std::int64_t>(&v)) return *p;
  if (auto* d = std::get_if<double>(&v)) return static_cast<std::int64_t>(*d);
  if (auto* b = std::get_if<bool>(&v)) return *b ? 1 : 0;
  return fallback;
}
double Value::as_double(double fallback) const {
  if (auto* p = std::get_if<double>(&v)) return *p;
  if (auto* i = std::get_if<std::int64_t>(&v)) return static_cast<double>(*i);
  return fallback;
}
const std::string& Value::as_string() const {
  if (auto* p = std::get_if<std::string>(&v)) return *p;
  return kEmptyString;
}
const Array& Value::as_array() const {
  if (auto* p = std::get_if<Array>(&v)) return *p;
  return kEmptyArray;
}
const Object& Value::as_object() const {
  if (auto* p = std::get_if<Object>(&v)) return *p;
  return kEmptyObject;
}
Array& Value::array() {
  if (!is_array()) v = Array{};
  return std::get<Array>(v);
}
Object& Value::object() {
  if (!is_object()) v = Object{};
  return std::get<Object>(v);
}
const Value* Value::find(std::string_view key) const {
  auto* o = std::get_if<Object>(&v);
  if (!o) return nullptr;
  for (const auto& kv : *o)
    if (kv.first == key) return &kv.second;
  return nullptr;
}
void Value::set(std::string key, Value value) {
  Object& o = object();
  for (auto& kv : o) {
    if (kv.first == key) {
      kv.second = std::move(value);
      return;
    }
  }
  o.emplace_back(std::move(key), std::move(value));
}
bool Value::truthy() const {
  if (is_null()) return false;
  if (auto* b = std::get_if<bool>(&v)) return *b;
  if (auto* i = std::get_if<std::int64_t>(&v)) return *i != 0;
  if (auto* d = std::get_if<double>(&v)) return *d != 0.0;
  if (auto* s = std::get_if<std::string>(&v)) return !s->empty();
  if (auto* a = std::get_if<Array>(&v)) return !a->empty();
  if (auto* o = std::get_if<Object>(&v)) return !o->empty();
  return false;
}

// ---------------------------------------------------------------- parser

namespace {

class Parser {
 public:
  explicit Parser(std::string_view t) : s_(t) {}

  std::optional<Value> run() {
    skip_ws();
    Value out;
    if (!value(out, 0)) return std::nullopt;
    skip_ws();
    if (i_ != s_.size()) return std::nullopt;
    return out;
  }

 private:
  std::string_view s_;
  std::size_t i_ = 0;

  void skip_ws() {
    while (i_ < s_.size() && (s_[i_] == ' ' || s_[i_] == '\t' || s_[i_] == '\n' || s_[i_] == '\r')) ++i_;
  }
  bool lit(std::string_view word) {
    if (s_.substr(i_, word.size()) == word) {
      i_ += word.size();
      return true;
    }
    return false;
  }

  bool value(Value& out, int depth) {
    if (depth > 512 || i_ >= s_.size()) return false;
    char c = s_[i_];
    if (c == '{') return object(out, depth);
    if (c == '[') return array(out, depth);
    if (c == '"') {
      std::string str;
      if (!string(str)) return false;
      out = Value(std::move(str));
      return true;
    }
    if (c == 't') { if (!lit("true")) return false; out = Value(true); return true; }
    if (c == 'f') { if (!lit("false")) return false; out = Value(false); return true; }
    if (c == 'n') { if (!lit("null")) return false; out = Value(); return true; }
    return number(out);
  }

  bool number(Value& out) {
    std::size_t start = i_;
    if (i_ < s_.size() && s_[i_] == '-') ++i_;
    if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9') return false;
    if (s_[i_] == '0') {
      ++i_;
    } else {
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
    }
    bool is_float = false;
    if (i_ < s_.size() && s_[i_] == '.') {
      is_float = true;
      ++i_;
      if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9') return false;
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
    }
    if (i_ < s_.size() && (s_[i_] == 'e' || s_[i_] == 'E')) {
      is_float = true;
      ++i_;
      if (i_ < s_.size() && (s_[i_] == '+' || s_[i_] == '-')) ++i_;
      if (i_ >= s_.size() || s_[i_] < '0' || s_[i_] > '9') return false;
      while (i_ < s_.size() && s_[i_] >= '0' && s_[i_] <= '9') ++i_;
    }
    std::string_view text = s_.substr(start, i_ - start);
    if (!is_float) {
      std::int64_t n = 0;
      auto r = std::from_chars(text.data(), text.data() + text.size(), n);
      if (r.ec == std::errc() && r.ptr == text.data() + text.size()) {
        out = Value(static_cast<long long>(n));
        return true;
      }
    }
    double d = 0;
    auto r = std::from_chars(text.data(), text.data() + text.size(), d);
    if (r.ec != std::errc() && r.ec != std::errc::result_out_of_range) return false;
    if (r.ec == std::errc::result_out_of_range) d = std::strtod(std::string(text).c_str(), nullptr);
    out = Value(d);
    return true;
  }

  static void put_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
      out += static_cast<char>(cp);
    } else if (cp < 0x800) {
      out += static_cast<char>(0xC0 | (cp >> 6));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out += static_cast<char>(0xE0 | (cp >> 12));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (cp >> 18));
      out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (cp & 0x3F));
    }
  }

  bool hex4(unsigned& out) {
    if (i_ + 4 > s_.size()) return false;
    unsigned n = 0;
    for (int k = 0; k < 4; ++k) {
      char c = s_[i_ + k];
      n <<= 4;
      if (c >= '0' && c <= '9') n |= static_cast<unsigned>(c - '0');
      else if (c >= 'a' && c <= 'f') n |= static_cast<unsigned>(c - 'a' + 10);
      else if (c >= 'A' && c <= 'F') n |= static_cast<unsigned>(c - 'A' + 10);
      else return false;
    }
    i_ += 4;
    out = n;
    return true;
  }

  bool string(std::string& out) {
    ++i_;  // opening quote
    for (;;) {
      // Fast path: copy a run of plain bytes.
      std::size_t run = i_;
      while (run < s_.size() && s_[run] != '"' && s_[run] != '\\' && static_cast<unsigned char>(s_[run]) >= 0x20) ++run;
      out.append(s_.data() + i_, run - i_);
      i_ = run;
      if (i_ >= s_.size()) return false;
      char c = s_[i_];
      if (c == '"') {
        ++i_;
        return true;
      }
      if (static_cast<unsigned char>(c) < 0x20) return false;
      ++i_;  // backslash
      if (i_ >= s_.size()) return false;
      char e = s_[i_++];
      switch (e) {
        case '"': out += '"'; break;
        case '\\': out += '\\'; break;
        case '/': out += '/'; break;
        case 'b': out += '\b'; break;
        case 'f': out += '\f'; break;
        case 'n': out += '\n'; break;
        case 'r': out += '\r'; break;
        case 't': out += '\t'; break;
        case 'u': {
          unsigned cp = 0;
          if (!hex4(cp)) return false;
          if (cp >= 0xD800 && cp < 0xDC00 && i_ + 1 < s_.size() && s_[i_] == '\\' && s_[i_ + 1] == 'u') {
            std::size_t save = i_;
            i_ += 2;
            unsigned lo = 0;
            if (hex4(lo) && lo >= 0xDC00 && lo < 0xE000) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
            } else {
              i_ = save;
            }
          }
          put_utf8(out, cp);
          break;
        }
        default: return false;
      }
    }
  }

  bool array(Value& out, int depth) {
    ++i_;
    Array items;
    skip_ws();
    if (i_ < s_.size() && s_[i_] == ']') {
      ++i_;
      out = Value(std::move(items));
      return true;
    }
    for (;;) {
      skip_ws();
      Value item;
      if (!value(item, depth + 1)) return false;
      items.push_back(std::move(item));
      skip_ws();
      if (i_ >= s_.size()) return false;
      if (s_[i_] == ',') { ++i_; continue; }
      if (s_[i_] == ']') { ++i_; break; }
      return false;
    }
    out = Value(std::move(items));
    return true;
  }

  bool object(Value& out, int depth) {
    ++i_;
    Object members;
    skip_ws();
    if (i_ < s_.size() && s_[i_] == '}') {
      ++i_;
      out = Value(std::move(members));
      return true;
    }
    for (;;) {
      skip_ws();
      if (i_ >= s_.size() || s_[i_] != '"') return false;
      std::string key;
      if (!string(key)) return false;
      skip_ws();
      if (i_ >= s_.size() || s_[i_] != ':') return false;
      ++i_;
      skip_ws();
      Value item;
      if (!value(item, depth + 1)) return false;
      // Duplicate keys: the last one wins (Python dict semantics), keeping the first position.
      bool replaced = false;
      for (auto& kv : members) {
        if (kv.first == key) {
          kv.second = std::move(item);
          replaced = true;
          break;
        }
      }
      if (!replaced) members.emplace_back(std::move(key), std::move(item));
      skip_ws();
      if (i_ >= s_.size()) return false;
      if (s_[i_] == ',') { ++i_; continue; }
      if (s_[i_] == '}') { ++i_; break; }
      return false;
    }
    out = Value(std::move(members));
    return true;
  }
};

// ---------------------------------------------------------------- writer

void escape_into(std::string& out, const std::string& s) {
  out += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x", c);
          out += buf;
        } else {
          out += static_cast<char>(c);
        }
    }
  }
  out += '"';
}

void write(std::string& out, const Value& value, const DumpOptions& opt, int level) {
  auto newline = [&](int lvl) {
    out += '\n';
    out.append(static_cast<std::size_t>(lvl * opt.indent), ' ');
  };
  if (value.is_null()) {
    out += "null";
  } else if (auto* b = std::get_if<bool>(&value.v)) {
    out += *b ? "true" : "false";
  } else if (auto* i = std::get_if<std::int64_t>(&value.v)) {
    out += std::to_string(*i);
  } else if (auto* d = std::get_if<double>(&value.v)) {
    if (std::isnan(*d)) out += "NaN";
    else if (std::isinf(*d)) out += *d > 0 ? "Infinity" : "-Infinity";
    else out += python_float_repr(*d);
  } else if (auto* s = std::get_if<std::string>(&value.v)) {
    escape_into(out, *s);
  } else if (auto* a = std::get_if<Array>(&value.v)) {
    if (a->empty()) {
      out += "[]";
      return;
    }
    out += '[';
    bool first = true;
    for (const auto& item : *a) {
      if (!first) out += ',';
      first = false;
      if (opt.indent >= 0) newline(level + 1);
      write(out, item, opt, level + 1);
    }
    if (opt.indent >= 0) newline(level);
    out += ']';
  } else if (auto* o = std::get_if<Object>(&value.v)) {
    if (o->empty()) {
      out += "{}";
      return;
    }
    std::vector<const std::pair<std::string, Value>*> order;
    order.reserve(o->size());
    for (const auto& kv : *o) order.push_back(&kv);
    if (opt.sort_keys)
      std::stable_sort(order.begin(), order.end(), [](auto* l, auto* r) { return l->first < r->first; });
    out += '{';
    bool first = true;
    for (const auto* kv : order) {
      if (!first) out += ',';
      first = false;
      if (opt.indent >= 0) newline(level + 1);
      escape_into(out, kv->first);
      out += opt.indent >= 0 ? ": " : ":";
      write(out, kv->second, opt, level + 1);
    }
    if (opt.indent >= 0) newline(level);
    out += '}';
  }
}

}  // namespace

void append_string(std::string& out, const std::string& s) { escape_into(out, s); }

std::optional<Value> parse(std::string_view text) { return Parser(text).run(); }

std::string dump(const Value& value, const DumpOptions& options) {
  std::string out;
  write(out, value, options, 0);
  return out;
}

std::string python_float_repr(double value) {
  if (value == 0.0) return std::signbit(value) ? "-0.0" : "0.0";
  char buf[64];
  auto r = std::to_chars(buf, buf + sizeof buf, value, std::chars_format::scientific);
  std::string sci(buf, r.ptr);  // like "-1.2345e+09"
  bool neg = sci[0] == '-';
  if (neg) sci.erase(0, 1);
  std::size_t epos = sci.find('e');
  std::string mant = sci.substr(0, epos);
  int exp10 = std::atoi(sci.c_str() + epos + 1);
  std::string digits;
  for (char c : mant)
    if (c != '.') digits += c;
  std::string out;
  if (exp10 >= -4 && exp10 < 16) {
    if (exp10 >= 0) {
      std::size_t int_len = static_cast<std::size_t>(exp10) + 1;
      if (digits.size() <= int_len) {
        out = digits + std::string(int_len - digits.size(), '0') + ".0";
      } else {
        out = digits.substr(0, int_len) + "." + digits.substr(int_len);
      }
    } else {
      out = "0." + std::string(static_cast<std::size_t>(-exp10 - 1), '0') + digits;
    }
  } else {
    out = digits.substr(0, 1);
    if (digits.size() > 1) out += "." + digits.substr(1);
    char eb[16];
    std::snprintf(eb, sizeof eb, "e%c%02d", exp10 < 0 ? '-' : '+', std::abs(exp10));
    out += eb;
  }
  return neg ? "-" + out : out;
}

}  // namespace cr::json
