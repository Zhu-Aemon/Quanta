#include "ui/settings.h"

#include <algorithm>

#include "ui/theme.h"

namespace ui {

namespace {
constexpr double kPanelW = 460;
constexpr double kPanelH = 376;
constexpr double kPadX = 20;
constexpr double kTitleH = 44;
constexpr double kRowH = 40;
}  // namespace

Rect Settings::panel(double w, double h) const {
  return Rect{(w - kPanelW) / 2, (h - kPanelH) / 2, kPanelW, kPanelH};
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

void Settings::mouse_move(double x, double y) {
  (void)x;
  hot_ = -1;
  if (!active_) return;
}

void Settings::mouse_down(double x, double y, double w, double h) {
  if (!active_) return;
  const Rect box = panel(w, h);
  if (x < box.x || x >= box.right() || y < box.y || y >= box.bottom()) {
    close();
    return;
  }
  const int row = static_cast<int>((y - box.y - kTitleH) / kRowH);
  if (row < 0 || row >= kItems) return;
  // 鼠标没有先选一次的必要；单击与键盘 Right 共用同一套修改和保存逻辑。
  index_ = row;
  cycle(row, 1);
}

void Settings::draw(Painter& p, const Theme& t, double w, double h) {
  if (!active_) return;
  p.fill(Rect{0, 0, w, h}, Color::hex(0x000000, 0.42));
  const Rect box = panel(w, h);
  p.fill(box, t.elevated);
  p.frame(box, t.border, 1);

  const double lh = p.line_height();
  const double asc = p.ascent();
  p.text(box.x + kPadX, box.y + (kTitleH - lh) / 2 + asc, "设置", t.text_primary);
  p.fill(Rect{box.x, box.y + kTitleH - 1, box.w, 1}, t.hairline);

  static const char* kNames[kItems] = {"主题", "行号", "缩进宽度", "字号", "自动换行",
                                      "自动保存", "使用 Tab 缩进"};
  for (int i = 0; i < kItems; ++i) {
    const double y = box.y + kTitleH + i * kRowH;
    if (i == index_) p.fill(Rect{box.x + 1, y, box.w - 2, kRowH}, t.hover);
    const double baseline = y + (kRowH - lh) / 2 + asc;
    p.text(box.x + kPadX, baseline, kNames[i], t.text_primary.with_alpha(0.9));
    const std::string value = value_text(i);
    p.text(box.right() - kPadX - p.text_width(value), baseline, value,
           i == index_ ? t.accent : t.text_secondary);
  }

  const std::string hint = "↑↓ 选择   ←→ 切换   Esc 关闭";
  p.text(box.x + kPadX, box.bottom() - 14, hint, t.text_tertiary);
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
  j.set("sidebar_width", core::Json(sidebar_w_));
  core::Json dirs = core::Json::array();
  for (const std::string& p : expanded_) dirs.push(core::Json(p));
  j.set("expanded", std::move(dirs));
  return j;
}

}  // namespace ui
