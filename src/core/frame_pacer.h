#pragma once

#include <algorithm>
#include <chrono>

namespace core {

/// 跨平台统一帧调度器（纯状态机，无 OS 依赖）：
/// - Discrete（点击/按键/滚轮/缩放）0ms 即时落屏；
/// - Motion（高频连续指针输入）按 frame_interval_us 节流并保证尾帧落屏；
/// - DEC Mode 2026 (?2026h) 同步锁帧期间暂缓半帧，最长等待 50ms 兜底防饿死；
/// - Passive（后台/PTY 输出）按 33ms (~30fps) 合帧，避免高速刷屏把主线程和合成器打满；
/// - 动画进行中按 frame_interval_us（缺省 16ms）调度下一帧。
enum class FrameUrgency {
  Passive,
  Motion,
  Discrete,
};

struct FrameDecision {
  bool draw_now = false;
  int next_wake_ms = -1;  // -1 表示无需主动定时唤醒
};

class FramePacer {
 public:
  static constexpr int kCoalesceMs = 33;
  static constexpr int kRenderHoldMaxMs = 50;
  static constexpr int kAnimIntervalMs = 16;
  static constexpr long long kAnimIntervalUs = 16000LL;
  /// 悬停等连续指针输入上限 60Hz：高刷屏下不必为悬停高亮白跑 160/240 FPS。
  static constexpr long long kMotionIntervalUs = 16667LL;

  FrameDecision evaluate(bool dirty, bool interactive, bool render_hold, bool animating,
                         std::chrono::steady_clock::time_point now) {
    return evaluate(dirty, interactive ? FrameUrgency::Discrete : FrameUrgency::Passive,
                    render_hold, animating, now, kAnimIntervalUs, kMotionIntervalUs);
  }

  FrameDecision evaluate(bool dirty, FrameUrgency urgency, bool render_hold, bool animating,
                         std::chrono::steady_clock::time_point now,
                         long long frame_interval_us = kAnimIntervalUs,
                         long long motion_interval_us = kMotionIntervalUs) {
    if (frame_interval_us <= 0) frame_interval_us = kAnimIntervalUs;
    if (motion_interval_us <= 0) motion_interval_us = frame_interval_us;
    const int interval_wake_ms =
        std::max(1, static_cast<int>((frame_interval_us + 999LL) / 1000LL));

    if (urgency == FrameUrgency::Discrete && (dirty || deferred_ || motion_deferred_)) {
      deferred_ = false;
      motion_deferred_ = false;
      hold_active_ = false;
      return FrameDecision{true, animating ? interval_wake_ms : -1};
    }

    if (urgency == FrameUrgency::Motion && dirty) {
      const long long rem_us = anim_wake_us(now, motion_interval_us);
      if (!has_presented_ || rem_us == 0) {
        deferred_ = false;
        motion_deferred_ = false;
        hold_active_ = false;
        return FrameDecision{true, animating ? interval_wake_ms : -1};
      }
      motion_deferred_ = true;
      const int wait_ms = std::max(1, static_cast<int>((rem_us + 999LL) / 1000LL));
      return FrameDecision{false, animating ? std::min(wait_ms, interval_wake_ms) : wait_ms};
    }

    if (motion_deferred_) {
      const long long rem_us = anim_wake_us(now, motion_interval_us);
      if (!has_presented_ || rem_us == 0) {
        deferred_ = false;
        motion_deferred_ = false;
        hold_active_ = false;
        return FrameDecision{true, animating ? interval_wake_ms : -1};
      }
      if (!dirty && !deferred_) {
        const int wait_ms = std::max(1, static_cast<int>((rem_us + 999LL) / 1000LL));
        return FrameDecision{false, animating ? std::min(wait_ms, interval_wake_ms) : wait_ms};
      }
    }

    if (!dirty && !deferred_) {
      hold_active_ = false;
      return FrameDecision{false, animating ? interval_wake_ms : -1};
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
      motion_deferred_ = false;
      return FrameDecision{true, interval_wake_ms};
    }

    if (has_presented_) {
      const int elapsed_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(now - last_presented_at_).count());
      if (elapsed_ms < kCoalesceMs) {
        deferred_ = true;
        return FrameDecision{false, std::max(1, kCoalesceMs - elapsed_ms)};
      }
    }

    deferred_ = false;
    motion_deferred_ = false;
    return FrameDecision{true, -1};
  }

  void mark_presented(std::chrono::steady_clock::time_point now) {
    has_presented_ = true;
    last_presented_at_ = now;
    deferred_ = false;
    motion_deferred_ = false;
    hold_active_ = false;
  }

  void reset() {
    deferred_ = false;
    motion_deferred_ = false;
    hold_active_ = false;
    has_presented_ = false;
  }

  bool has_pending() const { return deferred_ || motion_deferred_; }
  bool motion_pending() const { return motion_deferred_; }

  /// 统一计算主循环下一帧唤醒超时（微秒）：动画对齐 frame_interval_us，
  /// 合并中的指针悬停对齐 motion_interval_us，并保留 min_sleep_us 下限避免空转打满单核。
  long long next_wake_us(const FrameDecision& dec, bool animating,
                         std::chrono::steady_clock::time_point now, long long frame_interval_us,
                         long long fallback_us = 200000LL, long long min_sleep_us = 2000LL,
                         long long motion_interval_us = -1LL) const {
    long long wait_us = dec.next_wake_ms >= 0 ? static_cast<long long>(dec.next_wake_ms) * 1000LL
                                              : fallback_us;
    if (animating) {
      const long long rem_us = anim_wake_us(now, frame_interval_us);
      wait_us = std::min(wait_us, std::max(min_sleep_us, rem_us));
    }
    if (motion_deferred_) {
      const long long mi = motion_interval_us > 0 ? motion_interval_us : frame_interval_us;
      const long long rem_us = anim_wake_us(now, mi);
      wait_us = std::min(wait_us, std::max(min_sleep_us, rem_us));
    }
    return wait_us;
  }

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
  bool motion_deferred_ = false;
  bool hold_active_ = false;
  bool has_presented_ = false;
  std::chrono::steady_clock::time_point hold_started_at_{};
  std::chrono::steady_clock::time_point last_presented_at_{};
};

}  // namespace core
