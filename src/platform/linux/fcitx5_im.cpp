#include "platform/linux/fcitx5_im.h"

#include <gio/gio.h>

namespace platform {
namespace {

constexpr char kService[] = "org.fcitx.Fcitx5";
constexpr char kManagerPath[] = "/org/freedesktop/portal/inputmethod";
constexpr char kManagerIface[] = "org.fcitx.Fcitx.InputMethod1";
constexpr char kIface[] = "org.fcitx.Fcitx.InputContext1";

void on_signal(GDBusConnection*, const char*, const char*, const char*, const char* signal, GVariant* params,
               gpointer user) {
  if (g_strcmp0(signal, "CommitString") != 0) return;
  auto* self = static_cast<Fcitx5IM*>(user);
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
  // 能力位 8 = CAPACITY_FORMATTED_PREEDIT；不声明 client-side UI，候选窗仍由 fcitx5 自己画。
  if (GVariant* cap = call(conn, path_, "SetCapability", g_variant_new("(t)", static_cast<guint64>(8)))) {
    g_variant_unref(cap);
  }
}

Fcitx5IM::~Fcitx5IM() {
  if (!conn_) return;
  auto* conn = static_cast<GDBusConnection*>(conn_);
  if (GVariant* r = call(conn, path_, "DestroyIC", nullptr)) g_variant_unref(r);
  if (sub_) g_dbus_connection_signal_unsubscribe(conn, sub_);
  g_object_unref(conn);
}

void Fcitx5IM::focus_in() {
  if (GVariant* r = call(static_cast<GDBusConnection*>(conn_), path_, "FocusIn", nullptr)) g_variant_unref(r);
}

void Fcitx5IM::focus_out() {
  if (GVariant* r = call(static_cast<GDBusConnection*>(conn_), path_, "FocusOut", nullptr)) g_variant_unref(r);
}

bool Fcitx5IM::process_key(unsigned keyval, unsigned keycode, unsigned state, bool is_release, unsigned time) {
  if (!conn_) return false;
  GVariant* r = call(static_cast<GDBusConnection*>(conn_), path_, "ProcessKeyEvent",
                     g_variant_new("(uuubu)", keyval, keycode, state, is_release ? TRUE : FALSE, time));
  if (!r) return false;
  gboolean accepted = FALSE;
  g_variant_get(r, "(b)", &accepted);
  g_variant_unref(r);
  // 输入法可能在这次调用里就组好词上屏，先把信号派发掉，保证 commit 先于后续按键生效。
  pump();
  return accepted;
}

void Fcitx5IM::pump() {
  if (!conn_) return;
  GMainContext* ctx = g_main_context_default();
  while (g_main_context_iteration(ctx, FALSE)) {
  }
}

}  // namespace platform
