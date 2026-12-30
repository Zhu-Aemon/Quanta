#include "ui/workspace_internal.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "core/languages/language.h"
#include "core/text.h"
#include "ui/file_icons.h"
#include "ui/offset_painter.h"

namespace ui {
using namespace ws_detail;

namespace {

/// 活动栏 Python 图标：按官方蓝黄双色蛇形简化绘制（24×24 设计框），
/// 图标字体只能画单色，直接用圆角矩形叠出辨识度更高的 Python/ IPython 标志。
void draw_python_logo(Painter& p, double cx, double cy, double size, double alpha) {
  const double s = size / 24.0;
  const double l = cx - 12.0 * s;
  const double t = cy - 12.0 * s;
  const auto box = [&](double x, double y, double w, double h) {
    return Rect{l + x * s, t + y * s, w * s, h * s};
  };
  const Color blue = Color::hex(0x3776AB).with_alpha(alpha);
  const Color yellow = Color::hex(0xFFD43B).with_alpha(alpha);
  p.fill_rounded(box(6.0, 1.8, 10.0, 7.2), 3.1 * s, blue);
  p.fill_rounded(box(2.4, 6.0, 10.6, 8.0), 3.4 * s, blue);
  p.fill_rounded(box(11.0, 9.4, 10.6, 8.0), 3.4 * s, yellow);
  p.fill_rounded(box(8.0, 14.2, 10.0, 7.2), 3.1 * s, yellow);
  const Color eye = Color::hex(0xFFFFFF).with_alpha(0.94 * alpha);
  p.fill_rounded(box(8.1, 4.0, 2.7, 2.7), 1.35 * s, eye);
  p.fill_rounded(box(14.2, 16.2, 2.7, 2.7), 1.35 * s, eye);
}

}  // namespace


void Workspace::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
  for (Tab& t : tabs_) t.cached_tab_w = 0;
  metrics_ready_ = true;
  full_repaint_ = true;
  layout_views();
}


void Workspace::resize(int width, int height) {
  w_ = width;
  h_ = height;
  full_repaint_ = true;
  layout_views();
  find_.place(Rect{editor_x_, editor_top_, content_w(),
                   static_cast<double>(h_) - menu_h() - tab_h()});
}


void Workspace::draw_term_sidebar(Painter& p, const Theme& t) {
  UiFontScope ui_font(p);
  term_list_hits_.clear();
  const int term_tabs = term_tab_count();
  const Rect pbody = panel_body();
  if (!term().visible() || term_tabs <= 1 || pbody.empty() || pbody.w < 360) return;

  // 类 VS Code 终端右侧列表：竖向列出所有终端，带悬停高亮与逐行关闭按钮。
  const Rect list{pbody.right() - kTermListW, pbody.y, kTermListW, pbody.h};
  p.save();
  p.clip(list);
  p.fill(list, t.sidebar);
  p.fill(Rect{list.x, list.y, 1, list.h}, t.hairline);
  const double row_h = std::max(24.0, lh_ + 6.0);
  const int focused_pane = term_focus_index();
  for (int i = 0; i < term_tabs; ++i) {
    const double ry = list.y + 4 + i * row_h;
    if (ry >= list.bottom()) break;
    const Rect row{list.x + 5, ry + 1, list.w - 10, row_h - 2};
    const bool is_focused = (i == focused_pane);
    const bool is_partner = term_split_on() && (i == term_active_ || i == term_split_) && !is_focused;
    const bool is_hot = (i == hot_term_row_);
    if (is_focused)
      p.fill_rounded(row, 5, ui_active_row(t));
    else if (is_partner)
      p.fill_rounded(row, 5, ui_hover(t));
    else if (is_hot)
      p.fill_rounded(row, 5, ui_hover(t));
    if (term_split_on() && (i == term_active_ || i == term_split_)) {
      p.fill(Rect{row.x + 1, row.y + 4, 2, row.h - 8},
             is_focused ? t.accent : t.text_tertiary.with_alpha(0.55));
    }

    const double base = ry + (row_h - lh_) / 2 + asc_;
    const std::string& vt_title = terms_[static_cast<size_t>(i)]->title();
    std::string name =
        vt_title.empty() ? (i == 0 ? "终端" : "终端 " + std::to_string(i + 1)) : vt_title;
    const double max_name_w = std::max(24.0, row.w - 46);
    if (p.text_width(name) > max_name_w) {
      while (!name.empty() && p.text_width(name + "…") > max_name_w) {
        name.resize(core::prev_codepoint(name, name.size()));
      }
      name += "…";
    }
    p.text(row.x + 8, base, "\uf5c3", is_focused ? t.accent : t.text_tertiary);
    p.text(row.x + 26, base, name,
           is_focused || is_partner ? t.text_primary : t.text_secondary);
    if (is_hot || is_focused) {
      p.text(row.right() - 17, base, "\uf659",
             is_hot ? t.text_primary : t.text_tertiary);
    }
    term_list_hits_.push_back({Rect{list.x + 1, ry, list.w - 2, row_h}, i});
  }
  p.restore();
}


void Workspace::draw_bottom_tabs(Painter& p, const Theme& t) {
  UiFontScope ui_font(p);
  bottom_hits_.clear();
  const Rect box = panel_box();
  if (box.empty()) return;
  const double top = box.y;
  const double left = box.x;
  const double width = box.w;
  p.fill(Rect{left, top, width, bottom_tab_h()}, t.panel);
  p.fill(Rect{left, top + bottom_tab_h() - 1, width, 1}, t.hairline);

  // 类 VS Code 底部标签栏：左侧固定 终端 / 输出 / 调试 / 问题 / 端口 五个面板标签，
  // 多个终端不再横向挤在主标签栏里，而是由右侧列表与工具栏管理。
  const int term_tabs = term_tab_count();
  const std::string labels[5] = {"终端", "输出", "调试", "问题", "端口"};
  const bool on[5] = {term().visible(), panel_.visible(), debug_out_.visible(),
                      problems_view_.visible(), ports_view_.visible()};
  const int keys[5] = {term_active_, 1000, 1008, 1001, 1002};
  double x = left + 8;
  for (int i = 0; i < 5; ++i) {
    const double tw = p.text_width(labels[i]) + 24;
    const Rect pill{x + 2, top + 4, tw - 4, bottom_tab_h() - 8};
    if (on[i]) {
      p.fill_rounded(pill, 5, t.elevated);
      p.fill_rounded(Rect{x + 8, top + bottom_tab_h() - 2, tw - 16, 2}, 1, t.accent);
    } else if (hot_bottom_hit_ == keys[i]) {
      p.fill_rounded(pill, 5, ui_hover(t));
    }
    p.text(x + 12, top + (bottom_tab_h() - lh_) / 2 + asc_, labels[i],
           on[i] ? t.text_primary : t.text_secondary);
    bottom_hits_.push_back({x, tw, keys[i]});
    x += tw + 2;
  }

  // 右侧操作按钮：新建终端 / 拆分终端 / 窄屏终端列表 / 最大化 / 收起
  const double by = top + (bottom_tab_h() - lh_) / 2 + asc_;
  const double bh = bottom_tab_h() - 8;
  const double bw = std::max(24.0, bh);
  const double btop = top + 4;
  double bx = box.right() - 8 - bw;
  const auto draw_btn = [&](int id, std::string_view glyph, bool active_btn) {
    const Rect btn{bx, btop, bw, bh};
    if (active_btn)
      p.fill_rounded(btn, 5, ui_active_row(t));
    else if (hot_bottom_hit_ == id)
      p.fill_rounded(btn, 5, ui_hover(t));
    p.text(bx + (bw - p.text_width(glyph)) / 2, by, glyph,
           active_btn || hot_bottom_hit_ == id ? t.text_primary : t.text_secondary);
    bottom_hits_.push_back({bx, bw, id});
    bx -= bw + 3;
  };
  draw_btn(1004, "\uf659", false);
  draw_btn(1003, panel_max_ ? "\uf3de" : "\uf3df", panel_max_);
  if (term().visible()) {
    // 拆分终端图标（左右两格）
    const Rect split_btn{bx, btop, bw, bh};
    if (term_split_on())
      p.fill_rounded(split_btn, 5, ui_active_row(t));
    else if (hot_bottom_hit_ == 1007)
      p.fill_rounded(split_btn, 5, ui_hover(t));
    const Color sc =
        term_split_on() || hot_bottom_hit_ == 1007 ? t.text_primary : t.text_secondary;
    // 按按钮边长与行高比例定宽高，高 DPI / 大字号下不退化成细长竖条。
    const double iw = std::max(14.0, std::round(std::min(bw - 6.0, lh_ * 0.68)));
    const double ih = std::max(12.0, std::round(iw * 0.86));
    const double ix = std::round(bx + (bw - iw) * 0.5);
    const double iy = std::round(btop + (bh - ih) * 0.5);
    const double mid = std::round(ix + iw * 0.5);
    p.frame_rounded({ix, iy, iw, ih}, 2.5, sc, 1.2);
    p.fill({mid - 0.5, iy + 1.0, 1.2, ih - 2.0}, sc);
    bottom_hits_.push_back({bx, bw, 1007});
    bx -= bw + 3;
    draw_btn(1006, "+", false);
  }
  // 面板太窄放不下右侧终端栏时，退回下拉按钮。
  if (term_tabs > 1 && box.w < 360) {
    draw_btn(1005, "\uf282", term_list_open_);
  }

  // 窄面板下展开的终端下拉列表
  if (term_list_open_ && term_tabs > 0 && box.w < 360) {
    term_list_hits_.clear();
    const double row_h = 26;
    const double list_w = 200;
    const double list_h = row_h * term_tabs + 8;
    const Rect list{left + 8, top - list_h - 4, list_w, list_h};
    draw_soft_shadow(p, list, 8);
    p.fill_rounded(list, 8, t.elevated);
    p.frame_rounded(list, 8, t.border, 1);
    for (int i = 0; i < term_tabs; ++i) {
      const double ry = list.y + 4 + i * row_h;
      const Rect row{list.x + 5, ry + 1, list.w - 10, row_h - 2};
      if (i == term_active_ && term().visible()) p.fill_rounded(row, 5, t.selection);
      const std::string name = i == 0 ? "终端" : "终端 " + std::to_string(i + 1);
      p.text(row.x + 10, ry + (row_h - lh_) / 2 + asc_, name, t.text_primary);
      p.text(row.right() - 18, ry + (row_h - lh_) / 2 + asc_, "\uf659", t.text_tertiary);
      term_list_hits_.push_back({row, i});
    }
  }
  if (hot_bottom_hit_ >= 1000) {
    const char* tip = nullptr;
    if (hot_bottom_hit_ == 1004) tip = "关闭面板";
    else if (hot_bottom_hit_ == 1003) tip = panel_max_ ? "还原面板" : "最大化面板";
    else if (hot_bottom_hit_ == 1007) tip = "拆分终端";
    else if (hot_bottom_hit_ == 1006) tip = "新建终端";
    else if (hot_bottom_hit_ == 1005) tip = "终端列表";
    if (tip) {
      for (const BottomTabHit& hit : bottom_hits_)
        if (hit.which == hot_bottom_hit_) {
          draw_tooltip(p, Rect{hit.x, btop, hit.w, bh}, tip);
          break;
        }
    }
  }
}


void Workspace::sync_side_visibility() {
  const bool show = !zen_ && sidebar_open_;
  sidebar_.set_visible(show && side_tab_ == SideTab::Explorer);
  search_view_.set_visible(show && side_tab_ == SideTab::Search);
  scm_.set_visible(show && side_tab_ == SideTab::Scm);
  debug_panel_.set_visible(show && side_tab_ == SideTab::Debug);
  outline_.set_visible(show && side_tab_ == SideTab::Outline);
  remote_panel_.set_visible(show && side_tab_ == SideTab::Remote);
}


void Workspace::update_tab_rows() {
  if (!tab_wrap_ || zen_ || tabs_.empty()) {
    tab_rows_ = 1;
    return;
  }
  const double act_w = (zen_ || activity_hidden_) ? 0.0 : kActivityW;
  const double side_w_now =
      sidebar_open_ ? std::clamp(side_w_, Sidebar::kMinWidth, Sidebar::kMaxWidth) : 0.0;
  const double ex = sidebar_right_ ? 0.0 : act_w + side_w_now;
  const double base_right = sidebar_right_ ? static_cast<double>(w_) - act_w - side_w_now
                                           : static_cast<double>(w_);
  double dock_w = 0.0;
  if (ipython_panel_open_) {
    const double wanted = std::clamp(ipython_panel_w_, 280.0, ipython_dock_max_width());
    const double room = std::max(0.0, base_right - ex - 80.0);
    dock_w = std::min(wanted, room);
    if (dock_w < 1.0) dock_w = 0.0;
  }
  const double cw = std::max(0.0, base_right - dock_w - ex);
  const double actions_w = split_on() ? 72.0 : 40.0;
  const double avail_row0 = std::max(120.0, cw - actions_w - 36.0);
  const double avail_full = std::max(120.0, cw - 36.0);
  const double icon_gap = std::max(23.0, std::max(15.0, std::ceil(asc_ * 0.9)) + 8.0);

  int rows = 1;
  double rx = 0.0;
  for (const Tab& t : tabs_) {
    double w = t.cached_tab_w;
    if (w <= 0.0) {
      std::string nm = t.content ? t.content->title() : "未命名";
      if (nm.empty()) nm = "未命名";
      double tw = 0.0;
      for (size_t i = 0; i < nm.size();) {
        const unsigned char c = static_cast<unsigned char>(nm[i]);
        const size_t step = c < 0x80 ? 1 : (c < 0xE0 ? 2 : (c < 0xF0 ? 3 : 4));
        tw += c < 0x80 ? adv_ : adv_wide_;
        i = std::min(nm.size(), i + step);
      }
      w = std::clamp(tw + kTabPad + icon_gap + 34.0, kTabMin, kTabMax);
    }
    const double cap = (rows == 1) ? avail_row0 : avail_full;
    if (rx > 0.0 && rx + w > cap) {
      ++rows;
      rx = w;
    } else {
      rx += w;
    }
  }
  tab_rows_ = std::clamp(rows, 1, 6);
}


void Workspace::layout_views() {
  full_repaint_ = true;
  dirty_regions_ = kRegAll;
  ++layout_gen_;
  update_tab_rows();
  const double top_menu_h = zen_ ? 0.0 : menu_h();
  editor_top_ = zen_ ? 0.0 : menu_h() + tab_h() + breadcrumb_h();
  sync_side_visibility();
  // 活动栏默认贴左，侧边栏停靠右侧时一起移到最右
  const double act_w = (zen_ || activity_hidden_) ? 0.0 : kActivityW;
  const double act_x = sidebar_right_ ? static_cast<double>(w_) - act_w : 0.0;
  const double side_w_now =
      (!zen_ && sidebar_open_) ? std::clamp(side_w_, Sidebar::kMinWidth, Sidebar::kMaxWidth) : 0.0;
  const double side_left = sidebar_right_ ? act_x - side_w_now : act_x + act_w;
  editor_x_ = sidebar_right_ ? 0.0 : act_w + side_w_now;
  const double base_content_right =
      (sidebar_right_ && !zen_) ? side_left : static_cast<double>(w_);
  // 右侧 IPython dock 与“面板/侧边栏停靠右侧”互斥；窄窗口优先保证编辑区至少 80px。
  double dock_w = 0.0;
  if (!zen_ && ipython_panel_open_) {
    const double wanted = std::clamp(ipython_panel_w_, 280.0, ipython_dock_max_width());
    const double room = std::max(0.0, base_content_right - editor_x_ - 80.0);
    dock_w = std::min(wanted, room);
    if (dock_w < 1.0) dock_w = 0.0;
  }
  content_right_ = base_content_right - dock_w;
  const double st_h = win_status_h();
  const double wb = static_cast<double>(h_) - st_h;
  // 右侧 dock 从菜单栏下方一直顶到底（不跟着编辑器的标签栏/面包屑下移），
  // 关闭顶部变量区后 IPython 控制台标题也立即贴到最上方。
  const double dock_top = zen_ ? 0.0 : menu_h();
  const double dock_h = std::max(0.0, wb - dock_top);
  ipython_dock_rect_ =
      dock_w > 0.0
          ? Rect{base_content_right - dock_w, dock_top, dock_w, dock_h}
          : Rect{};
  if (!ipython_dock_rect_.empty()) {
    const double top_h =
        ipython_data_visible_ ? std::floor(ipython_dock_rect_.h * 0.42) : 0.0;
    data_dock_rect_ = ipython_data_visible_
                          ? Rect{ipython_dock_rect_.x, ipython_dock_rect_.y,
                                 ipython_dock_rect_.w, top_h}
                          : Rect{};
    ipython_console_rect_ = Rect{ipython_dock_rect_.x, ipython_dock_rect_.y + top_h,
                                 ipython_dock_rect_.w,
                                 std::max(0.0, ipython_dock_rect_.h - top_h)};
    const double header_h = std::min(bottom_tab_h(), ipython_console_rect_.h);
    ipython_console_header_rect_ = Rect{ipython_console_rect_.x, ipython_console_rect_.y,
                                        ipython_console_rect_.w, header_h};
    ipython_console_body_rect_ =
        Rect{ipython_console_rect_.x, ipython_console_rect_.y + header_h,
             ipython_console_rect_.w, std::max(0.0, ipython_console_rect_.h - header_h)};
    const double bh = std::max(18.0, header_h - 8.0);
    const double by = ipython_console_header_rect_.y + (header_h - bh) * 0.5;
    const double close_w = 26.0;
    const double text_w = std::max(34.0, lh_ * 2.2);
    double bx = ipython_console_header_rect_.right() - 4.0 - close_w;
    ipython_close_btn_ = Rect{bx, by, close_w, bh};
    bx -= 2.0 + text_w;
    ipython_clear_btn_ = Rect{bx, by, text_w, bh};
    bx -= 2.0 + text_w;
    ipython_restart_btn_ = Rect{bx, by, text_w, bh};
    bx -= 2.0 + text_w;
    ipython_data_toggle_btn_ = Rect{bx, by, text_w, bh};
    ipy_tab_rects_.clear();
    ipy_tab_close_rects_.clear();
    ipy_new_btn_ = Rect{};
    if (!ipython_consoles_.empty()) {
      const double left = ipython_console_header_rect_.x + 6.0;
      const double right_limit =
          !ipython_data_toggle_btn_.empty() ? ipython_data_toggle_btn_.x - 4.0
                                            : ipython_console_header_rect_.right() - 4.0;
      const double new_w = 22.0;
      const double avail = std::max(0.0, right_limit - left - new_w - 4.0);
      const int n = static_cast<int>(ipython_consoles_.size());
      std::vector<double> widths(static_cast<size_t>(n), 0.0);
      double total = 0.0;
      for (int i = 0; i < n; ++i) {
        const std::string& title = ipython_consoles_[static_cast<size_t>(i)]->title;
        widths[static_cast<size_t>(i)] =
            std::max(50.0, static_cast<double>(title.size()) * adv_ + 26.0);
        total += widths[static_cast<size_t>(i)] + 2.0;
      }
      if (total > avail && avail > 0.0) {
        const double each = std::max(36.0, avail / n);
        for (int i = 0; i < n; ++i) widths[static_cast<size_t>(i)] = each;
      }
      double tx = left;
      for (int i = 0; i < n; ++i) {
        double w = widths[static_cast<size_t>(i)];
        if (avail > 0.0 && tx + w > left + avail) w = std::max(0.0, left + avail - tx);
        ipy_tab_rects_.push_back(Rect{tx, by, w, bh});
        ipy_tab_close_rects_.push_back(w > 26.0 ? Rect{tx + w - 14.0, by, 14.0, bh} : Rect{});
        tx += w + 2.0;
      }
      ipy_new_btn_ = Rect{std::min(tx, right_limit - new_w), by, new_w, bh};
    }
    if (!data_dock_rect_.empty()) {
      const double data_hh =
          lh_ <= 21 ? DataPanel::kHeaderH : std::round(lh_ + 16.0);
      const double cb = 22.0;
      ipython_data_close_btn_ =
          Rect{data_dock_rect_.right() - cb - 4.0,
               data_dock_rect_.y + std::max(0.0, (data_hh - cb) * 0.5), cb, cb};
      const double mode_w = std::max(72.0, adv_wide_ * 2.0 + 38.0);
      const double mode_y = data_dock_rect_.y + std::max(0.0, (data_hh - cb) * 0.5);
      const double plot_label_w = adv_wide_ * 2.0 + 8.0;
      const double mode_x =
          ipython_data_close_btn_.x - 6.0 - plot_label_w - mode_w;
      ipython_plot_mode_btn_ = Rect{mode_x + plot_label_w, mode_y, mode_w, cb};
    } else {
      ipython_data_close_btn_ = Rect{};
      ipython_plot_mode_btn_ = Rect{};
    }
  } else {
    data_dock_rect_ = Rect{};
    ipython_console_rect_ = Rect{};
    ipython_console_header_rect_ = Rect{};
    ipython_console_body_rect_ = Rect{};
    ipython_data_toggle_btn_ = Rect{};
    ipython_data_close_btn_ = Rect{};
    ipython_plot_mode_btn_ = Rect{};
    ipython_restart_btn_ = Rect{};
    ipython_clear_btn_ = Rect{};
    ipython_close_btn_ = Rect{};
    ipy_tab_rects_.clear();
    ipy_tab_close_rects_.clear();
    ipy_new_btn_ = Rect{};
  }
  data_panel_.set_visible(!zen_ && ipython_panel_open_ && !ipython_dock_rect_.empty() &&
                          ipython_data_visible_);
  for (auto& console : ipython_consoles_) {
    if (!console->term) continue;
    console->term->set_show_header(false);
    console->term->set_metrics(adv_, adv_wide_, lh_, asc_);
    const bool term_show = !zen_ && ipython_panel_open_ &&
                           !ipython_console_body_rect_.empty() &&
                           console.get() == ipy_active();
    console->term->set_visible(term_show);
    if (term_show) console->term->resize(ipython_console_body_rect_);
  }
  double panel_h =
      (zen_ || panel_right_)
          ? 0.0
          : (panel_max_ ? std::max(0.0, wb - editor_top_)
                        : std::max({panel_.height(), term().height(), problems_view_.height(),
                                    ports_view_.height(), debug_out_.height()}));
  // 面板是否真的露出来了：右置时只有可见才占编辑区宽度
  panel_visible_ = false;
  for (auto& tm : terms_) panel_visible_ = panel_visible_ || tm->visible();
  panel_visible_ = panel_visible_ || panel_.visible() || problems_view_.visible() ||
                   ports_view_.visible() || debug_out_.visible();
  const int editor_w =
      std::max(80, static_cast<int>(content_right_) - static_cast<int>(editor_x_) -
                       (panel_right_ && panel_visible_ ? static_cast<int>(panel_w_) : 0));
  split_x_ = editor_x_ + editor_w * split_ratio_ - 1;
  // 拖过上边界就按拖出来的高度摆，最多给编辑区留 120
  if (panel_h_want_ > 0 && panel_h > 0 && !panel_max_)
    panel_h = std::min(panel_h_want_, std::max(120.0, wb - editor_top_ - 120));
  bottom_h_ = panel_h;
  const double btab_h = panel_h > 0 ? bottom_tab_h() : 0.0;
  const double body_y = wb - panel_h + btab_h;
  const double body_h = std::max(0.0, panel_h - btab_h);
  const int editor_h = std::max(40, static_cast<int>(wb - editor_top_ - panel_h));
  split_y_ = editor_top_ + editor_h * split_ratio_ - 1;
  // 有了标签栏，面板自己的标题条就是重复信息
  const bool own_header = panel_h <= 0 && !panel_right_;
  panel_.set_show_header(own_header);
  debug_out_.set_show_header(own_header);
  for (auto& tm : terms_) tm->set_show_header(own_header);
  problems_view_.set_show_header(own_header);
  ports_view_.set_show_header(own_header);
  // 底部停靠时 body_y/body_h 已经算好；右侧停靠时重新按面板矩形摆
  const Rect pbody =
      panel_right_ ? Rect{content_right_ - panel_w_, editor_top_ + bottom_tab_h(), panel_w_,
                          std::max(0.0, wb - editor_top_ - bottom_tab_h())}
                   : Rect{editor_x_, body_y, content_right_ - editor_x_, body_h};
  panel_.set_metrics(adv_, adv_wide_, lh_, asc_);
  panel_.resize(pbody);
  debug_out_.set_metrics(adv_, adv_wide_, lh_, asc_);
  {
    const double input_h = lh_ <= 21 ? 28.0 : std::round(lh_ + 10.0);
    const double out_h = std::max(0.0, pbody.h - input_h);
    debug_out_.resize(Rect{pbody.x, pbody.y, pbody.w, out_h});
    debug_input_rect_ =
        pbody.h > input_h ? Rect{pbody.x, pbody.y + out_h, pbody.w, input_h} : Rect{};
  }
  const bool show_term_list = term().visible() && term_tab_count() > 1 && pbody.w >= 360;
  const Rect term_body =
      show_term_list ? Rect{pbody.x, pbody.y, std::max(120.0, pbody.w - kTermListW), pbody.h}
                     : pbody;
  for (auto& tm : terms_) {
    tm->set_metrics(adv_, adv_wide_, lh_, asc_);
    tm->resize(term_body);
  }
  if (term_split_on()) {  // 左右各占一半
    const double full = term_body.w;
    const double half = std::floor((full - 1) / 2);
    term().resize(Rect{term_body.x, term_body.y, half, term_body.h});
    terms_[static_cast<size_t>(term_split_)]->resize(
        Rect{term_body.x + half + 1, term_body.y, full - half - 1, term_body.h});
  }
  problems_view_.set_metrics(adv_, adv_wide_, lh_, asc_);
  problems_view_.resize(pbody);
  ports_view_.set_metrics(adv_, adv_wide_, lh_, asc_);
  ports_view_.resize(pbody);
  const Rect side_rect{side_left, top_menu_h, side_w_now, std::max(0.0, wb - menu_h())};
  sidebar_.set_metrics(adv_, adv_wide_, lh_, asc_);
  sidebar_.set_width(side_w_now > 0 ? side_w_now : side_w_);
  sidebar_.resize(side_rect);
  settings_.place(Rect{editor_x_, editor_top_, content_right_ - editor_x_,
                       static_cast<double>(editor_h)});
  auto layout_side = [&](auto& panel) {
    panel.set_metrics(adv_, adv_wide_, lh_, asc_);
    panel.resize(side_rect);
  };
  layout_side(search_view_);
  layout_side(scm_);
  layout_side(debug_panel_);
  data_panel_.set_metrics(adv_, adv_wide_, lh_, asc_);
  data_panel_.resize(data_dock_rect_);
  layout_side(outline_);
  layout_side(remote_panel_);
  ref_popup_.set_metrics(adv_, adv_wide_, lh_, asc_);
  ref_popup_.place(Rect{0, top_menu_h, static_cast<double>(w_),
                        std::max(0.0, work_bottom() - top_menu_h)});
  diff_peek_.set_metrics(adv_, adv_wide_, lh_, asc_);
  diff_peek_.place(Rect{editor_x_, editor_top_, content_w(),
                        std::max(0.0, work_bottom() - editor_top_ - bottom_h_)});
  md_.set_metrics(adv_, adv_wide_, lh_, asc_);
  md_.resize(Rect{editor_x_, editor_top_, content_right_ - editor_x_,
                  static_cast<double>(editor_h)});
  ctx_.set_metrics(adv_, adv_wide_, lh_, asc_);
  ctx_.place(Rect{0, top_menu_h, static_cast<double>(w_), static_cast<double>(h_) - top_menu_h});
  prompt_.set_metrics(adv_, adv_wide_, lh_, asc_);
  prompt_.place(Rect{editor_x_, top_menu_h, content_right_ - editor_x_,
                     static_cast<double>(h_) - top_menu_h});
  picker_.set_metrics(adv_, adv_wide_, lh_, asc_);
  find_.set_metrics(adv_, adv_wide_, lh_, asc_);
  picker_.place(Rect{editor_x_, top_menu_h, content_right_ - editor_x_,
                     static_cast<double>(h_) - top_menu_h});
  const int split_top_h = std::max(40, static_cast<int>(split_y_ - editor_top_ - 1));
  const int split_bot_h = std::max(40, editor_h - split_top_h - 2);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    tabs_[i].view->set_metrics(adv_, adv_wide_, lh_, asc_);
    Rect pane{editor_x_, editor_top_, static_cast<double>(editor_w), static_cast<double>(editor_h)};
    if (split_on() && split_h_ && static_cast<int>(i) == active_)
      pane = Rect{editor_x_, editor_top_, static_cast<double>(editor_w),
                  static_cast<double>(split_top_h)};
    else if (split_on() && split_h_ && static_cast<int>(i) == split_tab_)
      pane = Rect{editor_x_, split_y_ + 1, static_cast<double>(editor_w),
                  static_cast<double>(split_bot_h)};
    else if (split_on() && !split_h_ && static_cast<int>(i) == active_)
      pane.w = std::max(80.0, split_x_ - editor_x_ - 1);
    else if (split_on() && !split_h_ && static_cast<int>(i) == split_tab_)
      pane = Rect{split_x_ + 1, editor_top_, std::max(80.0, content_right_ - (split_x_ + 1)),
                  static_cast<double>(editor_h)};
    tabs_[i].view->resize(static_cast<int>(pane.w), static_cast<int>(pane.h));
    if (tabs_[i].content) {
      tabs_[i].content->set_metrics(adv_, adv_wide_, lh_, asc_);
      tabs_[i].content->place(pane);
    }
  }
}


Rect Workspace::panel_box() const {
  const double wb = work_bottom();
  if (panel_right_) {
    if (!panel_visible_) return Rect{};
    return Rect{content_right_ - panel_w_, editor_top_, panel_w_, std::max(0.0, wb - editor_top_)};
  }
  if (bottom_h_ <= 0) return Rect{};
  return Rect{editor_x_, wb - bottom_h_, content_right_ - editor_x_, bottom_h_};
}


Rect Workspace::panel_body() const {
  const Rect box = panel_box();
  return Rect{box.x, box.y + bottom_tab_h(), box.w, std::max(0.0, box.h - bottom_tab_h())};
}


void Workspace::draw_repl_input(Painter& p) {
  if (!repl_on_ || !panel_.visible()) return;
  const double ph = panel_.height();
  const double top = work_bottom() - ph;
  const double tx = editor_x_ + 150;
  if (tx > w_ - 20) return;
  p.fill({tx - 8, top + 2, w_ - tx - 4, OutputPanel::kHeaderH - 4}, theme_->sidebar);
  const std::string shown = "> " + repl_input_;
  p.text(tx, top + 18, shown, theme_->text_primary);
  const double cx = tx + p.text_width(shown);
  p.fill({cx + 1, top + 6, 1.5, lh_ - 4}, theme_->accent);
}

void Workspace::draw_debug_console_input(Painter& p) {
  if (!debug_out_.visible() || debug_input_rect_.empty()) return;
  const Theme& t = *theme_;
  UiFontScope ui_font(p);
  const Rect r = debug_input_rect_;
  p.fill(r, t.panel);
  p.fill(Rect{r.x, r.y, r.w, 1}, t.hairline);
  p.save();
  p.clip(r);
  const std::string shown = "> " + debug_input_;
  const double baseline = r.y + (r.h - lh_) / 2.0 + asc_;
  const double tx = r.x + 12.0;
  p.text(tx, baseline, shown, t.text_primary);
  debug_input_caret_ = Rect{tx + p.text_width(shown) + 1.0, r.y + (r.h - lh_) / 2.0 + 2.0,
                            1.5, std::max(8.0, lh_ - 4.0)};
  if (debug_console_focused()) p.fill(debug_input_caret_, t.accent);
  p.restore();
}


void Workspace::draw_ipython_completion(Painter& p) {
  ipy_comp_rect_ = Rect{};
  ipy_comp_hits_.clear();
  if (zen_ || !ipy_comp_active_ || ipy_comp_items_.empty() || ipython_dock_rect_.empty()) return;
  UiFontScope ui_font(p);
  const int visible = std::min<int>(8, static_cast<int>(ipy_comp_items_.size()));
  double width = 180.0;
  for (int i = 0; i < visible; ++i)
    width = std::max(width, p.text_width(ipy_comp_items_[static_cast<size_t>(i)]) + 24.0);
  width = std::min(width, std::max(120.0, ipython_dock_rect_.w - 16.0));
  width = std::min(width, 420.0);
  const double row_h = 22.0;
  const double height = visible * row_h + 8.0;
  const Rect& dock = ipython_dock_rect_;
  Rect anchor;
  if (ipython_term_) anchor = ipython_term_->cursor_rect();
  double x = anchor.empty() ? dock.x + 12.0 : anchor.x;
  double y = anchor.empty() ? work_bottom() - height - 16.0 : anchor.bottom() + 2.0;
  if (y + height > work_bottom() - 4.0)
    y = anchor.empty() ? work_bottom() - height - 16.0 : anchor.y - height - 2.0;
  x = std::clamp(x, dock.x + 4.0, std::max(dock.x + 4.0, dock.right() - width - 4.0));
  y = std::clamp(y, menu_h() + 4.0,
                 std::max(menu_h() + 4.0, work_bottom() - height - 4.0));
  ipy_comp_rect_ = Rect{x, y, width, height};
  draw_soft_shadow(p, ipy_comp_rect_, 7.0);
  p.fill_rounded(ipy_comp_rect_, 6.0, theme_->elevated);
  p.frame_rounded(ipy_comp_rect_, 6.0, theme_->border, 1.0);
  int first = 0;
  if (ipy_comp_selected_ >= visible) first = ipy_comp_selected_ - visible + 1;
  p.save();
  p.clip(ipy_comp_rect_);
  for (int i = 0; i < visible; ++i) {
    const int index = first + i;
    const Rect row{x + 4.0, y + 4.0 + i * row_h, width - 8.0, row_h - 2.0};
    ipy_comp_hits_.push_back({row, index});
    if (index == ipy_comp_selected_) p.fill_rounded(row, 4.0, theme_->selection);
    p.text(row.x + 6.0, row.y + (row.h - lh_) / 2.0 + asc_,
           ipy_comp_items_[static_cast<size_t>(index)],
           index == ipy_comp_selected_ ? theme_->text_primary : theme_->text_secondary);
  }
  p.restore();
}


void Workspace::draw_ipython_dock(Painter& p) {
  if (zen_ || !ipython_panel_open_ || ipython_dock_rect_.empty()) return;
  const Theme& t = *theme_;
  p.fill(ipython_dock_rect_, t.panel);
  data_panel_.draw(p, t);
  if (!ipython_plot_mode_btn_.empty()) {
    UiFontScope ui_font(p);
    const std::string mode = settings_.ipython_plot_mode();
    const std::string plot_label = "绘图";
    p.text(ipython_plot_mode_btn_.x - p.text_width(plot_label) - 7.0,
           ipython_plot_mode_btn_.y +
               (ipython_plot_mode_btn_.h - p.line_height()) * 0.5 + p.ascent(),
           plot_label, t.text_secondary);
    const Rect& combo = ipython_plot_mode_btn_;
    const bool hot = hot_ipython_btn_ == 6;
    p.fill_rounded(combo, 4.0, hot ? ui_hover(t) : t.elevated);
    p.frame_rounded(combo, 4.0, t.hairline, 1.0);
    const double base = combo.y + (combo.h - p.line_height()) * 0.5 + p.ascent();
    p.text(combo.x + 8.0, base, mode == "popup" ? "弹窗" : "内嵌",
           hot ? t.text_primary : t.text_secondary);
    const std::string arrow = "▾";
    p.text(combo.right() - p.text_width(arrow) - 7.0, base, arrow, t.text_tertiary);
  }
  if (!ipython_data_close_btn_.empty()) {
    UiFontScope ui_font(p);
    const Rect& cb = ipython_data_close_btn_;
    if (hot_ipython_btn_ == 5) p.fill_rounded(cb, 4, ui_hover(t));
    p.text(cb.x + (cb.w - p.text_width("×")) / 2,
           cb.y + (cb.h - p.line_height()) / 2 + p.ascent(), "×",
           hot_ipython_btn_ == 5 ? t.text_primary : t.text_tertiary);
  }
  if (data_dock_rect_.bottom() > ipython_dock_rect_.y) {
    p.fill(Rect{ipython_dock_rect_.x, data_dock_rect_.bottom() - 1, ipython_dock_rect_.w, 1},
           t.border);
  }
  const Rect& hdr = ipython_console_header_rect_;
  if (!hdr.empty()) {
    p.fill(hdr, t.sidebar);
    p.fill(Rect{hdr.x, hdr.bottom() - 1, hdr.w, 1}, t.border);
    UiFontScope ui_font(p);
    // 多控制台标签（当前高亮；右侧 × 关闭，双击重命名）。
    for (size_t i = 0; i < ipy_tab_rects_.size() && i < ipython_consoles_.size(); ++i) {
      const Rect& tr = ipy_tab_rects_[i];
      if (tr.w <= 0) continue;
      const bool active_tab = static_cast<int>(i) == active_ipython_;
      const bool hot_tab = hot_ipy_tab_ == static_cast<int>(i);
      if (active_tab)
        p.fill_rounded(tr, 4, ui_active_row(t));
      else if (hot_tab)
        p.fill_rounded(tr, 4, ui_hover(t));
      const double ty = tr.y + (tr.h - p.line_height()) / 2 + p.ascent();
      p.save();
      p.clip(Rect{tr.x + 4, tr.y, std::max(0.0, tr.w - 20), tr.h});
      p.text(tr.x + 7, ty, ipython_consoles_[i]->title,
             active_tab ? t.text_primary : t.text_secondary);
      p.restore();
      if (i < ipy_tab_close_rects_.size() && !ipy_tab_close_rects_[i].empty()) {
        const Rect& cr = ipy_tab_close_rects_[i];
        p.text(cr.x + (cr.w - p.text_width("×")) / 2, ty, "×",
               hot_tab ? t.text_primary : t.text_tertiary);
      }
    }
    if (!ipy_new_btn_.empty()) {
      const Rect& nb = ipy_new_btn_;
      if (hot_ipy_new_) p.fill_rounded(nb, 4, ui_hover(t));
      const double pw = p.text_width("+");
      p.text(nb.x + (nb.w - pw) / 2, nb.y + (nb.h - p.line_height()) / 2 + p.ascent(), "+",
             hot_ipy_new_ ? t.text_primary : t.text_secondary);
    }
    const auto draw_btn = [&](const Rect& r, int id, std::string_view label,
                            bool active = false) {
      if (r.empty()) return;
      if (active)
        p.fill_rounded(r, 4, ui_active_row(t));
      else if (hot_ipython_btn_ == id)
        p.fill_rounded(r, 4, ui_hover(t));
      const double tw = p.text_width(label);
      p.text(r.x + (r.w - tw) / 2, r.y + (r.h - p.line_height()) / 2 + p.ascent(), label,
             active ? t.accent
                    : (hot_ipython_btn_ == id ? t.text_primary : t.text_secondary));
    };
    draw_btn(ipython_data_toggle_btn_, 4, "数据", ipython_data_visible_);
    draw_btn(ipython_restart_btn_, 1, "重启");
    draw_btn(ipython_clear_btn_, 2, "清空");
    draw_btn(ipython_close_btn_, 3, "×");
  }
  if (ipython_term_ && ipython_term_->visible()) ipython_term_->draw(p, t);
  p.fill(Rect{ipython_dock_rect_.x, ipython_dock_rect_.y, 1, ipython_dock_rect_.h}, t.border);
}


std::string Workspace::sync_draw_pre_state(bool check_layout) {
  poll_scm();
  poll_git_marks();
  poll_git_log();
  if (sidebar_.take_expanded_changed()) {
    settings_.set_expanded(sidebar_.expanded_paths());
    save_settings();
  }
  if (check_layout) {
    // 面板的显隐会改变编辑区高度，绘制前重排一次，省得每处 set_visible 都记得补 layout
    layout_views();
  }
  {
    size_t sig = tabs_.size() * 131 + static_cast<size_t>(active_);
    for (const auto& t : tabs_) sig = sig * 131 + std::hash<std::string>{}(t.doc->path());
    if (sig != open_ed_sig_) {
      open_ed_sig_ = sig;
      save_settings();  // 标签变了就把会话记下来，下次启动能接着打开
    }
  }

  if (outline_.visible()) {
    Tab* t = active();
    const unsigned version = t ? t->doc->version() : 0;
    if (!t || version != outline_version_ || active_ != outline_tab_) {
      outline_version_ = version;
      outline_tab_ = active_;
      std::vector<Outline::Entry> entries;
      if (t) {
        for (const auto& sym : t->view->outline()) {
          entries.push_back(Outline::Entry{sym.name, sym.row, sym.depth});
        }
      }
      outline_.set_entries(std::move(entries));
      outline_local_ms_ = now_ms();
    }
    // 本地大纲先显示；LSP 运行且文件稳定片刻后，用 documentSymbol 结果替换（更准）。
    if (t && !outline_lsp_pending_ && version != outline_lsp_version_ &&
        now_ms() - outline_local_ms_ > 250) {
      const std::string path = ws_abs(t->doc->path());
      core::LspClient* client = lsp_for(path);
      if (client && client->running()) {
        outline_lsp_pending_ = true;
        outline_lsp_request_ = client->document_symbols(path);
        outline_lsp_version_ = version;
        outline_lsp_tab_ = active_;
        outline_lsp_ms_ = now_ms();
      }
    }
    if (outline_lsp_pending_ && now_ms() - outline_lsp_ms_ > 10000) {
      outline_lsp_pending_ = false;
      outline_lsp_request_ = -1;
    }
    if (t) outline_.set_active_row(t->view->cursor_row());
  }

  // 断点要赶在编辑器自己绘制之前灌进视图，否则总慢一帧；行内组字只在焦点真在编辑器时显示
  const Tab* act = active();
  const bool ed_ime = !ime_preedit_.empty() && act && !act->is_virtual() && !picker_.active() &&
                      !find_.active() && !prompt_.active() && !dialog_.active() &&
                      !ctx_.active() && !menu_.open() && focus_area_ == FocusArea::Editor &&
                      !zen_;
  for (Tab& t : tabs_) {
    const auto it = breakpoints_.find(ws_abs(t.doc->path()));
    t.view->set_breakpoints(it == breakpoints_.end() ? std::set<int>() : it->second);
    t.view->set_debug_row(debug_row_);
    t.view->set_ime_preedit(ed_ime && &t == act ? ime_preedit_ : std::string(),
                            ime_preedit_cursor_);
  }

  const std::string active_path = (act && !act->is_virtual()) ? act->doc->path() : std::string();
  if (!act || !act->is_virtual()) {
    if (active_path != timeline_path_) {
      timeline_path_ = active_path;
      refresh_timeline();
    }
  }
  refresh_cmake_bar();
  scm_.set_log_active(act && act->is_git_log());
  panel_.set_exit(last_exit_);
  return active_path;
}

void Workspace::draw_sidebar_region(Painter& p, const std::string& active_path) {
  const std::string emphasized_cmake =
      (!zen_ && cmake_bar_.visible) ? cmake_bar_.cmake_lists : std::string();
  sidebar_.draw(p, *theme_, active_path, emphasized_cmake);
  search_view_.draw(p, *theme_);
  scm_.draw(p, *theme_);
  debug_panel_.draw(p, *theme_);
  outline_.draw(p, *theme_);
  remote_panel_.draw(p, *theme_);
}

void Workspace::draw_editor_area_region(Painter& p, bool allow_scroll_blit) {
  if (split_on() && split_h_ && active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
    const double body_h = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
    const double top_h = std::max(0.0, split_y_ - editor_top_ - 1);
    const double bot_h = std::max(0.0, body_h - top_h - 2);
    draw_tab_pane(p, tabs_[static_cast<size_t>(active_)],
                  Rect{editor_x_, editor_top_, content_w(), top_h}, allow_scroll_blit);
    const bool hot = split_drag_ || std::abs(last_y_ - split_y_) <= 6;
    p.fill({editor_x_, split_y_ - 1, content_w(), 4},
           hot ? theme_->accent.with_alpha(0.55) : theme_->hairline);
    draw_tab_pane(p, tabs_[static_cast<size_t>(split_tab_)],
                  Rect{editor_x_, split_y_ + 1, content_w(), bot_h}, allow_scroll_blit);
  } else if (split_on() && active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
    const double body_h = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
    const double left_w = split_x_ - editor_x_ - 1;
    draw_tab_pane(p, tabs_[static_cast<size_t>(active_)],
                  Rect{editor_x_, editor_top_, left_w, body_h}, allow_scroll_blit);
    const bool hot = split_drag_ || std::abs(last_x_ - split_x_) <= 6;
    p.fill({split_x_ - 1, editor_top_, 4, body_h},
           hot ? theme_->accent.with_alpha(0.55) : theme_->hairline);
    const double right_w = std::max(0.0, content_right_ - (split_x_ + 1));
    draw_tab_pane(p, tabs_[static_cast<size_t>(split_tab_)],
                  Rect{split_x_ + 1, editor_top_, right_w, body_h}, allow_scroll_blit);
  } else if (Tab* t = active()) {
    const double body_h = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
    draw_tab_pane(p, *t, Rect{editor_x_, editor_top_, content_w(), body_h}, allow_scroll_blit);
  } else {
    const double body_h = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
    p.fill(Rect{editor_x_, editor_top_, content_w(), body_h}, theme_->window);
    draw_welcome(p);
  }
}

void Workspace::draw_bottom_region(Painter& p) {
  if (zen_) return;
  if (term().visible()) {
    sync_term_focus();
    for (auto& tm : terms_)
      if (tm->visible()) tm->draw(p, *theme_);
    if (term_split_on()) {
      const Rect& left = term().area();
      p.fill(Rect{left.right(), left.y, 1, left.h}, theme_->hairline);
    }
    draw_term_sidebar(p, *theme_);
  } else {
    term_list_hits_.clear();
    panel_.draw(p, *theme_, last_exit_);
  }
  if (debug_out_.visible()) {
    debug_out_.draw(p, *theme_, 0);
    draw_debug_console_input(p);
  }
  if (problems_view_.visible()) {
    refresh_problems();
    problems_view_.draw(p, *theme_);
  }
  if (ports_view_.visible()) ports_view_.draw(p, *theme_);
  draw_repl_input(p);
  draw_bottom_tabs(p, *theme_);
}

void Workspace::draw(Painter& p) {
  const std::string active_path = sync_draw_pre_state(true);
  p.fill(Rect{0, 0, static_cast<double>(w_), static_cast<double>(h_)}, theme_->window);

  const bool chrome = !zen_;  // 禅模式不画菜单栏/标签栏/面包屑/面板
  if (!zen_ && !activity_hidden_) draw_activity(p);
  draw_sidebar_region(p, active_path);
  if (chrome) {
    draw_tabs(p);
    draw_breadcrumbs(p, active());
  }

  draw_editor_area_region(p, false);
  if (md_.visible()) md_.draw(p, *theme_);

  draw_bottom_region(p);
  if (!zen_) {
    draw_ipython_dock(p);
    draw_ipython_completion(p);
  }
  draw_debug_toolbar(p);
  draw_status_bar(p);
  find_.draw(p, *theme_);
  draw_completion(p);
  diff_peek_.draw(p, *theme_);
  ref_popup_.draw(p, *theme_);
  picker_.draw(p, *theme_);
  ctx_.draw(p, *theme_);

  // 菜单栏最后画：展开的下拉要盖住标签栏和编辑区（和真实窗口的层级一致）。
  if (chrome && !native_menu_)
    menu_.draw(p, *theme_, static_cast<double>(w_), static_cast<double>(h_));
  if (chrome) draw_activity_tip(p);
  if ((scm_.visible() || remote_panel_.visible()) && !dialog_.active()) {
    Rect tip_anchor;
    const std::string tip =
        scm_.visible() ? scm_.hover_tip(tip_anchor) : remote_panel_.hover_tip(tip_anchor);
    if (!tip.empty() && !tip_anchor.empty()) {
      UiFontScope ui_font(p);
      const double tlh = p.line_height();
      const double tasc = p.ascent();
      const double tw = p.text_width(tip) + 18.0;
      const double th = tlh + 10.0;
      const double tx =
          std::clamp(tip_anchor.x + (tip_anchor.w - tw) / 2.0, 4.0, std::max(4.0, w_ - tw - 4.0));
      const double ty =
          std::clamp(tip_anchor.bottom() + 4.0, 4.0, std::max(4.0, h_ - th - 4.0));
      const Rect tbox{tx, ty, tw, th};
      draw_soft_shadow(p, tbox, 6.0);
      p.fill_rounded(tbox, 6.0, theme_->elevated);
      p.frame_rounded(tbox, 6.0, theme_->border, 1.0);
      p.text(tx + 9.0, ty + (th - tlh) / 2.0 + tasc, tip, theme_->text_primary);
    }
  }
  draw_toasts(p);
  prompt_.draw(p, *theme_);
  if (dialog_.active()) dialog_.draw(p, *theme_, w_, h_);
  if (!ime_preedit_.empty()) {
    const Tab* act = active();
    const bool ed_ime = act && !act->is_virtual() && !picker_.active() && !find_.active() &&
                        !prompt_.active() && !dialog_.active() && !ctx_.active() &&
                        !menu_.open() && focus_area_ == FocusArea::Editor && !zen_;
    if (!ed_ime) {
      int cx = 0, cy = 0, ch = 0;
      if (ime_caret_rect(cx, cy, ch)) {
        const double pw = p.text_width(ime_preedit_) + 8;
        const double ph = lh_;
        const double px = std::clamp(static_cast<double>(cx), 2.0, std::max(2.0, w_ - pw - 2.0));
        const double py =
            std::clamp(static_cast<double>(cy - ch), 2.0, std::max(2.0, h_ - ph - 2.0));
        p.fill({px, py, pw, ph}, theme_->elevated);
        p.frame({px, py, pw, ph}, theme_->border, 1);
        p.text(px + 4, py + asc_, ime_preedit_, theme_->text_primary);
        p.fill({px + 4, py + ph - 2, pw - 8, 1.5}, theme_->accent);
        const size_t pc =
            std::min(ime_preedit_.size(), static_cast<size_t>(std::max(0, ime_preedit_cursor_)));
        const double pc_x = px + 4 + p.text_width(std::string_view(ime_preedit_).substr(0, pc));
        p.fill({pc_x, py + 2, 2.0, ph - 4}, theme_->accent);
      }
    }
  }

  // 悬停提示仅在编辑区未被命令面板/菜单/浮层遮挡时显示（签名与跳转快捷键提示除外）。
  const bool hover_blocked = dialog_.active() || picker_.active() || prompt_.active() ||
                             ctx_.active() || menu_.open() || ref_popup_.active() ||
                             diff_peek_.active();
  const bool hover_on_editor =
      sig_box_ || peek_show_ || hit_layer_at(last_x_, last_y_) == UiLayer::EditorPane;
  if (!hover_text_.empty() && !hover_blocked && hover_on_editor) {
    UiFontScope ui_font(p);
    std::vector<std::string> lines;
    size_t pos = 0;
    while (pos <= hover_text_.size() && lines.size() < 14) {
      const size_t eol = hover_text_.find('\n', pos);
      std::string line = hover_text_.substr(
          pos, eol == std::string::npos ? std::string::npos : eol - pos);
      while (line.size() > 78) {
        lines.push_back(line.substr(0, 78));
        line = line.substr(78);
        if (lines.size() >= 14) break;
      }
      if (lines.size() < 14) lines.push_back(line);
      if (eol == std::string::npos) break;
      pos = eol + 1;
    }
    double bw = 0;
    for (const std::string& l : lines) bw = std::max(bw, p.text_width(l));
    bw += 24;
    const double extra_gap = lines.size() > 1 ? 6.0 : 0.0;
    const double bh = static_cast<double>(lines.size()) * lh_ + 16 + extra_gap;
    double bx = last_x_ + 14;
    double by = last_y_ + 20;
    if (sig_box_ || peek_show_) {
      if (Tab* st = active()) {
        double cx = 0;
        double cy = 0;
        st->view->cursor_screen(cx, cy);
        bx = editor_x_ + cx + 8;
        by = editor_top_ + cy + 22;
      }
    }
    bx = std::clamp(bx, editor_x_ + 4, std::max(editor_x_ + 4, w_ - bw - 8));
    by = std::clamp(by, static_cast<double>(menu_h()) + 4, std::max(menu_h() + 4.0, h_ - bh - 8));
    hover_box_ = Rect{bx, by, bw, bh};
    // 亮色主题下 elevated 常与白色编辑器同色，弹出说明框抬升成浅灰蓝卡片并加柔和阴影以示区分
    const bool light = is_light_theme(*theme_);
    const int d = std::abs(theme_->elevated.r - theme_->window.r) +
                  std::abs(theme_->elevated.g - theme_->window.g) +
                  std::abs(theme_->elevated.b - theme_->window.b);
    const Color card_bg = d < 18 ? (light ? Color::hex(0xF3F6FA) : Color::hex(0x252932))
                                 : theme_->elevated;
    draw_soft_shadow(p, hover_box_, 8.0);
    p.fill_rounded(hover_box_, 8.0, card_bg);
    p.frame_rounded(hover_box_, 8.0, theme_->border, 1.0);
    double ty = by + 8 + asc_;
    for (size_t i = 0; i < lines.size(); ++i) {
      p.text(bx + 12, ty, lines[i], i == 0 ? theme_->text_primary : theme_->text_secondary);
      ty += lh_;
      if (i == 0 && lines.size() > 1) {
        p.fill(Rect{bx + 10, ty - asc_ + 2, bw - 20, 1.0}, theme_->hairline);
        ty += extra_gap;
      }
    }
  }
  drawn_state_ = current_drawn_state();
  move_ack_valid_ = false;
  overlay_move_dirty_ = false;
  full_repaint_ = false;
  lsp_dirty_ = false;
  dirty_regions_ = kRegNone;
}


Workspace::DrawnState Workspace::current_drawn_state() const {
  DrawnState s;
  s.layout_gen = layout_gen_;
  s.w = w_;
  s.h = h_;
  s.active = active_;
  s.split_tab = split_tab_;
  s.term_active = term_active_;
  s.term_split = term_split_;
  s.sidebar_open = sidebar_open_;
  s.side_tab = static_cast<int>(side_tab_);
  s.panel_visible = panel_visible_;
  s.bottom_tab = (term().visible() ? 1 : 0) | (panel_.visible() ? 2 : 0) |
                 (problems_view_.visible() ? 4 : 0) | (ports_view_.visible() ? 8 : 0) |
                 (debug_out_.visible() ? 16 : 0);
  s.ipython_open = ipython_panel_open_;
  s.term_visible = term().visible();

  std::string hot_scm_tip;
  {
    Rect dummy;
    hot_scm_tip = scm_.visible() ? scm_.hover_tip(dummy)
                                 : (remote_panel_.visible() ? remote_panel_.hover_tip(dummy)
                                                            : std::string());
  }
  s.overlays_open =
      menu_.open() || ctx_.active() || picker_.active() || ref_popup_.active() ||
      diff_peek_.active() || prompt_.active() || find_.active() || dialog_.active() ||
      tip_activity_ >= 0 || sig_box_ || peek_show_ || md_.visible() || comp_.active ||
      ipy_comp_active_ || !hover_text_.empty() || !toasts_.empty() || !ime_preedit_.empty() ||
      !hot_scm_tip.empty();
  {
    uint64_t oh = rev_mix(0, static_cast<uint64_t>(tip_activity_ + 1));
    oh = rev_mix(oh, toasts_.size());
    for (const Toast& toast : toasts_) oh = rev_mix_str(oh, toast.text);
    oh = rev_mix_str(oh, hover_text_);
    oh = rev_mix_str(oh, hot_scm_tip);
    oh = rev_mix_str(oh, ime_preedit_);
    oh = rev_mix(oh, sig_box_ ? 1u : 0u);
    oh = rev_mix(oh, peek_show_ ? 1u : 0u);
    oh = rev_mix(oh, ctx_.active() ? 1u : 0u);
    if (picker_.active()) oh = rev_mix_str(oh, picker_.title());
    s.overlay_rev = oh;
  }

  // 各区域完全自报版本号，Workspace 不再探测或枚举子控件私有字段，避免新旧面板状态漏记。
  s.menu_rev = menu_.revision();
  {
    uint64_t h = rev_mix(0, debug_active_ ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(hot_debug_toolbar_));
    h = rev_mix_double(h, debug_toolbar_off_x_);
    h = rev_mix_double(h, debug_toolbar_off_y_);
    s.debug_toolbar_rev = h;
  }
  {
    uint64_t h = rev_mix(0, static_cast<uint64_t>(hot_activity_));
    h = rev_mix(h, scm_.change_count());
    h = rev_mix(h, remote_connected_ ? 1u : 0u);
    h = rev_mix(h, sidebar_open_ ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(side_tab_));
    h = rev_mix(h, ipython_panel_open_ ? 1u : 0u);
    h = rev_mix(h, term().visible() ? 1u : 0u);
    s.activity_rev = h;
  }

  {
    uint64_t h = rev_mix(0, static_cast<uint64_t>(side_tab_));
    h = rev_mix(h, sidebar_focused() ? 1u : 0u);
    switch (side_tab_) {
      case SideTab::Explorer:
        h = rev_mix(h, sidebar_.revision());
        if (const Tab* t = active(); t && t->doc) h = rev_mix_str(h, t->doc->path());
        h = rev_mix_str(h, active_cmake_lists_);
        break;
      case SideTab::Search:
        h = rev_mix(h, search_view_.revision());
        break;
      case SideTab::Scm:
        h = rev_mix(h, scm_.revision());
        break;
      case SideTab::Debug:
        h = rev_mix(h, debug_panel_.revision());
        break;
      case SideTab::Outline:
        h = rev_mix(h, outline_.revision());
        break;
      case SideTab::Remote:
        h = rev_mix(h, remote_panel_.revision());
        break;
    }
    s.sidebar_rev = h;
    s.sidebar_animating =
        sidebar_open_ && !zen_ &&
        ((side_tab_ == SideTab::Explorer && sidebar_.animating()) ||
         (side_tab_ == SideTab::Search && search_view_.animating()) ||
         (side_tab_ == SideTab::Scm && scm_.animating()) ||
         (side_tab_ == SideTab::Outline && outline_.animating()) ||
         (side_tab_ == SideTab::Debug && debug_panel_.animating()) ||
         (side_tab_ == SideTab::Remote && remote_panel_.animating()));
  }

  {
    uint64_t h = rev_mix(0, tabs_.size());
    h = rev_mix(h, static_cast<uint64_t>(active_));
    h = rev_mix(h, static_cast<uint64_t>(split_tab_));
    h = rev_mix(h, focus_right_ ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(hot_tab_));
    // 鼠标在同一个标签内滑进/滑出 × 关闭按钮或分屏按钮时，hot_tab_ 不变，
    // 必须把这两个子按钮的悬停态混入 tabs_rev，否则保留式渲染会跳过重绘导致 hover 消失。
    int hot_close_tab = -1;
    if (hot_tab_ >= 0 && hot_tab_ < static_cast<int>(tabs_.size()) &&
        inside(tab_viewport_, last_x_, last_y_)) {
      const Rect& tb = tabs_[static_cast<size_t>(hot_tab_)].box;
      const Rect cb{tb.right() - 25.0, tb.y + (tb.h - 20.0) / 2.0, 20.0, 20.0};
      if (inside(cb, last_x_, last_y_)) hot_close_tab = hot_tab_;
    }
    h = rev_mix(h, static_cast<uint64_t>(hot_close_tab));
    h = rev_mix(h, (!split_btn_.empty() && inside(split_btn_, last_x_, last_y_)) ? 1u : 0u);
    h = rev_mix(h, tab_wrap_ ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(tab_rows_));
    h = rev_mix_double(h, tab_scroll_);
    for (const Tab& tb : tabs_) {
      if (tb.content) {
        h = rev_mix_str(h, tb.content->title());
        h = rev_mix(h, tb.content->is_dirty() ? 1u : 0u);
      }
      if (tb.view) h = rev_mix(h, static_cast<uint64_t>(tb.view->lang()));
    }
    s.tabs_rev = h;
  }

  const Tab* act = active();
  if (act && act->content) {
    s.active_content_rev = rev_mix(act->content->content_revision(),
                                   act->content->is_dirty() ? 1u : 0u);
    s.active_scroll_rev = act->content->scroll_revision();
    s.active_animating = act->content->animating();

    uint64_t bh = rev_mix(0, static_cast<uint64_t>(hot_breadcrumb_));
    bh = rev_mix_str(bh, act->content->breadcrumb_title());
    if (act->doc) bh = rev_mix_str(bh, act->doc->path());
    if (!act->is_virtual()) bh = rev_mix(bh, s.active_content_rev);
    s.breadcrumbs_rev = bh;
  } else {
    s.active_content_rev = rev_mix(static_cast<uint64_t>(welcome_hover_), recent_paths_.size());
    s.active_scroll_rev = 0;
    s.active_animating = false;
    s.breadcrumbs_rev = static_cast<uint64_t>(hot_breadcrumb_);
  }

  if (split_on() && split_tab_ >= 0 && split_tab_ < static_cast<int>(tabs_.size())) {
    const Tab& st = tabs_[static_cast<size_t>(split_tab_)];
    if (st.content) {
      s.split_rev = rev_mix(st.content->revision(), st.content->is_dirty() ? 1u : 0u);
      s.split_animating = st.content->animating();
    }
  }

  {
    uint64_t h = rev_mix(0, static_cast<uint64_t>(hot_bottom_hit_));
    h = rev_mix(h, static_cast<uint64_t>(hot_term_row_));
    h = rev_mix(h, static_cast<uint64_t>(focus_area_));
    if (term().visible()) {
      h = rev_mix(h, term().ui_revision());
      h = rev_mix(h, terms_.size());
      if (term_split_on() && term_split_ >= 0 && term_split_ < static_cast<int>(terms_.size())) {
        h = rev_mix(h, terms_[static_cast<size_t>(term_split_)]->ui_revision());
      }
    }
    if (panel_.visible()) {
      h = rev_mix(h, panel_.revision());
      h = rev_mix(h, static_cast<uint64_t>(last_exit_));
    }
    if (problems_view_.visible()) h = rev_mix(h, problems_view_.revision());
    if (ports_view_.visible()) h = rev_mix(h, ports_view_.revision());
    if (debug_out_.visible()) {
      h = rev_mix(h, debug_out_.revision());
      h = rev_mix(h, repl_focused() ? 1u : 0u);
      h = rev_mix(h, debug_console_focused() ? 1u : 0u);
      h = rev_mix_str(h, repl_input_);
    }
    s.bottom_rev = h;
    s.bottom_animating =
        (problems_view_.visible() && problems_view_.animating()) ||
        (ports_view_.visible() && ports_view_.animating());
  }

  if (ipython_panel_open_) {
    uint64_t h = rev_mix(0, static_cast<uint64_t>(hot_ipython_btn_));
    h = rev_mix(h, ipython_data_visible_ ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(focus_area_));
    if (data_panel_.visible()) h = rev_mix(h, data_panel_.revision());
    if (ipython_term_) h = rev_mix(h, ipython_term_->ui_revision());
    s.ipython_rev = h;
  }

  {
    uint64_t h = s.active_content_rev;
    if (act && act->content) h = rev_mix_str(h, act->content->status_info());
    const bool hot_git =
        !status_git_rect_.empty() && inside(status_git_rect_, last_x_, last_y_);
    h = rev_mix(h, hot_git ? 1u : 0u);
    int hot_hit_idx = -1;
    for (size_t hi = 0; hi < status_bar_hits_.size(); ++hi) {
      const StatusBarHit& sb = status_bar_hits_[hi];
      if (!sb.rect.empty() && last_x_ >= sb.rect.x - sb.pad_x &&
          last_x_ <= sb.rect.right() + sb.pad_x && last_y_ >= sb.rect.y &&
          last_y_ <= sb.rect.bottom()) {
        hot_hit_idx = static_cast<int>(hi);
        break;
      }
    }
    h = rev_mix(h, static_cast<uint64_t>(hot_hit_idx + 1));
    h = rev_mix(h, csv_active() ? 1u : 0u);
    h = rev_mix(h, static_cast<uint64_t>(hot_status_cmake_));
    h = rev_mix_str(h, remote_label_);
    h = rev_mix_str(h, remote_progress_);
    h = rev_mix_str(h, remote_busy_msg_);
    h = rev_mix(h, remote_connected_ ? 1u : 0u);
    h = rev_mix(h, remote_reconnecting_ ? 1u : 0u);
    h = rev_mix_str(h, scm_.branch());
    h = rev_mix(h, scm_.change_count());
    h = rev_mix_str(h, python_bar_text_);
    h = rev_mix_str(h, active_cmake_lists_);
    h = rev_mix(h, cmake_bar_.visible ? 1u : 0u);
    h = rev_mix_str(h, cmake_bar_.build_type);
    h = rev_mix_str(h, cmake_bar_.build_target);
    h = rev_mix_str(h, cmake_bar_.target);
    s.status_rev = h;
  }

  return s;
}


void Workspace::draw_tab_pane(Painter& p, Tab& t, const Rect& pane, bool allow_scroll_blit) {
  if (t.deferred_remote && !t.is_pdf()) {
    p.fill(pane, theme_->window);
    UiFontScope ui_font(p);
    const std::string msg =
        t.deferred_loading ? ("正在从远端加载 " + ws_filename(t.doc->path()) + "…")
                           : "切到此标签页时将从远端按需加载该文件";
    const double tw = p.text_width(msg);
    p.text(pane.x + std::max(12.0, (pane.w - tw) * 0.5),
           pane.y + pane.h * 0.5 + asc_ * 0.4, msg, theme_->text_secondary);
    return;
  }
  if (t.content) {
    t.content->set_metrics(adv_, adv_wide_, lh_, asc_);
    t.content->draw(p, *theme_, pane, allow_scroll_blit);
  }
}


bool Workspace::draw_retained(Painter& p, FrameUpdate& update_out) {
  update_out = FrameUpdate{};
  const DrawnState cur = current_drawn_state();

  unsigned regs = dirty_regions_;
  if (cur.menu_rev != drawn_state_.menu_rev) regs |= kRegMenu;
  if (cur.activity_rev != drawn_state_.activity_rev) regs |= kRegActivity;
  if (cur.sidebar_rev != drawn_state_.sidebar_rev ||
      cur.sidebar_animating || drawn_state_.sidebar_animating) {
    regs |= kRegSidebar;
  }
  if (cur.tabs_rev != drawn_state_.tabs_rev) regs |= kRegTabs;
  if (cur.breadcrumbs_rev != drawn_state_.breadcrumbs_rev) regs |= kRegBreadcrumbs;
  if (cur.active_content_rev != drawn_state_.active_content_rev ||
      cur.active_scroll_rev != drawn_state_.active_scroll_rev ||
      cur.active_animating || drawn_state_.active_animating) {
    regs |= (split_on() && focus_right_) ? kRegSplit : kRegEditor;
  }
  if (cur.split_rev != drawn_state_.split_rev ||
      cur.split_animating || drawn_state_.split_animating) {
    regs |= kRegSplit;
  }
  if (cur.bottom_rev != drawn_state_.bottom_rev ||
      cur.bottom_animating || drawn_state_.bottom_animating) {
    regs |= kRegBottom;
  }
  if (cur.ipython_rev != drawn_state_.ipython_rev) regs |= kRegIpython;
  if (cur.status_rev != drawn_state_.status_rev) regs |= kRegStatus;
  if ((regs & (kRegEditor | kRegSplit)) && sidebar_open_ && side_tab_ == SideTab::Outline &&
      cur.active_content_rev != drawn_state_.active_content_rev) {
    regs |= kRegSidebar;
  }

  const bool structural_same =
      !full_repaint_ && !lsp_dirty_ && !zen_ && !cur.overlays_open &&
      !drawn_state_.overlays_open && cur.overlay_rev == drawn_state_.overlay_rev &&
      cur.debug_toolbar_rev == drawn_state_.debug_toolbar_rev &&
      cur.layout_gen == drawn_state_.layout_gen &&
      cur.w == drawn_state_.w && cur.h == drawn_state_.h && cur.active == drawn_state_.active &&
      cur.split_tab == drawn_state_.split_tab && cur.term_active == drawn_state_.term_active &&
      cur.term_split == drawn_state_.term_split &&
      cur.sidebar_open == drawn_state_.sidebar_open && cur.side_tab == drawn_state_.side_tab &&
      cur.panel_visible == drawn_state_.panel_visible &&
      cur.bottom_tab == drawn_state_.bottom_tab && cur.term_visible == drawn_state_.term_visible &&
      cur.ipython_open == drawn_state_.ipython_open;

  // 仅当全部区域均无变化时，才走底层终端 PTY 输出增量刷新（或无终端直接零绘制返回）。
  if (structural_same && regs == kRegNone) {
    if (term().visible() && !term_split_on()) {
      sync_term_focus();
      Rect dmg;
      if (!term().draw_incremental(p, *theme_, dmg) || dmg.empty()) return false;
      update_out.bounds = dmg;
      update_out.dirty_rects.push_back(dmg);
      return true;
    }
    return false;
  }

  // 仅单栏支持增量平移的标签页发生纯视口滚动时，跳过其他区域陪跑并输出 scroll_blit 增量更新。
  const double eh = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
  const Rect editor_pane{editor_x_, editor_top_, std::max(0.0, content_w()), eh};
  Tab* act_tab = active();
  const bool only_active_scroll_blit =
      structural_same && !debug_active_ && !md_.visible() && cur.split_tab < 0 &&
      (regs & ~kRegEditor) == 0 && (regs & kRegEditor) != 0 &&
      cur.active_content_rev == drawn_state_.active_content_rev &&
      (cur.active_scroll_rev != drawn_state_.active_scroll_rev ||
       cur.active_animating || drawn_state_.active_animating) &&
      act_tab && act_tab->content && act_tab->content->supports_scroll_blit();
  if (only_active_scroll_blit) {
    draw_tab_pane(p, *act_tab, editor_pane, true);
    const FrameUpdate& local = act_tab->content->last_frame_update();
    if (local.empty()) {
      drawn_state_ = cur;
      dirty_regions_ = kRegNone;
      return false;
    }
    update_out.bounds = editor_pane;
    if (local.has_scroll && !local.scroll_rect.empty()) {
      update_out.has_scroll = true;
      update_out.scroll_dy = local.scroll_dy;
      update_out.scroll_rect = Rect{
          editor_pane.x + local.scroll_rect.x, editor_pane.y + local.scroll_rect.y,
          std::min(local.scroll_rect.w, editor_pane.w - local.scroll_rect.x),
          std::min(local.scroll_rect.h, editor_pane.h - local.scroll_rect.y)};
    }
    for (const Rect& lr : local.dirty_rects) {
      if (lr.empty()) continue;
      const Rect shifted{editor_pane.x + lr.x, editor_pane.y + lr.y,
                         std::min(lr.w, std::max(0.0, editor_pane.w - lr.x)),
                         std::min(lr.h, std::max(0.0, editor_pane.h - lr.y))};
      if (!shifted.empty()) update_out.dirty_rects.push_back(shifted);
    }
    if (!update_out.has_scroll && update_out.dirty_rects.empty()) {
      update_out.dirty_rects.push_back(editor_pane);
    }
    drawn_state_ = cur;
    move_ack_valid_ = false;
    overlay_move_dirty_ = false;
    dirty_regions_ = kRegNone;
    return true;
  }

  // 分区域保留绘制：按区域版本号差异只重绘真正变化的功能区，支持设置页/图片/IPython 等与终端共存。
  const bool can_partial_regions = structural_same && !debug_active_ && !md_.visible();
  if (can_partial_regions) {
    const std::string active_path = sync_draw_pre_state(false);
    const auto add_dirty_rect = [&](const Rect& r) {
      if (r.empty()) return;
      update_out.dirty_rects.push_back(r);
      if (update_out.bounds.empty()) {
        update_out.bounds = r;
      } else {
        const double x0 = std::min(update_out.bounds.x, r.x);
        const double y0 = std::min(update_out.bounds.y, r.y);
        const double x1 = std::max(update_out.bounds.right(), r.right());
        const double y1 = std::max(update_out.bounds.bottom(), r.bottom());
        update_out.bounds = Rect{x0, y0, x1 - x0, y1 - y0};
      }
    };

    const double wb = work_bottom();
    const double top_menu_h = menu_h();
    if ((regs & kRegMenu) && !zen_ && !native_menu_ && !menu_.open() && menu_h() > 0) {
      const Rect mr{0.0, 0.0, static_cast<double>(w_), menu_h()};
      p.save();
      p.clip(mr);
      menu_.draw(p, *theme_, static_cast<double>(w_), static_cast<double>(h_));
      p.restore();
      add_dirty_rect(mr);
    }
    if ((regs & kRegActivity) && !activity_hidden_) {
      const Rect ar{activity_left(), top_menu_h, kActivityW, std::max(0.0, wb - top_menu_h)};
      p.save();
      p.clip(ar);
      draw_activity(p);
      p.restore();
      add_dirty_rect(ar);
    }
    if ((regs & kRegSidebar) && sidebar_open_) {
      const double sw = std::clamp(side_w_, Sidebar::kMinWidth, Sidebar::kMaxWidth);
      const double sl = sidebar_right_ ? (activity_hidden_ ? w_ - sw : activity_left() - sw)
                                       : (activity_hidden_ ? 0.0 : kActivityW);
      const Rect sr{sl, top_menu_h, sw, std::max(0.0, wb - top_menu_h)};
      p.save();
      p.clip(sr);
      draw_sidebar_region(p, active_path);
      p.restore();
      add_dirty_rect(sr);
    }
    if (regs & kRegTabs) {
      const Rect tr{editor_x_, top_menu_h, content_w(), tab_h()};
      p.save();
      p.clip(tr);
      draw_tabs(p);
      p.restore();
      add_dirty_rect(tr);
    }
    if (regs & kRegBreadcrumbs) {
      const Rect br{editor_x_, top_menu_h + tab_h(), content_w(), breadcrumb_h()};
      if (!br.empty()) {
        p.save();
        p.clip(br);
        draw_breadcrumbs(p, active());
        p.restore();
        add_dirty_rect(br);
      }
    }
    if (regs & (kRegEditor | kRegSplit)) {
      if (split_on() && active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
        const Rect p_left =
            split_h_ ? Rect{editor_x_, editor_top_, content_w(),
                            std::max(0.0, split_y_ - editor_top_ - 1)}
                     : Rect{editor_x_, editor_top_, split_x_ - editor_x_ - 1, eh};
        const Rect p_right =
            split_h_
                ? Rect{editor_x_, split_y_ + 1, content_w(),
                       std::max(0.0, eh - p_left.h - 2)}
                : Rect{split_x_ + 1, editor_top_,
                       std::max(0.0, content_right_ - (split_x_ + 1)), eh};
        if (regs & kRegEditor) {
          p.save();
          p.clip(p_left);
          draw_tab_pane(p, tabs_[static_cast<size_t>(active_)], p_left, false);
          p.restore();
          add_dirty_rect(p_left);
        }
        if (regs & kRegSplit) {
          p.save();
          p.clip(p_right);
          draw_tab_pane(p, tabs_[static_cast<size_t>(split_tab_)], p_right, false);
          p.restore();
          add_dirty_rect(p_right);
        }
      } else {
        p.save();
        p.clip(editor_pane);
        draw_editor_area_region(p, false);
        p.restore();
        add_dirty_rect(editor_pane);
      }
    }
    if (regs & kRegBottom) {
      const Rect bmr = panel_box();
      if (!bmr.empty()) {
        p.save();
        p.clip(bmr);
        p.fill(bmr, theme_->window);
        draw_bottom_region(p);
        p.restore();
        add_dirty_rect(bmr);
      }
    } else if (term().visible() && !term_split_on()) {
      // 滚设置/改代码时后台终端若有 PTY 输出，同步刷新其脏行避免延后到下一帧。
      sync_term_focus();
      Rect term_dmg;
      if (term().draw_incremental(p, *theme_, term_dmg) && !term_dmg.empty()) {
        add_dirty_rect(term_dmg);
      }
    }
    if ((regs & kRegIpython) && ipython_panel_open_ && !ipython_dock_rect_.empty()) {
      p.save();
      p.clip(ipython_dock_rect_);
      draw_ipython_dock(p);
      p.restore();
      add_dirty_rect(ipython_dock_rect_);
    }
    if ((regs & kRegStatus) && win_status_h() > 0) {
      const Rect str{0.0, wb, static_cast<double>(w_), win_status_h()};
      p.save();
      p.clip(str);
      draw_status_bar(p);
      p.restore();
      add_dirty_rect(str);
    }

    drawn_state_ = current_drawn_state();
    move_ack_valid_ = false;
    overlay_move_dirty_ = false;
    dirty_regions_ = kRegNone;
    return !update_out.empty();
  }

  draw(p);
  if (cur.overlays_open) {
    // 有弹出层盖在编辑器上方时，下帧不能直接把被遮住的像素 scroll_copy 平移。
    for (Tab& t : tabs_) {
      if (t.view) t.view->invalidate_scroll_cache();
    }
  }
  const Rect full_dmg{0, 0, static_cast<double>(w_), static_cast<double>(h_)};
  update_out.bounds = full_dmg;
  update_out.dirty_rects.push_back(full_dmg);
  return true;
}

bool Workspace::draw_retained(Painter& p, Rect& damage_out) {
  FrameUpdate upd;
  if (!draw_retained(p, upd)) {
    damage_out = Rect{};
    return false;
  }
  damage_out = upd.bounds;
  return true;
}


std::vector<Workspace::BreadcrumbItem> Workspace::breadcrumb_items(Tab* t) const {
  std::vector<BreadcrumbItem> items;
  if (!t) return items;
  if (t->is_virtual() && t->content) {
    items.push_back({t->content->breadcrumb_title(), "", -1, false, false});
    return items;
  }
  const std::string full = ws_abs(t->doc->path());
  const std::string base = !full.empty() ? root_for(full) : root_dir_;
  if (!full.empty() && !base.empty() && ws_inside(full, base)) {
    const std::string rel = ws_rel(full, base);
    if (!rel.empty() && rel != "." && rel.rfind("..", 0) != 0) {
      std::string acc = base;
      const size_t last_sep = rel.find_last_of("/\\");
      const std::string parent_rel = last_sep == std::string::npos ? std::string() : rel.substr(0, last_sep);
      size_t pos = 0;
      while (pos < parent_rel.size()) {
        size_t next = parent_rel.find_first_of("/\\", pos);
        if (next == std::string::npos) next = parent_rel.size();
        const std::string seg = parent_rel.substr(pos, next - pos);
        pos = next + 1;
        if (seg.empty() || seg == ".") continue;
        acc = ws_join(acc, seg);
        items.push_back({seg, acc, -1, false, false});
      }
    }
  }
  const std::string fname = t->doc->name().empty() ? "未命名" : t->doc->name();
  items.push_back({fname, full, -1, true, false});
  for (const auto& crumb : t->view->breadcrumb()) {
    if (!crumb.name.empty()) items.push_back({crumb.name, "", crumb.row, false, true});
  }
  return items;
}


/// 空工作区时的欢迎屏：品牌行 + 开始动作 + 最近文件 + 底部快捷键提示。
/// 只有一种字号，靠间距、颜色和强调条分层；行内右侧对齐快捷键。
void Workspace::draw_welcome(Painter& p) {
  UiFontScope ui_font(p);
  welcome_hits_.clear();
  const Theme& t = *theme_;
  const double lh = p.line_height();
  const double asc = p.ascent();
  const double cw = content_w();
  const double body_h = std::max(0.0, work_bottom() - editor_top_ - bottom_h_);
  const bool two_col = cw >= 780.0;
  const double total_w = std::clamp(cw - 96.0, 320.0, two_col ? 920.0 : 640.0);
  const double x0 = editor_x_ + std::max(32.0, (cw - total_w) / 2.0);
  const double col_w = two_col ? std::floor((total_w - 48.0) * 0.52) : total_w;
  const double right_x = x0 + col_w + 48.0;
  const double right_w = std::max(180.0, total_w - col_w - 48.0);
  double y = editor_top_ + std::max(44.0, (body_h - 460.0) * 0.42);

  // 顶部标题区：复刻 VS Code 欢迎页的克制排版（主标题 + 副标题，无突兀色条）
  p.text(x0, y + asc, "Quanta", t.text_primary);
  p.text(x0, y + lh + 4 + asc, "原生代码编辑器 · C++ / Python / IPython", t.text_tertiary);
  const double start_y = y + lh * 2.0 + 26.0;
  y = start_y;

  auto section = [&](double sx, double& sy, const char* name) {
    p.text(sx, sy + asc, name, t.text_primary);
    sy += lh + 10.0;
  };
  auto action_row = [&](const char* glyph, const std::string& label, const std::string& accel,
                        int id) {
    const Rect row{x0 - 8, y - 3, col_w + 16, lh + 8};
    const bool hot = welcome_hover_ == id;
    if (hot) p.fill_rounded(row, 6, ui_hover(t));
    p.text(x0, y + asc, glyph, t.accent);
    const double icon_gap = std::max(22.0, p.icon_width(glyph, asc) + 8.0);
    p.text(x0 + icon_gap, y + asc, label, t.accent);
    if (!accel.empty()) {
      p.text(x0 + col_w - p.text_width(accel), y + asc, accel, t.text_tertiary);
    }
    welcome_hits_.push_back({row, id});
    y += lh + 8.0;
  };

  section(x0, y, "开始");
  action_row("\uf35c", "新建文件", "Ctrl+N", 1);
  action_row("\uf3d7", "打开文件…", "Ctrl+O", 2);
  action_row("\uf3d1", "打开文件夹…", "Ctrl+K Ctrl+O", 3);
  action_row("\uf749", "连接远端 SSH…", "", 5);
  action_row("\uf5bd", "显示所有命令…", "Ctrl+Shift+P", 4);
  y += 18.0;

  section(x0, y, "最近");
  int shown = 0;
  if (!is_remote()) {
    for (size_t i = 0; i < recent_workspaces_.size() && shown < 5; ++i) {
      const std::string& dir = recent_workspaces_[i];
      if (dir.empty() || (!root_dir_.empty() && same_path(dir, root_dir_))) continue;
      std::string name = ws_filename(dir);
      if (name.empty()) name = dir;
      const int id = 200 + static_cast<int>(i);
      const Rect row{x0 - 8, y - 3, col_w + 16, lh + 8};
      const bool hot = welcome_hover_ == id;
      if (hot) p.fill_rounded(row, 6, ui_hover(t));
      p.text(x0, y + asc, name, t.accent);
      const double avail = col_w - p.text_width(name) - 18.0;
      std::string shown_dir = dir;
      while (!shown_dir.empty() && p.text_width(shown_dir) > avail)
        shown_dir = shown_dir.substr(core::utf8_next(shown_dir, 0));
      if (!shown_dir.empty())
        p.text(x0 + p.text_width(name) + 14.0, y + asc, shown_dir, t.text_tertiary);
      welcome_hits_.push_back({row, id});
      y += lh + 8.0;
      ++shown;
    }
  }
  const std::vector<std::string> recents = recent_file_list();
  for (size_t i = 0; i < recents.size() && shown < 6; ++i) {
    const std::string name = ws_filename(recents[i]);
    const int id = 100 + static_cast<int>(i);
    const Rect row{x0 - 8, y - 3, col_w + 16, lh + 8};
    const bool hot = welcome_hover_ == id;
    if (hot) p.fill_rounded(row, 6, ui_hover(t));
    p.text(x0, y + asc, name, t.accent);
    const double avail = col_w - p.text_width(name) - 18.0;
    std::string dir = ws_parent(recents[i]);
    while (!dir.empty() && p.text_width(dir) > avail) dir = dir.substr(core::utf8_next(dir, 0));
    if (!dir.empty()) p.text(x0 + p.text_width(name) + 14.0, y + asc, dir, t.text_tertiary);
    welcome_hits_.push_back({row, id});
    y += lh + 8.0;
    ++shown;
  }
  if (shown == 0) {
    p.text(x0, y + asc, "暂无最近打开的工作区或文件", t.text_tertiary);
    y += lh + 8.0;
  }

  if (two_col) {
    double ry = start_y;
    section(right_x, ry, "快速上手");
    struct GuideCard {
      const char* glyph;
      const char* title;
      const char* desc;
      int id;
    };
    static const std::string kLspGuideDesc =
        "内置 clangd / " + core::python_lsp_auto_order_text(" / ") + " 与 F5 断点调试";
    static const GuideCard kGuides[] = {
        {"\uf3f2", "C++ / Python 开发闭环", kLspGuideDesc.c_str(), 4},
        {"\uf749", "OpenSSH 远程开发", "直连远端 Linux 工程，本地 120Hz 绘制不卡顿", 5},
        {"\uf5ea", "终端 · IPython · Git 图谱", "libghostty-vt 终端、交互式数据面板与 Rebased 提交图", 4},
    };
    const double card_h = lh * 2.0 + 22.0;
    for (const GuideCard& g : kGuides) {
      Rect card{right_x, ry, right_w, card_h};
      p.fill_rounded(card, 8.0, t.panel);
      p.frame_rounded(card, 8.0, t.border, 1.0);
      p.text(card.x + 14.0, card.y + 10.0 + asc, g.glyph, t.accent);
      const double tx = card.x + 14.0 + std::max(22.0, p.icon_width(g.glyph, asc) + 8.0);
      p.save();
      p.clip(Rect{tx, card.y, std::max(20.0, card.right() - 12.0 - tx), card.h});
      p.text(tx, card.y + 10.0 + asc, g.title, t.text_primary);
      p.text(tx, card.y + 12.0 + lh + asc, g.desc, t.text_tertiary);
      p.restore();
      ry += card_h + 10.0;
    }
    y = std::max(y, ry);
  }

  const std::string tip = "F5 调试 · Ctrl+F5 运行 · Ctrl+Alt+Enter 发送到 IPython · Ctrl+` 终端";
  p.text(x0, y + 18.0 + asc, tip, t.text_tertiary);
}


void Workspace::welcome_activate(int id) {
  switch (id) {
    case 1: new_blank(); break;
    case 2: show_open_dialog(); break;
    case 3: show_open_folder(); break;
    case 4: show_commands(); break;
    case 5: open_remote_sidebar(); break;
    default: {
      if (id >= 200) {
        const size_t idx = static_cast<size_t>(id - 200);
        if (idx < recent_workspaces_.size()) open_folder(recent_workspaces_[idx]);
        break;
      }
      const size_t idx = static_cast<size_t>(id - 100);
      const std::vector<std::string> recents = recent_file_list();
      if (idx < recents.size()) open_or_focus(recents[idx]);
      break;
    }
  }
}


void Workspace::draw_breadcrumbs(Painter& p, Tab* t) {
  breadcrumb_hits_.clear();
  const double bh = breadcrumb_h();
  if (bh <= 0) return;
  UiCompactScope compact(p);
  const double top = menu_h() + tab_h();
  const double width = content_w();
  p.fill(Rect{editor_x_, top, width, bh}, theme_->window);
  p.fill(Rect{editor_x_, top, width, 1}, theme_->hairline);
  p.fill(Rect{editor_x_, editor_top_ - 1, width, 1}, theme_->hairline);
  if (!t || width <= 24.0) return;

  std::vector<BreadcrumbItem> items = breadcrumb_items(t);
  if (items.empty()) return;

  const double slh = p.compact_line_height();
  const double sasc = p.compact_ascent();
  const double sep_w = p.text_width("›");
  const double sep_gap = 5.0;
  const double icon_pad = 5.0;
  auto item_width = [&](const BreadcrumbItem& it) {
    double w = p.text_width(it.label);
    if (it.is_file) {
      const IconStyle fi = icon_for(it.label);
      w += p.text_width(fi.glyph) + icon_pad;
    } else if (it.is_symbol) {
      w += p.text_width("\uf362") + icon_pad;
    }
    return w;
  };
  auto total_width = [&](size_t start_idx, bool with_ellipsis) {
    double total = with_ellipsis ? (p.text_width("…") + sep_gap * 2.0 + sep_w) : 0.0;
    for (size_t i = start_idx; i < items.size(); ++i) {
      total += item_width(items[i]);
      if (i + 1 < items.size()) total += sep_gap * 2.0 + sep_w;
    }
    return total;
  };

  size_t start_idx = 0;
  bool with_ellipsis = false;
  const double avail_w = std::max(40.0, width - 24.0);
  while (start_idx + 1 < items.size() && !items[start_idx].is_file &&
         !items[start_idx].is_symbol && total_width(start_idx, with_ellipsis) > avail_w) {
    with_ellipsis = true;
    ++start_idx;
  }

  p.save();
  p.clip(Rect{editor_x_ + 4.0, top + 1.0, std::max(0.0, width - 8.0), std::max(0.0, bh - 2.0)});
  const double baseline = top + (bh - slh) / 2.0 + sasc;
  const double pill_h = std::max(16.0, std::min(bh - 4.0, slh + 4.0));
  const double pill_y = top + (bh - pill_h) / 2.0;
  double x = editor_x_ + 12.0;

  if (with_ellipsis) {
    p.text(x, baseline, "…", theme_->text_tertiary);
    x += p.text_width("…");
    p.text(x + sep_gap, baseline, "›", theme_->text_tertiary);
    x += sep_gap * 2.0 + sep_w;
  }

  for (size_t i = start_idx; i < items.size(); ++i) {
    const BreadcrumbItem& it = items[i];
    const bool last = i + 1 == items.size();
    const double iw = item_width(it);
    const Rect hit_rc{x - 4.0, pill_y, iw + 8.0, pill_h};
    const int hit_idx = static_cast<int>(breadcrumb_hits_.size());
    if (hit_idx == hot_breadcrumb_) {
      p.fill_rounded(hit_rc, 4.0, ui_hover(*theme_));
    }
    double cx = x;
    if (it.is_file) {
      const IconStyle fi = icon_for(it.label);
      p.text(cx, baseline, fi.glyph, Color::hex(fi.color));
      cx += p.text_width(fi.glyph) + icon_pad;
    } else if (it.is_symbol) {
      p.text(cx, baseline, "\uf362", theme_->accent.with_alpha(0.85));
      cx += p.text_width("\uf362") + icon_pad;
    }
    const Color fg = (last || hit_idx == hot_breadcrumb_) ? theme_->text_primary
                     : it.is_file                         ? theme_->text_secondary
                                                          : theme_->text_tertiary;
    p.text(cx, baseline, it.label, fg);
    breadcrumb_hits_.push_back(BreadcrumbHit{hit_rc, it.path, it.row, it.is_file});
    x += iw;
    if (!last) {
      p.text(x + sep_gap, baseline, "›", theme_->text_tertiary);
      x += sep_gap * 2.0 + sep_w;
    }
  }
  p.restore();
}


double Workspace::activity_left() const {
  if (zen_ || activity_hidden_) return 0.0;
  return sidebar_right_ ? static_cast<double>(w_) - kActivityW : 0.0;
}


void Workspace::draw_activity(Painter& p) {
  UiFontScope ui_font(p);
  const Theme& t = *theme_;
  const double ax = activity_left();
  const double wb = work_bottom();
  p.fill(Rect{ax, menu_h(), kActivityW, std::max(0.0, wb - menu_h())}, t.sidebar);
  p.fill(Rect{sidebar_right_ ? ax : kActivityW - 1, menu_h(), 1, std::max(0.0, wb - menu_h())},
         t.border);
  // 图标字体是 1 em 见方的设计框，比 Nerd Font 的 0.6 em 大一截；活动栏按 22 px 画。
  static const char* kGlyphs[4] = {"\uf3d8", "\uf52a", "\uf69d", "\uf1dc"};
  constexpr double kIconSize = 22;
  const bool on[6] = {sidebar_.visible(),           search_view_.visible(), scm_.visible(),
                      debug_panel_.visible(),       ipython_panel_open_ && !zen_,
                      remote_panel_.visible()};
  for (int i = 0; i < 6; ++i) {
    const double y = menu_h() + 8 + i * 46;
    activity_boxes_[i] = Rect{ax, y, kActivityW, 46};
    const Rect& b = activity_boxes_[i];
    if (i == hot_activity_) p.fill(b, ui_hover(t));
    if (on[i]) {
      p.fill(Rect{sidebar_right_ ? b.x + b.w - 2 : b.x, b.y + 8, 2, b.h - 16}, t.accent);
      p.fill(Rect{b.x, b.y, b.w, b.h}, ui_active_row(t));
    }
    const Color fg = on[i] ? t.text_primary : (i == hot_activity_ ? t.text_secondary : t.text_tertiary);
    if (i == 4) {
      const double alpha = (on[i] || i == hot_activity_) ? 1.0 : 0.86;
      draw_python_logo(p, b.x + b.w * 0.5, b.y + b.h * 0.5, kIconSize + 2.0, alpha);
    } else if (i == 5) {
      // 远程开发图标用矢量路径绘制（与 Bootstrap 1.5px 线框风格一致，不依赖外部图标字体）
      const double cx = std::round(b.x + b.w * 0.5);
      const double cy = std::round(b.y + b.h * 0.5);
      p.frame_rounded(Rect{cx - 9.0, cy - 8.5, 18.0, 10.5}, 2.5, fg, 1.5);
      p.line(cx - 5.5, cy - 3.25, cx - 0.5, cy - 3.25, 1.5, fg);
      p.fill_rounded(Rect{cx + 2.5, cy - 4.5, 2.5, 2.5}, 1.25, fg);
      p.fill_rounded(Rect{cx + 5.8, cy - 4.5, 2.5, 2.5}, 1.25, fg);
      p.line(cx, cy + 2.0, cx, cy + 6.5, 1.5, fg);
      p.line(cx - 8.0, cy + 7.0, cx + 8.0, cy + 7.0, 1.5, fg);
      p.fill_rounded(Rect{cx - 2.0, cy + 5.0, 4.0, 4.0}, 1.5, fg);
    } else {
      p.icon(b.x + (b.w - p.icon_width(kGlyphs[i], kIconSize)) / 2,
             b.y + b.h / 2 + kIconSize * 0.53, kGlyphs[i], kIconSize, fg);
    }
    if (i == 2 && scm_.change_count() > 0) {
      // 角标绑定活动栏图标尺寸而非编辑器 font_size：避免大字号 1x 下数字撑爆药丸，
      // 开启原生矢量缩放时则随 device scale 同步清晰放大。
      constexpr double kBadgeFont = 10.5;
      constexpr double kBadgeH = 16.0;
      const std::string badge =
          scm_.change_count() > 99 ? "99+" : std::to_string(scm_.change_count());
      const double tw = p.ui_text_sized_width(badge, kBadgeFont);
      const double bw = std::max(kBadgeH, std::ceil(tw) + 8.0);
      const Rect br{b.right() - bw - 3.0, b.bottom() - kBadgeH - 4.0, bw, kBadgeH};
      p.fill_rounded(br, kBadgeH * 0.5,
                     scm_.status().conflicted_count > 0 ? t.syntax_error : t.accent);
      const double baseline = br.y + (kBadgeH + kBadgeFont * 0.72) * 0.5;
      p.ui_text_sized(br.x + (br.w - tw) * 0.5, baseline, badge, kBadgeFont,
                      Color::hex(0xFFFFFF));
    } else if (i == 5 && (is_remote() || remote_reconnecting_)) {
      const Color dot =
          remote_reconnecting_ || !remote_connected_ ? t.syntax_type : t.accent;
      p.fill_rounded(Rect{b.right() - 12.0, b.y + 8.0, 7.0, 7.0}, 3.5, dot);
    }
  }
  // 底部终端快捷按钮 + 设置齿轮（贴在全局状态栏上方）
  const double act_bottom = work_bottom();
  const bool term_on = term().visible();
  activity_boxes_[6] = Rect{ax, act_bottom - 94, kActivityW, 46};
  const Rect& tb = activity_boxes_[6];
  if (hot_activity_ == 6) p.fill(tb, ui_hover(t));
  if (term_on) {
    p.fill(Rect{sidebar_right_ ? tb.x + tb.w - 2 : tb.x, tb.y + 8, 2, tb.h - 16}, t.accent);
    p.fill(tb, ui_active_row(t));
  }
  const Color tf =
      term_on ? t.text_primary : (hot_activity_ == 6 ? t.text_secondary : t.text_tertiary);
  p.icon(tb.x + (tb.w - p.icon_width("\uf5c3", kIconSize)) / 2,
         tb.y + tb.h / 2 + kIconSize * 0.53, "\uf5c3", kIconSize, tf);

  // 底部齿轮：设置
  activity_boxes_[7] = Rect{ax, act_bottom - 48, kActivityW, 46};
  const Rect& g = activity_boxes_[7];
  if (hot_activity_ == 7) p.fill(g, ui_hover(t));
  const bool gear_on = settings_tab_active();
  if (gear_on) {
    p.fill(Rect{sidebar_right_ ? g.x + g.w - 2 : g.x, g.y + 8, 2, g.h - 16}, t.accent);
    p.fill(g, ui_active_row(t));
  }
  const Color gf =
      gear_on ? t.text_primary : (hot_activity_ == 7 ? t.text_secondary : t.text_tertiary);
  p.icon(g.x + (g.w - p.icon_width("\uf3e5", kIconSize)) / 2, g.y + g.h / 2 + kIconSize * 0.53,
         "\uf3e5", kIconSize, gf);
}


void Workspace::draw_activity_tip(Painter& p) {
  if (tip_activity_ < 0 || tip_activity_ >= 8) return;
  UiFontScope ui_font(p);
  static const char* kTips[8] = {"资源管理器   Ctrl+Shift+E", "搜索   Ctrl+Shift+F",
                                 "源代码管理   Ctrl+Shift+G", "运行和调试   Ctrl+Shift+D",
                                 "IPython 面板   Ctrl+Shift+X", "远程开发 (SSH)",
                                 "终端   Ctrl+`", "设置   Ctrl+,"};
  const Rect& b = activity_boxes_[tip_activity_];
  const double tw = p.text_width(kTips[tip_activity_]);
  const double th = p.line_height() + 12;
  Rect box{sidebar_right_ ? b.x - tw - 26 : kActivityW + 6, b.y + 6, tw + 20, th};
  if (box.y + box.h > h_ - 4) box.y = h_ - 4 - box.h;
  p.fill(Rect{box.x + 1, box.y + 2, box.w, box.h}, Color{0, 0, 0}.with_alpha(0.35));
  p.fill(box, theme_->elevated);
  p.frame(box, theme_->border, 1);
  p.text(box.x + 10, box.y + (box.h - p.line_height()) / 2 + p.ascent(),
         kTips[tip_activity_], theme_->text_primary);
}


bool Workspace::hover_tick() {
  if (zen_ || hot_activity_ < 0) {
    if (tip_activity_ >= 0) {
      tip_activity_ = -1;
      return true;
    }
    return false;
  }
  if (tip_activity_ == hot_activity_) return false;
  if (std::chrono::steady_clock::now() - activity_hover_at_ < std::chrono::milliseconds(600))
    return false;
  tip_activity_ = hot_activity_;
  return true;
}


void Workspace::notify(std::string text) {
  toasts_.push_back(Toast{std::move(text), std::chrono::steady_clock::now()});
  if (toasts_.size() > 3) toasts_.erase(toasts_.begin());
}


bool Workspace::toast_tick() {
  if (toasts_.empty()) return false;
  const auto now = std::chrono::steady_clock::now();
  const size_t before = toasts_.size();
  toasts_.erase(std::remove_if(toasts_.begin(), toasts_.end(),
                               [&](const Toast& t) {
                                 const bool is_err = t.text.find("fatal:") != std::string::npos ||
                                                     t.text.find("error:") != std::string::npos ||
                                                     t.text.find("失败") != std::string::npos;
                                 const auto ttl = is_err ? std::chrono::seconds(7)
                                                         : std::chrono::seconds(4);
                                 return now - t.at > ttl;
                               }),
                toasts_.end());
  return toasts_.size() != before;
}


void Workspace::draw_toasts(Painter& p) {
  if (toasts_.empty() || zen_) return;
  UiFontScope ui_font(p);
  const Theme& t = *theme_;
  const double lh = p.line_height();
  const double asc = p.ascent();
  const double max_tw = std::min(540.0, std::max(260.0, static_cast<double>(w_) - 28.0));
  double y = static_cast<double>(h_) - 34;
  for (auto it = toasts_.rbegin(); it != toasts_.rend(); ++it) {
    const double pad_x = 14.0;
    const double max_text_w = std::max(120.0, max_tw - pad_x * 2.0);
    std::vector<std::string> lines;
    const std::string& msg = it->text;
    if (p.text_width(msg) <= max_text_w) {
      lines.push_back(msg);
    } else {
      size_t cut = msg.size();
      while (cut > 0 && p.text_width(std::string_view(msg).substr(0, cut)) > max_text_w) {
        cut = core::utf8_prev(msg, cut);
      }
      if (cut == 0) cut = core::utf8_next(msg, 0);
      lines.push_back(msg.substr(0, cut));
      std::string rest = msg.substr(cut);
      if (p.text_width(rest) > max_text_w) {
        const double ell = p.text_width("...");
        size_t e = rest.size();
        while (e > 0 && p.text_width(std::string_view(rest).substr(0, e)) + ell > max_text_w) {
          e = core::utf8_prev(rest, e);
        }
        rest = rest.substr(0, e) + "...";
      }
      lines.push_back(std::move(rest));
    }
    double content_w = 0.0;
    for (const std::string& l : lines) content_w = std::max(content_w, p.text_width(l));
    const double tw = std::clamp(content_w + pad_x * 2.0, 260.0, max_tw);
    const double th = static_cast<double>(lines.size()) * lh + 18.0;
    const Rect box{static_cast<double>(w_) - tw - 14.0, y - th, tw, th};
    const bool is_err = msg.find("fatal:") != std::string::npos ||
                        msg.find("error:") != std::string::npos ||
                        msg.find("失败") != std::string::npos;
    draw_soft_shadow(p, box, 8.0);
    p.fill_rounded(box, 8.0, t.elevated);
    p.frame_rounded(box, 8.0, is_err ? t.syntax_error : t.accent, 1.0);
    p.save();
    p.clip(Rect{box.x + pad_x, box.y + 4.0, std::max(0.0, box.w - pad_x * 2.0),
                std::max(0.0, box.h - 8.0)});
    double ty = box.y + 9.0 + asc;
    for (const std::string& l : lines) {
      p.text(box.x + pad_x, ty, l, t.text_primary);
      ty += lh;
    }
    p.restore();
    y -= th + 8.0;
  }
}


int Workspace::activity_hit(double x, double y) const {
  const double ax = activity_left();
  if (activity_hidden_ || x < ax || x > ax + kActivityW) return -1;
  for (int i = 0; i < 8; ++i)
    if (inside(activity_boxes_[i], x, y)) return i;
  return -1;
}


void Workspace::draw_tabs(Painter& p) {
  UiFontScope ui_font(p);
  const double row_h = tab_row_h();
  const double top0 = menu_h();
  const double lh = p.line_height();
  const double asc = p.ascent();
  const double icon_w = std::max(15.0, std::ceil(p.icon_width("\uf3d1", asc)));
  const double icon_gap = std::max(23.0, icon_w + 8.0);
  auto fit_tab_title = [&](std::string_view text, double max_w) -> std::string {
    if (max_w <= 6.0) return {};
    if (p.text_width(text) <= max_w) return std::string(text);
    const double ell_w = p.text_width("…");
    if (ell_w > max_w) return {};
    std::string out(text);
    while (!out.empty()) {
      size_t back = out.size() - 1;
      while (back > 0 && (static_cast<unsigned char>(out[back]) & 0xC0) == 0x80) --back;
      out.resize(back);
      if (p.text_width(out) + ell_w <= max_w) break;
    }
    out += "…";
    return out;
  };

  // 先按自然宽度度量标签（不再强行挤压到 46px 切半个字母）：换行关闭时保持舒适宽度并水平滚动，开启时整行折行。
  std::vector<double> widths(tabs_.size());
  double total = 0;
  for (size_t i = 0; i < tabs_.size(); ++i) {
    std::string nm = tabs_[i].content ? tabs_[i].content->title() : "未命名";
    if (nm.empty()) nm = "未命名";
    widths[i] = std::clamp(p.text_width(nm) + kTabPad + icon_gap + 34, kTabMin, kTabMax);
    tabs_[i].cached_tab_w = widths[i];
    total += widths[i];
  }
  const double actions_w = split_on() ? 72.0 : 40.0;
  const double avail_row0 = std::max(0.0, content_w() - actions_w - 36.0);
  const double avail_full = std::max(0.0, content_w() - 36.0);

  struct TabPlacement {
    int row = 0;
    double x = 0;
    double w = 0;
  };
  std::vector<TabPlacement> placed(tabs_.size());
  int wrapped_rows = 1;
  double last_x = editor_x_;
  int last_row = 0;

  if (tab_wrap_ && !tabs_.empty()) {
    tab_scroll_ = 0.0;
    tab_max_scroll_ = 0.0;
    int r = 0;
    double rx = 0.0;
    for (size_t i = 0; i < tabs_.size(); ++i) {
      const double cap = std::max(kTabMin, r == 0 ? avail_row0 : avail_full);
      if (rx > 0.0 && rx + widths[i] > cap) {
        if (r + 1 < 6) {
          ++r;
          rx = 0.0;
        }
      }
      placed[i] = TabPlacement{r, editor_x_ + rx, widths[i]};
      rx += widths[i];
      last_row = r;
      last_x = editor_x_ + rx;
    }
    wrapped_rows = std::clamp(r + 1, 1, 6);
    if (wrapped_rows != tab_rows_) {
      tab_rows_ = wrapped_rows;
      layout_views();
    }
  } else {
    if (tab_rows_ != 1) {
      tab_rows_ = 1;
      layout_views();
    }
    tab_max_scroll_ = std::max(0.0, total - avail_row0);
    tab_scroll_ = std::clamp(tab_scroll_, 0.0, tab_max_scroll_);
    const TabContent* active_content = active() ? active()->content.get() : nullptr;
    if (active_content != tab_active_content_ || tabs_.size() != tab_layout_count_ ||
        avail_row0 != tab_layout_avail_) {
      if (active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
        double left = 0;
        for (int i = 0; i < active_; ++i) left += widths[static_cast<size_t>(i)];
        const double right = left + widths[static_cast<size_t>(active_)];
        if (left < tab_scroll_)
          tab_scroll_ = left;
        else if (right > tab_scroll_ + avail_row0)
          tab_scroll_ = right - avail_row0;
      }
      tab_scroll_ = std::clamp(tab_scroll_, 0.0, tab_max_scroll_);
    }
    tab_active_content_ = active_content;
    tab_layout_count_ = tabs_.size();
    tab_layout_avail_ = avail_row0;
    double x = editor_x_ - tab_scroll_;
    for (size_t i = 0; i < tabs_.size(); ++i) {
      placed[i] = TabPlacement{0, x, widths[i]};
      x += widths[i];
    }
  }

  const double bar_h = tab_h();
  p.fill(Rect{editor_x_, top0, content_w(), bar_h}, theme_->panel);
  if (breadcrumb_h() <= 0) {
    p.fill(Rect{editor_x_, editor_top_ - 1, content_w(), 1}, theme_->hairline);
  }
  tab_viewport_ = tab_wrap_ ? Rect{editor_x_, top0, content_w(), bar_h}
                            : Rect{editor_x_, top0, avail_row0, row_h};

  p.save();
  p.clip(tab_viewport_);
  for (size_t i = 0; i < tabs_.size(); ++i) {
    Tab& t = tabs_[i];
    std::string name = t.content ? t.content->title() : "未命名";
    if (name.empty()) name = "未命名";
    const double x = placed[i].x;
    const double w = placed[i].w;
    const double ry = top0 + placed[i].row * row_h;
    t.box = Rect{x, ry, w, row_h};
    const double right = x + w;
    if (!tab_wrap_ && (right <= editor_x_ || x >= editor_x_ + avail_row0)) {
      t.box = Rect{};
      continue;
    }
    const bool is_active = static_cast<int>(i) == active_;
    if (is_active) {
      p.fill(t.box, theme_->window);
      p.fill(Rect{x, ry, w, 2}, theme_->accent);
    } else if (static_cast<int>(i) == hot_tab_) {
      p.fill(t.box, ui_hover(*theme_));
    }
    if (t.pinned) p.fill(Rect{x + 3, ry + 6, 2, row_h - 12}, theme_->accent);
    const IconStyle icon =
        t.content ? t.content->tab_icon(*theme_, t.doc->path()) : icon_for(name);
    const Color icon_col =
        t.content ? t.content->tab_icon_color(*theme_, icon) : Color::hex(icon.color);
    const double base_y = baseline_in(ry, row_h, lh, asc);
    p.text(x + kTabPad, base_y, icon.glyph, icon_col);
    const double text_x = x + kTabPad + icon_gap;
    const double max_text_w = std::max(0.0, right - 28.0 - text_x);
    const std::string drawn_name = fit_tab_title(name, max_text_w);
    p.save();
    p.clip(Rect{text_x, ry, max_text_w, row_h});
    p.text(text_x, base_y, drawn_name,
           is_active ? theme_->text_primary
                     : (t.preview ? theme_->text_tertiary : theme_->text_secondary));
    p.restore();
    // 脏标记圆点与关闭叉共用右侧单一槽位：平时显示圆点，悬停该槽位时切为关闭叉，避免重叠。
    const Rect close_box{right - 25, ry + (row_h - 20) / 2.0, 20, 20};
    const bool close_hot = inside(close_box, last_x_, last_y_);
    if (close_hot) {
      p.fill_rounded(close_box, 4, ui_hover(*theme_));
      const double off = std::max(0.0, (close_box.w - p.text_width("×")) / 2.0);
      p.text(close_box.x + off, base_y, "×", theme_->text_primary);
    } else if (t.content && t.content->is_dirty()) {
      const double off = std::max(0.0, (close_box.w - p.text_width("●")) / 2.0);
      p.text(close_box.x + off, base_y, "●", theme_->accent);
    } else {
      const double off = std::max(0.0, (close_box.w - p.text_width("×")) / 2.0);
      p.text(close_box.x + off, base_y, "×", theme_->text_tertiary);
    }
    p.fill(Rect{right - 1, ry + 8, 1, row_h - 16}, theme_->hairline);
  }
  if (tab_wrap_ && tab_rows_ > 1) {
    for (int r = 1; r < tab_rows_; ++r)
      p.fill(Rect{editor_x_, top0 + r * row_h, content_w(), 1}, theme_->hairline);
  }
  if (!tab_wrap_ && tab_max_scroll_ > 0.5 && avail_row0 > 40.0) {
    const double ratio = avail_row0 / std::max(1.0, total);
    const double thumb_w = std::max(28.0, avail_row0 * ratio);
    const double thumb_x =
        editor_x_ + (avail_row0 - thumb_w) * (tab_scroll_ / std::max(1.0, tab_max_scroll_));
    p.fill_rounded(Rect{thumb_x, top0 + row_h - 2.5, thumb_w, 2.0}, 1.0,
                   theme_->text_tertiary.with_alpha(0.45));
  }
  p.restore();

  const double btn_h = std::max(24.0, row_h - 10.0);
  if (tab_wrap_) {
    const double plus_y = top0 + last_row * row_h + (row_h - btn_h) / 2.0;
    const double max_px = std::max(editor_x_, content_right_ - btn_h - 8.0);
    plus_ = Rect{std::min(last_x + 6.0, max_px), plus_y, btn_h, btn_h};
  } else {
    const double tabs_right = editor_x_ + (total > avail_row0 ? avail_row0 : total);
    const double btn_y = top0 + (row_h - btn_h) / 2.0;
    plus_ = Rect{tabs_right + 6, btn_y, btn_h, btn_h};
  }
  if (hot_tab_ == -2) p.fill_rounded(plus_, 5, ui_hover(*theme_));
  p.text(plus_.x + (plus_.w - p.text_width("+")) / 2.0,
         baseline_in(plus_.y, plus_.h, lh, asc), "+", theme_->text_secondary);

  // 右上角编辑器动作：拆分 / 关闭分屏（固定停在第一行右上角）。
  const double btn_y = top0 + (row_h - btn_h) / 2.0;
  split_btn_ = Rect{content_right_ - 8 - btn_h, btn_y, btn_h, btn_h};
  const bool split_hot = inside(split_btn_, last_x_, last_y_);
  if (split_on())
    p.fill_rounded(split_btn_, 5, ui_active_row(*theme_));
  else if (split_hot)
    p.fill_rounded(split_btn_, 5, ui_hover(*theme_));
  const Color split_color =
      split_on() || split_hot ? theme_->text_primary : theme_->text_secondary;
  const double iw = std::max(14.0, std::round(std::min(btn_h - 8.0, lh_ * 0.68)));
  const double ih = std::max(12.0, std::round(iw * 0.86));
  const double ix = std::round(split_btn_.x + (split_btn_.w - iw) * 0.5);
  const double iy = std::round(split_btn_.y + (split_btn_.h - ih) * 0.5);
  const double mid = std::round(ix + iw * 0.5);
  p.frame_rounded({ix, iy, iw, ih}, 2.5, split_color, 1.2);
  p.fill({mid - 0.5, iy + 1.0, 1.2, ih - 2.0}, split_color);
  const Rect close_split_rect =
      split_on() ? Rect{split_btn_.x - 6 - btn_h, btn_y, btn_h, btn_h} : Rect{};
  const double md_anchor = split_on() ? close_split_rect.x - 6.0 : split_btn_.x - 6.0;
  bool md_file = false;
  if (active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
    const Tab& at = tabs_[static_cast<size_t>(active_)];
    md_file = !at.is_virtual() && at.doc && core::lang_of(at.doc->path()) == core::Lang::Markdown;
  }
  md_toggle_btn_ = md_file ? Rect{md_anchor - btn_h, btn_y, btn_h, btn_h} : Rect{};
  if (split_on()) {
    close_split_btn_ = close_split_rect;
    const bool close_hot = inside(close_split_btn_, last_x_, last_y_);
    if (close_hot) p.fill_rounded(close_split_btn_, 5, ui_hover(*theme_));
    p.text(close_split_btn_.x + (close_split_btn_.w - p.text_width("×")) / 2.0,
           baseline_in(close_split_btn_.y, close_split_btn_.h, lh, asc), "×",
           close_hot ? theme_->text_primary : theme_->text_secondary);
  } else {
    close_split_btn_ = Rect{};
  }
  if (!md_toggle_btn_.empty()) {
    const bool preview_on = md_.visible();
    const bool md_hot = hot_tab_ == -3 || inside(md_toggle_btn_, last_x_, last_y_);
    if (preview_on)
      p.fill_rounded(md_toggle_btn_, 5, ui_active_row(*theme_));
    else if (md_hot)
      p.fill_rounded(md_toggle_btn_, 5, ui_hover(*theme_));
    const Color ic = preview_on || md_hot ? theme_->text_primary : theme_->text_secondary;
    const double cx = md_toggle_btn_.x + md_toggle_btn_.w * 0.5;
    const double cy = md_toggle_btn_.y + md_toggle_btn_.h * 0.5;
    if (preview_on) {
      // 预览态：铅笔图标（点击返回编辑）。
      p.line(cx - 6.0, cy + 6.0, cx + 5.0, cy - 5.0, 2.2, ic);
      p.line(cx - 6.0, cy + 6.0, cx - 2.2, cy + 5.2, 1.6, ic);
      p.line(cx + 5.0, cy - 5.0, cx + 4.2, cy - 1.2, 1.6, ic);
      p.line(cx - 6.0, cy + 6.0, cx - 7.5, cy + 7.5, 1.6, ic);
    } else {
      // 编辑态：眼睛图标（点击进入预览）。
      const double w = std::max(14.0, std::round(std::min(btn_h - 10.0, lh_ * 0.78)));
      const double h = w * 0.56;
      const double left = cx - w * 0.5;
      const double right = cx + w * 0.5;
      const double top = cy - h * 0.5;
      const double bottom = cy + h * 0.5;
      p.curve(left, cy, cx - w * 0.26, top - h * 0.35, cx + w * 0.26, top - h * 0.35, right, cy,
              1.5, ic);
      p.curve(right, cy, cx + w * 0.26, bottom + h * 0.35, cx - w * 0.26, bottom + h * 0.35,
              left, cy, 1.5, ic);
      p.fill_rounded(Rect{cx - w * 0.15, cy - w * 0.15, w * 0.30, w * 0.30}, w * 0.15, ic);
    }
  }
}


void Workspace::tab_mouse_down(double x, double y) {
  if (!md_toggle_btn_.empty() && inside(md_toggle_btn_, x, y)) {
    if (active_ >= 0 && active_ < static_cast<int>(tabs_.size())) {
      const Tab& at = tabs_[static_cast<size_t>(active_)];
      if (!at.is_virtual() && at.doc && core::lang_of(at.doc->path()) == core::Lang::Markdown)
        toggle_markdown_preview();
    }
    return;
  }
  if (inside(split_btn_, x, y)) {
    if (!split_on()) toggle_split();
    return;
  }
  if (!close_split_btn_.empty() && inside(close_split_btn_, x, y)) {
    split_tab_ = -1;
    split_h_ = false;
    focus_right_ = false;
    layout_views();
    return;
  }
  if (inside(plus_, x, y)) {
    new_blank();
    return;
  }
  for (size_t i = 0; i < tabs_.size(); ++i) {
    const Rect& r = tabs_[i].box;
    if (!inside(tab_viewport_, x, y) || !inside(r, x, y)) continue;
    set_focus(FocusArea::Editor);
    if (x >= r.right() - 26) {
      focus_tab(static_cast<int>(i));
      close_tabs({static_cast<int>(i)});
    } else {
      focus_tab(static_cast<int>(i));
      tab_drag_ = static_cast<int>(i);
      if (tabs_[i].is_settings())
        settings_.open();
      else if (!any_settings_visible())
        settings_.close();
    }
    layout_views();
    return;
  }
}


void Workspace::draw_completion(Painter& p) {
  if (!comp_.active || comp_.items.empty()) return;
  UiFontScope ui_font(p);
  const int visible = std::min<int>(10, static_cast<int>(comp_.items.size()));
  double width = 220;
  for (int i = 0; i < visible; ++i) width = std::max(width, p.text_width(comp_.items[i].label) + 100);
  width = std::min(width, 520.0);
  const double height = visible * 20 + 8;
  double x = comp_.x;
  if (x + width > w_ - 8) x = std::max(8.0, w_ - 8 - width);
  double y = comp_.y;
  if (y + height > h_ - 8) y = std::max(36.0, comp_.y - height - lh_ - 6);
  int first = 0;
  if (comp_.selected >= visible) first = comp_.selected - visible + 1;

  const bool light = is_light_theme(*theme_);
  const int d = std::abs(theme_->elevated.r - theme_->window.r) +
                std::abs(theme_->elevated.g - theme_->window.g) +
                std::abs(theme_->elevated.b - theme_->window.b);
  const Color card_bg = d < 18 ? (light ? Color::hex(0xF3F6FA) : Color::hex(0x252932))
                               : theme_->elevated;
  const Rect cbox{x, y, width, height};
  draw_soft_shadow(p, cbox, 8.0);
  p.fill_rounded(cbox, 8.0, card_bg);
  p.frame_rounded(cbox, 8.0, theme_->border, 1.0);
  for (int i = 0; i < visible; ++i) {
    const int index = first + i;
    const double ry = y + 4 + i * 20;
    if (index == comp_.selected) p.fill({x + 1, ry, width - 2, 20}, theme_->selection);
    const core::LspCompletion& item = comp_.items[index];
    p.text(x + 10, ry + 14, item.label, theme_->text_primary);
    if (!item.detail.empty()) {
      const double label_end = x + 10 + p.text_width(item.label) + 12;
      const double detail_x = x + width - 10 - p.text_width(item.detail);
      if (detail_x > label_end) p.text(detail_x, ry + 14, item.detail, theme_->text_tertiary);
    }
  }
}


void Workspace::draw_tooltip(Painter& p, const Rect& anchor, const std::string& text) {
  if (text.empty() || anchor.empty()) return;
  UiFontScope ui_font(p);
  const double tlh = p.line_height();
  const double tasc = p.ascent();
  const double tw = p.text_width(text) + 18.0;
  const double th = tlh + 10.0;
  const double tx =
      std::clamp(anchor.x + (anchor.w - tw) / 2.0, 4.0, std::max(4.0, w_ - tw - 4.0));
  double ty = anchor.bottom() + 6.0;
  if (ty + th > h_ - 4.0) ty = anchor.y - th - 6.0;
  ty = std::clamp(ty, 4.0, std::max(4.0, h_ - th - 4.0));
  const Rect box{tx, ty, tw, th};
  draw_soft_shadow(p, box, 6.0);
  p.fill_rounded(box, 6.0, theme_->elevated);
  p.frame_rounded(box, 6.0, theme_->border, 1.0);
  p.text(box.x + 9.0, box.y + (th - tlh) / 2.0 + tasc, text, theme_->text_primary);
}


void Workspace::draw_debug_toolbar(Painter& p) {
  debug_toolbar_rect_ = Rect{};
  debug_toolbar_grip_rect_ = Rect{};
  debug_toolbar_hits_.clear();
  if (zen_ || !debug_active_) return;
  struct Button {
    const char* glyph;
    const char* tip;
    int id;
    bool enabled;
    Color color;
  };
  const bool light = is_light_theme(*theme_);
  const Color green = theme_->syntax_string;
  const Color amber = light ? Color::hex(0xB7791F) : Color::hex(0xE5B567);
  const Color step_blue = theme_->accent;
  const Color red = theme_->syntax_error;
  // 用 Nerd Symbols 里的 VS Code Codicons：继续 / 暂停 / 下一步 / 进入 / 跳出 / 重启 / 停止。
  const Button buttons[] = {
      {"\ueacf", "继续", 0, debug_paused_, green},
      {"\uead1", "暂停", 6, !debug_paused_, amber},
      {"\uead6", "下一步（单步跳过）", 1, debug_paused_, step_blue},
      {"\uead4", "进入函数（单步进入）", 2, debug_paused_, step_blue},
      {"\uead5", "跳出函数", 3, debug_paused_, step_blue},
      {"\uead2", "重启", 4, true, amber},
      {"\uead7", "停止", 5, true, red},
  };
  constexpr size_t kCount = sizeof(buttons) / sizeof(buttons[0]);
  UiFontScope ui_font(p);
  const double bh = std::max(26.0, lh_ + 8.0);
  const double pad = 4.0;
  const double gap = 2.0;
  const double bw = std::max(30.0, bh);
  const double grip_w = 18.0;
  const double total = pad * 2.0 + grip_w + gap + kCount * (bw + gap) - gap;
  const double avail = std::max(120.0, content_right_ - editor_x_ - 16.0);
  const double w = std::min(total, avail);
  const double h = bh + 10.0;
  const double def_x = std::max(editor_x_ + 8.0, content_right_ - w - 14.0);
  const double def_y = editor_top_ + 8.0;
  const double min_x = editor_x_ + 4.0;
  const double max_x = std::max(min_x, content_right_ - w - 4.0);
  const double min_y = editor_top_ + 4.0;
  const double max_y = std::max(min_y, work_bottom() - h - 4.0);
  const double x = std::clamp(def_x + debug_toolbar_off_x_, min_x, max_x);
  const double y = std::clamp(def_y + debug_toolbar_off_y_, min_y, max_y);
  debug_toolbar_rect_ = Rect{x, y, w, h};
  draw_soft_shadow(p, debug_toolbar_rect_, 8);
  p.fill_rounded(debug_toolbar_rect_, 8, theme_->elevated);
  p.frame_rounded(debug_toolbar_rect_, 8, theme_->border, 1.0);
  p.save();
  p.clip(debug_toolbar_rect_);
  const double by = y + 5.0;
  double bx = x + pad;
  // 左侧拖动手柄：竖排三个点
  {
    const Rect grip{bx, by, grip_w, bh};
    debug_toolbar_grip_rect_ = grip;
    if (hot_debug_toolbar_ == 100)
      p.fill_rounded(grip, 5, ui_hover(*theme_));
    const Color fg = hot_debug_toolbar_ == 100 ? theme_->text_primary : theme_->text_tertiary;
    // cod-kebab-vertical：竖排三个点，按住可以拖动整条工具栏
    p.text(grip.x + (grip.w - p.text_width("\ueb10")) / 2.0,
           grip.y + (grip.h - p.line_height()) / 2.0 + p.ascent(), "\ueb10", fg);
    bx += grip_w + gap;
  }
  Rect hot_rect;
  for (size_t i = 0; i < kCount; ++i) {
    const Rect r{bx, by, bw, bh};
    if (bx + bw <= debug_toolbar_rect_.right() + 0.5) {
      debug_toolbar_hits_.push_back({r, buttons[i].id});
      const bool hot = buttons[i].enabled && hot_debug_toolbar_ == buttons[i].id;
      if (hot) {
        p.fill_rounded(r, 5, ui_hover(*theme_));
        hot_rect = r;
      }
      Color fg = !buttons[i].enabled ? buttons[i].color.with_alpha(0.32) : buttons[i].color;
      if (hot && buttons[i].enabled) fg = fg.with_alpha(1.0);
      // codicon debug-stop（）本身就是方块字形，按红色绘制即可。
      p.text(r.x + (r.w - p.text_width(buttons[i].glyph)) / 2.0,
             r.y + (r.h - p.line_height()) / 2.0 + p.ascent(), buttons[i].glyph, fg);
    }
    bx += bw + gap;
  }
  p.restore();
  if (hot_debug_toolbar_ == 100) {
    draw_tooltip(p, debug_toolbar_grip_rect_, "拖动工具栏");
  } else if (!hot_rect.empty()) {
    for (const Button& b : buttons)
      if (b.id == hot_debug_toolbar_) {
        draw_tooltip(p, hot_rect, b.tip);
        break;
      }
  }
}


void Workspace::draw_status_bar(Painter& p) {
  status_git_rect_ = Rect{};
  status_remote_rect_ = Rect{};
  status_git_graph_rect_ = Rect{};
  status_cmake_project_rect_ = Rect{};
  status_cmake_build_rect_ = Rect{};
  status_cmake_debug_rect_ = Rect{};
  status_cmake_type_rect_ = Rect{};
  status_cmake_action_build_rect_ = Rect{};
  status_cmake_action_debug_rect_ = Rect{};
  status_csv_toggle_rect_ = Rect{};
  status_python_rect_ = Rect{};
  status_lsp_rect_ = Rect{};
  status_lsp_down_rect_ = Rect{};
  const double st_h = win_status_h();
  if (st_h <= 0) return;
  const double status_y = work_bottom();
  p.fill(Rect{0, status_y, static_cast<double>(w_), st_h}, theme_->panel);
  p.fill(Rect{0, status_y, static_cast<double>(w_), 1}, theme_->hairline);

  double left_x = 10.0;
  {
    UiFontScope ui_font(p);
    UiCompactScope compact(p);
    const double clh = p.compact_line_height();
    const double casc = p.compact_ascent();
    const bool remote = is_remote() || remote_reconnecting_;
    std::string rlbl = "SSH";
    if (remote) {
      if (remote_reconnecting_) {
        rlbl = remote_label_.empty() ? std::string("SSH 连接中…")
                                     : ("SSH 连接中: " + remote_label_);
        if (!remote_progress_.empty()) rlbl += " · " + remote_progress_;
      } else if (!remote_connected_)
        rlbl = "SSH 已断开";
      else if (!remote_busy_msg_.empty())
        rlbl = remote_busy_msg_;
      else if (!remote_label_.empty())
        rlbl = "SSH: " + remote_label_;
    }
    const double max_rw = std::min(360.0, w_ * 0.42);
    const double rw = std::min(max_rw, 18.0 + p.text_width(rlbl));
    status_remote_rect_ = Rect{left_x, status_y + 3.0, rw, st_h - 6.0};
    const bool hot = inside(status_remote_rect_, last_x_, last_y_);
    Color bg = remote ? (remote_reconnecting_ || !remote_connected_ ? theme_->syntax_type.with_alpha(0.24)
                                                                   : theme_->accent.with_alpha(0.20))
                      : (hot ? ui_hover(*theme_) : theme_->elevated);
    if (remote && hot) bg = bg.with_alpha(std::min(1.0, bg.a + 0.12));
    p.fill_rounded(status_remote_rect_, 5.0, bg);
    const Color fg = remote ? (remote_reconnecting_ || !remote_connected_ ? theme_->syntax_type
                                                                           : theme_->accent)
                            : (hot ? theme_->text_primary : theme_->text_secondary);
    p.save();
    p.clip(status_remote_rect_);
    p.text(left_x + 9.0, status_y + (st_h - clh) / 2.0 + casc, rlbl, fg);
    p.restore();
    left_x = status_remote_rect_.right() + 10.0;
  }

  // 状态栏信息从窗口左边起排（VS Code 风格），sidebar 打开时也能利用整条底栏。
  double ed_left = left_x;
  if (!scm_.branch().empty()) {
    UiFontScope ui_font(p);
    UiCompactScope compact(p);
    const double clh = p.compact_line_height();
    const double casc = p.compact_ascent();
    const core::GitStatus& st = scm_.status();
    std::string git_lbl = scm_.branch();
    if (st.ahead > 0) git_lbl += " ↑" + std::to_string(st.ahead);
    if (st.behind > 0) git_lbl += " ↓" + std::to_string(st.behind);
    if (st.conflicted_count > 0)
      git_lbl += " · !" + std::to_string(st.conflicted_count);
    else if (scm_.change_count() > 0)
      git_lbl += " · " + std::to_string(scm_.change_count());
    const double max_gw =
        editor_x_ > left_x + 96.0 ? editor_x_ - left_x - 8.0 : std::min(190.0, w_ * 0.25);
    const double iw = std::max(12.0, p.text_width("\uf69d"));
    const double gw = std::min(max_gw, iw + 18.0 + p.text_width(git_lbl));
    if (gw > 20.0) {
      status_git_rect_ = Rect{left_x, status_y + 3.0, gw, st_h - 6.0};
      p.save();
      p.clip(status_git_rect_);
      const Color fg = st.conflicted_count > 0 ? theme_->syntax_error : theme_->accent;
      if (inside(status_git_rect_, last_x_, last_y_))
        p.fill_rounded(status_git_rect_, 5.0, ui_hover(*theme_));
      const double base = status_y + (st_h - clh) / 2.0 + casc;
      p.text(left_x + 6.0, base, "\uf69d", fg);
      p.text(left_x + 6.0 + iw + 5.0, base, git_lbl,
             st.conflicted_count > 0 ? fg : theme_->text_secondary);
      p.restore();
      // Git Graph 快捷入口：紧挨分支，点开提交图谱标签页。
      const std::string graph_lbl = "Git Graph";
      const double graph_w = p.text_width(graph_lbl) + 10.0;
      const double graph_x = status_git_rect_.right() + 6.0;
      if (graph_x + graph_w <= static_cast<double>(w_) - 40.0) {
        status_git_graph_rect_ = Rect{graph_x, status_y + 3.0, graph_w, st_h - 6.0};
        if (inside(status_git_graph_rect_, last_x_, last_y_))
          p.fill_rounded(status_git_graph_rect_, 5.0, ui_hover(*theme_));
        p.text(graph_x + 5.0, base, graph_lbl, theme_->text_secondary);
      }
      ed_left = status_git_graph_rect_.empty() ? status_git_rect_.right() + 8.0
                                               : status_git_graph_rect_.right() + 10.0;
    }
  }
  // 右下角显示 Python 默认解释器（点击切换并同步 .quanta/launch.json）。
  refresh_python_bar();
  const double baseline = status_y + (st_h - lh_) / 2.0 + asc_;
  double py_w = 0.0;
  std::string py_text = python_bar_text_;
  {
    UiFontScope ui_font(p);
    // 解释器路径段最多占约 240px，同时给 SSH/Git/CMake/解码/行尾等状态留足空间。
    const double max_py_w = std::min(240.0, std::max(120.0, static_cast<double>(w_) * 0.22));
    const std::string prefix = "Python: ";
    if (p.text_width(py_text) > max_py_w) {
      // 宽度不够时保留 `Python: ` 前缀，从路径头部省略，保证文件名/末端目录可见。
      std::string path_part =
          py_text.rfind(prefix, 0) == 0 ? py_text.substr(prefix.size()) : py_text;
      const double avail =
          std::max(0.0, max_py_w - p.text_width(prefix) - p.text_width("…"));
      size_t begin = path_part.size();
      while (begin > 0) {
        const size_t prev = begin - 1;
        size_t cp = prev;
        while (cp > 0 && (static_cast<unsigned char>(path_part[cp]) & 0xC0) == 0x80) --cp;
        if (p.text_width("…" + path_part.substr(cp)) > avail) break;
        begin = cp;
      }
      py_text = prefix + "…" + path_part.substr(begin);
    }
    py_w = p.text_width(py_text) + 8.0;
  }
  // 状态栏横跨整个窗口：语言/编码/行尾等编辑器状态也贴到 Python 段左侧，
  // 不再按 content_right（会被右侧 IPython dock 截断）排在中间。
  const double status_right = static_cast<double>(w_);
  const double python_reserve = py_w > 0.0 ? py_w + 18.0 : 0.0;
  ed_left = draw_cmake_status_bar(p, ed_left, status_y, st_h, python_reserve);
  const double editor_right = std::max(ed_left, status_right - python_reserve);
  bool drew_extra = false;
  if (Tab* t = active(); t && t->content) {
    const std::string extra = t->content->status_info();
    if (!extra.empty()) {
      UiFontScope ui_font(p);
      t->content->place(tab_pane_rect(*t));
      p.text(ed_left + 10.0, status_y + (st_h - lh_) / 2.0 + asc_, extra, theme_->text_secondary);
      drew_extra = true;
    }
  }
  if (!drew_extra) {
    Tab* t = active();
    if (t && t->view && !t->is_virtual()) {
      t->view->draw_status_bar(p, ed_left, status_y, std::max(0.0, editor_right - ed_left), st_h);
    }
  }
  if (py_w > 0.0) {
    UiFontScope ui_font(p);
    // 解释器状态始终贴窗口最右下角；IPython 右侧 dock 打开时不能被挤到中间。
    status_python_rect_ =
        Rect{std::max(ed_left, static_cast<double>(w_) - 12.0 - py_w), status_y + 2.0, py_w,
             st_h - 4.0};
    p.save();
    p.clip(status_python_rect_);
    if (inside(status_python_rect_, last_x_, last_y_))
      p.fill_rounded(status_python_rect_, 4.0, ui_hover(*theme_));
    p.text(status_python_rect_.x + 4.0, baseline, py_text, theme_->text_secondary);
    p.restore();
  }
  draw_lsp_status(p);
  rebuild_status_bar_hits();
}


double Workspace::draw_cmake_status_bar(Painter& p, double ed_left, double status_y, double st_h,
                                        double extra_right_reserve) {
  refresh_cmake_bar();
  const bool csv = csv_active();
  if ((!cmake_bar_.visible && !csv) || st_h <= 0) return ed_left;
  UiFontScope ui_font(p);
  // 底栏各段之间留约半个字符的呼吸感，避免 CMake/构建/调试/生成/▶/CSV 贴得太紧。
  const double gap = 8.0;
  const double pad = 4.0;
  const std::string build = cmake_bar_.build_target.empty() ? "ALL" : cmake_bar_.build_target;
  const std::string debug = cmake_bar_.target.empty() ? "未指定" : cmake_bar_.target;
  // 正在构建/运行时同一个位置变成「停止」，不用先去菜单里找停止命令。
  const bool busy = process_running();
  std::vector<std::string> texts;
  std::vector<Rect*> rects;
  // CSV 按钮排在 CMake 之前：窄窗口下即使 CMake 段被挤掉，CSV 对齐/缩回仍然可见。
  if (csv) {
    texts.push_back("对齐/缩回 CSV");
    rects.push_back(&status_csv_toggle_rect_);
  }
  if (cmake_bar_.visible) {
    for (const std::string& s : {std::string("CMake: ") + cmake_bar_.project_label,
                                 std::string("构建: ") + build,
                                 std::string("调试: ") + debug,
                                 std::string("类型: ") + cmake_bar_.build_type,
                                 busy ? std::string("停止") : std::string("生成"),
                                 std::string("▶")})
      texts.push_back(s);
    rects.push_back(&status_cmake_project_rect_);
    rects.push_back(&status_cmake_build_rect_);
    rects.push_back(&status_cmake_debug_rect_);
    rects.push_back(&status_cmake_type_rect_);
    rects.push_back(&status_cmake_action_build_rect_);
    rects.push_back(&status_cmake_action_debug_rect_);
  }
  // 给右侧 Ln/Col、Spaces 与编码/行尾/语言留出位置；窄窗口下只画能放下的段。
  double reserve = 0.0;
  if (Tab* t = active(); t && t->view && !t->is_virtual()) {
    const std::string ln_guess = "Ln " + std::to_string(t->view->cursor_row() + 1) + ", Col 999";
    std::string enc = t->doc->encoding();
    if (enc == "UTF-8" && t->doc->has_utf8_bom()) enc = "UTF-8 BOM";
    const std::string eol = t->doc->eol() == "\r\n" ? "CRLF" : "LF";
    const std::string lang = core::language_name(core::lang_of(t->doc->path()));
    const std::string right_guess = enc + "    " + eol + "    " + lang;
    reserve = 12.0 + p.text_width(ln_guess) + p.text_width("    ") +
              p.text_width("Spaces: 8") + 28.0 + p.text_width(right_guess) + 14.0;
  }
  const double content_right = static_cast<double>(w_);
  const double max_right =
      std::max(ed_left, content_right - reserve - extra_right_reserve - 4.0);
  double x = ed_left;
  double right = ed_left;
  const double baseline = status_y + (st_h - lh_) / 2.0 + asc_;
  for (size_t i = 0; i < texts.size(); ++i) {
    const double tw = p.text_width(texts[i]);
    const double want = tw + pad * 2.0;
    Rect rect;
    if (i == 0) {
      const double avail = max_right - x;
      if (avail < 36.0) break;
      rect = Rect{x, status_y + 2.0, std::min(want, avail), st_h - 4.0};
    } else {
      if (x + want > max_right) break;
      rect = Rect{x, status_y + 2.0, want, st_h - 4.0};
    }
    *rects[i] = rect;
    p.save();
    p.clip(rect);
    if (inside(rect, last_x_, last_y_)) p.fill_rounded(rect, 4.0, ui_hover(*theme_));
    p.text(rect.x + pad, baseline, texts[i], theme_->text_secondary);
    p.restore();
    right = rect.right();
    x = rect.right() + gap;
  }
  return right > ed_left ? right + gap : ed_left;
}


void Workspace::draw_lsp_status(Painter& p) {
  const double st_h = win_status_h();
  if (st_h <= 0) return;
  UiFontScope ui_font(p);
  const Tab* t = active();
  if (!t || !t->view || t->is_virtual()) return;
  int errors = 0;
  int warnings = 0;
  for (const EditorView::Mark& m : t->view->marks()) {
    if (m.severity <= 1)
      ++errors;
    else if (m.severity == 2)
      ++warnings;
  }
  core::LspClient* client = lsp_for(ws_abs(t->doc->path()));
  const auto state = lsp_start_state_.find(client);
  const bool down = client && !client->running() && state != lsp_start_state_.end() &&
                    state->second.retry_ms > 0;
  if (errors == 0 && warnings == 0 && !down) return;

  // 紧跟在全局底栏 Ln/Col 和 Spaces: N 之后，并在编码/EOL/语言左侧安全截断。
  const double left_end =
      std::max(t->view->status_ln_rect().right(), t->view->status_indent_rect().right());
  double x = left_end > 0 ? left_end + 20.0 : editor_x_ + 20.0;
  double max_x = static_cast<double>(w_) - 14.0;
  for (const Rect& r : {t->view->status_encoding_rect(), t->view->status_eol_rect(),
                        t->view->status_lang_rect()}) {
    if (r.w > 0) max_x = std::min(max_x, r.x - 14.0);
  }
  if (status_python_rect_.w > 0) max_x = std::min(max_x, status_python_rect_.x - 12.0);
  if (x >= max_x) return;

  const double status_y = work_bottom();
  const double baseline = status_y + (st_h - lh_) / 2.0 + asc_;
  const double pad_x = 7.0;
  p.save();
  p.clip({x, status_y, max_x - x, st_h});
  if (errors || warnings) {
    double diag_w = 0.0;
    std::string err_text;
    std::string warn_text;
    if (errors) {
      err_text = "× " + std::to_string(errors);
      diag_w += p.text_width(err_text);
    }
    if (warnings) {
      if (errors) diag_w += 12.0;
      warn_text = "! " + std::to_string(warnings);
      diag_w += p.text_width(warn_text);
    }
    // 胶囊与文字统一对齐 status_git_rect_（四边完整圆角 5px，严禁被 clip 切平左圆角）。
    const double draw_w = std::min(diag_w + pad_x * 2.0, std::max(0.0, max_x - x));
    status_lsp_rect_ = Rect{x, status_y + 3.0, draw_w, std::max(0.0, st_h - 6.0)};
    if (inside(status_lsp_rect_, last_x_, last_y_)) {
      p.fill_rounded(status_lsp_rect_, 5.0, ui_hover(*theme_));
    }
    double tx = x + pad_x;
    if (errors) {
      p.text(tx, baseline, err_text, theme_->syntax_error);
      tx += p.text_width(err_text) + 12.0;
    }
    if (warnings && tx < max_x) {
      p.text(tx, baseline, warn_text, theme_->syntax_type);
      tx += p.text_width(warn_text) + 12.0;
    }
    x = status_lsp_rect_.right() + 8.0;
  }
  if (down && x < max_x) {
    const std::string name =
        client == lsp_py_ ? (py_lsp_status_.active_label.empty() ? "Python LSP"
                                                                 : py_lsp_status_.active_label)
                          : "clangd";
    const std::string text = name + " 未运行 · 点击重启";
    const double tw = p.text_width(text);
    const double draw_w = std::min(tw + pad_x * 2.0, std::max(0.0, max_x - x));
    status_lsp_down_rect_ = Rect{x, status_y + 3.0, draw_w, std::max(0.0, st_h - 6.0)};
    if (inside(status_lsp_down_rect_, last_x_, last_y_)) {
      p.fill_rounded(status_lsp_down_rect_, 5.0, ui_hover(*theme_));
    }
    p.text(x + pad_x, baseline, text, theme_->syntax_type);
  }
  p.restore();
}


double Workspace::active_scroll_pos() const {
  const Tab* t = active();
  if (!t) return 0.0;
  return t->content ? t->content->scroll_pos()
                    : (t->view ? t->view->visual_scroll_pos() : 0.0);
}


int Workspace::active_scroll_row() const {
  const Tab* t = active();
  return t && t->view ? t->view->scroll_row() : 0;
}

}  // namespace ui
