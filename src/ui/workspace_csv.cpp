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
  // 对齐后列宽会被拉长，必须逐行横向展开；开着自动换行会把同一行折成多段，列就错位了。
  t->view->set_word_wrap(false);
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


void Workspace::csv_toggle_active() {
  Tab* t = active();
  if (!t || t->is_virtual() || !t->view || core::lang_of(t->doc->path()) != core::Lang::Csv) {
    notify("当前不是 CSV/TSV 文件");
    return;
  }
  const std::string before = t->doc->text();
  const char delim = core::detect_csv_delimiter(before);
  const core::CsvEditResult aligned = core::csv_align(before, delim);
  if (!aligned.ok) {
    notify(aligned.error.empty() ? "CSV 对齐失败" : aligned.error);
    return;
  }
  const bool already_aligned = !aligned.changed || aligned.text == before;
  const core::CsvEditResult result =
      already_aligned ? core::csv_shrink(before, delim) : aligned;
  if (!result.ok) {
    notify(result.error.empty() ? "CSV 缩回失败" : result.error);
    return;
  }
  if (!result.changed || result.text == before) {
    notify(already_aligned ? "CSV 已经缩回" : "CSV 已经对齐");
    return;
  }
  if (!already_aligned) t->view->set_word_wrap(false);
  t->view->prepare_edit();
  t->doc->splice(0, before.size(), result.text);
  t->view->sync_to_document();
  lsp_dirty_ = true;
  full_repaint_ = true;
  notify(already_aligned ? "CSV 已缩回" : "CSV 已对齐");
}

}  // namespace ui
