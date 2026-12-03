#include "core/languages/builtin.h"

namespace core {
namespace {
const std::unordered_set<std::string_view> kKeywords{
    "and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del", "elif",
    "else", "except", "False", "finally", "for", "from", "global", "if", "import", "in", "is",
    "lambda", "None", "nonlocal", "not", "or", "pass", "raise", "return", "True", "try", "while",
    "with", "yield", "match", "case", "self", "cls",
};
}  // namespace

const LanguageDef& python_language() {
  static const LanguageDef d{Lang::Python, "Python", {".py", ".pyi"}, {}, &kKeywords, nullptr};
  return d;
}

}  // namespace core
