#pragma once

#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace splm::json {

// Strict RFC 8259 zero-dependency JSON parser and serializer.
class Value {
 public:
  using Array = std::vector<Value>;
  using Object = std::vector<std::pair<std::string, Value>>;

  enum class Type { Null, Bool, Int, Double, String, Array, Object };

  Value() : data_(nullptr) {}
  Value(std::nullptr_t) : data_(nullptr) {}
  Value(bool b) : data_(b) {}
  Value(int v) : data_(static_cast<int64_t>(v)) {}
  Value(int64_t v) : data_(v) {}
  Value(uint32_t v) : data_(static_cast<int64_t>(v)) {}
  Value(size_t v) : data_(static_cast<int64_t>(v)) {}
  Value(double v) : data_(v) {}
  Value(const char* s) : data_(std::string(s ? s : "")) {}
  Value(std::string s) : data_(std::move(s)) {}
  Value(std::string_view s) : data_(std::string(s)) {}
  Value(Array a) : data_(std::move(a)) {}
  Value(Object o) : data_(std::move(o)) {}

  static Value array() { return Value(Array{}); }
  static Value object() { return Value(Object{}); }

  Type type() const noexcept {
    return static_cast<Type>(data_.index());
  }

  bool is_null() const noexcept { return type() == Type::Null; }
  bool is_bool() const noexcept { return type() == Type::Bool; }
  bool is_int() const noexcept { return type() == Type::Int; }
  bool is_double() const noexcept { return type() == Type::Double; }
  bool is_number() const noexcept { return is_int() || is_double(); }
  bool is_string() const noexcept { return type() == Type::String; }
  bool is_array() const noexcept { return type() == Type::Array; }
  bool is_object() const noexcept { return type() == Type::Object; }

  bool as_bool(bool fallback = false) const noexcept {
    return is_bool() ? std::get<bool>(data_) : fallback;
  }
  int64_t as_int(int64_t fallback = 0) const noexcept {
    if (is_int()) return std::get<int64_t>(data_);
    if (is_double()) {
      const double d = std::get<double>(data_);
      if (!std::isfinite(d) ||
          d < static_cast<double>(INT64_MIN) ||
          d > 9223372036854774784.0) {
        return fallback;
      }
      return static_cast<int64_t>(d);
    }
    return fallback;
  }
  double as_double(double fallback = 0.0) const noexcept {
    if (is_double()) return std::get<double>(data_);
    if (is_int()) return static_cast<double>(std::get<int64_t>(data_));
    return fallback;
  }
  const std::string& as_string() const { return std::get<std::string>(data_); }
  const Array& as_array() const { return std::get<Array>(data_); }
  Array& as_array() { return std::get<Array>(data_); }
  const Object& as_object() const { return std::get<Object>(data_); }
  Object& as_object() { return std::get<Object>(data_); }

  const Value* get(std::string_view key) const noexcept {
    if (!is_object()) return nullptr;
    const auto& obj = std::get<Object>(data_);
    for (auto it = obj.rbegin(); it != obj.rend(); ++it) {
      if (it->first == key) return &it->second;
    }
    return nullptr;
  }

  void set(std::string key, Value val) {
    auto& obj = std::get<Object>(data_);
    for (auto& kv : obj) {
      if (kv.first == key) {
        kv.second = std::move(val);
        return;
      }
    }
    obj.emplace_back(std::move(key), std::move(val));
  }

  void push(Value val) {
    std::get<Array>(data_).push_back(std::move(val));
  }

 private:
  std::variant<std::nullptr_t, bool, int64_t, double, std::string, Array, Object> data_;
};

inline void append_escaped_string(std::string& out, std::string_view s) {
  out.push_back('"');
  const size_t n = s.size();
  size_t i = 0;
  while (i < n) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
      switch (c) {
        case '"':  out.append("\\\""); break;
        case '\\': out.append("\\\\"); break;
        case '\b': out.append("\\b"); break;
        case '\f': out.append("\\f"); break;
        case '\n': out.append("\\n"); break;
        case '\r': out.append("\\r"); break;
        case '\t': out.append("\\t"); break;
        default:
          if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
            out.append(buf, 6);
          } else {
            out.push_back(static_cast<char>(c));
          }
          break;
      }
      ++i;
      continue;
    }

    // Strict UTF-8 validation (reject invalid continuation bytes, overlong encodings,
    // UTF-16 surrogates U+D800..U+DFFF, and code points > U+10FFFF).
    if (c >= 0xC2 && c <= 0xDF) {
      if (i + 1 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
        if ((b1 & 0xC0u) == 0x80u) {
          out.append(s.data() + i, 2);
          i += 2;
          continue;
        }
      }
    } else if (c >= 0xE0 && c <= 0xEF) {
      if (i + 2 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
        const bool cont_ok = ((b1 & 0xC0u) == 0x80u) && ((b2 & 0xC0u) == 0x80u);
        const bool overlong = (c == 0xE0 && b1 < 0xA0);
        const bool surrogate = (c == 0xED && b1 >= 0xA0);
        if (cont_ok && !overlong && !surrogate) {
          out.append(s.data() + i, 3);
          i += 3;
          continue;
        }
      }
    } else if (c >= 0xF0 && c <= 0xF4) {
      if (i + 3 < n) {
        const unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
        const unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
        const unsigned char b3 = static_cast<unsigned char>(s[i + 3]);
        const bool cont_ok = ((b1 & 0xC0u) == 0x80u) &&
                             ((b2 & 0xC0u) == 0x80u) &&
                             ((b3 & 0xC0u) == 0x80u);
        const bool overlong = (c == 0xF0 && b1 < 0x90);
        const bool too_high = (c == 0xF4 && b1 > 0x8F);
        if (cont_ok && !overlong && !too_high) {
          out.append(s.data() + i, 4);
          i += 4;
          continue;
        }
      }
    }

    out.append("\\uFFFD");
    ++i;
  }
  out.push_back('"');
}

inline void dump_into(const Value& v, std::string& out) {
  switch (v.type()) {
    case Value::Type::Null:
      out.append("null");
      break;
    case Value::Type::Bool:
      out.append(v.as_bool() ? "true" : "false");
      break;
    case Value::Type::Int: {
      char buf[32];
      int n = std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(v.as_int()));
      if (n > 0) out.append(buf, static_cast<size_t>(n));
      break;
    }
    case Value::Type::Double: {
      const double d = v.as_double();
      if (!std::isfinite(d)) {
        out.append("null");
      } else {
        char buf[64];
        int n = std::snprintf(buf, sizeof(buf), "%.17g", d);
        if (n > 0) out.append(buf, static_cast<size_t>(n));
      }
      break;
    }
    case Value::Type::String:
      append_escaped_string(out, v.as_string());
      break;
    case Value::Type::Array: {
      out.push_back('[');
      const auto& arr = v.as_array();
      for (size_t i = 0; i < arr.size(); ++i) {
        if (i > 0) out.push_back(',');
        dump_into(arr[i], out);
      }
      out.push_back(']');
      break;
    }
    case Value::Type::Object: {
      out.push_back('{');
      const auto& obj = v.as_object();
      for (size_t i = 0; i < obj.size(); ++i) {
        if (i > 0) out.push_back(',');
        append_escaped_string(out, obj[i].first);
        out.push_back(':');
        dump_into(obj[i].second, out);
      }
      out.push_back('}');
      break;
    }
  }
}

inline std::string dump(const Value& v) {
  std::string out;
  out.reserve(256);
  dump_into(v, out);
  return out;
}

namespace detail {

class Parser {
 public:
  static constexpr int kMaxDepth = 64;

  explicit Parser(std::string_view input) : s_(input) {}

  std::optional<Value> parse_root(std::string* err_out) {
    skip_ws();
    auto v = parse_value(0);
    if (!v) {
      if (err_out) *err_out = err_;
      return std::nullopt;
    }
    skip_ws();
    if (pos_ != s_.size()) {
      fail("trailing characters after JSON value");
      if (err_out) *err_out = err_;
      return std::nullopt;
    }
    return v;
  }

 private:
  void fail(const char* msg) {
    if (err_.empty()) err_ = msg;
  }

  void skip_ws() noexcept {
    while (pos_ < s_.size()) {
      const char c = s_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') ++pos_;
      else break;
    }
  }

  std::optional<Value> parse_value(int depth) {
    if (depth > kMaxDepth) {
      fail("JSON nesting depth exceeded");
      return std::nullopt;
    }
    skip_ws();
    if (pos_ >= s_.size()) {
      fail("unexpected end of JSON input");
      return std::nullopt;
    }
    const char c = s_[pos_];
    if (c == 'n') return parse_null();
    if (c == 't' || c == 'f') return parse_bool();
    if (c == '"') {
      auto str = parse_string();
      if (!str) return std::nullopt;
      return Value(std::move(*str));
    }
    if (c == '[') return parse_array(depth + 1);
    if (c == '{') return parse_object(depth + 1);
    if (c == '-' || (c >= '0' && c <= '9')) return parse_number();
    fail("unexpected token in JSON");
    return std::nullopt;
  }

  std::optional<Value> parse_null() {
    if (s_.substr(pos_, 4) == "null") {
      pos_ += 4;
      return Value(nullptr);
    }
    fail("invalid literal (expected null)");
    return std::nullopt;
  }

  std::optional<Value> parse_bool() {
    if (s_.substr(pos_, 4) == "true") {
      pos_ += 4;
      return Value(true);
    }
    if (s_.substr(pos_, 5) == "false") {
      pos_ += 5;
      return Value(false);
    }
    fail("invalid boolean literal");
    return std::nullopt;
  }

  static bool parse_hex4(std::string_view sv, uint32_t& out) noexcept {
    if (sv.size() < 4) return false;
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) {
      const char c = sv[static_cast<size_t>(i)];
      v <<= 4;
      if (c >= '0' && c <= '9') v |= static_cast<uint32_t>(c - '0');
      else if (c >= 'a' && c <= 'f') v |= static_cast<uint32_t>(10 + c - 'a');
      else if (c >= 'A' && c <= 'F') v |= static_cast<uint32_t>(10 + c - 'A');
      else return false;
    }
    out = v;
    return true;
  }

  static void append_utf8(std::string& out, uint32_t cp) {
    if (cp <= 0x7Fu) {
      out.push_back(static_cast<char>(cp));
    } else if (cp <= 0x7FFu) {
      out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0xFFFFu) {
      out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
      out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
      out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
    }
  }

  std::optional<std::string> parse_string() {
    if (pos_ >= s_.size() || s_[pos_] != '"') {
      fail("expected '\"'");
      return std::nullopt;
    }
    ++pos_;
    std::string out;
    while (pos_ < s_.size()) {
      const unsigned char c = static_cast<unsigned char>(s_[pos_++]);
      if (c == '"') return out;
      if (c < 0x20) {
        fail("unescaped control character in JSON string");
        return std::nullopt;
      }
      if (c != '\\') {
        out.push_back(static_cast<char>(c));
        continue;
      }
      if (pos_ >= s_.size()) {
        fail("unterminated escape in JSON string");
        return std::nullopt;
      }
      const char esc = s_[pos_++];
      switch (esc) {
        case '"':  out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/':  out.push_back('/'); break;
        case 'b':  out.push_back('\b'); break;
        case 'f':  out.push_back('\f'); break;
        case 'n':  out.push_back('\n'); break;
        case 'r':  out.push_back('\r'); break;
        case 't':  out.push_back('\t'); break;
        case 'u': {
          if (pos_ + 4 > s_.size()) {
            fail("truncated \\uXXXX escape");
            return std::nullopt;
          }
          uint32_t u1 = 0;
          if (!parse_hex4(s_.substr(pos_, 4), u1)) {
            fail("invalid hex in \\uXXXX escape");
            return std::nullopt;
          }
          pos_ += 4;
          if (u1 >= 0xD800u && u1 <= 0xDBFFu) {
            if (pos_ + 6 > s_.size() || s_[pos_] != '\\' || s_[pos_ + 1] != 'u') {
              fail("missing low surrogate after high surrogate");
              return std::nullopt;
            }
            uint32_t u2 = 0;
            if (!parse_hex4(s_.substr(pos_ + 2, 4), u2) || u2 < 0xDC00u || u2 > 0xDFFFu) {
              fail("invalid low surrogate");
              return std::nullopt;
            }
            pos_ += 6;
            const uint32_t cp = 0x10000u + (((u1 - 0xD800u) << 10) | (u2 - 0xDC00u));
            append_utf8(out, cp);
          } else if (u1 >= 0xDC00u && u1 <= 0xDFFFu) {
            fail("unexpected lone low surrogate");
            return std::nullopt;
          } else {
            append_utf8(out, u1);
          }
          break;
        }
        default:
          fail("invalid escape character in JSON string");
          return std::nullopt;
      }
    }
    fail("unterminated JSON string");
    return std::nullopt;
  }

  std::optional<Value> parse_number() {
    const size_t start = pos_;
    if (s_[pos_] == '-') ++pos_;
    if (pos_ >= s_.size()) {
      fail("invalid JSON number");
      return std::nullopt;
    }
    if (s_[pos_] == '0') {
      ++pos_;
    } else if (s_[pos_] >= '1' && s_[pos_] <= '9') {
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    } else {
      fail("invalid JSON number");
      return std::nullopt;
    }

    bool is_float = false;
    if (pos_ < s_.size() && s_[pos_] == '.') {
      is_float = true;
      ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
        fail("invalid fractional part in JSON number");
        return std::nullopt;
      }
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }
    if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
      is_float = true;
      ++pos_;
      if (pos_ < s_.size() && (s_[pos_] == '+' || s_[pos_] == '-')) ++pos_;
      if (pos_ >= s_.size() || s_[pos_] < '0' || s_[pos_] > '9') {
        fail("invalid exponent in JSON number");
        return std::nullopt;
      }
      while (pos_ < s_.size() && s_[pos_] >= '0' && s_[pos_] <= '9') ++pos_;
    }

    std::string tok(s_.substr(start, pos_ - start));
    char* endp = nullptr;
    if (!is_float) {
      errno = 0;
      long long iv = std::strtoll(tok.c_str(), &endp, 10);
      if (errno == 0 && endp == tok.c_str() + tok.size()) {
        return Value(static_cast<int64_t>(iv));
      }
    }
    errno = 0;
    double dv = std::strtod(tok.c_str(), &endp);
    const bool underflow = (errno == ERANGE && std::isfinite(dv));
    if ((errno != 0 && !underflow) || endp != tok.c_str() + tok.size() || !std::isfinite(dv)) {
      fail("JSON number out of range");
      return std::nullopt;
    }
    return Value(dv);
  }

  std::optional<Value> parse_array(int depth) {
    ++pos_;  // skip '['
    Value::Array arr;
    skip_ws();
    if (pos_ < s_.size() && s_[pos_] == ']') {
      ++pos_;
      return Value(std::move(arr));
    }
    for (;;) {
      auto elem = parse_value(depth);
      if (!elem) return std::nullopt;
      arr.push_back(std::move(*elem));
      skip_ws();
      if (pos_ >= s_.size()) {
        fail("unterminated JSON array");
        return std::nullopt;
      }
      if (s_[pos_] == ']') {
        ++pos_;
        return Value(std::move(arr));
      }
      if (s_[pos_] != ',') {
        fail("expected ',' or ']' in JSON array");
        return std::nullopt;
      }
      ++pos_;
    }
  }

  std::optional<Value> parse_object(int depth) {
    ++pos_;  // skip '{'
    Value::Object obj;
    skip_ws();
    if (pos_ < s_.size() && s_[pos_] == '}') {
      ++pos_;
      return Value(std::move(obj));
    }
    for (;;) {
      skip_ws();
      auto key = parse_string();
      if (!key) return std::nullopt;
      skip_ws();
      if (pos_ >= s_.size() || s_[pos_] != ':') {
        fail("expected ':' after object key");
        return std::nullopt;
      }
      ++pos_;
      auto val = parse_value(depth);
      if (!val) return std::nullopt;
      obj.emplace_back(std::move(*key), std::move(*val));
      skip_ws();
      if (pos_ >= s_.size()) {
        fail("unterminated JSON object");
        return std::nullopt;
      }
      if (s_[pos_] == '}') {
        ++pos_;
        return Value(std::move(obj));
      }
      if (s_[pos_] != ',') {
        fail("expected ',' or '}' in JSON object");
        return std::nullopt;
      }
      ++pos_;
    }
  }

  std::string_view s_;
  size_t pos_ = 0;
  std::string err_;
};

}  // namespace detail

inline std::optional<Value> parse(std::string_view input, std::string* err_out = nullptr) {
  detail::Parser p(input);
  return p.parse_root(err_out);
}

}  // namespace splm::json
