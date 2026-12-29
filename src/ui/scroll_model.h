#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>

#include "ui/retained.h"

namespace ui {

/// 精确解析解临界阻尼弹簧平滑滚动器（C1 速度连续，零脉冲尖峰与回弹）：
/// 统一内嵌于 ScrollModel，编辑器、PDF 预览与各侧栏/面板共用同一套手感与 VSync dt 注入。
class SmoothScroller {
 public:
  explicit SmoothScroller(double omega = 30.0) : omega_(omega) {}

  void set_target(double target, double settle_eps = 0.005, double vel_eps = 0.05) {
    settle_eps_ = settle_eps;
    vel_eps_ = vel_eps;
    if (std::abs(target - target_) < 1e-9 && animating_) return;
    target_ = target;
    if (!animating_) {
      // 预留 8ms 初始相位：保证首帧立刻跨过 1px 产生即时跟手反馈，又不制造速度尖峰。
      last_time_ = std::chrono::steady_clock::now() - std::chrono::milliseconds(8);
      animating_ = true;
    }
  }

  void jump_to(double pos) {
    pos_ = pos;
    target_ = pos;
    vel_ = 0.0;
    animating_ = false;
    external_dt_ms_ = -1.0;
  }

  void set_dt_ms(double dt_ms) { external_dt_ms_ = dt_ms; }

  /// 推进一帧；返回当前插值后的显示位置。
  double step() {
    if (!animating_) {
      external_dt_ms_ = -1.0;
      vel_ = 0.0;
      pos_ = target_;
      return pos_;
    }
    const auto now = std::chrono::steady_clock::now();
    double raw_dt = 0.0;
    if (external_dt_ms_ >= 0.0) {
      raw_dt = external_dt_ms_;
      external_dt_ms_ = -1.0;
    } else {
      raw_dt = std::chrono::duration<double, std::milli>(now - last_time_).count();
    }
    last_time_ = now;
    if (raw_dt >= 120.0) {
      jump_to(target_);
      return pos_;
    }
    const double dt = std::max(1.0, raw_dt) * 0.001;
    const double x0 = pos_ - target_;
    const double v0 = vel_;
    const double e = std::exp(-omega_ * dt);
    const double c2 = v0 + omega_ * x0;
    const double x = (x0 + c2 * dt) * e;
    const double v = (c2 - omega_ * (x0 + c2 * dt)) * e;
    pos_ = target_ + x;
    vel_ = v;
    if (std::abs(x) < settle_eps_ && std::abs(v) < vel_eps_) {
      jump_to(target_);
    }
    return pos_;
  }

  bool animating() const { return animating_; }
  double pos() const { return pos_; }
  double target() const { return target_; }
  double settle_eps() const { return settle_eps_; }
  double vel_eps() const { return vel_eps_; }

 private:
  double omega_ = 30.0;
  double pos_ = 0.0;
  double target_ = 0.0;
  double vel_ = 0.0;
  double settle_eps_ = 0.005;
  double vel_eps_ = 0.05;
  double external_dt_ms_ = -1.0;
  bool animating_ = false;
  std::chrono::steady_clock::time_point last_time_{};
};

/// 统一的可滚动视口/列表滚动模型（兼容行号与像素两种单位）：
/// - pos / rev：逻辑目标位置与脏版本号（供滚动条、命中测试与保留式渲染使用）；
/// - spring：临界阻尼弹簧（离散滚轮平滑滑行，触控板小数增量 1:1 零延迟跟手）。
/// 编辑器、PDF 预览、侧栏、差异视图、Git 图谱、搜索与设置共用同一套物理参数与 VSync dt 注入。
struct ScrollModel {
  /// 标记当前同步分发栈来自触控板/高精度连续滚动：
  /// 即使单帧位移恰好等于行高整数倍（如 macOS 触控板 dy=20pt / lh=20 -> rows=1.0），
  /// 也绝不误判成离散鼠标滚轮而启动弹簧、导致下一帧接管时吞掉位移。
  struct PreciseScope {
    explicit PreciseScope(bool active) : prev_(precise_flag()) {
      if (active) precise_flag() = true;
    }
    ~PreciseScope() { precise_flag() = prev_; }
    PreciseScope(const PreciseScope&) = delete;
    PreciseScope& operator=(const PreciseScope&) = delete;

   private:
    bool prev_ = false;
  };

  static bool& precise_flag() {
    static thread_local bool flag = false;
    return flag;
  }

  static bool precise_input_active() { return precise_flag(); }

  double pos = 0.0;
  uint64_t rev = 0;
  bool smooth_enabled = true;
  SmoothScroller spring;

  static bool is_discrete_step(double delta) {
    return std::abs(delta) >= 0.5 && std::abs(delta - std::round(delta)) < 1e-6;
  }

  static double max_scroll(int total_items, double visible_rows) {
    const double vis = std::max(1.0, std::floor(visible_rows));
    return std::max(0.0, static_cast<double>(total_items) - vis);
  }

  void reset(double p = 0.0) {
    const double prev = pos;
    const bool was_anim = spring.animating();
    pos = p;
    spring.jump_to(p);
    if (pos != prev || was_anim) ++rev;
  }

  void clamp(int total_items, double visible_rows) {
    const double prev = pos;
    pos = std::clamp(pos, 0.0, max_scroll(total_items, visible_rows));
    if (pos != prev) {
      spring.jump_to(pos);
      ++rev;
    } else if (!spring.animating()) {
      spring.jump_to(pos);
    }
  }

  void clamp_range(double max_val) {
    const double prev = pos;
    pos = std::clamp(pos, 0.0, std::max(0.0, max_val));
    if (pos != prev) {
      if (spring.animating()) {
        spring.set_target(pos, spring.settle_eps(), spring.vel_eps());
      } else {
        spring.jump_to(pos);
      }
      ++rev;
    }
  }

  void scroll_by(double delta_rows, int total_items, double visible_rows) {
    const double prev = pos;
    pos = std::clamp(pos + delta_rows, 0.0, max_scroll(total_items, visible_rows));
    spring.jump_to(pos);
    if (pos != prev) ++rev;
  }

  void scroll_to(double target_row, int total_items, double visible_rows) {
    const double prev = pos;
    pos = std::clamp(target_row, 0.0, max_scroll(total_items, visible_rows));
    spring.jump_to(pos);
    if (pos != prev) ++rev;
  }

  void scroll_to_range(double target, double max_val) {
    const double prev = pos;
    pos = std::clamp(target, 0.0, std::max(0.0, max_val));
    spring.jump_to(pos);
    if (pos != prev) ++rev;
  }

  /// 统一滚轮/触控板入口：整数离散滚轮启用临界阻尼弹簧，小数连续触控板 1:1 瞬时跟手。
  void wheel_by(double delta_rows, int total_items, double visible_rows,
                double settle_eps = 0.005, double vel_eps = 0.05) {
    wheel_by_scaled(delta_rows, 1.0, max_scroll(total_items, visible_rows), settle_eps, vel_eps);
  }

  /// 带单位缩放的统一滚轮/触控板入口（raw_units=原始行数，scale=目标单位/原始行）。
  void wheel_by_scaled(double raw_units, double unit_scale, double max_val,
                       double settle_eps = 0.005, double vel_eps = 0.05,
                       bool force_precise = false) {
    const double clamped_max = std::max(0.0, max_val);
    const double prev_draw = draw_pos();
    const double prev = pos;
    const bool is_precise = force_precise || precise_input_active();
    if (smooth_enabled && !is_precise && is_discrete_step(raw_units)) {
      pos = std::clamp(pos + raw_units * unit_scale, 0.0, clamped_max);
      if (std::abs(pos - prev_draw) < 1e-9) {
        spring.jump_to(pos);
      } else {
        if (!spring.animating()) spring.jump_to(prev_draw);
        spring.set_target(pos, settle_eps, vel_eps);
      }
    } else {
      // 连续触控板事件或关闭平滑滚动时：1:1 零延迟跟手，避免尾段顿挫。
      pos = std::clamp(prev_draw + raw_units * unit_scale, 0.0, clamped_max);
      spring.jump_to(pos);
    }
    if (pos != prev || spring.animating()) ++rev;
  }

  /// 统一物理像素的行列表滚轮入口（Sidebar/Search/GitLog/Scm/Outline/Debug/Data 等）：
  /// 不论各视图行高是 lh_、lh_+10 还是 lh_*2+2，同样的滚轮/手指位移都滚过相同的屏幕像素，
  /// 且收敛阈值统一为 0.15 px / 1.5 px·s⁻¹。
  void wheel_by_rows(double raw_rows, double base_lh, double row_h,
                     int total_items, double visible_rows) {
    const double blh = std::max(1.0, base_lh);
    const double rh = std::max(1.0, row_h);
    wheel_by_scaled(raw_rows, blh / rh, max_scroll(total_items, visible_rows),
                    0.15 / rh, 1.5 / rh);
  }

  /// 统一物理像素的像素视口滚轮入口（PDF 预览 / 设置页等）：
  void wheel_by_px(double raw_rows, double base_lh, double max_px) {
    wheel_by_scaled(raw_rows, std::max(1.0, base_lh), max_px, 0.15, 1.5);
  }

  /// 平滑跳转到指定范围位置（PageUp/PageDown/Home/End/方向键）。
  void smooth_to_range(double target, double max_val, double settle_eps = 0.005,
                       double vel_eps = 0.05) {
    const double prev_draw = draw_pos();
    const double prev = pos;
    pos = std::clamp(target, 0.0, std::max(0.0, max_val));
    if (!smooth_enabled || std::abs(pos - prev_draw) < 1e-9) {
      spring.jump_to(pos);
    } else {
      if (!spring.animating()) spring.jump_to(prev_draw);
      spring.set_target(pos, settle_eps, vel_eps);
    }
    if (pos != prev || spring.animating()) ++rev;
  }

  void ensure_visible(int row, int total_items, double visible_rows) {
    if (row < 0 || total_items <= 0) return;
    const double prev = pos;
    const double vis = std::max(1.0, std::floor(visible_rows));
    if (static_cast<double>(row) < pos) {
      pos = static_cast<double>(row);
    } else if (static_cast<double>(row + 1) > pos + vis) {
      pos = static_cast<double>(row + 1) - vis;
    }
    pos = std::clamp(pos, 0.0, max_scroll(total_items, vis));
    spring.jump_to(pos);
    if (pos != prev) ++rev;
  }

  double step_frame() {
    if (!spring.animating()) {
      spring.jump_to(pos);
      return pos;
    }
    const double prev = spring.pos();
    const double cur = spring.step();
    if (cur != prev || !spring.animating()) ++rev;
    return cur;
  }

  double draw_pos() const { return spring.animating() ? spring.pos() : pos; }
  bool animating() const { return spring.animating(); }
  void set_dt_ms(double dt_ms) { spring.set_dt_ms(dt_ms); }

  int first_row(int total_items) const {
    if (total_items <= 0) return 0;
    return std::clamp(static_cast<int>(std::floor(pos)), 0, total_items - 1);
  }

  int draw_first_row(int total_items) const {
    if (total_items <= 0) return 0;
    return std::clamp(static_cast<int>(std::floor(draw_pos())), 0, total_items - 1);
  }

  int end_row(int total_items, double visible_rows) const {
    if (total_items <= 0) return 0;
    const int first = first_row(total_items);
    const int count = static_cast<int>(std::ceil(std::max(1.0, visible_rows))) + 2;
    return std::min(total_items, first + count);
  }

  int draw_end_row(int total_items, double visible_rows) const {
    if (total_items <= 0) return 0;
    const int first = draw_first_row(total_items);
    const int count = static_cast<int>(std::ceil(std::max(1.0, visible_rows))) + 2;
    return std::min(total_items, first + count);
  }

  double frac_y(double row_h) const { return (pos - std::floor(pos)) * row_h; }
  double draw_frac_y(double row_h, double dpr = 1.0) const {
    const double p = draw_pos();
    const double raw = (p - std::floor(p)) * row_h;
    const double s = std::max(1.0, dpr);
    return std::round(raw * s) / s;
  }

  /// 对像素单位滚动模型做设备像素格对齐，消除非整数缩放下的模糊与亚像素抖动。
  double draw_px(double dpr = 1.0) const {
    const double s = std::max(1.0, dpr);
    return std::round(draw_pos() * s) / s;
  }

  int hit_row(double offset_y, double row_h, int total_items) const {
    if (offset_y < 0 || row_h <= 0 || total_items <= 0) return -1;
    const int i = static_cast<int>(std::floor(draw_pos() + offset_y / row_h));
    return (i >= 0 && i < total_items) ? i : -1;
  }

  double ratio(int total_items, double visible_rows) const {
    const double mx = max_scroll(total_items, visible_rows);
    return mx > 0.0 ? std::clamp(pos / mx, 0.0, 1.0) : 0.0;
  }

  double draw_ratio(int total_items, double visible_rows) const {
    const double mx = max_scroll(total_items, visible_rows);
    return mx > 0.0 ? std::clamp(draw_pos() / mx, 0.0, 1.0) : 0.0;
  }
};

}  // namespace ui
