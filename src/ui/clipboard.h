#pragma once

#include <string>
#include <string_view>

namespace ui {

/// 系统剪贴板。UI 层只认这个接口，X11/Win32/Cocoa 各自实现，
/// 这样 ui/ 里不会出现任何平台头文件。
class Clipboard {
 public:
  virtual ~Clipboard() = default;
  virtual std::string get() = 0;
  virtual void set(std::string_view text) = 0;
  /// 剪贴板里是图片时返回 PNG 字节，没有图片就返回空串。
  virtual std::string get_image() { return {}; }
  /// 把 PNG 图片写入剪贴板（Plots 面板复制当前图）。平台不支持时保持空实现。
  virtual void set_image(std::string_view png) { (void)png; }
};

}  // namespace ui
