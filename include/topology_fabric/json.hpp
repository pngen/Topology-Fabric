// TopologyFabric/json.hpp - a small, bounded, dependency-free JSON value.
#pragma once
#include <cstdint>
#include <string>
#include <variant>
#include <vector>
#include <map>
#include <stdexcept>
#include <memory>
#include <charconv>
#include <cmath>
#include <limits>
#include <string_view>
#include <system_error>
#include <algorithm>

namespace topology_fabric::json {

class Value;
using Array = std::vector<Value>;
using Object = std::map<std::string, Value>;

class Value {
 public:
  enum class Kind { Null, Bool, Int, Uint, Double, String, Array, Object };

  using Storage = std::variant<std::nullptr_t, bool, int64_t, uint64_t, double,
                               std::string, std::shared_ptr<Array>, std::shared_ptr<Object>>;

  Value() : data_(nullptr) {}
  Value(std::nullptr_t) : data_(nullptr) {}
  Value(bool b) : data_(b) {}
  Value(int64_t v) : data_(v) {}
  Value(uint64_t v) : data_(v) {}
  Value(int v) : data_(static_cast<int64_t>(v)) {}
  Value(double v) : data_(v) {}
  Value(std::string s) : data_(std::move(s)) {}
  Value(const char* s) : data_(std::string(s)) {}
  Value(Array a) : data_(std::make_shared<Array>(std::move(a))) {}
  Value(Object o) : data_(std::make_shared<Object>(std::move(o))) {}

  static Value array() { return Value(Array{}); }
  static Value object() { return Value(Object{}); }

  Kind kind() const noexcept {
    switch (data_.index()) {
      case 0: return Kind::Null;
      case 1: return Kind::Bool;
      case 2: return Kind::Int;
      case 3: return Kind::Uint;
      case 4: return Kind::Double;
      case 5: return Kind::String;
      case 6: return Kind::Array;
      default: return Kind::Object;
    }
  }
  bool is_null() const noexcept { return data_.index() == 0; }
  bool is_bool() const noexcept { return data_.index() == 1; }
  bool is_int() const noexcept { return data_.index() == 2; }
  bool is_uint() const noexcept { return data_.index() == 3; }
  bool is_double() const noexcept { return data_.index() == 4; }
  bool is_string() const noexcept { return data_.index() == 5; }
  bool is_array() const noexcept { return data_.index() == 6; }
  bool is_object() const noexcept { return data_.index() == 7; }
  bool is_number() const noexcept { return is_int() || is_uint() || is_double(); }

  bool as_bool() const { return std::get<bool>(data_); }
  int64_t as_int() const { return std::get<int64_t>(data_); }
  uint64_t as_uint() const { return std::get<uint64_t>(data_); }
  double as_double() const { return std::get<double>(data_); }
  const std::string& as_string() const { return std::get<std::string>(data_); }
  const Array& as_array() const { return *std::get<std::shared_ptr<Array>>(data_); }
  Array& as_array_mut() { return *std::get<std::shared_ptr<Array>>(data_); }
  const Object& as_object() const { return *std::get<std::shared_ptr<Object>>(data_); }
  Object& as_object_mut() { return *std::get<std::shared_ptr<Object>>(data_); }

  Value& operator[](const std::string& k) { auto& o = as_object_mut(); return o[k]; }
  const Value* find(const std::string& k) const {
    if (!is_object()) return nullptr;
    auto& o = as_object(); auto it = o.find(k); return it == o.end() ? nullptr : &it->second;
  }
  void set(const std::string& k, Value v) { as_object_mut()[k] = std::move(v); }

  // Numeric access (double) regardless of int/uint/double storage.
  double number() const {
    switch (kind()) {
      case Kind::Int: return static_cast<double>(as_int());
      case Kind::Uint: return static_cast<double>(as_uint());
      case Kind::Double: return as_double();
      default: return 0.0;
    }
  }
  // Integer access. A value outside the int64 range is limited to that range;
  // a fraction is cut off; NaN is 0.
  int64_t integer() const {
    constexpr int64_t lo = (std::numeric_limits<int64_t>::min)();
    constexpr int64_t hi = (std::numeric_limits<int64_t>::max)();
    switch (kind()) {
      case Kind::Int: return as_int();
      case Kind::Uint: return as_uint() > static_cast<uint64_t>(hi) ? hi : static_cast<int64_t>(as_uint());
      case Kind::Double: {
        const double d = as_double();
        if (std::isnan(d)) return 0;
        if (d <= -9223372036854775808.0) return lo;
        if (d >= 9223372036854775808.0) return hi;
        return static_cast<int64_t>(d);
      }
      default: return 0;
    }
  }
  const Storage& storage() const noexcept { return data_; }

  bool operator==(const Value& o) const { return data_ == o.data_; }

 private:
  Storage data_;
};

// --- Parser (bounded) -----------------------------------------------------
enum class ParseError : uint8_t {
  None, UnexpectedChar, UnexpectedEnd, TrailGarbage, DepthExceeded, SizeExceeded,
  InvalidNumber, InvalidEscape, InvalidUtf8
};
inline const char* describe(ParseError e) noexcept {
  switch (e) {
    case ParseError::None: return "no error";
    case ParseError::UnexpectedChar: return "unexpected character";
    case ParseError::UnexpectedEnd: return "unexpected end of the text";
    case ParseError::TrailGarbage: return "trailing garbage after JSON value";
    case ParseError::DepthExceeded: return "values are nested too deeply";
    case ParseError::SizeExceeded: return "a size bound is exceeded";
    case ParseError::InvalidNumber: return "invalid number";
    case ParseError::InvalidEscape: return "invalid escape in string";
    case ParseError::InvalidUtf8: return "invalid UTF-8 in string";
  }
  return "unknown error";
}
struct ParseResult {
  Value value;
  ParseError error = ParseError::None;
  size_t consumed = 0;
  std::string message;
  bool ok() const { return error == ParseError::None; }
};

struct ParseOptions {
  size_t max_depth = 128;
  size_t max_nodes = 4u << 20;       // bound total value count
  size_t max_string_bytes = 1u << 24; // 16 MiB per string
  bool allow_nan_inf = false;
};

namespace detail {
inline void skip_ws(const char* p, size_t len, size_t& i) {
  while (i < len && (p[i] == ' ' || p[i] == '\t' || p[i] == '\n' || p[i] == '\r')) ++i;
}
inline bool is_digit(char c) { return c >= '0' && c <= '9'; }

// Length of the well-formed UTF-8 sequence that starts at `at` (1..4), or 0.
inline size_t utf8_sequence(const char* p, size_t len, size_t at) noexcept {
  auto byte = [&](size_t i) { return static_cast<unsigned char>(p[i]); };
  const unsigned char b0 = byte(at);
  size_t n = 0;
  uint32_t cp = 0;
  if (b0 < 0x80) return 1;
  if (b0 >= 0xC2 && b0 <= 0xDF) { n = 2; cp = b0 & 0x1Fu; }
  else if (b0 >= 0xE0 && b0 <= 0xEF) { n = 3; cp = b0 & 0x0Fu; }
  else if (b0 >= 0xF0 && b0 <= 0xF4) { n = 4; cp = b0 & 0x07u; }
  else return 0;
  if (at + n > len) return 0;
  for (size_t i = 1; i < n; ++i) {
    if ((byte(at + i) & 0xC0u) != 0x80u) return 0;
    cp = (cp << 6) | (byte(at + i) & 0x3Fu);
  }
  if (n == 3 && (cp < 0x800u || (cp >= 0xD800u && cp <= 0xDFFFu))) return 0;   // overlong / surrogate
  if (n == 4 && (cp < 0x10000u || cp > 0x10FFFFu)) return 0;                   // overlong / out of range
  return n;
}

// Reads the text of a JSON number. Never depends on the locale of the process.
// A magnitude beyond the range of a double is infinite, one below it is zero.
inline double to_double(std::string_view tok) noexcept {
  double d = 0.0;
  if (std::from_chars(tok.data(), tok.data() + tok.size(), d).ec == std::errc{}) return d;
  // Out of range: the position of the first digit that counts says which way.
  const bool neg = tok.front() == '-';
  const size_t e = tok.find_first_of("eE");
  const std::string_view mant = tok.substr(neg ? 1 : 0, e == std::string_view::npos ? e : e - (neg ? 1 : 0));
  const size_t point = (std::min)(mant.find('.'), mant.size());
  const size_t first = (std::min)(mant.find_first_of("123456789"), mant.size());
  long long exp10 = 0;
  if (e != std::string_view::npos) {
    size_t i = e + 1;
    const bool down = i < tok.size() && tok[i] == '-';
    if (i < tok.size() && (tok[i] == '-' || tok[i] == '+')) ++i;
    for (; i < tok.size() && exp10 < 1'000'000'000'000LL; ++i) exp10 = exp10 * 10 + (tok[i] - '0');
    if (down) exp10 = -exp10;
  }
  const bool large = static_cast<long long>(point) - static_cast<long long>(first) + exp10 > 0;
  const double r = large ? std::numeric_limits<double>::infinity() : 0.0;
  return neg ? -r : r;
}

class Parser {
 public:
  Parser(const char* data, size_t len, ParseOptions opt)
      : p_(data), len_(len), opt_(opt) {}

  ParseResult parse() {
    Value v;
    auto r = parse_value(v, 0);
    if (r != ParseError::None)
      return {Value{}, r, pos_, (msg_.empty() ? std::string(describe(r)) : msg_) + " at offset " + std::to_string(pos_)};
    skip_ws(p_, len_, pos_);
    if (pos_ != len_) return {Value{}, ParseError::TrailGarbage, pos_, "trailing garbage after JSON value"};
    return {std::move(v), ParseError::None, pos_, {}};
  }

 private:
  const char* p_;
  size_t len_;
  ParseOptions opt_;
  size_t pos_ = 0;
  size_t nodes_ = 0;
  std::string msg_;

  bool fail(ParseError e, const std::string& m) { err_ = e; msg_ = m; return false; }

  ParseError parse_value(Value& out, size_t depth) {
    if (depth > opt_.max_depth) return ParseError::DepthExceeded;
    if (++nodes_ > opt_.max_nodes) return ParseError::SizeExceeded;
    skip_ws(p_, len_, pos_);
    if (pos_ >= len_) return ParseError::UnexpectedEnd;
    char c = p_[pos_];
    switch (c) {
      case '{': return parse_object(out, depth);
      case '[': return parse_array(out, depth);
      case '"': { std::string s; if (!parse_string(s)) return err_; out = Value(std::move(s)); return ParseError::None; }
      case 't': if (match("true")) { out = Value(true); return ParseError::None; } return ParseError::UnexpectedChar;
      case 'f': if (match("false")) { out = Value(false); return ParseError::None; } return ParseError::UnexpectedChar;
      case 'n': if (match("null")) { out = Value(nullptr); return ParseError::None; } return ParseError::UnexpectedChar;
      default:
        if (c == '-' || is_digit(c) || c == '+' || c == 'I' || c == 'N') return parse_number(out);
        return ParseError::UnexpectedChar;
    }
  }

  bool match(const char* word) {
    size_t n = 0; while (word[n]) ++n;
    if (pos_ + n > len_) return false;
    for (size_t i = 0; i < n; ++i) if (p_[pos_ + i] != word[i]) return false;
    pos_ += n; return true;
  }

  // Reads the four hex digits of a \u escape; pos_ is at the 'u'.
  bool parse_hex4(uint32_t& cp) {
    if (pos_ + 5 > len_) return fail(ParseError::UnexpectedEnd, "truncated \\u escape");
    if (std::from_chars(p_ + pos_ + 1, p_ + pos_ + 5, cp, 16).ptr != p_ + pos_ + 5)
      return fail(ParseError::InvalidEscape, "invalid \\u escape");
    pos_ += 5;
    return true;
  }

  // Every way a string can fail sets the error: a caller that sees `false`
  // must never be able to report success for the value it was reading.
  bool parse_string(std::string& out) {
    if (p_[pos_] != '"') return fail(ParseError::UnexpectedChar, "expected a string");
    ++pos_;
    std::string buf;
    while (pos_ < len_) {
      char c = p_[pos_];
      if (c == '"') { ++pos_; out = std::move(buf); return true; }
      if (c == '\\') {
        ++pos_;
        if (pos_ >= len_) return fail(ParseError::UnexpectedEnd, "unterminated escape in string");
        char e = p_[pos_];
        switch (e) {
          case '"': buf.push_back('"'); ++pos_; break;
          case '\\': buf.push_back('\\'); ++pos_; break;
          case '/': buf.push_back('/'); ++pos_; break;
          case 'b': buf.push_back('\b'); ++pos_; break;
          case 'f': buf.push_back('\f'); ++pos_; break;
          case 'n': buf.push_back('\n'); ++pos_; break;
          case 'r': buf.push_back('\r'); ++pos_; break;
          case 't': buf.push_back('\t'); ++pos_; break;
          case 'u': {
            uint32_t cp = 0;
            if (!parse_hex4(cp)) return false;
            // Characters beyond U+FFFF are written as a pair of surrogates.
            // Half a pair is no character.
            if (cp >= 0xD800u && cp <= 0xDFFFu) {
              uint32_t low = 0;
              const bool pair = cp <= 0xDBFFu && pos_ + 1 < len_ && p_[pos_] == '\\' && p_[pos_ + 1] == 'u';
              if (pair) { ++pos_; if (!parse_hex4(low)) return false; }
              if (low < 0xDC00u || low > 0xDFFFu) return fail(ParseError::InvalidEscape, "unpaired surrogate in \\u escape");
              cp = 0x10000u + ((cp - 0xD800u) << 10) + (low - 0xDC00u);
            }
            append_utf8(buf, cp);
            break;
          }
          default: return fail(ParseError::InvalidEscape, "invalid escape in string");
        }
        if (buf.size() > opt_.max_string_bytes) return fail(ParseError::SizeExceeded, "string exceeds the size bound");
      } else if (static_cast<unsigned char>(c) >= 0x80) {
        // The writer emits strings as they are, so text outside ASCII arrives
        // as raw UTF-8. It is accepted when it is well formed.
        const size_t n = utf8_sequence(p_, len_, pos_);
        if (n == 0) return fail(ParseError::InvalidUtf8, "invalid UTF-8 in string");
        buf.append(p_ + pos_, n); pos_ += n;
        if (buf.size() > opt_.max_string_bytes) return fail(ParseError::SizeExceeded, "string exceeds the size bound");
      } else if (static_cast<unsigned char>(c) < 0x20) {
        return fail(ParseError::UnexpectedChar, "unescaped control character in string");
      } else {
        buf.push_back(c); ++pos_;
        if (buf.size() > opt_.max_string_bytes) return fail(ParseError::SizeExceeded, "string exceeds the size bound");
      }
    }
    return fail(ParseError::UnexpectedEnd, "unterminated string");
  }

  static void append_utf8(std::string& s, uint32_t cp) {
    if (cp <= 0x7F) s.push_back(static_cast<char>(cp));
    else if (cp <= 0x7FF) { s.push_back(static_cast<char>(0xC0 | (cp >> 6))); s.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else if (cp <= 0xFFFF) { s.push_back(static_cast<char>(0xE0 | (cp >> 12))); s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); s.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
    else { s.push_back(static_cast<char>(0xF0 | (cp >> 18))); s.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F))); s.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F))); s.push_back(static_cast<char>(0x80 | (cp & 0x3F))); }
  }

  // Reads one or more digits.
  bool digits() {
    const size_t start = pos_;
    while (pos_ < len_ && is_digit(p_[pos_])) ++pos_;
    return pos_ != start;
  }

  ParseError parse_number(Value& out) {
    const size_t start = pos_;
    const bool neg = p_[pos_] == '-';
    if (neg) ++pos_;
    if (pos_ < len_ && (p_[pos_] == 'I' || p_[pos_] == 'N')) {
      using lim = std::numeric_limits<double>;
      const bool nan = match("NaN");
      if ((!nan && !match("Infinity") && !match("Inf")) || !opt_.allow_nan_inf) return ParseError::InvalidNumber;
      const double d = nan ? lim::quiet_NaN() : lim::infinity();
      out = Value(neg ? -d : d);
      return ParseError::None;
    }
    bool isDouble = false;
    const size_t whole = pos_;
    if (!digits()) return ParseError::InvalidNumber;
    if (p_[whole] == '0' && pos_ - whole > 1) return ParseError::InvalidNumber;   // a leading zero
    if (pos_ < len_ && p_[pos_] == '.') { isDouble = true; ++pos_; if (!digits()) return ParseError::InvalidNumber; }
    if (pos_ < len_ && (p_[pos_] == 'e' || p_[pos_] == 'E')) {
      isDouble = true; ++pos_;
      if (pos_ < len_ && (p_[pos_] == '+' || p_[pos_] == '-')) ++pos_;
      if (!digits()) return ParseError::InvalidNumber;
    }
    const std::string_view tok(p_ + start, pos_ - start);
    if (isDouble) { out = Value(to_double(tok)); return ParseError::None; }
    // An integer that does not fit is rejected, never clamped. Non-negative
    // values use the whole unsigned range, so every uint64 the writer emits
    // reads back as written.
    int64_t i = 0;
    uint64_t u = 0;
    const std::errc ec = neg ? std::from_chars(tok.data(), tok.data() + tok.size(), i).ec
                             : std::from_chars(tok.data(), tok.data() + tok.size(), u).ec;
    if (ec != std::errc{}) return ParseError::InvalidNumber;
    out = neg ? Value(i) : Value(u);
    return ParseError::None;
  }

  ParseError parse_array(Value& out, size_t depth) {
    ++pos_; // '['
    Array arr;
    skip_ws(p_, len_, pos_);
    if (pos_ < len_ && p_[pos_] == ']') { ++pos_; out = Value(std::move(arr)); return ParseError::None; }
    while (true) {
      skip_ws(p_, len_, pos_);
      if (pos_ >= len_) return ParseError::UnexpectedEnd;
      Value child;
      auto r = parse_value(child, depth + 1);
      if (r != ParseError::None) return r;
      arr.push_back(std::move(child));
      skip_ws(p_, len_, pos_);
      if (pos_ >= len_) return ParseError::UnexpectedEnd;
      char c = p_[pos_];
      if (c == ',') { ++pos_; continue; }
      if (c == ']') { ++pos_; out = Value(std::move(arr)); return ParseError::None; }
      return ParseError::UnexpectedChar;
    }
  }

  ParseError parse_object(Value& out, size_t depth) {
    ++pos_; // '{'
    Object obj;
    skip_ws(p_, len_, pos_);
    if (pos_ < len_ && p_[pos_] == '}') { ++pos_; out = Value(std::move(obj)); return ParseError::None; }
    while (true) {
      skip_ws(p_, len_, pos_);
      if (pos_ >= len_ || p_[pos_] != '"') return ParseError::UnexpectedChar;
      std::string key;
      if (!parse_string(key)) return err_;
      skip_ws(p_, len_, pos_);
      if (pos_ >= len_ || p_[pos_] != ':') return ParseError::UnexpectedChar;
      ++pos_;
      skip_ws(p_, len_, pos_);
      Value child;
      auto r = parse_value(child, depth + 1);
      if (r != ParseError::None) return r;
      obj[std::move(key)] = std::move(child);
      skip_ws(p_, len_, pos_);
      if (pos_ >= len_) return ParseError::UnexpectedEnd;
      char c = p_[pos_];
      if (c == ',') { ++pos_; continue; }
      if (c == '}') { ++pos_; out = Value(std::move(obj)); return ParseError::None; }
      return ParseError::UnexpectedChar;
    }
  }

  ParseError err_ = ParseError::None;
};

}  // namespace detail

inline ParseResult parse(const std::string& text, ParseOptions opt = {}) {
  detail::Parser parser(text.data(), text.size(), opt);
  return parser.parse();
}

// --- Serializer -----------------------------------------------------------
enum class WriteMode { Compact, Pretty };
inline void write_value(const Value& v, std::string& out, WriteMode mode, int depth) {
  auto indent = [&](int d) {
    if (mode == WriteMode::Compact) return;
    out.push_back('\n');
    for (int i = 0; i < d; ++i) out.append("  ");
  };
  switch (v.kind()) {
    case Value::Kind::Null: out += "null"; break;
    case Value::Kind::Bool: out += v.as_bool() ? "true" : "false"; break;
    case Value::Kind::Int: out += std::to_string(v.as_int()); break;
    case Value::Kind::Uint: out += std::to_string(v.as_uint()); break;
    case Value::Kind::Double: {
      double d = v.as_double();
      if (std::isnan(d)) { out += "null"; break; }
      if (std::isinf(d)) { if (d > 0) out += "1e9999"; else out += "-1e9999"; break; }
      // The shortest text that reads back as the same double, always in a
      // form the parser reads as a double, so value and type both survive a
      // round trip, whatever locale the process has set.
      char num[40];
      std::string s(num, std::to_chars(num, num + sizeof(num), d).ptr);
      if (s.find_first_of(".eE") == std::string::npos) s += ".0";
      out += s; break;
    }
    case Value::Kind::String: {
      // The output is always valid JSON: bytes that are no UTF-8 are written
      // as U+FFFD, the replacement character.
      const std::string& s = v.as_string();
      out.push_back('"');
      for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (static_cast<unsigned char>(c) >= 0x80) {
          const size_t n = detail::utf8_sequence(s.data(), s.size(), i);
          if (n == 0) { out += "\xEF\xBF\xBD"; continue; }
          out.append(s, i, n);
          i += n - 1;
          continue;
        }
        switch (c) {
          case '"': out += "\\\""; break;
          case '\\': out += "\\\\"; break;
          case '\n': out += "\\n"; break;
          case '\r': out += "\\r"; break;
          case '\t': out += "\\t"; break;
          case '\b': out += "\\b"; break;
          case '\f': out += "\\f"; break;
          default: if (static_cast<unsigned char>(c) < 0x20) { out += "\\u00"; out.push_back("0123456789abcdef"[(c >> 4) & 0xF]); out.push_back("0123456789abcdef"[c & 0xF]); } else out.push_back(c);
        }
      }
      out.push_back('"'); break;
    }
    case Value::Kind::Array: {
      out.push_back('[');
      const auto& a = v.as_array();
      for (size_t i = 0; i < a.size(); ++i) {
        if (i) out.push_back(',');
        indent(depth + 1);
        write_value(a[i], out, mode, depth + 1);
      }
      if (!a.empty()) indent(depth);
      out.push_back(']'); break;
    }
    case Value::Kind::Object: {
      out.push_back('{');
      const auto& o = v.as_object();
      bool first = true;
      for (const auto& [k, val] : o) {
        if (!first) out.push_back(',');
        first = false;
        indent(depth + 1);
        write_value(Value(k), out, mode, depth + 1);
        out += ":";
        if (mode == WriteMode::Pretty) out.push_back(' ');
        write_value(val, out, mode, depth + 1);
      }
      if (!first) indent(depth);
      out.push_back('}'); break;
    }
  }
}

inline std::string dump(const Value& v, WriteMode mode = WriteMode::Compact) {
  std::string out;
  write_value(v, out, mode, 0);
  return out;
}

}  // namespace topology_fabric::json