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
  std::string last_im_;

  void focus_in();
  void focus_out();
  void set_cursor_rect(int x, int y, int w, int h);

  /// 返回 true 表示按键被输入法吃了（正在组字），调用方不要再处理这个键。
  bool process_key(unsigned keyval, unsigned keycode, unsigned state, bool is_release, unsigned time);

  /// 主循环每轮调一次，把 DBus 上排队的信号派发掉。
  void pump();

  /// 上屏的文字（UTF-8）。
  std::function<void(const std::string&)> on_commit;
  /// 行内组字串（UTF-8）与光标字节偏移。
  std::function<void(const std::string&, int)> on_preedit;

  void dispatch_preedit(const std::string& text, int cursor_bytes);
  void dispatch_commit(const std::string& text);

 private:
  void* conn_ = nullptr;
  unsigned sub_ = 0;
  std::string path_;
  std::string last_preedit_;
  int last_preedit_cursor_ = 0;
  int rect_x_ = 0;
  int rect_y_ = 0;
  int rect_w_ = 1;
  int rect_h_ = 1;
};

}  // namespace platform
