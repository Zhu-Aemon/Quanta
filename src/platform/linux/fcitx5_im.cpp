#include "platform/linux/fcitx5_im.h"

#include <gio/gio.h>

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
  if (g_strcmp0(signal, "CommitString") != 0) return;
  const char* text = nullptr;
  g_variant_get(params, "(&s)", &text);
  if (self->on_commit && text && *text) self->on_commit(text);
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

}  // namespace

Fcitx5IM::Fcitx5IM() {
  GError* err = nullptr;
  auto* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!conn) {
    if (err) g_error_free(err);
    return;
  }
  GVariantBuilder builder;
  g_variant_builder_init(&builder, G_VARIANT_TYPE("a(ss)"));
  g_variant_builder_add(&builder, "(ss)", "quanta", "quanta");
  GVariant* r = g_dbus_connection_call_sync(conn, kService, kManagerPath, kManagerIface, "CreateInputContext",
                                            g_variant_new("(a(ss))", &builder), G_VARIANT_TYPE("(oay)"),
                                            G_DBUS_CALL_FLAGS_NONE, 3000, nullptr, &err);
  if (!r) {
    if (err) g_error_free(err);
    g_object_unref(conn);
    return;
  }
  GVariant* child = g_variant_get_child_value(r, 0);
  path_ = g_variant_get_string(child, nullptr);
  g_variant_unref(child);
  g_variant_unref(r);
  conn_ = conn;
  sub_ = g_dbus_connection_signal_subscribe(conn, kService, kIface, nullptr, path_.c_str(), nullptr,
                                            G_DBUS_SIGNAL_FLAGS_NONE, on_signal, this, nullptr);
  // 声明支持 preedit（1=PREEDIT，2=FORMATTED_PREEDIT）并启用 PREEDIT：
  // 不声明能力时 fcitx5 不会把组字过程交给客户端，中文输入法收不到键。
  if (GVariant* sup = call(conn, path_, "SetSupportedCapability", g_variant_new("(t)", static_cast<guint64>(3)))) g_variant_unref(sup);
  if (GVariant* cap = call(conn, path_, "SetCapability", g_variant_new("(t)", static_cast<guint64>(1)))) g_variant_unref(cap);
  if (GVariant* rect = call(conn, path_, "SetCursorRect", g_variant_new("(iiii)", 0, 0, 1, 1))) g_variant_unref(rect);
}

Fcitx5IM::~Fcitx5IM() {
  if (!conn_) return;
  auto* conn = static_cast<GDBusConnection*>(conn_);
  if (GVariant* r = call(conn, path_, "DestroyIC", nullptr)) g_variant_unref(r);
  if (sub_) g_dbus_connection_signal_unsubscribe(conn, sub_);
  g_object_unref(conn);
}

void Fcitx5IM::focus_in() {
  if (!conn_) return;
  call_async(static_cast<GDBusConnection*>(conn_), path_, "FocusIn");
  focused_ = true;
}

void Fcitx5IM::focus_out() {
  if (!conn_) return;
  call_async(static_cast<GDBusConnection*>(conn_), path_, "FocusOut");
  focused_ = false;
}

bool Fcitx5IM::process_key(unsigned keyval, unsigned keycode, unsigned state, bool is_release, unsigned time) {
  if (!conn_) return false;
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


void Fcitx5IM::pump() {
  if (!conn_) return;
  // 固定次数派发：输入法可能持续产生信号，while 循环会把事件循环卡死。
  GMainContext* ctx = g_main_context_default();
  for (int i = 0; i < 32; i++) {
    if (!g_main_context_iteration(ctx, FALSE)) break;
  }
}

}  // namespace platform
