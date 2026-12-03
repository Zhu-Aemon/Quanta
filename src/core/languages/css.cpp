#include "core/languages/builtin.h"

namespace core {
const LanguageDef& css_language() {
  static const LanguageDef d{Lang::Css, "CSS", {".css", ".scss", ".sass", ".less"}, {}, nullptr, nullptr};
  return d;
}

}  // namespace core
