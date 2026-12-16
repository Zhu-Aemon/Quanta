#include "core/json.h"

#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <stdexcept>

namespace core {
namespace {

struct Parser {
  static constexpr int kMaxDepth = 128;

  std::string_view s;
  size_t i = 0;
  std::string err;
  int depth = 0;

  bool fail(const std::string& why) {
    if (err.empty()) err = why + "（位置 " + std::to_string(i) + "）";
    return false;
  }
  void skip_ws() {
    for (;;) {
      while (i < s.size() && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) ++i;
      // VS Code 的 launch/settings 使用 JSONC；字符串内容不经过这里。
      if (i + 1 < s.size() && s[i] == '/' && s[i + 1] == '/') {
        i += 2;
        while (i < s.size() && s[i] != '\n' && s[i] != '\r') ++i;
        continue;
      }
      if (i + 1 < s.size() && s[i] == '/' && s[i + 1] == '*') {
        const size_t end = s.find("*/", i + 2);
        i = end == std::string_view::npos ? s.size() : end + 2;
        continue;
      }
      break;
    }
  }
  bool parse_value(Json& out) {
    skip_ws();
    if (i >= s.size()) return fail("提前结束");
    const char c = s[i];
    if (c == '{' || c == '[') {
      // 深嵌套直接返回错误：JSON 来自磁盘上的配置与语言服务器，不能让它打穿调用栈。
      if (depth >= kMaxDepth) return fail("嵌套过深");
      ++depth;
      const bool ok = c == '{' ? parse_object(out) : parse_array(out);
      --depth;
      return ok;
    }
    if (c == '"') {
      std::string v;
      if (!parse_string(v)) return false;
      out = Json(std::move(v));
      return true;
    }
    if (c == 't' || c == 'f') return parse_bool(out);
    if (c == 'n') return parse_null(out);
    return parse_number(out);
  }
  bool parse_object(Json& out) {
    ++i;  // {
    Json obj = Json::object();
    skip_ws();
    if (i < s.size() && s[i] == '}') {
      ++i;
      out = std::move(obj);
      return true;
    }
    for (;;) {
      skip_ws();
      std::string key;
      if (i >= s.size() || s[i] != '"') return fail("对象键必须是字符串");
      if (!parse_string(key)) return false;
      skip_ws();
      if (i >= s.size() || s[i] != ':') return fail("缺少冒号");
      ++i;
      Json v;
      if (!parse_value(v)) return false;
      obj.set(std::move(key), std::move(v));
      skip_ws();
      if (i < s.size() && s[i] == ',') {
        ++i;
        skip_ws();
        if (i < s.size() && s[i] == '}') {
          ++i;
          out = std::move(obj);
          return true;
        }
        continue;
      }
      if (i < s.size() && s[i] == '}') {
        ++i;
        out = std::move(obj);
        return true;
      }
      return fail("对象未闭合");
    }
  }
  bool parse_array(Json& out) {
    ++i;  // [
    Json arr = Json::array();
    skip_ws();
    if (i < s.size() && s[i] == ']') {
      ++i;
      out = std::move(arr);
      return true;
    }
    for (;;) {
      Json v;
      if (!parse_value(v)) return false;
      arr.push(std::move(v));
      skip_ws();
      if (i < s.size() && s[i] == ',') {
        ++i;
        skip_ws();
        if (i < s.size() && s[i] == ']') {
          ++i;
          out = std::move(arr);
          return true;
        }
        continue;
      }
      if (i < s.size() && s[i] == ']') {
        ++i;
        out = std::move(arr);
        return true;
      }
      return fail("数组未闭合");
    }
  }
  bool parse_string(std::string& out) {
    ++i;  // "
    out.clear();
    while (i < s.size()) {
      const char c = s[i++];
      if (c == '"') return true;
      if (c != '\\') {
        out.push_back(c);
        continue;
      }
      if (i >= s.size()) return fail("转义不完整");
      const char e = s[i++];
      switch (e) {
        case '"': out.push_back('"'); break;
        case '\\': out.push_back('\\'); break;
        case '/': out.push_back('/'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'u': {
          if (i + 4 > s.size()) return fail("\\u 不完整");
          unsigned cp = 0;
          for (int k = 0; k < 4; ++k) {
            const char h = s[i++];
            cp <<= 4;
            if (h >= '0' && h <= '9')
              cp |= static_cast<unsigned>(h - '0');
            else if (h >= 'a' && h <= 'f')
              cp |= static_cast<unsigned>(h - 'a' + 10);
            else if (h >= 'A' && h <= 'F')
              cp |= static_cast<unsigned>(h - 'A' + 10);
            else
              return fail("\\u 非法十六进制");
          }
          // 代理对：只有合法的「高代理 + 低代理」才合成；落单代理项按 U+FFFD 处理，
          // 绝不能把 0xD800 这类码点写成非法 UTF-8。
          if (cp >= 0xD800 && cp <= 0xDBFF) {
            unsigned lo = 0;
            bool has_lo = false;
            if (i + 6 <= s.size() && s[i] == '\\' && s[i + 1] == 'u') {
              unsigned candidate = 0;
              bool valid = true;
              for (int k = 0; k < 4; ++k) {
                const char h = s[i + 2 + static_cast<size_t>(k)];
                candidate <<= 4;
                if (h >= '0' && h <= '9')
                  candidate |= static_cast<unsigned>(h - '0');
                else if (h >= 'a' && h <= 'f')
                  candidate |= static_cast<unsigned>(h - 'a' + 10);
                else if (h >= 'A' && h <= 'F')
                  candidate |= static_cast<unsigned>(h - 'A' + 10);
                else {
                  valid = false;
                  break;
                }
              }
              if (valid && candidate >= 0xDC00 && candidate <= 0xDFFF) {
                lo = candidate;
                has_lo = true;
              }
            }
            if (has_lo) {
              cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
              i += 6;
            } else {
              cp = 0xFFFD;
            }
          } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            cp = 0xFFFD;  // 孤立的低代理项
          }
          append_utf8(out, cp);
          break;
        }
        default:
          return fail("未知转义");
      }
    }
    return fail("字符串未闭合");
  }
  static void append_utf8(std::string& out, unsigned cp) {
    if (cp < 0x80) {
      out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
  }
  bool parse_bool(Json& out) {
    if (s.compare(i, 4, "true") == 0) {
      i += 4;
      out = Json(true);
      return true;
    }
    if (s.compare(i, 5, "false") == 0) {
      i += 5;
      out = Json(false);
      return true;
    }
    return fail("非法字面量");
  }
  bool parse_null(Json& out) {
    if (s.compare(i, 4, "null") != 0) return fail("非法字面量");
    i += 4;
    out = Json();
    return true;
  }
  bool parse_number(Json& out) {
    const size_t start = i;
    if (i < s.size() && s[i] == '-') ++i;
    while (i < s.size() && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == 'e' || s[i] == 'E' ||
                            s[i] == '-' || s[i] == '+'))
      ++i;
    if (i == start) return fail("非法数字");
    const std::string text(s.substr(start, i - start));
    char* end = nullptr;
    errno = 0;
    const double v = std::strtod(text.c_str(), &end);
    // 1e999 之类的溢出会被 strtod 变成 inf；写成 inf 不是合法 JSON，必须直接拒绝。
    if (end == nullptr || *end != '\0' || errno == ERANGE || !std::isfinite(v))
      return fail("数字越界");
    out = Json(v);
    return true;
  }
};

void dump_string(const std::string& s, std::string& out) {
  out.push_back('"');
  for (const char ch : s) {
    const unsigned char c = static_cast<unsigned char>(ch);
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
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(ch);  // UTF-8 原样输出
        }
    }
  }
  out.push_back('"');
}

void dump_value(const Json& v, std::string& out, int depth = 0) {
  // 程序里构造出来的嵌套同样可能有环/极深；超过上限输出 null，保证 dump 永远不会爆栈。
  if (depth > 128) {
    out += "null";
    return;
  }
  if (v.is_null()) {
    out += "null";
  } else if (v.is_bool()) {
    out += v.boolean() ? "true" : "false";
  } else if (v.is_number()) {
    const double n = v.number();
    if (!std::isfinite(n)) {
      out += "null";  // inf/nan 不是合法 JSON
      return;
    }
    // 最短往返格式：0.1 不会再被写成 0.10000000000000001。
    char buf[64];
    const auto res = std::to_chars(buf, buf + sizeof(buf), n);
    if (res.ec == std::errc())
      out.append(buf, res.ptr);
    else
      out += "null";
  } else if (v.is_string()) {
    dump_string(v.str(), out);
  } else if (v.is_array()) {
    out.push_back('[');
    for (size_t i = 0; i < v.size(); ++i) {
      if (i) out.push_back(',');
      dump_value(v[i], out, depth + 1);
    }
    out.push_back(']');
  } else {
    const Json::Object* o = v.object_items();
    out.push_back('{');
    bool first = true;
    for (const auto& kv : *o) {
      if (!first) out.push_back(',');
      first = false;
      dump_string(kv.first, out);
      out.push_back(':');
      dump_value(kv.second, out, depth + 1);
    }
    out.push_back('}');
  }
}

void dump_value_pretty(const Json& v, std::string& out, int depth, int indent) {
  if (depth > 128) {
    out += "null";
    return;
  }
  const auto newline = [&](int d) {
    out.push_back('\n');
    out.append(static_cast<size_t>(std::max(0, d) * std::max(0, indent)), ' ');
  };
  if (v.is_array()) {
    if (v.size() == 0) {
      out += "[]";
      return;
    }
    out.push_back('[');
    for (size_t i = 0; i < v.size(); ++i) {
      if (i) out.push_back(',');
      newline(depth + 1);
      dump_value_pretty(v[i], out, depth + 1, indent);
    }
    newline(depth);
    out.push_back(']');
    return;
  }
  if (v.is_object()) {
    const Json::Object* o = v.object_items();
    if (!o || o->empty()) {
      out += "{}";
      return;
    }
    out.push_back('{');
    bool first = true;
    for (const auto& kv : *o) {
      if (!first) out.push_back(',');
      first = false;
      newline(depth + 1);
      dump_string(kv.first, out);
      out += ": ";
      dump_value_pretty(kv.second, out, depth + 1, indent);
    }
    newline(depth);
    out.push_back('}');
    return;
  }
  dump_value(v, out, depth);
}

}  // namespace

Json Json::parse(std::string_view text, std::string* error) {
  Parser p{text, 0, {}, 0};
  Json out;
  const bool ok = p.parse_value(out);
  if (!ok) {
    if (error) *error = p.err;
    return Json();
  }
  p.skip_ws();
  if (p.i != text.size()) {
    if (error) *error = "结尾有多余字符（位置 " + std::to_string(p.i) + "）";
    return Json();
  }
  if (error) error->clear();
  return out;
}

std::string Json::dump() const {
  std::string out;
  dump_value(*this, out);
  return out;
}

std::string Json::dump_pretty(int indent) const {
  std::string out;
  dump_value_pretty(*this, out, 0, indent);
  return out;
}

std::string format_json_text(std::string_view text, std::string* error) {
  if (error) error->clear();
  const auto first = text.find_first_not_of(" \t\r\n");
  if (first == std::string_view::npos) return std::string(text);
  // 注释在 JSON 解析后不会被保留；自动格式化不能悄悄吞掉用户写的注释。
  bool in_string = false;
  bool escaped = false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
      continue;
    }
    if (c == '/' && i + 1 < text.size() && (text[i + 1] == '/' || text[i + 1] == '*')) {
      if (error) *error = "含注释的 JSONC 暂不自动格式化，避免丢失注释";
      return {};
    }
  }
  std::string parse_error;
  const Json root = Json::parse(text, &parse_error);
  if (!parse_error.empty()) {
    if (error) *error = parse_error;
    return {};
  }
  return root.dump_pretty(2) + "\n";
}

bool Json::boolean() const {
  if (!std::holds_alternative<bool>(value_)) throw std::runtime_error("JSON 不是布尔值");
  return std::get<bool>(value_);
}

double Json::number() const {
  if (!std::holds_alternative<double>(value_)) throw std::runtime_error("JSON 不是数字");
  return std::get<double>(value_);
}

const std::string& Json::str() const {
  if (!std::holds_alternative<std::string>(value_)) throw std::runtime_error("JSON 不是字符串");
  return std::get<std::string>(value_);
}

size_t Json::size() const {
  if (const auto* a = std::get_if<Array>(&value_)) return a->size();
  if (const auto* o = std::get_if<Object>(&value_)) return o->size();
  return 0;
}

const Json& Json::operator[](size_t i) const {
  const auto* a = std::get_if<Array>(&value_);
  if (!a) throw std::runtime_error("JSON 不是数组");
  if (i >= a->size()) throw std::out_of_range("JSON 数组越界");
  return (*a)[i];
}

const Json* Json::find(std::string_view key) const {
  const auto* o = std::get_if<Object>(&value_);
  if (!o) return nullptr;
  for (const auto& kv : *o)
    if (kv.first == key) return &kv.second;
  return nullptr;
}

const Json& Json::at(std::string_view key) const {
  const Json* v = find(key);
  if (!v) throw std::out_of_range("JSON 缺少键: " + std::string(key));
  return *v;
}

void Json::push(Json v) {
  auto* a = std::get_if<Array>(&value_);
  if (!a) throw std::runtime_error("JSON 不是数组");
  a->push_back(std::move(v));
}

void Json::set(std::string key, Json v) {
  auto* o = std::get_if<Object>(&value_);
  if (!o) throw std::runtime_error("JSON 不是对象");
  for (auto& kv : *o) {
    if (kv.first == key) {
      kv.second = std::move(v);
      return;
    }
  }
  o->emplace_back(std::move(key), std::move(v));
}

}  // namespace core
