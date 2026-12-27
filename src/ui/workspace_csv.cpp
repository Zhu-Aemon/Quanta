#include "ui/workspace_internal.h"

#include <algorithm>
#include <string>

#include "core/csv.h"
#include "core/languages/language.h"

namespace ui {

bool Workspace::csv_active() const {
  const Tab* t = active();
  return t && t->view && !t->is_virtual() && !t->doc->path().empty() &&
         core::lang_of(t->doc->path()) == core::Lang::Csv;
}

void Workspace::csv_align_active() {
  Tab* t = active();
  if (!t || t->is_virtual() || !t->view || core::lang_of(t->doc->path()) != core::Lang::Csv) {
    notify("当前不是 CSV/TSV 文件");
    return;
  }
  const std::string before = t->doc->text();
  const char delim = core::detect_csv_delimiter(before);
  const core::CsvEditResult result = core::csv_align(before, delim);
  if (!result.ok) {
    notify(result.error.empty() ? "CSV 对齐失败" : result.error);
    return;
  }
  if (!result.changed || result.text == before) {
    notify("CSV 已经对齐");
    return;
  }
  t->view->prepare_edit();
  t->doc->splice(0, before.size(), result.text);
  t->view->sync_to_document();
  lsp_dirty_ = true;
  full_repaint_ = true;
  notify("CSV 已对齐");
}

void Workspace::csv_shrink_active() {
  Tab* t = active();
  if (!t || t->is_virtual() || !t->view || core::lang_of(t->doc->path()) != core::Lang::Csv) {
    notify("当前不是 CSV/TSV 文件");
    return;
  }
  const std::string before = t->doc->text();
  const char delim = core::detect_csv_delimiter(before);
  const core::CsvEditResult result = core::csv_shrink(before, delim);
  if (!result.ok) {
    notify(result.error.empty() ? "CSV 缩回失败" : result.error);
    return;
  }
  if (!result.changed || result.text == before) {
    notify("CSV 已经缩回");
    return;
  }
  t->view->prepare_edit();
  t->doc->splice(0, before.size(), result.text);
  t->view->sync_to_document();
  lsp_dirty_ = true;
  full_repaint_ = true;
  notify("CSV 已缩回");
}

}  // namespace ui
