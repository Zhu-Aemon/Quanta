#include "ui/data_panel.h"

#include <algorithm>
#include <cmath>
#include <utility>

#include "core/text.h"

namespace ui {
namespace {

void text_fit(Painter& p, double x, double right, double baseline, std::string_view text,
              Color color) {
  const double available = right - x;
  if (available <= 0 || text.empty()) return;
  if (p.text_width(text) <= available) {
    p.text(x, baseline, text, color);
    return;
  }
  constexpr std::string_view ellipsis = "…";
  const double budget = available - p.text_width(ellipsis);
  size_t cut = 0;
  while (cut < text.size()) {
    const size_t next =
        std::min(text.size(), cut + std::max<size_t>(1, core::utf8_len(text[cut])));
    if (p.text_width(text.substr(0, next)) > budget) break;
    cut = next;
  }
  p.text(x, baseline, std::string(text.substr(0, cut)) + std::string(ellipsis), color);
}

}  // namespace

void DataPanel::set_metrics(double advance, double advance_wide, double line_height,
                            double ascent) {
  adv_ = advance;
  adv_wide_ = advance_wide;
  lh_ = line_height;
  asc_ = ascent;
}

void DataPanel::set_snapshot(core::IpythonDataSnapshot snapshot) {
  snapshot_ = std::move(snapshot);
  const int total = has_data() ? total_rows() : 0;
  scroll_.clamp(total, std::max(1.0, body().h / row_h()));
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
  ++ui_rev_;
}

DataPanelHit DataPanel::hit_for_row(int row) const {
  if (row < 0) return {};
  if (row == error_row() || row == vars_header_row() || row == figs_header_row()) return {};
  const int first_var = vars_first_row();
  const int var_rows = static_cast<int>(snapshot_.variables.size()) * 2;
  if (row >= first_var && row < first_var + var_rows) {
    return {DataPanelHit::Kind::Variable, (row - first_var) / 2};
  }
  if (row >= figs_first_row() && row < total_rows()) {
    return {DataPanelHit::Kind::Figure, row - figs_first_row()};
  }
  return {};
}

DataPanelHit DataPanel::hit_at(double x, double y) const {
  const Rect b = body();
  if (x < area_.x || x >= area_.right() || y < b.y || y >= b.bottom()) return {};
  if (!has_data()) return {};
  const int row = scroll_.hit_row(y - b.y, row_h(), total_rows());
  return hit_for_row(row);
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
  const double rh = row_h();
  const double vis_rows = std::max(1.0, body().h / rh);
  scroll_.wheel_by_rows(rows, lh_, rh, has_data() ? total_rows() : 0, vis_rows);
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
  const double rh = row_h();
  if (!has_data()) {
    double y = b.y + 10;
    if (!snapshot_.error.empty()) {
      const std::string prefix = snapshot_.valid ? "错误：" : "快照解析失败：";
      text_fit(p, area_.x + 14, area_.right() - 8, y + (rh - lh_) / 2 + asc_,
               prefix + snapshot_.error, t.syntax_error);
      y += rh;
    }
    // 空状态手写短行，避免在窄侧栏里把提示截成看不懂的半句。
    static const char* kHint[] = {
        "在 IPython 中运行代码后，",
        "变量和 matplotlib 图会显示",
        "在这里。",
        "可在运行菜单中选择",
        "「在 IPython 中运行当前文件」",
    };
    for (const char* line : kHint) {
      text_fit(p, area_.x + 14, area_.right() - 10, y + (rh - lh_) / 2 + asc_, line,
               t.text_tertiary);
      y += rh;
    }
    p.restore();
    p.fill(Rect{area_.right() - 1, area_.y, 1, area_.h}, t.border);
    return;
  }

  const int total = total_rows();
  const double vis_rows = std::max(1.0, b.h / rh);
  scroll_.clamp(total, vis_rows);
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(total);
  const int end = scroll_.draw_end_row(total, vis_rows);
  const double frac_y = scroll_.draw_frac_y(rh, p.pixel_scale());
  const bool need_scroll = total > static_cast<int>(std::floor(vis_rows));
  const double pad_r = need_scroll ? 10.0 : 8.0;
  const int first_var = vars_first_row();
  const int var_rows = static_cast<int>(snapshot_.variables.size()) * 2;
  const int figs_first = figs_first_row();
  for (int i = first; i < end; ++i) {
    const double y = b.y + (i - first) * rh - frac_y;
    const double baseline = y + (rh - lh_) / 2 + asc_;
    const DataPanelHit hit = hit_for_row(i);
    if (hit.kind != DataPanelHit::Kind::Nothing && hit == hot_) {
      p.fill_rounded(Rect{area_.x + 6, y + 1, std::max(0.0, area_.w - 12 - (need_scroll ? 5 : 0)),
                          rh - 2},
                     5.0, t.hover);
    }
    if (i == error_row()) {
      const std::string prefix = snapshot_.valid ? "错误：" : "快照解析失败：";
      text_fit(p, area_.x + 14, area_.right() - pad_r, baseline, prefix + snapshot_.error,
               t.syntax_error);
      continue;
    }
    if (i == vars_header_row()) {
      p.text(area_.x + 14, baseline,
             "变量 (" + std::to_string(snapshot_.variables.size()) + ")", t.text_tertiary);
      continue;
    }
    if (i >= first_var && i < first_var + var_rows) {
      const int vi = (i - first_var) / 2;
      const core::IpythonVariable& v = snapshot_.variables[static_cast<size_t>(vi)];
      const double x = area_.x + 14;
      const double right = area_.right() - pad_r;
      if ((i - first_var) % 2 == 0) {
        std::string meta = v.type;
        if (!v.shape.empty()) {
          if (!meta.empty()) meta += " · ";
          meta += v.shape;
        }
        double name_right = right;
        if (!meta.empty()) {
          const double pill_w = std::min((right - x) * 0.56, p.text_width(meta) + 12.0);
          const double pill_h = std::max(16.0, lh_ - 2.0);
          const Rect pill{right - pill_w, y + (rh - pill_h) * 0.5, pill_w, pill_h};
          p.fill_rounded(pill, 4.0, t.elevated);
          p.frame_rounded(pill, 4.0, t.hairline, 1.0);
          text_fit(p, pill.x + 6.0, pill.right() - 6.0, baseline, meta, t.syntax_type);
          name_right = pill.x - 8.0;
        }
        text_fit(p, x, name_right, baseline, v.name, t.text_primary);
      } else if (!v.summary.empty()) {
        text_fit(p, x + 6, right, baseline, v.summary, t.text_secondary);
      }
      continue;
    }
    if (i == figs_header_row()) {
      p.text(area_.x + 14, baseline,
             "图 (" + std::to_string(snapshot_.figures.size()) + ")", t.text_tertiary);
      continue;
    }
    if (i >= figs_first) {
      const int fi = i - figs_first;
      if (fi >= 0 && fi < static_cast<int>(snapshot_.figures.size())) {
        const core::IpythonFigure& fig = snapshot_.figures[static_cast<size_t>(fi)];
        const std::string label = "图 " + std::to_string(fi + 1) + "  " + fig.file;
        text_fit(p, area_.x + 14, area_.right() - pad_r, baseline, label, t.text_primary);
      }
    }
  }
  if (need_scroll && b.h > 20.0) {
    const double track_h = std::max(0.0, b.h - 6.0);
    const double thumb_h = std::max(20.0, track_h * vis_rows / static_cast<double>(total));
    const double thumb_y = b.y + 3.0 + (track_h - thumb_h) * scroll_.ratio(total, vis_rows);
    p.fill_rounded(Rect{area_.right() - 5, b.y + 3.0, 3.5, track_h}, 1.75,
                   t.text_tertiary.with_alpha(0.08));
    p.fill_rounded(Rect{area_.right() - 5, thumb_y, 3.5, thumb_h}, 1.75,
                   t.text_tertiary.with_alpha(0.40));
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
  if (variable.preview.empty()) {
    lines_.push_back({"无表格预览", 1});
  } else {
    size_t pos = 0;
    for (;;) {
      const size_t eol = variable.preview.find('\n', pos);
      std::string line = eol == std::string::npos
                             ? variable.preview.substr(pos)
                             : variable.preview.substr(pos, eol - pos);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      lines_.push_back({std::move(line), 2});
      if (eol == std::string::npos) break;
      pos = eol + 1;
    }
  }
  if (key_ != old_key) {
    scroll_.reset(0);
  }
  const int total = static_cast<int>(lines_.size());
  scroll_.clamp(total, std::max(1.0, visible_rows()));
  ++ui_rev_;
}

double DataPreviewTabContent::visible_rows() const {
  const double body_h = std::max(0.0, pane_.h - 16.0);
  return std::max(1.0, body_h / row_h());
}

void DataPreviewTabContent::scroll_by_rows(double rows) {
  scroll_.wheel_by_rows(rows, lh_, row_h(), static_cast<int>(lines_.size()), visible_rows());
}

bool DataPreviewTabContent::scroll(double rows, bool horizontal, bool ctrl, int x, int y) {
  (void)horizontal;
  (void)ctrl;
  (void)x;
  (void)y;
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
      scroll_.scroll_to(1e9, static_cast<int>(lines_.size()), visible_rows());
      return true;
    default:
      return true;  // 只读标签吞掉普通键，别落到隐藏文档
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
  const int total = static_cast<int>(lines_.size());
  const double rh = row_h();
  const double vis = visible_rows();
  scroll_.clamp(total, vis);
  scroll_.step_frame();
  const int first = scroll_.draw_first_row(total);
  const int end = scroll_.draw_end_row(total, vis);
  const double frac_y = scroll_.draw_frac_y(rh, p.pixel_scale());
  // 宽 DataFrame 一行可能有上万字符，按当前 pane 宽度只取能放下的前缀，避免每帧整行绘制。
  const double max_w = pane.w - 28.0;
  for (int i = first; i < end; ++i) {
    const double y = pane.y + 8 + (i - first) * rh - frac_y;
    const double baseline = y + (rh - lh_) / 2 + asc_;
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
  }
  p.restore();
}

std::unique_ptr<TabContent> make_data_preview_tab_content(const core::IpythonVariable& variable) {
  return std::make_unique<DataPreviewTabContent>(variable);
}

}  // namespace ui
