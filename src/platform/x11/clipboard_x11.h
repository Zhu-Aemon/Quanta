#pragma once

#include <X11/Xlib.h>

#include <string>
#include <string_view>

#include "ui/clipboard.h"

namespace platform {

/// CLIPBOARD 选区（Ctrl+C/V 用的那个）。作为 owner 时要响应别的程序的
/// SelectionRequest，所以事件循环里得把事件转给 serve_request。
class ClipboardX11 : public ui::Clipboard {
 public:
  void bind(Display* dpy, Window win);
  std::string get() override;
  void set(std::string_view text) override;
  std::string get_image() override;
  void set_image(std::string_view png) override;
  void serve_request(XEvent& ev);

 private:
  Display* dpy_ = nullptr;
  Window win_ = 0;
  Atom clip_ = 0;
  Atom utf8_ = 0;
  Atom targets_ = 0;
  Atom png_ = 0;
  std::string content_;
  bool image_ = false;
};

}  // namespace platform
