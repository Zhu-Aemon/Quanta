#include "core/languages/builtin.h"

namespace core {
namespace {
const std::unordered_set<std::string_view> kKeywords{
    "async", "await", "break", "case", "catch", "class", "const", "continue", "debugger", "default",
    "delete", "do", "else", "export", "extends", "false", "finally", "for", "from", "function",
    "get", "if", "import", "in", "instanceof", "let", "new", "null", "of", "return", "set",
    "static", "super", "switch", "this", "throw", "true", "try", "typeof", "undefined", "var",
    "void", "while", "with", "yield",
};
const std::unordered_set<std::string_view> kTypes{
    "Array", "Boolean", "Date", "Error", "JSON", "Map", "Math", "Number", "Object", "Promise",
    "RegExp", "Set", "String", "Symbol", "WeakMap", "WeakSet", "any", "bigint", "boolean", "never",
    "number", "object", "string", "symbol", "unknown", "void",
};
}  // namespace

const LanguageDef& javascript_language() {
  static const LanguageDef d{Lang::Js,
                             "JavaScript",
                             {".js", ".jsx", ".mjs", ".cjs", ".ts", ".tsx", ".mts", ".cts"},
                             {},
                             &kKeywords,
                             &kTypes};
  return d;
}

}  // namespace core
