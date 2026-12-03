#pragma once

#include <functional>
#include <string>

typedef struct _GDBusConnection GDBusConnection;

namespace platform {

/// fcitx5 的 DBus 客户端协议（org.fcitx.Fcitx.InputContext1）。
///
/// 不走 XIM 的原因：fcitx5 在 Wayland 会话里对 Xwayland 客户端不产生 Commit，
/// 客户端调了 XFilterEvent 只会把按键吞掉、拿不到一个字（实测）。
/// 这条 DBus 通道是 fcitx5 给 GTK/Qt 之外客户端准备的官方接口。
class Fcitx5IM {
 public:
  Fcitx5IM();
  ~Fcitx5IM();

  Fcitx5IM(const Fcitx5IM&) = delete;
  Fcitx5IM& operator=(const Fcitx5IM&) = delete;

  bool available() const { return conn_ != nullptr; }
  bool focused_ = false;
  bool im_ready_ = false;
  bool is_keyboard_layout(GDBusConnection* conn) const;
  std::string last_im_;

  void focus_in();
  void focus_out();

  /// 返回 true 表示按键被输入法吃了（正在组字），调用方不要再处理这个键。
  bool process_key(unsigned keyval, unsigned keycode, unsigned state, bool is_release, unsigned time);

  /// 主循环每轮调一次，把 DBus 上排队的信号派发掉。
  void pump();

  /// 上屏的文字（UTF-8）。
  std::function<void(const std::string&)> on_commit;

 private:
  void* conn_ = nullptr;
  unsigned sub_ = 0;
  std::string path_;
};

}  // namespace platform
