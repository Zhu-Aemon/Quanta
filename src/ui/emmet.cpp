#include "ui/emmet.h"

#include <cctype>
#include <vector>

namespace ui {
namespace {

struct Node {
  std::string tag;
  std::string id;
  std::vector<std::string> classes;
  std::vector<std::pair<std::string, std::string>> attrs;
  std::string text;
  int repeat = 1;
  std::vector<Node> children;
};

bool is_void_tag(const std::string& tag) {
  return tag == "area" || tag == "base" || tag == "br" || tag == "col" || tag == "embed" ||
         tag == "hr" || tag == "img" || tag == "input" || tag == "link" || tag == "meta" ||
         tag == "source" || tag == "track" || tag == "wbr";
}

class Parser {
 public:
  explicit Parser(const std::string& text) : text_(text) {}

  bool parse(std::vector<Node>* out) {
    while (pos_ < text_.size()) {
      Node node;
      if (!parse_node(&node)) return false;
      out->push_back(std::move(node));
      if (pos_ < text_.size() && text_[pos_] != '+') break;
      if (pos_ < text_.size() && text_[pos_] == '+') ++pos_;
    }
    return pos_ == text_.size() && !out->empty();
  }

 private:
  bool parse_node(Node* node) {
    const size_t start = pos_;
    // 标签名
    while (pos_ < text_.size() && (std::isalnum(static_cast<unsigned char>(text_[pos_])) != 0)) ++pos_;
    if (pos_ > start) {
      node->tag = text_.substr(start, pos_ - start);
    }
    bool has_modifier = false;
    for (;;) {
      if (pos_ >= text_.size()) break;
      const char c = text_[pos_];
      if (c == '#') {
        ++pos_;
        const size_t b = pos_;
        while (pos_ < text_.size() && (std::isalnum(static_cast<unsigned char>(text_[pos_])) != 0 ||
                                      text_[pos_] == '-' || text_[pos_] == '_')) {
          ++pos_;
        }
        node->id = text_.substr(b, pos_ - b);
        has_modifier = true;
      } else if (c == '.') {
        ++pos_;
        const size_t b = pos_;
        while (pos_ < text_.size() && (std::isalnum(static_cast<unsigned char>(text_[pos_])) != 0 ||
                                      text_[pos_] == '-' || text_[pos_] == '_')) {
          ++pos_;
        }
        node->classes.push_back(text_.substr(b, pos_ - b));
        has_modifier = true;
      } else if (c == '[') {
        ++pos_;
        const size_t b = pos_;
        while (pos_ < text_.size() && text_[pos_] != ']') ++pos_;
        const std::string body = text_.substr(b, pos_ - b);
        if (pos_ < text_.size()) ++pos_;
        const size_t eq = body.find('=');
        if (eq == std::string::npos) {
          node->attrs.emplace_back(body, "");
        } else {
          std::string value = body.substr(eq + 1);
          if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
            value = value.substr(1, value.size() - 2);
          }
          node->attrs.emplace_back(body.substr(0, eq), value);
        }
        has_modifier = true;
      } else if (c == '{') {
        ++pos_;
        const size_t b = pos_;
        while (pos_ < text_.size() && text_[pos_] != '}') ++pos_;
        node->text = text_.substr(b, pos_ - b);
        if (pos_ < text_.size()) ++pos_;
        has_modifier = true;
      } else {
        break;
      }
    }
    if (node->tag.empty()) {
      node->tag = has_modifier ? (node->text.empty() ? "div" : "span") : "";
      if (node->tag.empty()) return false;
      if (!node->id.empty() || !node->classes.empty()) node->tag = "div";
    }
    if (pos_ < text_.size() && text_[pos_] == '*') {
      ++pos_;
      int n = 0;
      while (pos_ < text_.size() && std::isdigit(static_cast<unsigned char>(text_[pos_])) != 0) {
        n = n * 10 + (text_[pos_] - '0');
        ++pos_;
      }
      node->repeat = n > 0 ? n : 1;
    }
    if (pos_ < text_.size() && text_[pos_] == '>') {
      ++pos_;
      Node child;
      if (!parse_node(&child)) return false;
      node->children.push_back(std::move(child));
      while (pos_ < text_.size() && text_[pos_] == '+') {
        ++pos_;
        Node next;
        if (!parse_node(&next)) return false;
        node->children.push_back(std::move(next));
      }
    }
    return true;
  }

  const std::string& text_;
  size_t pos_ = 0;
};

void write_node(const Node& node, int depth, int indent, std::string* out) {
  const std::string pad(static_cast<size_t>(depth * indent), ' ');
  std::string open = "<" + node.tag;
  if (!node.id.empty()) open += " id=\"" + node.id + "\"";
  if (!node.classes.empty()) {
    open += " class=\"";
    for (size_t i = 0; i < node.classes.size(); ++i) {
      if (i > 0) open += " ";
      open += node.classes[i];
    }
    open += "\"";
  }
  for (const auto& attr : node.attrs) {
    if (attr.second.empty()) {
      open += " " + attr.first;
    } else {
      open += " " + attr.first + "=\"" + attr.second + "\"";
    }
  }
  if (is_void_tag(node.tag)) {
    *out += pad + open + ">\n";
    return;
  }
  if (node.children.empty() && node.text.empty()) {
    *out += pad + open + "></" + node.tag + ">\n";
    return;
  }
  if (node.children.empty()) {
    *out += pad + open + ">" + node.text + "</" + node.tag + ">\n";
    return;
  }
  *out += pad + open + ">\n";
  for (const Node& child : node.children) {
    for (int i = 0; i < child.repeat; ++i) write_node(child, depth + 1, indent, out);
  }
  *out += pad + "</" + node.tag + ">\n";
}

bool expand_html(const std::string& abbr, int indent, std::string* out) {
  if (abbr.empty()) return false;
  if (abbr.find('<') != std::string::npos || abbr.find(' ') != std::string::npos) return false;
  Parser parser(abbr);
  std::vector<Node> nodes;
  if (!parser.parse(&nodes)) return false;
  std::string body;
  for (const Node& node : nodes) {
    for (int i = 0; i < node.repeat; ++i) write_node(node, 0, indent, &body);
  }
  if (body.empty()) return false;
  *out = body.substr(0, body.size() - 1);
  return true;
}

struct CssShort {
  const char* abbr;
  const char* prop;
};

const CssShort kCssExact[] = {
    {"df", "display: flex"},      {"db", "display: block"},     {"dn", "display: none"},
    {"dg", "display: grid"},      {"dib", "display: inline-block"},
    {"jc", "justify-content"},    {"ai", "align-items"},        {"fd", "flex-direction"},
    {"fw", "flex-wrap"},          {"gap", "gap"},               {"pos", "position"},
    {"abs", "position: absolute"}, {"rel", "position: relative"}, {"fix", "position: fixed"},
};

const CssShort kCssPrefix[] = {
    {"m", "margin"},        {"mt", "margin-top"},    {"mb", "margin-bottom"},
    {"ml", "margin-left"},  {"mr", "margin-right"},  {"mx", "margin-inline"},
    {"my", "margin-block"}, {"p", "padding"},        {"pt", "padding-top"},
    {"pb", "padding-bottom"}, {"pl", "padding-left"}, {"pr", "padding-right"},
    {"px", "padding-inline"}, {"py", "padding-block"}, {"w", "width"},
    {"h", "height"},        {"maw", "max-width"},    {"mah", "max-height"},
    {"miw", "min-width"},   {"mih", "min-height"},   {"fs", "font-size"},
    {"lh", "line-height"},  {"op", "opacity"},       {"z", "z-index"},
    {"br", "border-radius"}, {"b", "border"},        {"c", "color"},
    {"bg", "background"},   {"bgc", "background-color"}, {"ta", "text-align"},
};

std::string join_values(const std::string& raw) {
  // 10-20 => 10px 20px
  std::string out;
  std::string token;
  auto flush = [&]() {
    if (token.empty()) return;
    if (!out.empty()) out += " ";
    int digits = 0;
    for (const char c : token) {
      if (std::isdigit(static_cast<unsigned char>(c)) != 0) ++digits;
    }
    const bool all_digit = digits == static_cast<int>(token.size());
    out += token;
    if (all_digit) out += "px";
    token.clear();
  };
  for (const char c : raw) {
    if (c == '-') {
      flush();
      continue;
    }
    token.push_back(c);
  }
  flush();
  return out;
}

bool expand_css(const std::string& abbr, int indent, std::string* out) {
  if (abbr.size() < 2) return false;
  if (abbr.find(':') != std::string::npos || abbr.find(' ') != std::string::npos) return false;
  for (const CssShort& item : kCssExact) {
    if (abbr == item.abbr) {
      *out = std::string(item.prop);
      return true;
    }
  }
  for (const CssShort& item : kCssPrefix) {
    const std::string prefix = item.abbr;
    if (abbr.compare(0, prefix.size(), prefix) != 0) continue;
    const std::string value = abbr.substr(prefix.size());
    if (value.empty()) continue;
    if (std::isdigit(static_cast<unsigned char>(value[0])) == 0 && value[0] != '-' &&
        value[0] != '#' && value[0] != '$') {
      continue;
    }
    std::string resolved;
    if (value[0] == '#') {
      resolved = value;
    } else {
      resolved = join_values(value);
    }
    *out = std::string(item.prop) + ": " + resolved;
    return true;
  }
  (void)indent;
  return false;
}

}  // namespace

bool expand_emmet(const std::string& abbr, const std::string& ext, int indent, std::string* out) {
  if (abbr.empty() || out == nullptr) return false;
  if (ext == ".html" || ext == ".htm" || ext == ".vue" || ext == ".svelte") {
    return expand_html(abbr, indent < 1 ? 2 : indent, out);
  }
  if (ext == ".css" || ext == ".scss" || ext == ".less") {
    return expand_css(abbr, indent, out);
  }
  return false;
}

}  // namespace ui
