#include "core/languages/builtin.h"

namespace core {
const LanguageDef& markdown_language() {
  static const LanguageDef d{Lang::Markdown, "Markdown", {".md", ".markdown", ".mdx"}, {}, nullptr, nullptr};
  return d;
}

}  // namespace core
