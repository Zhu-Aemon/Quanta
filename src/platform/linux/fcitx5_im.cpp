#include "platform/linux/fcitx5_im.h"

#include <gio/gio.h>

#include <chrono>

namespace platform {
namespace {

constexpr char kService[] = "org.fcitx.Fcitx5";
constexpr char kManagerPath[] = "/org/freedesktop/portal/inputmethod";
constexpr char kManagerIface[] = "org.fcitx.Fcitx.InputMethod1";
constexpr char kIface[] = "org.fcitx.Fcitx.InputContext1";
constexpr char kControllerIface[] = "org.fcitx.Fcitx.Controller1";

void on_signal(GDBusConnection*, const char*, const char*, const char*, const char* signal, GVariant* params,
               gpointer user) {
  auto* self = static_cast<Fcitx5IM*>(user);
  if (g_strcmp0(signal, "CurrentIM") == 0) {
    // 参数可能是 (s) 或 (s,s,s)，第一个字段是输入法名。
    if (g_variant_n_children(params) > 0) {
      GVariant* first = g_variant_get_child_value(params, 0);
      self->last_im_ = g_variant_get_string(first, nullptr);
      g_variant_unref(first);
    }
    return;
  }
  if (g_strcmp0(signal, "UpdateFormattedPreedit") == 0) {
    GVariantIter* iter = nullptr;
    gint32 cursor_pos = 0;
    g_variant_get(params, "(a(si)i)", &iter, &cursor_pos);
    std::string text;
    const char* seg = nullptr;
    gint32 fmt = 0;
    while (g_variant_iter_loop(iter, "(&si)", &seg, &fmt)) {
      if (seg) text += seg;
    }
    g_variant_iter_free(iter);
    self->dispatch_preedit(text, cursor_pos);
    return;
  }
  if (g_strcmp0(signal, "CommitString") != 0) return;
  const char* text = nullptr;
  g_variant_get(params, "(&s)", &text);
  self->dispatch_commit(text ? text : "");
}

GVariant* call(GDBusConnection* conn, const std::string& path, const char* method, GVariant* args) {
  GError* err = nullptr;
  GVariant* r = g_dbus_connection_call_sync(conn, kService, path.c_str(), kIface, method, args, nullptr,
                                            G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
  if (!r && err) g_error_free(err);
  return r;
}

/// 焦点变化不需要结果：同步调用在 fcitx5 忙时会把 UI 线程卡住（点来点去最明显）。
/// 同一连接上的消息按序送达，所以先发的 FocusIn 一定先于后续 ProcessKeyEvent。
void call_async(GDBusConnection* conn, const std::string& path, const char* method) {
  g_dbus_connection_call(conn, kService, path.c_str(), kIface, method, nullptr, nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr, nullptr);
}

long long now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

void on_bus_signal(GDBusConnection*, const char*, const char*, const char*, const char* signal,
                   GVariant* params, gpointer user) {
  auto* self = static_cast<Fcitx5IM*>(user);
  if (g_strcmp0(signal, "NameOwnerChanged") != 0) return;
  const char* name = nullptr;
  const char* old_owner = nullptr;
  const char* new_owner = nullptr;
  g_variant_get(params, "(&s&s&s)", &name, &old_owner, &new_owner);
  if (g_strcmp0(name, kService) != 0) return;
  self->reset_connection();
}

}  // namespace

Fcitx5IM::Fcitx5IM() { connect_service(); }

bool Fcitx5IM::available() {
  if (!path_.empty()) return true;
  return ensure_connected();
}

bool Fcitx5IM::ensure_connected() {
  if (!path_.empty()) return true;
  const long long now = now_ms();
  if (last_attempt_ms_ != 0 && now - last_attempt_ms_ < 1000) return false;
  return connect_service();
}

bool Fcitx5IM::connect_service() {
  last_attempt_ms_ = now_ms();
  if (!conn_) {
    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!bus) {
      if (err) g_error_free(err);
      return false;
    }
    conn_ = bus;
  }
  auto* conn = static_cast<GDBusConnection*>(conn_);
  // 常驻监听 fcitx5 服务名：它退出/重启后旧 IC 路径失效，重置后下次按键会重新建连。
  if (!bus_sub_) {
    bus_sub_ = g_dbus_connection_signal_subscribe(
        conn, "org.freedesktop.DBus", "org.freedesktop.DBus", "NameOwnerChanged",
        "/org/freedesktop/DBus", kService, G_DBUS_SIGNAL_FLAGS_NONE, on_bus_signal, this,
        nullptr);
  }
  GVariantBuilder builder;
  g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ss)"));
  g_variant_builder_add(&builder, "(ss)", "program", "quanta");
  g_variant_builder_add(&builder, "(ss)", "display", "x11");
  GError* err = nullptr;
  GVariant* r = g_dbus_connection_call_sync(conn, kService, kManagerPath, kManagerIface,
                                            "CreateInputContext",
                                            g_variant_new("(a(ss))", &builder),
                                            G_VARIANT_TYPE("(oay)"), G_DBUS_CALL_FLAGS_NONE, 3000,
                                            nullptr, &err);
  if (!r) {
    if (err) g_error_free(err);
    return false;
  }
  GVariant* child = g_variant_get_child_value(r, 0);
  path_ = g_variant_get_string(child, nullptr);
  g_variant_unref(child);
  g_variant_unref(r);
  sub_ = g_dbus_connection_signal_subscribe(conn, kService, kIface, nullptr, path_.c_str(),
                                            nullptr, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, this,
                                            nullptr);
  // 声明 Preedit(1<<1) | FormattedPreedit(1<<4) = 18：让 fcitx5 把组字串交给编辑器行内绘制，
  // 候选窗只保留候选词列表，不再把拼音顶在弹窗里遮挡代码。
  if (GVariant* sup = call(conn, path_, "SetSupportedCapability",
                           g_variant_new("(t)", static_cast<guint64>(18))))
    g_variant_unref(sup);
  if (GVariant* cap = call(conn, path_, "SetCapability",
                           g_variant_new("(t)", static_cast<guint64>(18))))
    g_variant_unref(cap);
  if (GVariant* rect = call(conn, path_, "SetCursorRect", g_variant_new("(iiii)", 0, 0, 1, 1)))
    g_variant_unref(rect);
  return true;
}

void Fcitx5IM::reset_connection() {
  auto* conn = static_cast<GDBusConnection*>(conn_);
  if (conn && sub_) g_dbus_connection_signal_unsubscribe(conn, sub_);
  sub_ = 0;
  path_.clear();
  last_attempt_ms_ = 0;  // 允许下一次 available()/按键立刻重连
  focused_ = false;
  if (!last_preedit_.empty()) {
    last_preedit_.clear();
    last_preedit_cursor_ = 0;
    if (on_preedit) on_preedit({}, 0);
  }
}

Fcitx5IM::~Fcitx5IM() {
  if (!conn_) return;
  auto* conn = static_cast<GDBusConnection*>(conn_);
  if (!path_.empty()) {
    if (GVariant* r = call(conn, path_, "DestroyIC", nullptr)) g_variant_unref(r);
  }
  if (sub_) g_dbus_connection_signal_unsubscribe(conn, sub_);
  if (bus_sub_) g_dbus_connection_signal_unsubscribe(conn, bus_sub_);
  g_object_unref(conn);
}

void Fcitx5IM::focus_in() {
  if (!ensure_connected()) return;
  call_async(static_cast<GDBusConnection*>(conn_), path_, "FocusIn");
  focused_ = true;
}

void Fcitx5IM::focus_out() {
  if (!conn_ || path_.empty()) return;
  call_async(static_cast<GDBusConnection*>(conn_), path_, "FocusOut");
  focused_ = false;
  if (!last_preedit_.empty()) {
    last_preedit_.clear();
    last_preedit_cursor_ = 0;
    if (on_preedit) on_preedit({}, 0);
  }
}

void Fcitx5IM::set_cursor_rect(int x, int y, int w, int h) {
  if (!ensure_connected()) return;
  if (x == rect_x_ && y == rect_y_ && w == rect_w_ && h == rect_h_) return;
  rect_x_ = x;
  rect_y_ = y;
  rect_w_ = w;
  rect_h_ = h;
  g_dbus_connection_call(static_cast<GDBusConnection*>(conn_), kService, path_.c_str(), kIface,
                         "SetCursorRect", g_variant_new("(iiii)", x, y, w, h), nullptr,
                         G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, nullptr, nullptr);
}

bool Fcitx5IM::process_key(unsigned keyval, unsigned keycode, unsigned state, bool is_release, unsigned time) {
  if (!ensure_connected()) return false;
  if (!focused_) focus_in();  // 窗口有时拿不到 FocusIn 事件，第一次按键时补一次

  GVariant* r = call(static_cast<GDBusConnection*>(conn_), path_, "ProcessKeyEvent",
                     g_variant_new("(uuubu)", keyval, keycode, state, is_release ? TRUE : FALSE, time));
  if (!r) {
    return false;
  }
  gboolean accepted = FALSE;
  g_variant_get(r, "(b)", &accepted);
  g_variant_unref(r);
  // 输入法可能在这次调用里就组好词上屏，先把信号派发掉，保证 commit 先于后续按键生效。
  pump();
  return accepted;
}


void Fcitx5IM::dispatch_preedit(const std::string& text, int cursor_bytes) {
  if (text == last_preedit_ && cursor_bytes == last_preedit_cursor_) return;
  last_preedit_ = text;
  last_preedit_cursor_ = cursor_bytes;
  if (on_preedit) on_preedit(text, cursor_bytes);
}

void Fcitx5IM::dispatch_commit(const std::string& text) {
  last_preedit_.clear();
  last_preedit_cursor_ = 0;
  if (on_commit && !text.empty()) on_commit(text);
}

void Fcitx5IM::pump() {
  if (!conn_) return;
  // 固定次数派发：输入法可能持续产生信号，while 循环会把事件循环卡死。
  GMainContext* ctx = g_main_context_default();
  for (int i = 0; i < 32; i++) {
    if (!g_main_context_iteration(ctx, FALSE)) break;
  }
}

}  // namespace platform
