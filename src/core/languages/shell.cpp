#include "core/languages/builtin.h"

namespace core {
namespace {
const std::unordered_set<std::string_view> kKeywords{
    "case", "do", "done", "elif", "else", "esac", "exec", "exit", "export", "fi", "for",
    "function", "if", "in", "local", "readonly", "return", "select", "shift", "then", "time",
    "trap", "until", "while",
};
}  // namespace

const LanguageDef& shell_language() {
  static const LanguageDef d{Lang::Shell, "Shell", {".sh", ".bash", ".zsh", ".fish"}, {}, &kKeywords, nullptr};
  return d;
}

}  // namespace core
