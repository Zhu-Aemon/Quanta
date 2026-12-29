#pragma once

#include <string>
#include <string_view>

#include "ui/clipboard.h"

namespace platform {

/// 基于 Cocoa NSPasteboard 的系统剪贴板实现。
class ClipboardMacOS : public ui::Clipboard {
 public:
  std::string get() override;
  void set(std::string_view text) override;
  std::string get_image() override;
  void set_image(std::string_view png) override;
};

}  // namespace platform
