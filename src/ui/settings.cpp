#include "ui/settings.h"

#include <algorithm>
#include <cmath>

#include "ui/theme.h"

namespace ui {

namespace {

bool inside(const Rect& r, double x, double y) {
  return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

}  // namespace

Rect Settings::page_rect(double w, double h) const {
  if (!area_.empty()) return area_;
  return Rect{0, 0, w, h};
}

std::string Settings::value_text(int index) const {
  switch (index) {
    case 0: return theme_;
    case 1: return numbers_ ? "显示" : "隐藏";
    case 2: return std::to_string(indent_);
    case 3: return std::to_string(font_px_) + " px";
    case 4: return wrap_ ? "开" : "关";
    case 5: return auto_save_ ? "开" : "关";
    case 6: return use_tabs_ ? "开" : "关";
    case 7: return trim_trailing_ ? "开" : "关";
    case 8: return insert_final_newline_ ? "开" : "关";
    case 9: return format_on_save_ ? "开" : "关";
    case 10: return indent_guides_ ? "显示" : "隐藏";
    case 11: return render_ws_ ? "显示" : "隐藏";
    default: return {};
  }
}

void Settings::cycle(int index, int dir) {
  switch (index) {
    case 0: {
      const std::vector<ThemeEntry>& list = all_themes();
      size_t i = 0;
      for (size_t k = 0; k < list.size(); ++k)
        if (theme_ == list[k].name) i = k;
      const size_t n = list.size();
      theme_ = list[(i + (dir > 0 ? 1 : n - 1)) % n].name;
      break;
    }
    case 1: numbers_ = !numbers_; break;
    case 2:
      if (dir > 0) {
        indent_ = indent_ == 2 ? 4 : (indent_ == 4 ? 8 : 2);
      } else {
        indent_ = indent_ == 2 ? 8 : (indent_ == 4 ? 2 : 4);
      }
      break;
    case 3:
      font_px_ = std::clamp(font_px_ + dir, 12, 32);
      break;
    case 4: wrap_ = !wrap_; break;
    case 5: auto_save_ = !auto_save_; break;
    case 6: use_tabs_ = !use_tabs_; break;
    case 7: trim_trailing_ = !trim_trailing_; break;
    case 8: insert_final_newline_ = !insert_final_newline_; break;
    case 9: format_on_save_ = !format_on_save_; break;
    case 10: indent_guides_ = !indent_guides_; break;
    case 11: render_ws_ = !render_ws_; break;
    default: return;
  }
  changed_ = true;
}

void Settings::key(const KeyEvent& ev) {
  if (!active_) return;
  switch (ev.key) {
    case Key::Escape:
      close();
      return;
    case Key::Up:
      index_ = (index_ + kItems - 1) % kItems;
      return;
    case Key::Down:
      index_ = (index_ + 1) % kItems;
      return;
    case Key::Left:
      cycle(index_, -1);
      return;
    case Key::Right:
    case Key::Enter:
    case Key::Tab:
      cycle(index_, 1);
      return;
    default:
      return;
  }
}

void Settings::scroll(double rows) {
  if (!active_) return;
  scroll_ = std::clamp(scroll_ + rows * 36.0, 0.0, std::max(0.0, max_scroll_));
}

void Settings::mouse_move(double x, double y) {
  hot_ = -1;
  hot_close_ = false;
  if (!active_) return;
  if (inside(close_box_, x, y)) {
    hot_close_ = true;
    return;
  }
  for (int i = 0; i < kItems; ++i) {
    if (inside(row_boxes_[i], x, y)) {
      hot_ = i;
      break;
    }
  }
}

void Settings::mouse_down(double x, double y, double w, double h) {
  if (!active_) return;
  const Rect box = page_rect(w, h);
  if (!inside(box, x, y)) {
    close();
    return;
  }
  if (inside(close_box_, x, y)) {
    close();
    return;
  }
  // 缩进 2 / 4 / 8 分段按钮直接切换为对应宽度。
  static constexpr int kIndentVals[3] = {2, 4, 8};
  for (int s = 0; s < 3; ++s) {
    if (inside(seg_boxes_[s], x, y)) {
      index_ = 2;
      if (indent_ != kIndentVals[s]) {
        indent_ = kIndentVals[s];
        changed_ = true;
      }
      return;
    }
  }
  for (int i = 0; i < kItems; ++i) {
    if (inside(dec_boxes_[i], x, y)) {
      index_ = i;
      cycle(i, -1);
      return;
    }
    if (inside(inc_boxes_[i], x, y)) {
      index_ = i;
      cycle(i, 1);
      return;
    }
    if (inside(row_boxes_[i], x, y)) {
      index_ = i;
      cycle(i, 1);
      return;
    }
  }
}

void Settings::draw(Painter& p, const Theme& t, double w, double h) {
  if (!active_) return;
  UiFontScope ui_font(p);
  const Rect box = page_rect(w, h);
  p.save();
  p.clip(box);
  p.fill(box, t.window);

  const double lh = p.line_height();
  const double asc = p.ascent();
  const double header_h = std::max(52.0, lh * 2.1);
  p.fill(Rect{box.x, box.y, box.w, header_h}, t.panel);
  p.fill(Rect{box.x, box.y + header_h - 1, box.w, 1}, t.hairline);

  const double col_w = std::min(740.0, std::max(280.0, box.w - 48.0));
  const double col_x = box.x + (box.w - col_w) / 2.0;

  // 顶部标题栏：标题、工作区路径说明与关闭按钮
  const double title_base = box.y + (header_h - lh) / 2.0 + asc;
  p.text(col_x, title_base, "设置", t.text_primary);
  const std::string sub = "工作区配置 · .quanta/settings.json";
  const double sub_x = col_x + p.text_width("设置") + 16.0;
  close_box_ = Rect{col_x + col_w - 28, box.y + (header_h - 26) / 2.0, 26, 26};
  if (sub_x + p.text_width(sub) + 12 < close_box_.x) {
    p.text(sub_x, title_base, sub, t.text_tertiary);
  }
  if (hot_close_) p.fill_rounded(close_box_, 6, ui_hover(t));
  p.text(close_box_.x + (close_box_.w - p.text_width("×")) / 2.0,
         close_box_.y + (close_box_.h - lh) / 2.0 + asc, "×",
         hot_close_ ? t.text_primary : t.text_secondary);

  // 内容区：按 VS Code 分组展示设置卡片（保持 0..6 顺序，键盘与单击语义完全一致）
  const Rect body{box.x, box.y + header_h, box.w, std::max(0.0, box.h - header_h)};
  p.save();
  p.clip(body);

  static const char* kNames[kItems] = {"主题",         "行号",       "缩进宽度",
                                      "字号",         "自动换行",   "自动保存",
                                      "使用 Tab 缩进", "保存时删除行尾空格",
                                      "保存时补最终换行", "保存时格式化",
                                      "缩进参考线",     "显示空白字符"};
  static const char* kDescs[kItems] = {
      "切换编辑器、侧边栏与高亮主题配色",
      "在编辑器左侧显示行号槽与代码折叠箭头",
      "按 Tab 或自动缩进时使用的空格数量",
      "控制编辑器与界面文字的字号（12–32 px）",
      "单行超过视口宽度时自动折行显示（Word Wrap，Alt+Z）",
      "停止输入短暂停顿后自动写入磁盘",
      "按 Tab 键插入真实制表符而非空格",
      "保存前删掉每行末尾的空格和制表符",
      "保存前确保文件以换行结尾（空文件不加）",
      "保存前调用 clang-format / black 等格式化器",
      "在缩进层级处画竖直参考线",
      "用点显示空格、用箭头显示 Tab",
  };
  static const char* kSecTitle[kItems] = {"外观", "编辑器", nullptr, nullptr, nullptr,
                                          "文件与缩进", nullptr, nullptr, nullptr, nullptr,
                                          "编辑器显示", nullptr};

  for (int i = 0; i < kItems; ++i) {
    row_boxes_[i] = Rect{};
    dec_boxes_[i] = Rect{};
    inc_boxes_[i] = Rect{};
  }
  for (int s = 0; s < 3; ++s) seg_boxes_[s] = Rect{};

  const double card_h = std::max(58.0, lh * 2.1 + 16.0);
  const double card_gap = 6.0;
  const double sec_h = std::max(28.0, lh + 10.0);
  double total_h = 18.0;
  for (int i = 0; i < kItems; ++i) {
    if (kSecTitle[i]) total_h += (i == 0 ? 0.0 : 12.0) + sec_h;
    total_h += card_h + card_gap;
  }
  total_h += 24.0;
  max_scroll_ = std::max(0.0, total_h - body.h);
  scroll_ = std::clamp(scroll_, 0.0, max_scroll_);

  double y = body.y + 18.0 - scroll_;
  for (int i = 0; i < kItems; ++i) {
    if (kSecTitle[i]) {
      if (i > 0) y += 12.0;
      p.text(col_x + 4, y + (sec_h - lh) / 2.0 + asc, kSecTitle[i], t.text_secondary);
      y += sec_h;
    }

    const Rect card{col_x, y, col_w, card_h};
    row_boxes_[i] = card;
    const bool selected = (i == index_);
    const bool hovered = (i == hot_);
    if (selected) {
      p.fill_rounded(card, 8, ui_active_row(t));
      p.frame_rounded(card, 8, t.accent.with_alpha(0.45), 1);
    } else if (hovered) {
      p.fill_rounded(card, 8, ui_hover(t));
      p.frame_rounded(card, 8, t.hairline, 1);
    } else {
      p.fill_rounded(card, 8, t.panel.with_alpha(0.55));
      p.frame_rounded(card, 8, t.hairline.with_alpha(0.75), 1);
    }

    const double title_y = card.y + 10.0 + asc;
    const double desc_y = card.y + card.h - 10.0 - (lh - asc);
    p.text(card.x + 16, title_y, kNames[i], t.text_primary);
    p.text(card.x + 16, desc_y, kDescs[i], t.text_tertiary);

    // 右侧现代交互控件（全部对齐垂直居中）
    const double ctrl_h = std::max(26.0, lh + 6.0);
    const double ctrl_y = card.y + (card.h - ctrl_h) / 2.0;
    const double ctrl_base = ctrl_y + (ctrl_h - lh) / 2.0 + asc;
    const double right = card.right() - 16.0;

    if (i == 0) {
      // 主题选择器：<  Quanta Light  >
      const double arrow_w = 26.0;
      const double label_w = std::max(120.0, p.text_width(theme_) + 20.0);
      const double box_w = arrow_w * 2 + label_w;
      const Rect pill{right - box_w, ctrl_y, box_w, ctrl_h};
      p.fill_rounded(pill, 6, t.elevated);
      p.frame_rounded(pill, 6, t.border, 1);
      dec_boxes_[i] = Rect{pill.x, pill.y, arrow_w, ctrl_h};
      inc_boxes_[i] = Rect{pill.right() - arrow_w, pill.y, arrow_w, ctrl_h};
      p.text(dec_boxes_[i].x + (arrow_w - p.text_width("<")) / 2.0, ctrl_base, "<",
             t.text_secondary);
      p.text(pill.x + arrow_w + (label_w - p.text_width(theme_)) / 2.0, ctrl_base, theme_,
             t.accent);
      p.text(inc_boxes_[i].x + (arrow_w - p.text_width(">")) / 2.0, ctrl_base, ">",
             t.text_secondary);
    } else if (i == 2) {
      // 缩进宽度分段胶囊：[ 2 | 4 | 8 ]
      static constexpr int kVals[3] = {2, 4, 8};
      const double seg_w = 34.0;
      const double box_w = seg_w * 3.0;
      const Rect pill{right - box_w, ctrl_y, box_w, ctrl_h};
      p.fill_rounded(pill, 6, t.elevated);
      p.frame_rounded(pill, 6, t.border, 1);
      for (int s = 0; s < 3; ++s) {
        const Rect sr{pill.x + s * seg_w, pill.y, seg_w, ctrl_h};
        seg_boxes_[s] = sr;
        const bool on = (indent_ == kVals[s]);
        if (on) {
          p.fill_rounded(Rect{sr.x + 2, sr.y + 2, sr.w - 4, sr.h - 4}, 4, t.accent);
        }
        const std::string lbl = std::to_string(kVals[s]);
        p.text(sr.x + (sr.w - p.text_width(lbl)) / 2.0, ctrl_base, lbl,
               on ? Color::hex(0xFFFFFF) : t.text_secondary);
      }
    } else if (i == 3) {
      // 字号步进器：[ - | 21 px | + ]
      const double btn_w = 28.0;
      const std::string val = value_text(i);
      const double mid_w = std::max(56.0, p.text_width(val) + 16.0);
      const double box_w = btn_w * 2 + mid_w;
      const Rect pill{right - box_w, ctrl_y, box_w, ctrl_h};
      p.fill_rounded(pill, 6, t.elevated);
      p.frame_rounded(pill, 6, t.border, 1);
      dec_boxes_[i] = Rect{pill.x, pill.y, btn_w, ctrl_h};
      inc_boxes_[i] = Rect{pill.right() - btn_w, pill.y, btn_w, ctrl_h};
      p.text(dec_boxes_[i].x + (btn_w - p.text_width("-")) / 2.0, ctrl_base, "-",
             t.text_secondary);
      p.text(pill.x + btn_w + (mid_w - p.text_width(val)) / 2.0, ctrl_base, val, t.text_primary);
      p.text(inc_boxes_[i].x + (btn_w - p.text_width("+")) / 2.0, ctrl_base, "+",
             t.text_secondary);
    } else {
      // 现代 Switch 开关：行号 / 自动换行 / 自动保存 / 使用 Tab 缩进
      const bool on = (i == 1) ? numbers_ : (i == 4) ? wrap_ : (i == 5) ? auto_save_ : use_tabs_;
      const std::string state = value_text(i);
      const double sw = 38.0;
      const double sh = 20.0;
      const double sy = card.y + (card.h - sh) / 2.0;
      const Rect track{right - sw, sy, sw, sh};
      p.fill_rounded(track, sh / 2.0, on ? t.accent : t.border);
      const double knob = sh - 4.0;
      const double kx = on ? track.right() - knob - 2.0 : track.x + 2.0;
      p.fill_rounded(Rect{kx, track.y + 2.0, knob, knob}, knob / 2.0, Color::hex(0xFFFFFF));
      p.text(track.x - 10.0 - p.text_width(state), ctrl_base, state,
             on ? t.text_primary : t.text_tertiary);
    }

    y += card_h + card_gap;
  }

  // 右侧滚动条（页面高度不够时显示）
  if (max_scroll_ > 0 && body.h > 24) {
    const double thumb_h = std::max(28.0, body.h * body.h / total_h);
    const double thumb_y = body.y + (body.h - thumb_h) * (scroll_ / max_scroll_);
    p.fill_rounded(Rect{box.right() - 8, body.y + 4, 5, std::max(0.0, body.h - 8)}, 2.5,
                   t.text_tertiary.with_alpha(0.08));
    p.fill_rounded(Rect{box.right() - 8, thumb_y, 5, thumb_h}, 2.5,
                   t.text_tertiary.with_alpha(0.42));
  }

  p.restore();
  p.restore();
}

void Settings::load(const core::Json& j) {
  if (const core::Json* v = j.find("theme"); v && v->is_string()) {
    theme_ = v->str();
  } else if (const core::Json* v = j.find("dark"); v && v->is_bool()) {
    theme_ = v->boolean() ? "Solarized Dark" : "Solarized Light";  // 旧配置只有深浅两档
  }
  if (const core::Json* v = j.find("line_numbers")) {
    if (v->is_bool()) numbers_ = v->boolean();
  }
  if (const core::Json* v = j.find("indent")) {
    if (v->is_number()) indent_ = static_cast<int>(v->number());
    if (indent_ != 2 && indent_ != 4 && indent_ != 8) indent_ = 4;
  }
  if (const core::Json* v = j.find("font_size")) {
    if (v->is_number()) set_font_px(static_cast<int>(v->number()));
  }
  if (const core::Json* v = j.find("word_wrap")) {
    if (v->is_bool()) wrap_ = v->boolean();
  }
  if (const core::Json* v = j.find("auto_save")) {
    if (v->is_bool()) auto_save_ = v->boolean();
  }
  if (const core::Json* v = j.find("use_tabs")) {
    if (v->is_bool()) use_tabs_ = v->boolean();
  }
  if (const core::Json* v = j.find("trim_trailing_whitespace")) {
    if (v->is_bool()) trim_trailing_ = v->boolean();
  }
  if (const core::Json* v = j.find("insert_final_newline")) {
    if (v->is_bool()) insert_final_newline_ = v->boolean();
  }
  if (const core::Json* v = j.find("format_on_save")) {
    if (v->is_bool()) format_on_save_ = v->boolean();
  }
  if (const core::Json* v = j.find("indent_guides")) {
    if (v->is_bool()) indent_guides_ = v->boolean();
  }
  if (const core::Json* v = j.find("render_whitespace")) {
    if (v->is_bool()) render_ws_ = v->boolean();
  }
  if (const core::Json* v = j.find("sidebar_width")) {
    if (v->is_number()) sidebar_w_ = v->number();
  }
  expanded_.clear();
  if (const core::Json* v = j.find("expanded")) {
    if (const core::Json::Array* arr = v->array_items())
      for (const core::Json& e : *arr)
        if (e.is_string()) expanded_.push_back(e.str());
  }
}

core::Json Settings::save() const {
  core::Json j = core::Json::object();
  j.set("theme", core::Json(theme_));
  j.set("line_numbers", core::Json(numbers_));
  j.set("indent", core::Json(indent_));
  j.set("font_size", core::Json(font_px_));
  j.set("word_wrap", core::Json(wrap_));
  j.set("auto_save", core::Json(auto_save_));
  j.set("use_tabs", core::Json(use_tabs_));
  j.set("trim_trailing_whitespace", core::Json(trim_trailing_));
  j.set("insert_final_newline", core::Json(insert_final_newline_));
  j.set("format_on_save", core::Json(format_on_save_));
  j.set("indent_guides", core::Json(indent_guides_));
  j.set("render_whitespace", core::Json(render_ws_));
  j.set("sidebar_width", core::Json(sidebar_w_));
  core::Json dirs = core::Json::array();
  for (const std::string& p : expanded_) dirs.push(core::Json(p));
  j.set("expanded", std::move(dirs));
  return j;
}

}  // namespace ui
