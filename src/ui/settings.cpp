#include "ui/settings.h"

#include <algorithm>
#include <cmath>

#include "ui/theme.h"

namespace ui {

namespace {

bool inside(const Rect& r, double x, double y) {
  return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

// 按字符宽度把长说明折成至多两行，窄分屏下也绝不撞上右侧开关/按钮。
std::vector<std::string> wrap_desc_lines(const Painter& p, std::string_view text, double max_w) {
  if (max_w <= 16.0 || p.text_width(text) <= max_w) return {std::string(text)};
  size_t split = 0;
  size_t i = 0;
  while (i < text.size()) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    const size_t step = c < 0x80 ? 1 : (c < 0xE0 ? 2 : (c < 0xF0 ? 3 : 4));
    const size_t next = std::min(text.size(), i + step);
    if (p.text_width(text.substr(0, next)) > max_w) break;
    split = next;
    i = next;
  }
  if (split == 0) split = std::min(text.size(), size_t{1});
  // 若断点落在 ASCII 单词/数字中间，优先回退到最近的空格或中文边界再折行，避免把 "px"/"Wrap" 拆半。
  auto is_ascii_word = [](unsigned char ch) {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
  };
  if (split < text.size() && is_ascii_word(static_cast<unsigned char>(text[split - 1])) &&
      is_ascii_word(static_cast<unsigned char>(text[split]))) {
    size_t back = split;
    while (back > split / 2 && is_ascii_word(static_cast<unsigned char>(text[back - 1]))) --back;
    if (back > split / 2) split = back;
  }
  std::string line1(text.substr(0, split));
  std::string line2(text.substr(split));
  while (!line2.empty() && line2.front() == ' ') line2.erase(line2.begin());
  if (line2.empty()) return {line1};
  if (p.text_width(line2) > max_w) {
    while (line2.size() > 3 && p.text_width(line2 + "…") > max_w) {
      size_t back = line2.size() - 1;
      while (back > 0 && (static_cast<unsigned char>(line2[back]) & 0xC0) == 0x80) --back;
      line2.resize(back);
    }
    line2 += "…";
  }
  return {std::move(line1), std::move(line2)};
}

}  // namespace

Rect Settings::page_rect(double w, double h) const {
  if (!area_.empty()) return area_;
  return Rect{0, 0, w, h};
}

const Settings::SettingDesc* Settings::core_specs() {
  static constexpr SettingDesc kSpecs[kCoreItems] = {
      {"外观", "主题", "切换编辑器、侧边栏与高亮主题配色", ControlKind::ArrowCycle, nullptr,
       nullptr, nullptr, true},
      {"编辑器", "行号", "在编辑器左侧显示行号槽与代码折叠箭头", ControlKind::Toggle,
       &Settings::numbers_, "显示", "隐藏", false},
      {nullptr, "缩进宽度", "按 Tab 或自动缩进时使用的空格数量", ControlKind::SegmentedIndent,
       nullptr, nullptr, nullptr, false},
      {nullptr, "字号", "控制编辑器与界面文字的字号（12–32 px）", ControlKind::Stepper, nullptr,
       nullptr, nullptr, false},
      {nullptr, "自动换行", "单行超过视口宽度时自动折行显示（Word Wrap，Alt+Z）",
       ControlKind::Toggle, &Settings::wrap_, "开", "关", false},
      {"文件与缩进", "自动保存", "停止输入短暂停顿后自动写入磁盘", ControlKind::Toggle,
       &Settings::auto_save_, "开", "关", false},
      {nullptr, "使用 Tab 缩进", "按 Tab 键插入真实制表符而非空格", ControlKind::Toggle,
       &Settings::use_tabs_, "开", "关", false},
      {nullptr, "平滑滚动", "滚轮滚动时平滑补间动画（VNC/远程桌面建议关闭以单帧到位）",
       ControlKind::Toggle, &Settings::smooth_scroll_, "开", "关", false},
      {nullptr, "保存时删除行尾空格", "保存前删掉每行末尾的空格和制表符", ControlKind::Toggle,
       &Settings::trim_trailing_, "开", "关", false},
      {nullptr, "保存时补最终换行", "保存前确保文件以换行结尾（空文件不加）", ControlKind::Toggle,
       &Settings::insert_final_newline_, "开", "关", false},
      {"编辑器显示", "保存时格式化", "保存前调用 clang-format / black 等格式化器",
       ControlKind::Toggle, &Settings::format_on_save_, "开", "关", false},
      {nullptr, "缩进参考线", "在缩进层级处画竖直参考线", ControlKind::Toggle,
       &Settings::indent_guides_, "显示", "隐藏", false},
      {nullptr, "显示空白字符", "用点显示空格、用箭头显示 Tab", ControlKind::Toggle,
       &Settings::render_ws_, "显示", "隐藏", false},
      {nullptr, "字形光栅化", "配置字形抗锯齿与覆盖率量化策略（远程桌面默认开启亚像素量化）",
       ControlKind::ArrowCycle, nullptr, nullptr, nullptr, false},
      {nullptr, "标签栏自动换行", "开启后标签过多时自动折行显示，否则保持单行并支持横向滚动",
       ControlKind::Toggle, &Settings::tab_wrap_, "开", "关", false},
      {nullptr, "界面缩放", "原生矢量缩放界面、图标与边框（自动读 Xft.dpi 与 GDK_SCALE）",
       ControlKind::ArrowCycle, nullptr, nullptr, nullptr, false},
      {"IPython", "绘图方式", "内嵌：所有图都画在 IPython 控制台内；弹窗：每张图单独打开窗口。重启 IPython 后生效",
       ControlKind::ArrowCycle, nullptr, nullptr, nullptr, false},
  };
  return kSpecs;
}

std::string Settings::value_text(int index) const {
  if (index >= kCoreItems) return python_lsp_.value_text(index - kCoreItems);
  if (index < 0) return {};
  const SettingDesc& spec = core_specs()[index];
  if (spec.kind == ControlKind::Toggle && spec.toggle_member) {
    return (this->*spec.toggle_member) ? spec.on_label : spec.off_label;
  }
  switch (index) {
    case 0: return theme_;
    case 2: return std::to_string(indent_);
    case 3: return std::to_string(font_px_) + " px";
    case 13:
      return glyph_mode_ == "subpixel_quantized"
                 ? "亚像素量化"
                 : (glyph_mode_ == "aliased"
                        ? "无抗锯齿"
                        : (glyph_mode_ == "default" ? "标准抗锯齿" : "自动"));
    case 15:
      if (ui_scale_ <= 0.0) return "自动";
      return std::to_string(static_cast<int>(std::lround(ui_scale_ * 100.0))) + "%";
    case 16:
      return ipython_plot_mode_ == "popup" ? "弹窗" : "内嵌";
    default: return {};
  }
}

double Settings::parse_ui_scale(const core::Json& v) {
  if (v.is_string()) {
    const std::string& s = v.str();
    if (s == "auto" || s == "自动" || s.empty()) return 0.0;
    try {
      size_t pos = 0;
      double val = std::stod(s, &pos);
      if (pos < s.size() && s[pos] == '%') val /= 100.0;
      return val <= 0.0 ? 0.0 : std::clamp(val, 1.0, 3.0);
    } catch (...) {
      return 0.0;
    }
  }
  if (v.is_number()) {
    const double val = v.number();
    return val <= 0.0 ? 0.0 : std::clamp(val, 1.0, 3.0);
  }
  return 0.0;
}

void Settings::set_ui_scale(double scale) {
  const double clamped = scale <= 0.0 ? 0.0 : std::clamp(scale, 1.0, 3.0);
  if (std::abs(ui_scale_ - clamped) < 1e-4) return;
  ui_scale_ = clamped;
  ++ui_rev_;
}

void Settings::cycle(int index, int dir) {
  if (index >= kCoreItems) {
    bool sec_changed = false;
    if (python_lsp_.cycle(index - kCoreItems, dir, sec_changed)) {
      if (sec_changed) changed_ = true;
      ++ui_rev_;
    }
    return;
  }
  if (index < 0) return;
  const SettingDesc& spec = core_specs()[index];
  if (spec.kind == ControlKind::Toggle && spec.toggle_member) {
    this->*spec.toggle_member = !(this->*spec.toggle_member);
    if (spec.toggle_member == &Settings::smooth_scroll_) smooth_scroll_set_ = true;
    changed_ = true;
    ++ui_rev_;
    return;
  }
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
    case 13: {
      static constexpr const char* kModes[4] = {"auto", "subpixel_quantized", "aliased",
                                                "default"};
      int cur = glyph_mode_ == "subpixel_quantized"
                    ? 1
                    : (glyph_mode_ == "aliased"
                           ? 2
                           : (glyph_mode_ == "default" ? 3 : 0));
      cur = (cur + (dir > 0 ? 1 : 3)) % 4;
      glyph_mode_ = kModes[cur];
      break;
    }
    case 15: {
      static constexpr double kScales[6] = {0.0, 1.0, 1.25, 1.5, 1.75, 2.0};
      int cur = 0;
      double best = 99.0;
      for (int k = 0; k < 6; ++k) {
        const double d = std::abs(ui_scale_ - kScales[k]);
        if (d < best) {
          best = d;
          cur = k;
        }
      }
      cur = (cur + (dir > 0 ? 1 : 5)) % 6;
      ui_scale_ = kScales[cur];
      break;
    }
    case 16:
      ipython_plot_mode_ = ipython_plot_mode_ == "inline" ? "popup" : "inline";
      break;
    default: return;
  }
  changed_ = true;
  ++ui_rev_;
}

void Settings::key(const KeyEvent& ev) {
  if (!active_) return;
  switch (ev.key) {
    case Key::Escape:
      close();
      return;
    case Key::Up:
      index_ = (index_ + kItems - 1) % kItems;
      ++ui_rev_;
      break;
    case Key::Down:
      index_ = (index_ + 1) % kItems;
      ++ui_rev_;
      break;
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
  const Rect card = row_boxes_[index_];
  if (!card.empty() && !body_box_.empty()) {
    if (card.y < body_box_.y + 8.0) {
      scroll_.scroll_by(card.y - (body_box_.y + 8.0), static_cast<int>(std::ceil(last_total_h_)),
                        last_body_h_);
    } else if (card.bottom() > body_box_.bottom() - 8.0) {
      scroll_.scroll_by(card.bottom() - (body_box_.bottom() - 8.0),
                        static_cast<int>(std::ceil(last_total_h_)), last_body_h_);
    }
  }
}

void Settings::scroll(double rows) {
  if (!active_) return;
  const double max_px = std::max(0.0, std::max(last_total_h_, last_body_h_ + max_scroll_) -
                                          std::max(1.0, last_body_h_));
  scroll_.wheel_by_px(rows, last_lh_, max_px);
}

bool Settings::mouse_move(double x, double y) {
  if (scroll_drag_ && !body_box_.empty() && max_scroll_ > 0.0) {
    const double thumb_h = std::max(28.0, body_box_.h * body_box_.h / std::max(1.0, last_total_h_));
    const double usable = std::max(1.0, body_box_.h - thumb_h);
    const double frac = std::clamp((y - body_box_.y - thumb_h * 0.5) / usable, 0.0, 1.0);
    scroll_.scroll_to(frac * max_scroll_, static_cast<int>(std::ceil(last_total_h_)), body_box_.h);
    return true;
  }
  const int prev_hot = hot_;
  const bool prev_close = hot_close_;
  hot_ = -1;
  hot_close_ = false;
  if (!active_) {
    const bool sec_changed = python_lsp_.mouse_move(-1, -1);
    return hot_ != prev_hot || hot_close_ != prev_close || sec_changed;
  }
  if (inside(close_box_, x, y)) {
    hot_close_ = true;
    python_lsp_.mouse_move(-1, -1);
    return true;
  }
  const bool sec_changed = python_lsp_.mouse_move(x, y);
  for (int i = 0; i < kItems; ++i) {
    if (inside(row_boxes_[i], x, y)) {
      hot_ = i;
      break;
    }
  }
  const bool changed = hot_ != prev_hot || hot_close_ != prev_close || sec_changed;
  if (changed) ++ui_rev_;
  return changed;
}

void Settings::mouse_down(double x, double y, double w, double h) {
  if (!active_) return;
  const Rect box = page_rect(w, h);
  if (!inside(box, x, y)) return;
  ++ui_rev_;
  if (max_scroll_ > 0.0 && !body_box_.empty() && x >= box.right() - 14.0 &&
      y >= body_box_.y && y <= body_box_.bottom()) {
    scroll_drag_ = true;
    mouse_move(x, y);
    return;
  }
  // 先让独立设置分区处理自身子控件命中。
  bool sec_changed = false;
  if (python_lsp_.mouse_down(x, y, kCoreItems, index_, sec_changed)) {
    if (sec_changed) changed_ = true;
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
  // 最大列宽随行高成比例放宽（20px 行高维持 740px，23px 大字号扩至 ~1140px），避免大字号下两侧大块留白与文字拥挤。
  const double max_col = std::max(740.0, lh * 37.0);
  const double h_pad = std::clamp(box.w * 0.06, 24.0, 56.0);
  const double col_w = std::min(max_col, std::max(280.0, box.w - h_pad * 2.0));
  const double col_x = box.x + (box.w - col_w) / 2.0;
  close_box_ = Rect{};

  // 作为普通编辑器标签页展示：不画重复的独立标题栏和关闭按钮，直接随内容区滚动展示。
  const Rect body = box;
  p.save();
  p.clip(body);

  const SettingDesc* specs = core_specs();
  auto item_name = [&](int i) -> const char* {
    return i < kCoreItems ? specs[i].name : python_lsp_.item_name(i - kCoreItems);
  };
  auto item_desc = [&](int i) -> const char* {
    return i < kCoreItems ? specs[i].desc : python_lsp_.item_desc(i - kCoreItems);
  };
  auto item_sec_title = [&](int i) -> const char* {
    if (i < kCoreItems) return specs[i].section;
    return i == kCoreItems ? PythonLspSettingsSection::kSectionTitle : nullptr;
  };

  for (int i = 0; i < kItems; ++i) {
    row_boxes_[i] = Rect{};
    dec_boxes_[i] = Rect{};
    inc_boxes_[i] = Rect{};
  }
  for (int s = 0; s < 3; ++s) seg_boxes_[s] = Rect{};
  python_lsp_.clear_hit_boxes();

  // 先估算每张卡片右侧控件占宽与说明折行结果，确保滚动总高与卡片高度精确匹配且绝不遮挡控件。
  const double ctrl_h = std::max(26.0, lh + 6.0);
  const double sw = lh > 21.0 ? std::round(lh * 1.8) : 38.0;
  const double sh = lh > 21.0 ? std::round(lh * 0.95) : 20.0;
  const double arrow_w = lh > 21.0 ? std::round(lh * 1.25) : 26.0;
  const double seg_w = lh > 21.0 ? std::round(lh * 1.6) : 34.0;
  const double btn_w = lh > 21.0 ? std::round(lh * 1.3) : 28.0;
  auto ctrl_width = [&](int i) -> double {
    if (i < kCoreItems) {
      switch (specs[i].kind) {
        case ControlKind::ArrowCycle:
          return arrow_w * 2 + std::max(120.0, p.text_width(value_text(i)) + 20.0);
        case ControlKind::SegmentedIndent:
          return seg_w * 3.0;
        case ControlKind::Stepper:
          return btn_w * 2 + std::max(56.0, p.text_width(value_text(i)) + 16.0);
        case ControlKind::Toggle:
          return sw + 10.0 + p.text_width(value_text(i));
      }
    }
    const double w_sec = python_lsp_.ctrl_width(p, i - kCoreItems);
    return w_sec > 0.0 ? w_sec : (sw + 10.0 + p.text_width(value_text(i)));
  };

  std::vector<std::string> desc_lines[kItems];
  double card_heights[kItems]{};
  const double base_card_h = std::max(58.0, lh * 2.1 + 16.0);
  const double card_gap = 6.0;
  const double sec_h = std::max(28.0, lh + 10.0);
  const double intro_h = std::max(34.0, lh + 14.0);
  double total_h = 18.0 + intro_h + 6.0;
  for (int i = 0; i < kItems; ++i) {
    const double text_max_w = std::max(40.0, col_w - 32.0 - ctrl_width(i) - 16.0);
    desc_lines[i] = wrap_desc_lines(p, item_desc(i), text_max_w);
    const int extra = std::max(0, static_cast<int>(desc_lines[i].size()) - 1);
    card_heights[i] = base_card_h + extra * lh;
    if (i >= kCoreItems) {
      card_heights[i] += python_lsp_.extra_card_height(p, i - kCoreItems, col_w, lh);
    }
    if (item_sec_title(i)) total_h += (i == 0 ? 0.0 : 12.0) + sec_h;
    total_h += card_heights[i] + card_gap;
  }
  total_h += 24.0;
  body_box_ = body;
  last_body_h_ = std::max(1.0, body.h);
  last_total_h_ = total_h;
  last_lh_ = std::max(12.0, lh);
  max_scroll_ = std::max(0.0, total_h - body.h);
  scroll_.clamp(static_cast<int>(std::ceil(total_h)), last_body_h_);
  scroll_.step_frame();
  const double draw_scroll = scroll_.draw_px(p.pixel_scale());

  double y = body.y + 18.0 - draw_scroll;
  p.text(col_x + 4, y + (intro_h - lh) / 2.0 + asc, "工作区配置 · 本地用户目录自动保存",
         t.text_tertiary);
  p.fill(Rect{col_x, y + intro_h - 2, col_w, 1}, t.hairline);
  y += intro_h + 6.0;
  for (int i = 0; i < kItems; ++i) {
    if (const char* sec = item_sec_title(i)) {
      if (i > 0) y += 12.0;
      p.text(col_x + 4, y + (sec_h - lh) / 2.0 + asc, sec, t.text_secondary);
      y += sec_h;
    }

    const double card_h = card_heights[i];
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
    const double desc_y0 = card.y + 10.0 + lh * 1.1 + asc;
    p.text(card.x + 16, title_y, item_name(i), t.text_primary);
    for (size_t li = 0; li < desc_lines[i].size(); ++li) {
      p.text(card.x + 16, desc_y0 + static_cast<double>(li) * lh, desc_lines[i][li],
             t.text_tertiary);
    }

    // 右侧现代交互控件（全部对齐垂直居中）
    const double ctrl_y = card.y + (card.h - ctrl_h) / 2.0;
    const double ctrl_base = ctrl_y + (ctrl_h - lh) / 2.0 + asc;
    const double right = card.right() - 16.0;

    if (i < kCoreItems && specs[i].kind == ControlKind::ArrowCycle) {
      // 分段左右箭头选择器：<  值  >
      const std::string val = value_text(i);
      const double label_w = std::max(120.0, p.text_width(val) + 20.0);
      const double box_w = arrow_w * 2 + label_w;
      const Rect pill{right - box_w, ctrl_y, box_w, ctrl_h};
      p.fill_rounded(pill, 6, t.elevated);
      p.frame_rounded(pill, 6, t.border, 1);
      dec_boxes_[i] = Rect{pill.x, pill.y, arrow_w, ctrl_h};
      inc_boxes_[i] = Rect{pill.right() - arrow_w, pill.y, arrow_w, ctrl_h};
      p.text(dec_boxes_[i].x + (arrow_w - p.text_width("<")) / 2.0, ctrl_base, "<",
             t.text_secondary);
      p.text(pill.x + arrow_w + (label_w - p.text_width(val)) / 2.0, ctrl_base, val,
             specs[i].accent_value ? t.accent : t.text_primary);
      p.text(inc_boxes_[i].x + (arrow_w - p.text_width(">")) / 2.0, ctrl_base, ">",
             t.text_secondary);
    } else if (i < kCoreItems && specs[i].kind == ControlKind::SegmentedIndent) {
      // 缩进宽度分段胶囊：[ 2 | 4 | 8 ]
      static constexpr int kVals[3] = {2, 4, 8};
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
    } else if (i < kCoreItems && specs[i].kind == ControlKind::Stepper) {
      // 字号步进器：[ - | 21 px | + ]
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
    } else if (i >= kCoreItems && python_lsp_.ctrl_width(p, i - kCoreItems) > 0.0) {
      const double desc_bottom_y = desc_y0 + static_cast<double>(desc_lines[i].size()) * lh - asc;
      python_lsp_.draw_controls(p, t, i - kCoreItems, card, desc_bottom_y, ctrl_y, ctrl_h,
                                ctrl_base, lh, asc);
    } else {
      const bool on = (i < kCoreItems && specs[i].toggle_member)
                          ? (this->*specs[i].toggle_member)
                          : python_lsp_.jedi_assist();
      const std::string state = value_text(i);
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
    const double thumb_y = body.y + (body.h - thumb_h) * (scroll_.pos / max_scroll_);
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
  if (const core::Json* v = j.find("tab_wrap")) {
    if (v->is_bool()) tab_wrap_ = v->boolean();
  }
  if (const core::Json* v = j.find("auto_save")) {
    if (v->is_bool()) auto_save_ = v->boolean();
  }
  if (const core::Json* v = j.find("use_tabs")) {
    if (v->is_bool()) use_tabs_ = v->boolean();
  }
  if (const core::Json* v = j.find("smooth_scroll")) {
    if (v->is_bool()) {
      smooth_scroll_ = v->boolean();
      smooth_scroll_set_ = true;
    }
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
  if (const core::Json* v = j.find("glyph_mode")) {
    if (v->is_string()) set_glyph_mode(v->str());
  } else if (const core::Json* legacy = j.find("vnc_glyph_mode")) {
    if (legacy->is_string()) set_glyph_mode(legacy->str());
  }
  if (const core::Json* v = j.find("ui_scale")) {
    set_ui_scale(parse_ui_scale(*v));
  }
  if (const core::Json* v = j.find("ipython_plot_mode")) {
    if (v->is_string()) {
      ipython_plot_mode_ = v->str() == "popup" ? "popup" : "inline";
    }
  }
  python_lsp_.load(j);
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
  j.set("tab_wrap", core::Json(tab_wrap_));
  j.set("auto_save", core::Json(auto_save_));
  j.set("use_tabs", core::Json(use_tabs_));
  if (smooth_scroll_set_) j.set("smooth_scroll", core::Json(smooth_scroll_));
  j.set("trim_trailing_whitespace", core::Json(trim_trailing_));
  j.set("insert_final_newline", core::Json(insert_final_newline_));
  j.set("format_on_save", core::Json(format_on_save_));
  j.set("indent_guides", core::Json(indent_guides_));
  j.set("render_whitespace", core::Json(render_ws_));
  j.set("glyph_mode", core::Json(glyph_mode_));
  if (ui_scale_ > 0.0)
    j.set("ui_scale", core::Json(ui_scale_));
  else
    j.set("ui_scale", core::Json("auto"));
  j.set("ipython_plot_mode", core::Json(ipython_plot_mode_));
  python_lsp_.save(j);
  j.set("sidebar_width", core::Json(sidebar_w_));
  core::Json dirs = core::Json::array();
  for (const std::string& p : expanded_) dirs.push(core::Json(p));
  j.set("expanded", std::move(dirs));
  return j;
}

}  // namespace ui
