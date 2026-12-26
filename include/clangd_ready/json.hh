// SPDX-License-Identifier: AGPL-3.0-or-later
// Minimal JSON value, reader and writer (the subset clangd-ready needs).
//
// Objects keep insertion order (like a Python dict). The writer can sort keys and
// reproduces the byte layout of Python's json.dumps(ensure_ascii=False), so the files
// written by the C++ tool and by the old Python tool are interchangeable.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace cr::json {

struct Value;
using Array = std::vector<Value>;
using Object = std::vector<std::pair<std::string, Value>>;

struct Value {
  std::variant<std::nullptr_t, bool, std::int64_t, double, std::string, Array, Object> v{nullptr};

  Value() = default;
  Value(std::nullptr_t) {}
  Value(bool b) : v(b) {}
  Value(int i) : v(static_cast<std::int64_t>(i)) {}
  Value(long i) : v(static_cast<std::int64_t>(i)) {}
  Value(long long i) : v(static_cast<std::int64_t>(i)) {}
  Value(unsigned long i) : v(static_cast<std::int64_t>(i)) {}
  Value(double d) : v(d) {}
  Value(const char* s) : v(std::string(s)) {}
  Value(std::string s) : v(std::move(s)) {}
  Value(Array a) : v(std::move(a)) {}
  Value(Object o) : v(std::move(o)) {}

  bool is_null() const { return std::holds_alternative<std::nullptr_t>(v); }
  bool is_bool() const { return std::holds_alternative<bool>(v); }
  bool is_int() const { return std::holds_alternative<std::int64_t>(v); }
  bool is_double() const { return std::holds_alternative<double>(v); }
  bool is_number() const { return is_int() || is_double(); }
  bool is_string() const { return std::holds_alternative<std::string>(v); }
  bool is_array() const { return std::holds_alternative<Array>(v); }
  bool is_object() const { return std::holds_alternative<Object>(v); }

  bool as_bool(bool fallback = false) const;
  std::int64_t as_int(std::int64_t fallback = 0) const;  // doubles are truncated like Python int()
  double as_double(double fallback = 0.0) const;
  const std::string& as_string() const;  // empty string when not a string
  const Array& as_array() const;         // empty array when not an array
  const Object& as_object() const;       // empty object when not an object
  Array& array();                        // converts to an empty array first when needed
  Object& object();                      // converts to an empty object first when needed

  // dict.get semantics: nullptr when this is not an object or the key is absent.
  const Value* find(std::string_view key) const;
  // dict[key] = value (replaces in place, keeps the original position).
  void set(std::string key, Value value);
  // Python truthiness: null, false, 0, "", [] and {} are false.
  bool truthy() const;
};

// Parses a complete JSON document; std::nullopt on any syntax error.
std::optional<Value> parse(std::string_view text);

struct DumpOptions {
  bool sort_keys = false;
  int indent = -1;  // -1 = compact separators (",", ":"); >= 0 = Python indent layout (", " items on lines)
};
std::string dump(const Value& value, const DumpOptions& options = {});

// Appends `s` as a quoted, escaped JSON string (ensure_ascii=False rules).
void append_string(std::string& out, const std::string& s);

// Python repr(float): shortest round-trip digits, "1.0" for integral values, "1e-05" style exponents.
std::string python_float_repr(double value);

}  // namespace cr::json
