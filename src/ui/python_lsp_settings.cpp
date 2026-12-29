#include "ui/python_lsp_settings.h"

#include <algorithm>

namespace ui {

namespace {

constexpr double kChipGap = 8.0;
constexpr double kMaxCmdWidth = 220.0;

bool inside_rect(const Rect& r, double x, double y) {
  return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

std::string truncate_utf8_to_width(const Painter& p, std::string text, double max_w) {
  if (p.text_width(text) <= max_w) return text;
  while (text.size() > 3 && p.text_width(text + "…") > max_w) {
    size_t back = text.size() - 1;
    while (back > 0 && (static_cast<unsigned char>(text[back]) & 0xC0) == 0x80) --back;
    text.resize(back);
  }
  return text + "…";
}

}  // namespace

const char* PythonLspSettingsSection::item_name(int local_index) const {
  switch (local_index) {
    case 0: return "Python LSP 后端";
    case 1: return "自定义 LSP 命令";
    case 2: return "Jedi 补全辅助";
    default: return "";
  }
}

const char* PythonLspSettingsSection::item_desc(int local_index) const {
  switch (local_index) {
    case 0: {
      static const std::string kAutoDesc =
          "选择 Python 语言服务器（自动按 " + core::python_lsp_auto_order_text(" > ") + " 探测）";
      return kAutoDesc.c_str();
    }
    case 1:
      return "仅在后端设为「自定义命令」时生效，填写 stdio LSP 启动命令（如 my-lsp --stdio）";
    case 2:
      return "启用内置 Jedi 辅助补全，在 ruff 等轻量后端或 pylsp 异常时保持补全可用";
    default: return "";
  }
}

std::string PythonLspSettingsSection::value_text(int local_index) const {
  switch (local_index) {
    case 0: return core::python_lsp_choice(backend_id_).label;
    case 1: return custom_command_.empty() ? "未设置" : custom_command_;
    case 2: return jedi_assist_ ? "开" : "关";
    default: return {};
  }
}

bool PythonLspSettingsSection::cycle(int local_index, int dir, bool& changed_out) {
  switch (local_index) {
    case 0: {
      int cur = 0;
      for (int k = 0; k < core::kPythonLspChoiceCount; ++k) {
        if (backend_id_ == core::kPythonLspChoices[k].id) cur = k;
      }
      const int n = core::kPythonLspChoiceCount;
      backend_id_ = core::kPythonLspChoices[(cur + (dir > 0 ? 1 : n - 1)) % n].id;
      changed_out = true;
      return true;
    }
    case 1:
      if (on_edit_command) on_edit_command();
      return true;
    case 2:
      jedi_assist_ = !jedi_assist_;
      changed_out = true;
      return true;
    default:
      return false;
  }
}

int PythonLspSettingsSection::chip_row_count(const Painter& p, double inner_w) const {
  int rows = 1;
  double cx = 0.0;
  for (int k = 0; k < core::kPythonLspChoiceCount; ++k) {
    const double cw = std::max(60.0, p.text_width(core::kPythonLspChoices[k].label) + 24.0);
    if (cx > 0.0 && cx + cw > inner_w) {
      ++rows;
      cx = 0.0;
    }
    cx += cw + kChipGap;
  }
  return rows;
}

double PythonLspSettingsSection::ctrl_width(const Painter& p, int local_index) const {
  if (local_index == 0) return std::max(84.0, p.text_width("重启 LSP") + 24.0);
  if (local_index == 1) {
    const double edit_btn_w = std::max(72.0, p.text_width("编辑…") + 24.0);
    return edit_btn_w + 10.0 + std::min(kMaxCmdWidth, p.text_width(value_text(1)));
  }
  return 0.0;  // local_index == 2 使用通用 Switch 宽度
}

double PythonLspSettingsSection::extra_card_height(const Painter& p, int local_index,
                                                   double col_w, double lh) const {
  if (local_index != 0) return 0.0;
  const double chip_h = std::max(26.0, lh + 6.0);
  const double inner_w = std::max(120.0, col_w - 32.0);
  return chip_row_count(p, inner_w) * (chip_h + 6.0) + lh + 14.0;
}

void PythonLspSettingsSection::clear_hit_boxes() {
  for (int k = 0; k < core::kPythonLspChoiceCount; ++k) chip_boxes_[k] = Rect{};
  edit_box_ = Rect{};
  restart_box_ = Rect{};
}

void PythonLspSettingsSection::draw_controls(Painter& p, const Theme& t, int local_index,
                                             const Rect& card, double desc_bottom_y,
                                             double ctrl_y, double ctrl_h, double ctrl_base,
                                             double lh, double asc) {
  const double right = card.right() - 16.0;
  if (local_index == 0) {
    const double restart_btn_w = std::max(84.0, p.text_width("重启 LSP") + 24.0);
    const Rect rbtn{right - restart_btn_w, card.y + 12.0, restart_btn_w, ctrl_h};
    restart_box_ = rbtn;
    p.fill_rounded(rbtn, 6, hot_restart_ ? ui_hover(t) : t.elevated);
    p.frame_rounded(rbtn, 6, hot_restart_ ? t.accent.with_alpha(0.6) : t.border, 1);
    const std::string rlbl = "重启 LSP";
    p.text(rbtn.x + (rbtn.w - p.text_width(rlbl)) / 2.0,
           rbtn.y + (rbtn.h - lh) / 2.0 + asc, rlbl, t.text_primary);

    const double chip_h = std::max(26.0, lh + 6.0);
    double cx = card.x + 16.0;
    double cy = desc_bottom_y + 10.0;
    for (int k = 0; k < core::kPythonLspChoiceCount; ++k) {
      const core::PythonLspChoice& ch = core::kPythonLspChoices[k];
      const double cw = std::max(60.0, p.text_width(ch.label) + 24.0);
      if (cx > card.x + 16.0 && cx + cw > card.right() - 16.0) {
        cx = card.x + 16.0;
        cy += chip_h + 6.0;
      }
      const Rect cr{cx, cy, cw, chip_h};
      chip_boxes_[k] = cr;
      const bool on = (backend_id_ == ch.id);
      const bool ch_hot = (hot_chip_ == k);
      p.fill_rounded(cr, 6, on ? t.accent : (ch_hot ? ui_hover(t) : t.elevated));
      p.frame_rounded(cr, 6, on ? t.accent : (ch_hot ? t.accent.with_alpha(0.5) : t.border), 1);
      p.text(cr.x + (cr.w - p.text_width(ch.label)) / 2.0,
             cr.y + (cr.h - lh) / 2.0 + asc, ch.label,
             on ? Color::hex(0xFFFFFF) : t.text_secondary);
      cx += cw + kChipGap;
    }
    const std::string st = status_text_.empty()
                               ? (std::string("安装参考：") +
                                  core::python_lsp_choice(backend_id_).install_hint)
                               : status_text_;
    p.text(card.x + 16.0, cy + chip_h + 8.0 + asc, st, t.text_secondary);
    return;
  }

  if (local_index == 1) {
    const double edit_btn_w = std::max(72.0, p.text_width("编辑…") + 24.0);
    const Rect ebtn{right - edit_btn_w, ctrl_y, edit_btn_w, ctrl_h};
    edit_box_ = ebtn;
    p.fill_rounded(ebtn, 6, hot_edit_ ? ui_hover(t) : t.elevated);
    p.frame_rounded(ebtn, 6, hot_edit_ ? t.accent.with_alpha(0.6) : t.border, 1);
    const std::string elbl = "编辑…";
    p.text(ebtn.x + (ebtn.w - p.text_width(elbl)) / 2.0,
           ebtn.y + (ebtn.h - lh) / 2.0 + asc, elbl, t.text_primary);
    const std::string cmd_lbl = truncate_utf8_to_width(p, value_text(1), kMaxCmdWidth);
    p.text(ebtn.x - 10.0 - p.text_width(cmd_lbl), ctrl_base, cmd_lbl,
           custom_command_.empty() ? t.text_tertiary : t.text_primary);
  }
}

bool PythonLspSettingsSection::mouse_move(double x, double y) {
  const int prev_chip = hot_chip_;
  const bool prev_edit = hot_edit_;
  const bool prev_restart = hot_restart_;
  hot_chip_ = -1;
  hot_edit_ = false;
  hot_restart_ = false;
  for (int k = 0; k < core::kPythonLspChoiceCount; ++k) {
    if (inside_rect(chip_boxes_[k], x, y)) {
      hot_chip_ = k;
      break;
    }
  }
  hot_edit_ = inside_rect(edit_box_, x, y);
  hot_restart_ = inside_rect(restart_box_, x, y);
  return hot_chip_ != prev_chip || hot_edit_ != prev_edit || hot_restart_ != prev_restart;
}

bool PythonLspSettingsSection::mouse_down(double x, double y, int base_index, int& index_out,
                                          bool& changed_out) {
  for (int k = 0; k < core::kPythonLspChoiceCount; ++k) {
    if (inside_rect(chip_boxes_[k], x, y)) {
      index_out = base_index;
      const char* id = core::kPythonLspChoices[k].id;
      if (backend_id_ != id) {
        backend_id_ = id;
        changed_out = true;
      }
      return true;
    }
  }
  if (inside_rect(edit_box_, x, y)) {
    index_out = base_index + 1;
    if (on_edit_command) on_edit_command();
    return true;
  }
  if (inside_rect(restart_box_, x, y)) {
    index_out = base_index;
    if (on_restart) on_restart();
    return true;
  }
  return false;
}

void PythonLspSettingsSection::load(const core::Json& j) {
  if (const core::Json* v = j.find("python_lsp"); v && v->is_string()) {
    backend_id_ = core::normalize_python_lsp_id(v->str());
  }
  if (const core::Json* v = j.find("python_lsp_command"); v && v->is_string()) {
    custom_command_ = v->str();
  }
  if (const core::Json* v = j.find("python_jedi_assist"); v && v->is_bool()) {
    jedi_assist_ = v->boolean();
  }
}

void PythonLspSettingsSection::save(core::Json& j) const {
  j.set("python_lsp", core::Json(backend_id_));
  j.set("python_lsp_command", core::Json(custom_command_));
  j.set("python_jedi_assist", core::Json(jedi_assist_));
}

bool PythonLspSettingsSection::set_backend_id(std::string id) {
  const std::string norm = core::normalize_python_lsp_id(id);
  if (backend_id_ == norm) return false;
  backend_id_ = norm;
  return true;
}

bool PythonLspSettingsSection::set_custom_command(std::string cmd) {
  if (custom_command_ == cmd) return false;
  custom_command_ = std::move(cmd);
  return true;
}

bool PythonLspSettingsSection::set_jedi_assist(bool on) {
  if (jedi_assist_ == on) return false;
  jedi_assist_ = on;
  return true;
}

bool PythonLspSettingsSection::set_status_text(std::string status) {
  if (status_text_ == status) return false;
  status_text_ = std::move(status);
  return true;
}

}  // namespace ui
