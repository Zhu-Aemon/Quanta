#pragma once

#include <string_view>

#include "ui/keys.h"

namespace ui {

/// 可聚焦输入目标的统一接口：
/// Workspace 只维护单一 active_focus_ 指针，切焦自动释放上一个目标，
/// 文本输入与 IME 光标定位自动路由到当前 active_focus_，消除焦点串扰与漏清。
class FocusTarget {
 public:
  virtual ~FocusTarget() = default;
  virtual bool focus_visible() const = 0;
  virtual void on_focus_lost() {}
  virtual bool handle_key(const KeyEvent& /*ev*/) { return false; }
  virtual bool handle_text(std::string_view /*utf8*/) { return false; }
  virtual bool ime_caret_rect(int& /*x*/, int& /*y*/, int& /*h*/) const { return false; }
};

}  // namespace ui
