#include "core/languages/builtin.h"

namespace core {
const LanguageDef& html_language() {
  static const LanguageDef d{Lang::Html,
                             "HTML",
                             {".html", ".htm", ".xhtml", ".xml", ".svg", ".vue", ".svelte"},
                             {},
                             nullptr,
                             nullptr};
  return d;
}

}  // namespace core
