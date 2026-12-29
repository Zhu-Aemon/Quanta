#pragma once

#include <string>
#include <string_view>

#include "ui/clipboard.h"

namespace platform {

/// Win32 剪贴板：CF_UNICODETEXT / CF_HDROP 读文本，CF_DIB 读图片（转成 PNG 字节）。
class ClipboardWin32 : public ui::Clipboard {
 public:
  std::string get() override;
  void set(std::string_view text) override;
  std::string get_image() override;
  void set_image(std::string_view png) override;
};

}  // namespace platform
