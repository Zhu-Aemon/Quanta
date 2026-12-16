#pragma once

#include <algorithm>
#include <chrono>

namespace core {

/// 跨平台统一帧调度器（纯状态机，无 OS 依赖）：
/// - 用户交互输入 0ms 即时落屏；
/// - DEC Mode 2026 (?2026h) 同步锁帧期间暂缓半帧，最长等待 50ms 兜底防饿死；
/// - 被动后台/PTY 输出按 33ms (~30fps) 合帧，避免高速刷屏把主线程和合成器打满；
/// - 动画进行中按 16ms (~60fps) 调度下一帧。
struct FrameDecision {
  bool draw_now = false;
  int next_wake_ms = -1;  // -1 表示无需主动定时唤醒
};

class FramePacer {
 public:
  static constexpr int kCoalesceMs = 33;
  static constexpr int kRenderHoldMaxMs = 50;
  static constexpr int kAnimIntervalMs = 16;

  FrameDecision evaluate(bool dirty, bool interactive, bool render_hold, bool animating,
                         std::chrono::steady_clock::time_point now, bool scroll_paced = false) {
    if (!dirty && !deferred_) {
      hold_active_ = false;
      deferred_scroll_ = false;
      return FrameDecision{false, animating ? kAnimIntervalMs : -1};
    }

    if (interactive) {
      if (scroll_paced && has_presented_) {
        const int elapsed_ms = static_cast<int>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - last_presented_at_).count());
        if (elapsed_ms < kAnimIntervalMs) {
          deferred_ = true;
          deferred_scroll_ = true;
          return FrameDecision{false, std::max(1, kAnimIntervalMs - elapsed_ms)};
        }
      }
      deferred_ = false;
      deferred_scroll_ = false;
      hold_active_ = false;
      return FrameDecision{true, animating ? kAnimIntervalMs : -1};
    }

    if (render_hold) {
      if (!hold_active_) {
        hold_active_ = true;
        hold_started_at_ = now;
      }
      const int held_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - hold_started_at_).count());
      if (held_ms < kRenderHoldMaxMs) {
        deferred_ = true;
        return FrameDecision{false, std::max(1, kRenderHoldMaxMs - held_ms)};
      }
    } else {
      hold_active_ = false;
    }

    if (animating) {
      deferred_ = false;
      deferred_scroll_ = false;
      return FrameDecision{true, kAnimIntervalMs};
    }

    const int coalesce_ms = deferred_scroll_ ? kAnimIntervalMs : kCoalesceMs;
    if (has_presented_) {
      const int elapsed_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_presented_at_).count());
      if (elapsed_ms < coalesce_ms) {
        deferred_ = true;
        return FrameDecision{false, std::max(1, coalesce_ms - elapsed_ms)};
      }
    }

    deferred_ = false;
    deferred_scroll_ = false;
    return FrameDecision{true, -1};
  }

  void mark_presented(std::chrono::steady_clock::time_point now) {
    has_presented_ = true;
    last_presented_at_ = now;
    deferred_ = false;
    deferred_scroll_ = false;
    hold_active_ = false;
  }

  void reset() {
    deferred_ = false;
    deferred_scroll_ = false;
    hold_active_ = false;
    has_presented_ = false;
  }

  bool has_pending() const { return deferred_; }

  /// 从上次落屏起算到下一动画帧还剩多少毫秒（0 表示已到点）。
  int anim_wake_ms(std::chrono::steady_clock::time_point now,
                   int interval_ms = kAnimIntervalMs) const {
    if (!has_presented_) return 0;
    const int elapsed = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now - last_presented_at_).count());
    return std::max(0, interval_ms - elapsed);
  }

  /// 微秒精度动画唤醒余量（供 ppoll 对齐 160Hz = 6250us 这类非整毫秒周期）。
  long long anim_wake_us(std::chrono::steady_clock::time_point now, long long interval_us) const {
    if (!has_presented_) return 0;
    const long long elapsed =
        std::chrono::duration_cast<std::chrono::microseconds>(now - last_presented_at_).count();
    return std::max(0LL, interval_us - elapsed);
  }

 private:
  bool deferred_ = false;
  bool deferred_scroll_ = false;
  bool hold_active_ = false;
  bool has_presented_ = false;
  std::chrono::steady_clock::time_point hold_started_at_{};
  std::chrono::steady_clock::time_point last_presented_at_{};
};

}  // namespace core
