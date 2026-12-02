#include "ui/snippets.h"

#include <cctype>

namespace ui {
namespace {

const std::vector<Snippet>& cpp_snippets() {
  static const std::vector<Snippet> list = {
      {"for", "for (int ${1:i} = 0; ${1:i} < ${2:n}; ++${1:i}) {\n\t$0\n}"},
      {"if", "if (${1:cond}) {\n\t$0\n}"},
      {"while", "while (${1:cond}) {\n\t$0\n}"},
      {"main", "int main(int argc, char** argv) {\n\t$0\n\treturn 0;\n}"},
      {"func", "${1:void} ${2:name}(${3}) {\n\t$0\n}"},
      {"cls", "class ${1:Name} {\n public:\n  ${1:Name}() = default;\n\n  $0\n};"},
      {"vec", "for (const auto& ${1:item} : ${2:items}) {\n\t$0\n}"},
  };
  return list;
}

const std::vector<Snippet>& python_snippets() {
  static const std::vector<Snippet> list = {
      {"for", "for ${1:item} in ${2:items}:\n\t$0"},
      {"if", "if ${1:cond}:\n\t$0"},
      {"fori", "for ${1:i} in range(${2:n}):\n\t$0"},
      {"def", "def ${1:name}(${2:args}):\n\t$0"},
      {"cls", "class ${1:Name}:\n\tdef __init__(self${2}) -> None:\n\t\t$0"},
      {"try", "try:\n\t$0\nexcept ${1:Exception} as exc:\n\traise"},
      {"with", "with ${1:expr} as ${2:value}:\n\t$0"},
      {"main", "def main() -> None:\n\t$0\n\n\nif __name__ == \"__main__\":\n\tmain()"},
      {"print", "print(${1})"},
  };
  return list;
}

const std::vector<Snippet>& js_snippets() {
  static const std::vector<Snippet> list = {
      {"for", "for (let ${1:i} = 0; ${1:i} < ${2:n}; ++${1:i}) {\n\t$0\n}"},
      {"if", "if (${1:cond}) {\n\t$0\n}"},
      {"fn", "function ${1:name}(${2}) {\n\t$0\n}"},
      {"log", "console.log(${1});"},
      {"arrow", "const ${1:name} = (${2}) => {\n\t$0\n};"},
  };
  return list;
}

const std::vector<Snippet>& html_snippets() {
  static const std::vector<Snippet> list = {
      {"html5", "<!DOCTYPE html>\n<html lang=\"zh-CN\">\n<head>\n\t<meta charset=\"utf-8\">\n\t<title>${1:title}</title>\n</head>\n<body>\n\t$0\n</body>\n</html>"},
      {"div", "<div class=\"${1}\">\n\t$0\n</div>"},
      {"link", "<link rel=\"stylesheet\" href=\"${1:style.css}\">"},
      {"script", "<script src=\"${1:main.js}\"></script>"},
  };
  return list;
}

const std::vector<Snippet>& css_snippets() {
  static const std::vector<Snippet> list = {
      {"flex", "display: flex;\n\talign-items: ${1:center};\n\tjustify-content: ${2:center};"},
      {"grid", "display: grid;\n\tgrid-template-columns: ${1:repeat(2, 1fr)};\n\tgap: ${2:8px};"},
      {"abs", "position: absolute;\n\ttop: ${1:0};\n\tleft: ${2:0};"},
  };
  return list;
}

const std::vector<Snippet>& empty_snippets() {
  static const std::vector<Snippet> list;
  return list;
}

}  // namespace

const std::vector<Snippet>& snippets_for(const std::string& ext) {
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".h" || ext == ".hpp" || ext == ".c") {
    return cpp_snippets();
  }
  if (ext == ".py") return python_snippets();
  if (ext == ".js" || ext == ".jsx" || ext == ".ts" || ext == ".tsx" || ext == ".mjs") {
    return js_snippets();
  }
  if (ext == ".html" || ext == ".htm" || ext == ".vue" || ext == ".svelte") return html_snippets();
  if (ext == ".css" || ext == ".scss" || ext == ".less") return css_snippets();
  return empty_snippets();
}

std::string expand_snippet(const std::string& body, int indent, size_t* caret_offset) {
  std::string out;
  size_t caret = std::string::npos;
  const std::string pad(static_cast<size_t>(indent < 1 ? 1 : indent), ' ');
  for (size_t i = 0; i < body.size();) {
    const char c = body[i];
    if (c == '\t') {
      out += pad;
      i += 1;
    } else if (c == '\n') {
      out.push_back('\n');
      i += 1;
    } else if (c == '$' && i + 1 < body.size() && body[i + 1] == '{') {
      // ${1} 或 ${1:默认值}
      int depth = 1;
      size_t k = i + 2;
      while (k < body.size() && depth > 0) {
        if (body[k] == '{') ++depth;
        if (body[k] == '}') --depth;
        if (depth == 0) break;
        ++k;
      }
      const std::string inner = body.substr(i + 2, k - i - 2);
      const size_t colon = inner.find(':');
      const int number = std::stoi(inner.substr(0, colon));
      if (number == 0 && caret == std::string::npos) caret = out.size();
      if (colon != std::string::npos) out += inner.substr(colon + 1);
      i = k < body.size() ? k + 1 : k;
    } else if (c == '$' && i + 1 < body.size() &&
               std::isdigit(static_cast<unsigned char>(body[i + 1]))) {
      size_t j = i + 1;
      while (j < body.size() && std::isdigit(static_cast<unsigned char>(body[j]))) ++j;
      if (body[i + 1] == '0' && caret == std::string::npos) caret = out.size();
      i = j;
    } else {
      out.push_back(c);
      i += 1;
    }
  }
  if (caret_offset) *caret_offset = caret == std::string::npos ? out.size() : caret;
  return out;
}

}  // namespace ui
