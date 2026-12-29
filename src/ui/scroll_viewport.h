#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "ui/painter.h"
#include "ui/retained.h"
#include "ui/scroll_model.h"

namespace ui {

/// 所有可滚动视图（EditorView / DiffView / Sidebar / SearchView / GitLogView / Scm /
/// Outline / DebugPanel / DataPanel / RebaseView / Problems / Ports / RemotePanel / Settings）
/// 的共享滚动实现基类：
/// - 统一持有 vscroll_ / hscroll_（同一临界阻尼弹簧、物理像素步进、0.15px/1.5px·s⁻¹ 收敛阈值）；
/// - 统一提供 animating() / set_anim_dt_ms() / set_smooth_scroll() / scroll_revision()；
/// - 统一提供 begin_scroll_blit_frame() / finish_scroll_blit_frame()，保证不同视图
///   的 dpr 像素格对齐、scroll_copy 搬运、整行脏条带裁剪与 FrameUpdate 上报不可能各自漂移。
class ScrollViewport {
 public:
  virtual ~ScrollViewport() = default;

  bool animating() const { return vscroll_.animating() || hscroll_.animating(); }

  void set_anim_dt_ms(double dt_ms) {
    vscroll_.set_dt_ms(dt_ms);
    hscroll_.set_dt_ms(dt_ms);
  }

  void set_smooth_scroll(bool on) {
    vscroll_.smooth_enabled = on;
    hscroll_.smooth_enabled = on;
    if (!on) {
      vscroll_.reset(vscroll_.pos);
      hscroll_.reset(hscroll_.pos);
    }
  }

  double visual_scroll_pos() const { return vscroll_.draw_pos(); }

  uint64_t viewport_scroll_revision() const {
    return rev_mix(rev_mix(vscroll_.rev, hscroll_.rev), animating() ? 1u : 0u);
  }

  const FrameUpdate& last_frame_update() const { return last_frame_update_; }

 protected:
  struct BlitFrame {
    enum class Mode { Full, Blit, Skip };
    Mode mode = Mode::Full;
    double dpr = 1.0;
    double snapped_px = 0.0;
    double scroll_x_px = 0.0;
    double pos = 0.0;
    int first = 0;
    int end = 0;
    double frac_y = 0.0;
    double dy_px = 0.0;
    Rect scroll_box{};
    Rect dirty_strip{};
  };

  /// 推进弹簧、对齐物理像素格，并在允许且状态未变时尝试执行 scroll_copy 增量搬运。
  /// - sticky_changed=true 时仅额外把 [scroll_box.y, copy_top) 交由调用方重绘，正文仍走搬运。
  BlitFrame begin_scroll_blit_frame(Painter& p, bool allow_scroll_blit, bool state_unchanged,
                                    const Rect& scroll_box, double body_top, double copy_top,
                                    double body_h, int total_count, double vis_rows,
                                    double row_h, bool sticky_changed = false) {
    BlitFrame f;
    f.dpr = std::max(1.0, p.pixel_scale());
    f.scroll_box = scroll_box;
    vscroll_.step_frame();
    hscroll_.step_frame();

    const double max_pos = ScrollModel::max_scroll(total_count, vis_rows);
    const double raw_pos = std::clamp(vscroll_.draw_pos(), 0.0, max_pos);
    f.snapped_px = std::round(raw_pos * row_h * f.dpr) / f.dpr;
    f.scroll_x_px = hscroll_.draw_px(f.dpr);
    f.pos = row_h > 0.0 ? f.snapped_px / row_h : raw_pos;
    f.first = total_count > 0 ? std::clamp(static_cast<int>(std::floor(f.pos)), 0, total_count - 1)
                              : 0;
    f.frac_y = (f.pos - static_cast<double>(f.first)) * row_h;
    f.end = total_count > 0
                ? std::min(total_count,
                           f.first + static_cast<int>(std::ceil(std::max(1.0, vis_rows))) + 2)
                : 0;
    f.dy_px = blit_scroll_px_ - f.snapped_px;

    if (allow_scroll_blit && blit_valid_ && state_unchanged && scroll_box.h > 4.0 &&
        std::abs(f.dy_px) < scroll_box.h - 4.0 && !hscroll_.animating()) {
      if (f.dy_px == 0.0 && !sticky_changed) {
        f.mode = BlitFrame::Mode::Skip;
        last_frame_update_ = FrameUpdate{};
        return f;
      }
      if (f.dy_px == 0.0 || p.scroll_copy(scroll_box, f.dy_px)) {
        f.mode = BlitFrame::Mode::Blit;
        const double y_base = body_top - f.frac_y;
        const double body_bot = body_top + body_h;
        if (f.dy_px < 0.0) {
          const double raw_top = std::max(body_top, body_bot - std::abs(f.dy_px) - 2.0);
          const int fi = std::max(0, static_cast<int>(std::floor((raw_top - y_base) / row_h)));
          const double snap_top =
              std::max(body_top, std::min(raw_top, std::floor(y_base + fi * row_h)));
          f.dirty_strip =
              Rect{scroll_box.x, snap_top, scroll_box.w, std::max(0.0, body_bot - snap_top)};
        } else if (f.dy_px > 0.0) {
          const double raw_top = std::max(body_top, copy_top);
          const double raw_bot = std::min(body_bot, raw_top + std::abs(f.dy_px) + 2.0);
          const int li = std::max(0, static_cast<int>(std::floor((raw_bot - y_base) / row_h)));
          const double snap_bot =
              std::min(body_bot, std::max(raw_bot, std::ceil(y_base + (li + 1) * row_h)));
          f.dirty_strip =
              Rect{scroll_box.x, raw_top, scroll_box.w, std::max(0.0, snap_bot - raw_top)};
        }
      }
    }
    return f;
  }

  /// 提交本帧滚动缓存与 pane 相对坐标的 FrameUpdate。
  void finish_scroll_blit_frame(const BlitFrame& f, const Rect& pane, const Rect& bar_rect,
                                bool draw_bar, const Rect& extra_dirty = Rect{}) {
    blit_valid_ = true;
    blit_scroll_px_ = f.snapped_px;

    auto to_local = [&](const Rect& r) {
      return Rect{r.x - pane.x, r.y - pane.y, r.w, r.h};
    };
    last_frame_update_ = FrameUpdate{};
    last_frame_update_.bounds = Rect{0, 0, pane.w, pane.h};
    if (f.mode == BlitFrame::Mode::Blit) {
      last_frame_update_.has_scroll = true;
      last_frame_update_.scroll_rect = to_local(f.scroll_box);
      last_frame_update_.scroll_dy = f.dy_px;
      if (!f.dirty_strip.empty()) last_frame_update_.dirty_rects.push_back(to_local(f.dirty_strip));
      if (!extra_dirty.empty()) last_frame_update_.dirty_rects.push_back(to_local(extra_dirty));
      if (draw_bar && !bar_rect.empty()) {
        last_frame_update_.dirty_rects.push_back(to_local(bar_rect));
      }
    } else {
      last_frame_update_.dirty_rects.push_back(last_frame_update_.bounds);
    }
  }

  void invalidate_scroll_blit() {
    blit_valid_ = false;
    last_frame_update_ = FrameUpdate{};
  }

  ScrollModel vscroll_;
  ScrollModel hscroll_;
  FrameUpdate last_frame_update_{};
  bool blit_valid_ = false;
  double blit_scroll_px_ = 0.0;
};

}  // namespace ui
