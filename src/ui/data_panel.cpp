#include "ui/data_panel.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/text.h"

namespace ui {
namespace {

constexpr const char* kPlotLabels[] = {"上张", "下张", "放大", "缩小", "适应",
                                       "保存", "全存", "复制", "清除"};
constexpr int kPlotActionCount = 9;

std::string to_lower_ascii(std::string_view text) {
  std::string out(text);
  for (char& c : out)
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  return out;
}

/// 在列范围内裁剪绘制完整文本（Painter 记录完整串，视觉裁到列宽）。
void draw_clipped(Painter& p, double x, double right, double baseline, std::string_view text,
                  Color color, double lh, double asc) {
  if (right <= x || text.empty()) return;
  p.save();
  p.clip(Rect{x, baseline - asc - 4.0, right - x, lh + 8.0});
  p.text(x, baseline, text, color);
  p.restore();
}

}  // namespace

void DataPanel::set_metrics(double advance, double advance_wide, double line_height, double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DataPanel::set_snapshot(core::IpythonDataSnapshot snapshot) {
  snapshot_ = std::move(snapshot);
  if (plot_index_ >= static_cast<int>(snapshot_.figures.size())) plot_index_ = 0;
  if (plot_index_ < 0) plot_index_ = 0;
  const int total = has_data() ? static_cast<int>(build_rows().size()) : 0;
  scroll_.clamp(total, std::max(1, static_cast<int>(body().h / row_h())));
  if (hot_.kind == DataPanelHit::Kind::Variable &&
      hot_.index >= static_cast<int>(snapshot_.variables.size()))
    hot_ = DataPanelHit{};
  else if (hot_.kind == DataPanelHit::Kind::Figure &&
           hot_.index >= static_cast<int>(snapshot_.figures.size()))
    hot_ = DataPanelHit{};
  ++ui_rev_;
}

void DataPanel::clear() {
  snapshot_ = core::IpythonDataSnapshot{};
  scroll_.reset(0);
  hot_ = DataPanelHit{};
  plot_index_ = 0;
  plot_pixels_.clear();
  plot_w_ = 0;
  plot_h_ = 0;
  plot_key_.clear();
  plot_zoom_ = 0.0;
  ++ui_rev_;
}

void DataPanel::set_page(Page page) {
  if (page_ == page) return;
  page_ = page;
  scroll_.reset(0);
  hot_ = DataPanelHit{};
  ++ui_rev_;
}

void DataPanel::set_filter_focus(bool v) {
  if (filter_focused_ == v) return;
  filter_focused_ = v;
  ++ui_rev_;
}

void DataPanel::filter_append(std::string_view text) {
  if (text.empty()) return;
  filter_.append(text);
  scroll_.reset(0);
  hot_ = DataPanelHit{};
  ++ui_rev_;
}

void DataPanel::filter_backspace() {
  if (filter_.empty()) return;
  size_t cut = filter_.size();
  while (cut > 1 && (static_cast<unsigned char>(filter_[cut - 1]) & 0xC0) == 0x80) --cut;
  filter_.erase(cut - 1);
  scroll_.reset(0);
  hot_ = DataPanelHit{};
  ++ui_rev_;
}

bool DataPanel::filter_caret_rect(double& x, double& y, double& h) const {
  if (!visible_ || !filter_focused_ || page_ != Page::Variables) return false;
  const Rect fr = filter_rect();
  const double caret = measure(filter_);
  const double view_w = std::max(1.0, fr.w - 18.0);
  double scroll = 0.0;
  if (caret > view_w) scroll = caret - view_w + 2.0;
  x = fr.x + 9.0 - scroll + caret + 1.0;
  y = fr.y + 5.0;
  h = fr.h - 10.0;
  return true;
}

void DataPanel::plot_step(int delta) {
  const int n = static_cast<int>(snapshot_.figures.size());
  if (n <= 0 || delta == 0) return;
  plot_index_ = ((plot_index_ + delta) % n + n) % n;
  ++ui_rev_;
}

void DataPanel::plot_zoom_step(int dir) {
  const double base = plot_zoom_ <= 0.0 ? 1.0 : plot_zoom_;
  const double next = std::clamp(base * (dir > 0 ? 1.25 : 0.8), 0.2, 8.0);
  plot_zoom_ = std::abs(next - 1.0) < 0.01 ? 0.0 : next;
  ++ui_rev_;
}

void DataPanel::plot_fit() {
  if (plot_zoom_ == 0.0) return;
  plot_zoom_ = 0.0;
  ++ui_rev_;
}

void DataPanel::set_plot_image(std::vector<unsigned char> pixels, int width, int height,
                               std::string key) {
  plot_pixels_ = std::move(pixels);
  plot_w_ = width;
  plot_h_ = height;
  plot_key_ = std::move(key);
  ++ui_rev_;
}

void DataPanel::clear_figures() {
  snapshot_.figures.clear();
  plot_index_ = 0;
  plot_pixels_.clear();
  plot_w_ = 0;
  plot_h_ = 0;
  plot_key_.clear();
  plot_zoom_ = 0.0;
  hot_ = DataPanelHit{};
  ++ui_rev_;
}

double DataPanel::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[i])));
  }
  return width;
}

Rect DataPanel::tabs_area() const {
  const Rect b = body();
  return Rect{b.x + 8.0, b.y + 4.0, std::max(0.0, b.w - 16.0), tabs_h()};
}

Rect DataPanel::tab_rect(int index) const {
  const Rect ta = tabs_area();
  const double gap = 4.0;
  const double w = std::max(0.0, (ta.w - gap) / 2.0);
  return Rect{ta.x + index * (w + gap), ta.y, w, ta.h - 2.0};
}

Rect DataPanel::filter_rect() const {
  const Rect ta = tabs_area();
  return Rect{area_.x + 8.0, ta.bottom() + 4.0, std::max(0.0, area_.w - 16.0), filter_h()};
}

Rect DataPanel::colhead_rect() const {
  const Rect fr = filter_rect();
  return Rect{area_.x + 8.0, fr.bottom() + 2.0, std::max(0.0, area_.w - 16.0), colhead_h()};
}

double DataPanel::list_top() const { return colhead_rect().bottom() + 2.0; }

Rect DataPanel::plot_toolbar_area() const {
  const Rect ta = tabs_area();
  return Rect{area_.x + 8.0, ta.bottom() + 4.0, std::max(0.0, area_.w - 16.0), toolbar_h()};
}

Rect DataPanel::plot_action_rect(int action) const {
  const Rect ta = plot_toolbar_area();
  const double gap = 2.0;
  const double cell = std::max(0.0, (ta.w - gap * (kPlotActionCount - 1)) / kPlotActionCount);
  return Rect{ta.x + action * (cell + gap), ta.y, cell, ta.h};
}

Rect DataPanel::plot_info_rect() const {
  const Rect tb = plot_toolbar_area();
  return Rect{area_.x + 8.0, tb.bottom() + 4.0, std::max(0.0, area_.w - 16.0), row_h()};
}

Rect DataPanel::plot_area_rect() const {
  const Rect inf = plot_info_rect();
  const double y = inf.bottom() + 4.0;
  return Rect{area_.x + 8.0, y, std::max(0.0, area_.w - 16.0),
              std::max(0.0, area_.bottom() - y - 8.0)};
}

double DataPanel::plot_fit_scale() const {
  if (plot_w_ <= 0 || plot_h_ <= 0) return 1.0;
  const Rect pa = plot_area_rect();
  if (pa.w <= 0 || pa.h <= 0) return 1.0;
  return std::min(pa.w / static_cast<double>(plot_w_), pa.h / static_cast<double>(plot_h_));
}

bool DataPanel::matches_filter(const core::IpythonVariable& variable) const {
  if (filter_.empty()) return true;
  const std::string needle = to_lower_ascii(filter_);
  if (to_lower_ascii(variable.name).find(needle) != std::string::npos) return true;
  if (to_lower_ascii(variable.type).find(needle) != std::string::npos) return true;
  if (to_lower_ascii(variable.shape).find(needle) != std::string::npos) return true;
  if (to_lower_ascii(variable.summary).find(needle) != std::string::npos) return true;
  return false;
}

std::vector<int> DataPanel::filtered_vars() const {
  std::vector<int> out;
  out.reserve(snapshot_.variables.size());
  for (int i = 0; i < static_cast<int>(snapshot_.variables.size()); ++i)
    if (matches_filter(snapshot_.variables[static_cast<size_t>(i)])) out.push_back(i);
  return out;
}

std::vector<DataPanel::Row> DataPanel::build_rows() const {
  std::vector<Row> rows;
  if (!snapshot_.error.empty()) rows.push_back({Row::Kind::Error, -1, false});
  const std::vector<int> vars = filtered_vars();
  rows.push_back({Row::Kind::VarHeader, -1, false});
  if (vars.empty()) rows.push_back({Row::Kind::EmptyVars, -1, false});
  for (int vi : vars) {
    rows.push_back({Row::Kind::Variable, vi, false});
    rows.push_back({Row::Kind::Variable, vi, true});
  }
  rows.push_back({Row::Kind::FigureHeader, -1, false});
  for (int fi = 0; fi < static_cast<int>(snapshot_.figures.size()); ++fi)
    rows.push_back({Row::Kind::Figure, fi, false});
  return rows;
}

DataPanelHit DataPanel::hit_at(double x, double y) const {
  if (!visible_ || !has_data()) return {};
  if (x < area_.x || x >= area_.right() || y < area_.y || y >= area_.bottom()) return {};
  for (int i = 0; i < 2; ++i) {
    const Rect tr = tab_rect(i);
    if (x >= tr.x && x < tr.right() && y >= tr.y && y < tr.bottom())
      return {DataPanelHit::Kind::PageTab, i};
  }
  if (page_ == Page::Variables) {
    const Rect fr = filter_rect();
    if (x >= fr.x && x < fr.right() && y >= fr.y && y < fr.bottom())
      return {DataPanelHit::Kind::Filter, 0};
    const double top = list_top();
    if (y < top) return {};
    const std::vector<Row> rows = build_rows();
    if (rows.empty()) return {};
    const int row = scroll_.hit_row(y - top, row_h(), static_cast<int>(rows.size()));
    if (row < 0 || row >= static_cast<int>(rows.size())) return {};
    const Row& r = rows[static_cast<size_t>(row)];
    if (r.kind == Row::Kind::Variable)
      return {DataPanelHit::Kind::Variable, r.index};
    if (r.kind == Row::Kind::Figure) return {DataPanelHit::Kind::Figure, r.index};
    return {};
  }
  // Figures 页：工具条按钮 / 图区点击打开大图。
  for (int i = 0; i < kPlotActionCount; ++i) {
    const Rect ar = plot_action_rect(i);
    if (x >= ar.x && x < ar.right() && y >= ar.y && y < ar.bottom())
      return {DataPanelHit::Kind::PlotAction, i};
  }
  const Rect pa = plot_area_rect();
  const Rect inf = plot_info_rect();
  if (!snapshot_.figures.empty() &&
      ((x >= pa.x && x < pa.right() && y >= pa.y && y < pa.bottom()) ||
       (x >= inf.x && x < inf.right() && y >= inf.y && y < inf.bottom())))
    return {DataPanelHit::Kind::Figure, std::clamp(plot_index_, 0,
                                                   static_cast<int>(snapshot_.figures.size()) - 1)};
  return {};
}

void DataPanel::mouse_move(double x, double y) {
  if (!visible_) return;
  const DataPanelHit next = hit_at(x, y);
  if (next != hot_) {
    hot_ = next;
    ++ui_rev_;
  }
}

void DataPanel::scroll(double rows) {
  if (!has_data()) return;
  if (page_ == Page::Figures) {
    if (rows > 0)
      plot_step(1);
    else if (rows < 0)
      plot_step(-1);
    return;
  }
  const std::vector<Row> list = build_rows();
  const double top = list_top();
  const double rh = row_h();
  const double vis = std::max(1.0, std::max(0.0, area_.bottom() - top) / rh);
  scroll_.wheel_by_rows(rows, lh_, rh, static_cast<int>(list.size()), vis);
}

DataPanelHit DataPanel::mouse_down(double x, double y) {
  if (!visible_) return {};
  return hit_at(x, y);
}

void DataPanel::draw(Painter& p, const Theme& t) {
  if (!visible_) return;
  UiFontScope ui_font(p);
  p.fill(area_, t.sidebar);
  const double hh = header_h();
  p.fill(Rect{area_.x, area_.y, area_.w, hh}, t.sidebar);
  p.fill(Rect{area_.x, area_.y + hh - 1, area_.w, 1}, t.hairline);
  const double hb = area_.y + (hh - lh_) / 2 + asc_;
  p.text(area_.x + 14, hb, "IPython 数据", t.text_secondary);

  const Rect b = body();
  p.save();
  p.clip(b);
  if (!has_data()) {
    double y = b.y + 10;
    if (!snapshot_.error.empty()) {
      const std::string prefix = snapshot_.valid ? "错误：" : "快照解析失败：";
      draw_clipped(p, area_.x + 14, area_.right() - 8, y + (row_h() - lh_) / 2 + asc_,
                   prefix + snapshot_.error, t.syntax_error, lh_, asc_);
      y += row_h();
    }
    static const char* kHint[] = {
        "在 IPython 中运行代码后，",
        "变量和 matplotlib 图会显示",
        "在这里。",
        "可在运行菜单中选择",
        "「在 IPython 中运行当前文件」",
    };
    for (const char* line : kHint) {
      draw_clipped(p, area_.x + 14, area_.right() - 10, y + (row_h() - lh_) / 2 + asc_, line,
                   t.text_tertiary, lh_, asc_);
      y += row_h();
    }
    p.restore();
    p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
    return;
  }

  // 页签：变量 / 图（沿用旧标题文本以便状态展示）。
  for (int ti = 0; ti < 2; ++ti) {
    const Rect tr = tab_rect(ti);
    if (tr.w <= 0) continue;
    const bool active = (ti == 0) == (page_ == Page::Variables);
    const bool hot = hot_.kind == DataPanelHit::Kind::PageTab && hot_.index == ti;
    if (active)
      p.fill_rounded(tr, 4, ui_active_row(t));
    else if (hot)
      p.fill_rounded(tr, 4, ui_hover(t));
    const std::string label =
        ti == 0 ? "变量 (" + std::to_string(snapshot_.variables.size()) + ")"
                : "图 (" + std::to_string(snapshot_.figures.size()) + ")";
    draw_clipped(p, tr.x + 7, tr.right() - 4, tr.y + (tr.h - lh_) / 2 + asc_, label,
                 active ? t.text_primary : t.text_secondary, lh_, asc_);
  }

  if (page_ == Page::Variables) {
    const Rect fr = filter_rect();
    const bool fhot = hot_.kind == DataPanelHit::Kind::Filter;
    p.fill_rounded(fr, 5, t.elevated);
    p.frame_rounded(fr, 5, filter_focused_ ? t.accent : (fhot ? t.border : t.hairline), 1.0);
    const double fy = fr.y + (fr.h - lh_) / 2 + asc_;
    p.save();
    p.clip(Rect{fr.x + 6, fr.y, std::max(0.0, fr.w - 12), fr.h});
    if (!filter_.empty())
      p.text(fr.x + 9, fy, filter_, t.text_primary);
    else
      p.text(fr.x + 9, fy, "过滤变量（名称/类型/值）", t.text_tertiary);
    if (filter_focused_) {
      double cx = 0, cy = 0, ch = 0;
      if (filter_caret_rect(cx, cy, ch)) p.fill(Rect{cx, cy, 1, ch}, t.accent);
    }
    p.restore();

    // 列头：Name / Type / Size / Value。
    const Rect ch = colhead_rect();
    const double cb = ch.y + (ch.h - lh_) / 2 + asc_;
    const double cx = area_.x + 14;
    const double cright = area_.right() - 8;
    const double cw = std::max(0.0, cright - cx);
    draw_clipped(p, cx, cx + cw * 0.36 - 6, cb, "Name", t.text_tertiary, lh_, asc_);
    draw_clipped(p, cx + cw * 0.36, cx + cw * 0.64 - 6, cb, "Type", t.text_tertiary, lh_, asc_);
    draw_clipped(p, cx + cw * 0.64, cright, cb, "Size", t.text_tertiary, lh_, asc_);
    p.fill(Rect{area_.x + 8, ch.bottom() - 1, std::max(0.0, area_.w - 16), 1}, t.hairline);

    const std::vector<Row> rows = build_rows();
    const double top = list_top();
    const double area_h = std::max(0.0, area_.bottom() - top);
    const double vis_rows = std::max(1.0, area_h / row_h());
    scroll_.clamp(static_cast<int>(rows.size()), vis_rows);
    scroll_.step_frame();
    const int first = scroll_.draw_first_row(static_cast<int>(rows.size()));
    const int end = scroll_.draw_end_row(static_cast<int>(rows.size()), vis_rows);
    const double frac_y = scroll_.draw_frac_y(row_h(), p.pixel_scale());
    const bool need_scroll = static_cast<int>(rows.size()) > static_cast<int>(std::floor(vis_rows));
    const double pad_r = need_scroll ? 12.0 : 8.0;
    for (int i = first; i < end; ++i) {
      const double y = top + (i - first) * row_h() - frac_y;
      const double baseline = y + (row_h() - lh_) / 2 + asc_;
      const Row& r = rows[static_cast<size_t>(i)];
      DataPanelHit rh{};
      if (r.kind == Row::Kind::Variable)
        rh = {DataPanelHit::Kind::Variable, r.index};
      else if (r.kind == Row::Kind::Figure)
        rh = {DataPanelHit::Kind::Figure, r.index};
      if (rh.kind != DataPanelHit::Kind::Nothing && rh == hot_) {
        p.fill_rounded(Rect{area_.x + 6, y + 1,
                            std::max(0.0, area_.w - 12 - (need_scroll ? 5 : 0)), row_h() - 2},
                       5.0, t.hover);
      }
      if (r.kind == Row::Kind::Error) {
        const std::string prefix = snapshot_.valid ? "错误：" : "快照解析失败：";
        draw_clipped(p, area_.x + 14, area_.right() - pad_r, baseline,
                     prefix + snapshot_.error, t.syntax_error, lh_, asc_);
      } else if (r.kind == Row::Kind::VarHeader) {
        p.text(area_.x + 14, baseline,
               "变量 (" + std::to_string(snapshot_.variables.size()) + ")", t.text_tertiary);
      } else if (r.kind == Row::Kind::EmptyVars) {
        p.text(area_.x + 14, baseline, "没有匹配的变量", t.text_tertiary);
      } else if (r.kind == Row::Kind::Variable) {
        const core::IpythonVariable& v = snapshot_.variables[static_cast<size_t>(r.index)];
        const double x = area_.x + 14;
        const double right = area_.right() - pad_r;
        const double w = std::max(0.0, right - x);
        if (!r.second) {
          const double x1 = x;
          const double x2 = x + w * 0.36;
          const double x3 = x + w * 0.64;
          draw_clipped(p, x1, x2 - 6, baseline, v.name, t.text_primary, lh_, asc_);
          draw_clipped(p, x2, x3 - 6, baseline, v.type, t.syntax_type, lh_, asc_);
          draw_clipped(p, x3, right, baseline, v.shape, t.text_secondary, lh_, asc_);
        } else if (!v.summary.empty()) {
          draw_clipped(p, x + 6, right, baseline, v.summary, t.text_secondary, lh_, asc_);
        }
      } else if (r.kind == Row::Kind::FigureHeader) {
        p.text(area_.x + 14, baseline,
               "图 (" + std::to_string(snapshot_.figures.size()) + ")", t.text_tertiary);
      } else if (r.kind == Row::Kind::Figure) {
        if (r.index >= 0 && r.index < static_cast<int>(snapshot_.figures.size())) {
          const core::IpythonFigure& fig = snapshot_.figures[static_cast<size_t>(r.index)];
          const std::string label =
              "图 " + std::to_string(r.index + 1) + "  " + fig.file;
          draw_clipped(p, area_.x + 14, area_.right() - pad_r, baseline, label,
                       t.text_primary, lh_, asc_);
        }
      }
    }
    if (need_scroll && area_h > 20.0) {
      const double track_h = std::max(0.0, area_h - 6.0);
      const double thumb_h = std::max(20.0, track_h * vis_rows / static_cast<double>(rows.size()));
      const double thumb_y =
          top + 3.0 + (track_h - thumb_h) * scroll_.ratio(static_cast<int>(rows.size()), vis_rows);
      p.fill_rounded(Rect{area_.right() - 5, top + 3.0, 3.5, track_h}, 1.75,
                     t.text_tertiary.with_alpha(0.08));
      p.fill_rounded(Rect{area_.right() - 5, thumb_y, 3.5, thumb_h}, 1.75,
                     t.text_tertiary.with_alpha(0.40));
    }
  } else {
    // Plots 面板：工具条 + 当前图信息 + 自适应/缩放图预览。
    for (int i = 0; i < kPlotActionCount; ++i) {
      const Rect ar = plot_action_rect(i);
      if (ar.w <= 0) continue;
      const bool hot = hot_.kind == DataPanelHit::Kind::PlotAction && hot_.index == i;
      p.fill_rounded(ar, 4, hot ? ui_hover(t) : t.elevated);
      p.frame_rounded(ar, 4, t.hairline, 1);
      const std::string label = kPlotLabels[i];
      const double lw = p.text_width(label);
      p.save();
      p.clip(ar);
      p.text(ar.x + std::max(1.0, (ar.w - lw) / 2), ar.y + (ar.h - lh_) / 2 + asc_, label,
             t.text_secondary);
      p.restore();
    }
    const Rect inf = plot_info_rect();
    const double ib = inf.y + (inf.h - lh_) / 2 + asc_;
    if (snapshot_.figures.empty()) {
      p.text(area_.x + 14, ib, "还没有图", t.text_tertiary);
    } else {
      const int n = static_cast<int>(snapshot_.figures.size());
      const int idx = std::clamp(plot_index_, 0, n - 1);
      const int pct = static_cast<int>(std::lround((plot_zoom_ > 0.0 ? plot_zoom_ : 1.0) * 100.0));
      const std::string info = std::to_string(idx + 1) + "/" + std::to_string(n) + "  " +
                               snapshot_.figures[static_cast<size_t>(idx)].file + "  " +
                               std::to_string(pct) + "%";
      draw_clipped(p, area_.x + 14, area_.right() - 8, ib, info, t.text_secondary, lh_, asc_);
    }
    const Rect pa = plot_area_rect();
    if (snapshot_.figures.empty()) {
      p.text(pa.x + 6, pa.y + 24, "运行 matplotlib 绘图代码后，", t.text_tertiary);
      p.text(pa.x + 6, pa.y + 24 + lh_ + 2, "图会显示在这里。", t.text_tertiary);
    } else if (plot_pixels_.empty() || plot_w_ <= 0 || plot_h_ <= 0) {
      p.text(pa.x + 6, pa.y + 24, "正在加载图…", t.text_tertiary);
    } else {
      const double scale = plot_fit_scale() * (plot_zoom_ > 0.0 ? plot_zoom_ : 1.0);
      const double dw = plot_w_ * scale;
      const double dh = plot_h_ * scale;
      const double dx = pa.x + (pa.w - dw) / 2.0;
      const double dy = pa.y + (pa.h - dh) / 2.0;
      p.save();
      p.clip(pa);
      p.image(Rect{dx, dy, dw, dh}, plot_pixels_.data(), plot_w_, plot_h_);
      p.restore();
      p.frame(pa, t.hairline, 1.0);
      if (hot_.kind == DataPanelHit::Kind::Figure && hot_.index == plot_index_)
        p.frame(pa, t.accent.with_alpha(0.5), 1.0);
    }
  }

  p.restore();
  p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
}

DataPreviewTabContent::DataPreviewTabContent(const core::IpythonVariable& variable) {
  set_variable(variable);
}

void DataPreviewTabContent::set_metrics(double advance, double advance_wide, double line_height,
                                        double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DataPreviewTabContent::set_variable(const core::IpythonVariable& variable) {
  const std::string old_key = key_;
  key_ = "ipython-var:" + variable.name;
  title_ = variable.name;
  if (!variable.type.empty()) title_ += "  [" + variable.type + "]";
  lines_.clear();
  lines_.push_back({"变量：" + variable.name, 0});
  if (!variable.type.empty()) lines_.push_back({"类型：" + variable.type, 1});
  if (!variable.shape.empty()) lines_.push_back({"形状：" + variable.shape, 1});
  if (!variable.summary.empty()) lines_.push_back({"摘要：" + variable.summary, 1});
  has_table_ = variable.has_table && !variable.table_columns.empty();
  table_truncated_ = variable.table_truncated;
  table_columns_ = variable.table_columns;
  table_index_ = variable.table_index;
  table_rows_ = variable.table_rows;
  if (has_table_) {
    if (table_truncated_) lines_.push_back({"表格已截断，仅显示前若干行列", 1});
  } else if (variable.preview.empty()) {
    lines_.push_back({"无表格预览", 1});
  } else {
    size_t pos = 0;
    for (;;) {
      const size_t eol = variable.preview.find('\n', pos);
      std::string line = eol == std::string::npos ? variable.preview.substr(pos)
                                                  : variable.preview.substr(pos, eol - pos);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      lines_.push_back({std::move(line), 2});
      if (eol == std::string::npos) break;
      pos = eol + 1;
    }
  }
  meta_lines_ = static_cast<int>(lines_.size());
  if (key_ != old_key) {
    scroll_.reset(0);
    scroll_x_ = 0.0;
  }
  scroll_.clamp(total_rows(), std::max(1.0, visible_rows()));
  clamp_scroll_x();
  ++ui_rev_;
}

int DataPreviewTabContent::total_rows() const {
  return static_cast<int>(lines_.size()) +
         (has_table_ ? 1 + static_cast<int>(table_rows_.size()) : 0);
}

double DataPreviewTabContent::visible_rows() const {
  const double body_h = std::max(0.0, pane_.h - 16.0);
  return std::max(1.0, body_h / row_h());
}

void DataPreviewTabContent::scroll_by_rows(double rows) {
  scroll_.wheel_by_rows(rows, lh_, row_h(), total_rows(), visible_rows());
}

double DataPreviewTabContent::measure(std::string_view text) const {
  double width = 0;
  for (size_t i = 0; i < text.size();) {
    width += core::utf8_wide(text, i) ? adv_wide_ : adv_;
    i += std::max<size_t>(1, core::utf8_len(static_cast<unsigned char>(text[i])));
  }
  return width;
}

std::vector<double> DataPreviewTabContent::table_col_widths() const {
  std::vector<double> widths(table_columns_.size(), 24.0);
  for (size_t c = 0; c < table_columns_.size(); ++c) {
    double w = measure(table_columns_[c]) + 10.0;
    for (const auto& row : table_rows_) {
      if (c < row.size()) w = std::max(w, measure(row[c]) + 10.0);
    }
    widths[c] = std::clamp(w, 24.0, 180.0);
  }
  return widths;
}

double DataPreviewTabContent::index_col_width() const {
  if (table_index_.empty()) return 0.0;
  double w = measure("Index") + 10.0;
  for (const std::string& label : table_index_) w = std::max(w, measure(label) + 10.0);
  return std::clamp(w, 24.0, 100.0);
}

double DataPreviewTabContent::table_total_width() const {
  const std::vector<double> widths = table_col_widths();
  double total = index_col_width();
  for (double w : widths) total += w;
  return total;
}

void DataPreviewTabContent::clamp_scroll_x() {
  if (!has_table_) {
    scroll_x_ = 0.0;
    return;
  }
  const double view_w = std::max(1.0, pane_.w - 28.0);
  scroll_x_ = std::clamp(scroll_x_, 0.0, std::max(0.0, table_total_width() - view_w));
}

bool DataPreviewTabContent::scroll(double rows, bool horizontal, bool ctrl, int x, int y) {
  (void)ctrl;
  (void)x;
  (void)y;
  if (horizontal && has_table_) {
    const double before = scroll_x_;
    scroll_x_ += rows * adv_ * 4.0;
    clamp_scroll_x();
    if (scroll_x_ != before) ++scroll_.rev;
    return true;
  }
  scroll_by_rows(rows);
  return true;
}

bool DataPreviewTabContent::key(const KeyEvent& ev) {
  if (ev.ctrl || ev.alt) return false;
  const double page = std::max(1.0, std::floor(visible_rows()));
  switch (ev.key) {
    case Key::Up:
      scroll_by_rows(-1);
      return true;
    case Key::Down:
      scroll_by_rows(1);
      return true;
    case Key::PageUp:
      scroll_by_rows(-page);
      return true;
    case Key::PageDown:
      scroll_by_rows(page);
      return true;
    case Key::Home:
      if (scroll_.pos != 0.0 || scroll_.animating()) {
        scroll_.reset(0);
      }
      return true;
    case Key::End:
      scroll_.scroll_to(1e9, total_rows(), visible_rows());
      return true;
    case Key::Left:
      if (has_table_ && scroll_x_ > 0.0) {
        scroll_x_ = std::max(0.0, scroll_x_ - adv_ * 6.0);
        clamp_scroll_x();
        ++scroll_.rev;
      }
      return true;
    case Key::Right:
      if (has_table_) {
        const double before = scroll_x_;
        scroll_x_ += adv_ * 6.0;
        clamp_scroll_x();
        if (scroll_x_ != before) ++scroll_.rev;
      }
      return true;
    default:
      return true;  // 只读标签吞掉普通键，别落到隐藏文档编辑器上
  }
}

bool DataPreviewTabContent::mouse_down(int x, int y, bool double_click, bool ctrl, bool shift) {
  (void)x;
  (void)y;
  (void)double_click;
  (void)ctrl;
  (void)shift;
  return true;  // 只读预览：吞掉点击，别落到空白文档编辑器上
}

void DataPreviewTabContent::draw(Painter& p, const Theme& t, const Rect& pane, bool) {
  pane_ = pane;
  p.save();
  p.clip(pane);
  p.fill(pane, t.window);
  const int total = total_rows();
  const double rh = row_h();
  const double vis = visible_rows();
  scroll_.clamp(total, vis);
  scroll_.step_frame();
  clamp_scroll_x();
  const int first = scroll_.draw_first_row(total);
  const int end = scroll_.draw_end_row(total, vis);
  const double frac_y = scroll_.draw_frac_y(rh, p.pixel_scale());
  // 宽 DataFrame 一行可能有上万字符，按当前 pane 宽度只取能放下的前缀，避免每帧整行绘制。
  const double max_w = std::max(0.0, pane.w - 28.0);
  const int line_count = static_cast<int>(lines_.size());
  const std::vector<double> widths = has_table_ ? table_col_widths() : std::vector<double>{};
  const double idx_w = has_table_ ? index_col_width() : 0.0;
  const double total_w = has_table_ ? table_total_width() : 0.0;
  const double start_x = pane.x + 14.0 - scroll_x_;
  for (int i = first; i < end; ++i) {
    const double y = pane.y + 8 + (i - first) * rh - frac_y;
    const double baseline = y + (rh - lh_) / 2 + asc_;
    if (i < line_count) {
      const Line& line = lines_[static_cast<size_t>(i)];
      const Color color = line.kind == 1 ? t.text_secondary : t.text_primary;
      if (max_w <= 0 || line.text.empty()) continue;
      std::string_view text = line.text;
      size_t cut = 0;
      double width = 0.0;
      while (cut < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[cut]);
        const size_t len = std::max<size_t>(1, core::utf8_len(lead));
        const double adv = lead < 0x80 ? adv_ : adv_wide_;
        if (width + adv > max_w) break;
        width += adv;
        cut += len;
      }
      text = text.substr(0, cut);
      if (!text.empty()) p.text(pane.x + 14, baseline, text, color);
      continue;
    }
    if (!has_table_) continue;
    const int ridx = i - line_count;  // 0 = 表头，1.. = 数据行
    if (ridx == 0) {
      p.fill(Rect{pane.x + 2, y, std::max(0.0, pane.w - 4), rh}, t.elevated);
      double cx = start_x;
      if (idx_w > 0) {
        p.save();
        p.clip(Rect{cx + 1, baseline - asc_ - 3, idx_w - 3, lh_ + 6});
        p.text(cx + 4, baseline, "Index", t.text_tertiary);
        p.restore();
        cx += idx_w;
      }
      for (size_t c = 0; c < widths.size(); ++c) {
        p.save();
        p.clip(Rect{cx + 1, baseline - asc_ - 3, widths[c] - 3, lh_ + 6});
        p.text(cx + 4, baseline, table_columns_[c], t.text_secondary);
        p.restore();
        cx += widths[c];
      }
      p.fill(Rect{pane.x + 2, y + rh - 1, std::max(0.0, pane.w - 4), 1}, t.hairline);
    } else {
      const size_t row = static_cast<size_t>(ridx - 1);
      if (row >= table_rows_.size()) continue;
      double cx = start_x;
      if (idx_w > 0) {
        const std::string label = row < table_index_.size() ? table_index_[row]
                                                            : std::to_string(row);
        p.save();
        p.clip(Rect{cx + 1, baseline - asc_ - 3, idx_w - 3, lh_ + 6});
        p.text(cx + 4, baseline, label, t.text_tertiary);
        p.restore();
        cx += idx_w;
      }
      for (size_t c = 0; c < widths.size() && c < table_rows_[row].size(); ++c) {
        p.save();
        p.clip(Rect{cx + 1, baseline - asc_ - 3, widths[c] - 3, lh_ + 6});
        p.text(cx + 4, baseline, table_rows_[row][c], t.text_primary);
        p.restore();
        cx += widths[c];
      }
    }
  }
  // 横向滚动条（表格宽度超过视口时显示）。
  if (has_table_ && total_w > max_w && max_w > 0) {
    const Rect track{pane.x + 14, pane.bottom() - 7, max_w, 4};
    const double thumb_w = std::max(24.0, track.w * max_w / total_w);
    const double span = std::max(1.0, track.w - thumb_w);
    const double frac = std::clamp(scroll_x_ / std::max(1.0, total_w - max_w), 0.0, 1.0);
    p.fill_rounded(track, 2, t.text_tertiary.with_alpha(0.12));
    p.fill_rounded(Rect{track.x + span * frac, track.y, thumb_w, track.h}, 2,
                   t.text_tertiary.with_alpha(0.45));
  }
  p.restore();
}

std::unique_ptr<TabContent> make_data_preview_tab_content(const core::IpythonVariable& variable) {
  return std::make_unique<DataPreviewTabContent>(variable);
}

}  // namespace ui
