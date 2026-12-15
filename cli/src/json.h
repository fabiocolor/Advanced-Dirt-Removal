// Minimal JSON value, parser and writer for the command-line tool.
#pragma once
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace adrcli {

struct Json {
  enum Type { Null, Bool, Number, String, Array, Object } type = Null;
  bool b = false;
  double n = 0;
  std::string s;
  std::vector<Json> a;
  std::vector<std::pair<std::string, Json>> o;  // insertion order kept

  Json() = default;
  Json(std::nullptr_t) {}
  Json(bool v) : type(Bool), b(v) {}
  Json(int v) : type(Number), n(v) {}
  Json(long v) : type(Number), n(double(v)) {}
  Json(long long v) : type(Number), n(double(v)) {}
  Json(unsigned v) : type(Number), n(v) {}
  Json(unsigned long v) : type(Number), n(double(v)) {}
  Json(unsigned long long v) : type(Number), n(double(v)) {}
  Json(double v) : type(Number), n(v) {}
  Json(float v) : type(Number), n(double(v)) {}
  Json(const char* v) : type(String), s(v) {}
  Json(std::string v) : type(String), s(std::move(v)) {}
  static Json array() { Json j; j.type = Array; return j; }
  static Json object() { Json j; j.type = Object; return j; }

  Json& operator[](const std::string& key) {
    if (type == Null) type = Object;
    for (auto& kv : o)
      if (kv.first == key) return kv.second;
    o.emplace_back(key, Json());
    return o.back().second;
  }
  const Json* find(const std::string& key) const {
    for (auto& kv : o)
      if (kv.first == key) return &kv.second;
    return nullptr;
  }
  void push(Json v) {
    if (type == Null) type = Array;
    a.push_back(std::move(v));
  }
  bool is_number() const { return type == Number; }

  std::string dump(int indent = 2) const {
    std::string out;
    write(out, indent, 0);
    return out;
  }

 private:
  static void quote(std::string& out, const std::string& v) {
    out += '"';
    for (unsigned char c : v) {
      switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
          if (c < 0x20) {
            char buf[8];
            std::snprintf(buf, sizeof buf, "\\u%04x", c);
            out += buf;
          } else {
            out += char(c);
          }
      }
    }
    out += '"';
  }
  void write(std::string& out, int indent, int depth) const {
    auto newline = [&](int d) {
      if (indent <= 0) return;
      out += '\n';
      out.append(size_t(indent * d), ' ');
    };
    switch (type) {
      case Null: out += "null"; break;
      case Bool: out += b ? "true" : "false"; break;
      case Number: {
        if (!std::isfinite(n)) { out += "null"; break; }
        char buf[40];
        if (n == std::floor(n) && std::fabs(n) < 9.007199254740992e15) std::snprintf(buf, sizeof buf, "%.0f", n);
        else std::snprintf(buf, sizeof buf, "%.17g", n);
        // Shortest representation that reads back to the same double.
        for (int p = 6; p <= 17 && !(n == std::floor(n) && std::fabs(n) < 9.007199254740992e15); ++p) {
          char t[40];
          std::snprintf(t, sizeof t, "%.*g", p, n);
          if (std::strtod(t, nullptr) == n) { std::snprintf(buf, sizeof buf, "%s", t); break; }
        }
        out += buf;
        break;
      }
      case String: quote(out, s); break;
      case Array: {
        out += '[';
        // Short arrays of numbers stay on one line.
        bool flat = a.size() <= 8;
        for (auto& v : a) flat = flat && (v.type == Number || v.type == Bool || v.type == Null);
        for (size_t k = 0; k < a.size(); ++k) {
          if (k) out += flat ? ", " : ",";
          if (!flat) newline(depth + 1);
          a[k].write(out, indent, depth + 1);
        }
        if (!flat && !a.empty()) newline(depth);
        out += ']';
        break;
      }
      case Object: {
        out += '{';
        for (size_t k = 0; k < o.size(); ++k) {
          if (k) out += ',';
          newline(depth + 1);
          quote(out, o[k].first);
          out += indent > 0 ? ": " : ":";
          o[k].second.write(out, indent, depth + 1);
        }
        if (!o.empty()) newline(depth);
        out += '}';
        break;
      }
    }
  }
};

class JsonParser {
 public:
  explicit JsonParser(const std::string& text) : t_(text) {}
  Json parse() {
    Json v = value();
    ws();
    if (p_ != t_.size()) error("unexpected text after the JSON value");
    return v;
  }

 private:
  const std::string& t_;
  size_t p_ = 0;
  [[noreturn]] void error(const std::string& what) {
    size_t line = 1, col = 1;
    for (size_t k = 0; k < p_ && k < t_.size(); ++k) {
      if (t_[k] == '\n') { ++line; col = 1; } else ++col;
    }
    throw std::runtime_error("JSON line " + std::to_string(line) + ", column " + std::to_string(col) + ": " + what);
  }
  void ws() {
    while (p_ < t_.size() && (t_[p_] == ' ' || t_[p_] == '\n' || t_[p_] == '\r' || t_[p_] == '\t')) ++p_;
  }
  bool take(char c) {
    ws();
    if (p_ < t_.size() && t_[p_] == c) { ++p_; return true; }
    return false;
  }
  Json value() {
    ws();
    if (p_ >= t_.size()) error("unexpected end");
    const char c = t_[p_];
    if (c == '{') {
      ++p_;
      Json o = Json::object();
      if (take('}')) return o;
      do {
        ws();
        if (p_ >= t_.size() || t_[p_] != '"') error("expected a key string");
        std::string k = string();
        if (!take(':')) error("expected ':'");
        o.o.emplace_back(k, value());
      } while (take(','));
      if (!take('}')) error("expected ',' or '}'");
      return o;
    }
    if (c == '[') {
      ++p_;
      Json a = Json::array();
      if (take(']')) return a;
      do a.a.push_back(value()); while (take(','));
      if (!take(']')) error("expected ',' or ']'");
      return a;
    }
    if (c == '"') return Json(string());
    if (t_.compare(p_, 4, "true") == 0) { p_ += 4; return Json(true); }
    if (t_.compare(p_, 5, "false") == 0) { p_ += 5; return Json(false); }
    if (t_.compare(p_, 4, "null") == 0) { p_ += 4; return Json(); }
    const char* start = t_.c_str() + p_;
    char* end = nullptr;
    const double v = std::strtod(start, &end);
    if (end == start) error("unexpected character");
    p_ += size_t(end - start);
    return Json(v);
  }
  std::string string() {
    ++p_;
    std::string s;
    while (p_ < t_.size() && t_[p_] != '"') {
      char c = t_[p_++];
      if (c == '\\') {
        if (p_ >= t_.size()) error("bad escape");
        c = t_[p_++];
        switch (c) {
          case 'n': s += '\n'; break;
          case 't': s += '\t'; break;
          case 'r': s += '\r'; break;
          case 'b': s += '\b'; break;
          case 'f': s += '\f'; break;
          case 'u': {
            if (p_ + 4 > t_.size()) error("bad \\u escape");
            const unsigned code = unsigned(std::strtoul(t_.substr(p_, 4).c_str(), nullptr, 16));
            p_ += 4;
            if (code < 0x80) s += char(code);
            else if (code < 0x800) { s += char(0xc0 | (code >> 6)); s += char(0x80 | (code & 0x3f)); }
            else { s += char(0xe0 | (code >> 12)); s += char(0x80 | ((code >> 6) & 0x3f)); s += char(0x80 | (code & 0x3f)); }
            break;
          }
          default: s += c;
        }
      } else {
        s += c;
      }
    }
    if (p_ >= t_.size()) error("unterminated string");
    ++p_;
    return s;
  }
};

}  // namespace adrcli
