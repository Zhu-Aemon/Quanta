#include "platform/wayland/wayland_app.h"

#include <fcntl.h>
#include <gio/gio.h>
#include <glib.h>
#include <linux/input-event-codes.h>
#include <poll.h>
#include <sys/mman.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-cursor.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <xkbcommon/xkbcommon.h>

#include <algorithm>
#include <chrono>
#include <clocale>
#include <cmath>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "core/frame_pacer.h"
#include "core/shell.h"
#include "core/version.h"
#include "fractional-scale-v1-client-protocol.h"
#include "platform/app_host.h"
#include "platform/linux/dialogs.h"
#include "platform/linux/fcitx5_im.h"
#include <gio/gio.h>
#include "platform/process.h"
#include "platform/surface_host.h"
#include "platform/wayland/wayland_surface.h"
#include "text-input-unstable-v3-client-protocol.h"
#include "ui/clipboard.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"
#include "viewporter-client-protocol.h"
#include "xdg-decoration-unstable-v1-client-protocol.h"
#include "xdg-foreign-unstable-v2-client-protocol.h"
#include "xdg-shell-client-protocol.h"

namespace platform {

namespace {

constexpr int kDefaultW = 1280;
constexpr int kDefaultH = 860;
constexpr int kFontPx = 15;

std::string uri_to_path(const std::string& uri) {
  std::string p = uri;
  if (p.rfind("file://", 0) == 0) {
    p = p.substr(7);
    if (!p.empty() && p[0] != '/') {
      const size_t slash = p.find('/');
      p = slash == std::string::npos ? std::string() : p.substr(slash);
    }
  }
  std::string out;
  for (size_t i = 0; i < p.size(); ++i) {
    if (p[i] == '%' && i + 2 < p.size()) {
      const auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int hi = hex(p[i + 1]), lo = hex(p[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(p[i]);
  }
  return out;
}

std::vector<std::string> drop_uri_paths(const std::string& text) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos < text.size()) {
    const size_t nl = text.find_first_of("\r\n", pos);
    const std::string line =
        text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (line.rfind("file://", 0) != 0) continue;
    std::string path = uri_to_path(line);
    if (!path.empty()) out.push_back(std::move(path));
  }
  return out;
}

void locate_assets() {
  if (const char* env = std::getenv("QUANTA_ASSET_DIR"); env && *env) return;
  char buf[4096];
  const ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n <= 0) return;
  buf[n] = '\0';
  namespace fs = std::filesystem;
  const fs::path exe_dir = fs::path(buf).parent_path();
  std::error_code ec;
  if (fs::is_directory(exe_dir / "assets", ec)) {
    ::setenv("QUANTA_ASSET_DIR", (exe_dir / "assets").string().c_str(), 1);
  }
}

char code_from_keysym(xkb_keysym_t sym) {
  if (sym >= XKB_KEY_a && sym <= XKB_KEY_z) return static_cast<char>(sym);
  if (sym >= XKB_KEY_A && sym <= XKB_KEY_Z) return static_cast<char>(sym - XKB_KEY_A + 'a');
  if (sym >= XKB_KEY_0 && sym <= XKB_KEY_9) return static_cast<char>(sym);
  switch (sym) {
    case XKB_KEY_grave:
    case XKB_KEY_asciitilde: return '`';
    case XKB_KEY_space: return ' ';
    case XKB_KEY_slash:
    case XKB_KEY_question: return '/';
    case XKB_KEY_minus:
    case XKB_KEY_underscore: return '-';
    case XKB_KEY_equal:
    case XKB_KEY_plus: return '=';
    case XKB_KEY_bracketleft:
    case XKB_KEY_braceleft: return '[';
    case XKB_KEY_bracketright:
    case XKB_KEY_braceright: return ']';
    case XKB_KEY_backslash:
    case XKB_KEY_bar: return '\\';
    case XKB_KEY_percent: return '5';
    case XKB_KEY_semicolon: return ';';
    case XKB_KEY_apostrophe: return '\'';
    case XKB_KEY_comma: return ',';
    case XKB_KEY_period: return '.';
    default: return 0;
  }
}

ui::Key key_from_keysym(xkb_keysym_t sym) {
  switch (sym) {
    case XKB_KEY_Left: return ui::Key::Left;
    case XKB_KEY_Right: return ui::Key::Right;
    case XKB_KEY_Up: return ui::Key::Up;
    case XKB_KEY_Down: return ui::Key::Down;
    case XKB_KEY_Home: return ui::Key::Home;
    case XKB_KEY_End: return ui::Key::End;
    case XKB_KEY_Page_Up: return ui::Key::PageUp;
    case XKB_KEY_Page_Down: return ui::Key::PageDown;
    case XKB_KEY_BackSpace: return ui::Key::Backspace;
    case XKB_KEY_Delete: return ui::Key::Delete;
    case XKB_KEY_Return:
    case XKB_KEY_KP_Enter: return ui::Key::Enter;
    case XKB_KEY_Tab:
    case XKB_KEY_ISO_Left_Tab: return ui::Key::Tab;
    case XKB_KEY_Escape: return ui::Key::Escape;
    case XKB_KEY_F1: return ui::Key::F1;
    case XKB_KEY_F2: return ui::Key::F2;
    case XKB_KEY_F3: return ui::Key::F3;
    case XKB_KEY_F5: return ui::Key::F5;
    case XKB_KEY_F6: return ui::Key::F6;
    case XKB_KEY_F7: return ui::Key::F7;
    case XKB_KEY_F8: return ui::Key::F8;
    case XKB_KEY_F9: return ui::Key::F9;
    case XKB_KEY_F10: return ui::Key::F10;
    case XKB_KEY_F11: return ui::Key::F11;
    case XKB_KEY_F12: return ui::Key::F12;
    default: return ui::Key::Unknown;
  }
}

bool is_modifier_keysym(xkb_keysym_t sym) {
  switch (sym) {
    case XKB_KEY_Shift_L:
    case XKB_KEY_Shift_R:
    case XKB_KEY_Control_L:
    case XKB_KEY_Control_R:
    case XKB_KEY_Alt_L:
    case XKB_KEY_Alt_R:
    case XKB_KEY_Super_L:
    case XKB_KEY_Super_R:
    case XKB_KEY_Meta_L:
    case XKB_KEY_Meta_R:
    case XKB_KEY_Hyper_L:
    case XKB_KEY_Hyper_R:
    case XKB_KEY_Caps_Lock:
    case XKB_KEY_Num_Lock:
    case XKB_KEY_Scroll_Lock:
      return true;
    default:
      return false;
  }
}

struct WlOfferData {
  std::vector<std::string> mimes;
};

struct WlApp;

class ClipboardWayland final : public ui::Clipboard {
 public:
  explicit ClipboardWayland(WlApp* app) : app_(app) {}
  std::string get() override;
  void set(std::string_view text) override;
  std::string get_image() override;

  std::string content_;
  wl_data_source* source_ = nullptr;
  wl_data_offer* sel_offer_ = nullptr;
  std::vector<std::string> sel_mimes_;

 private:
  WlApp* app_ = nullptr;
};

struct WlApp {
  wl_display* display = nullptr;
  wl_registry* registry = nullptr;
  wl_compositor* compositor = nullptr;
  wl_shm* shm = nullptr;
  wl_seat* seat = nullptr;
  wl_data_device_manager* data_mgr = nullptr;
  wl_data_device* data_dev = nullptr;
  xdg_wm_base* wm_base = nullptr;
  zxdg_decoration_manager_v1* deco_mgr = nullptr;
  wp_viewporter* viewporter = nullptr;
  wp_fractional_scale_manager_v1* frac_mgr = nullptr;
  zwp_text_input_manager_v3* ti_mgr = nullptr;
  zxdg_exporter_v2* exporter = nullptr;

  wl_surface* surface = nullptr;
  xdg_surface* xdg_surf = nullptr;
  xdg_toplevel* toplevel = nullptr;
  zxdg_toplevel_decoration_v1* decoration = nullptr;
  wp_viewport* viewport = nullptr;
  wp_fractional_scale_v1* frac_scale = nullptr;
  zwp_text_input_v3* text_input = nullptr;
  bool ti_focused = false;
  bool ti_has_preedit = false;
  bool ti_has_commit = false;
  std::string ti_preedit;
  int ti_preedit_cursor = 0;
  std::string ti_commit;
  int ti_rect_x = -1;
  int ti_rect_y = -1;
  int ti_rect_w = -1;
  int ti_rect_h = -1;

  wl_pointer* pointer = nullptr;
  wl_keyboard* keyboard = nullptr;
  wl_cursor_theme* cursor_theme = nullptr;
  wl_surface* cursor_surf = nullptr;
  int cursor_theme_size = 0;
  int cursor_kind = 0;
  uint32_t pointer_enter_serial = 0;

  xkb_context* xkb_ctx = nullptr;
  xkb_keymap* xkb_map = nullptr;
  xkb_state* xkb_st = nullptr;
  xkb_mod_index_t mod_shift = XKB_MOD_INVALID;
  xkb_mod_index_t mod_ctrl = XKB_MOD_INVALID;
  xkb_mod_index_t mod_alt = XKB_MOD_INVALID;
  xkb_mod_index_t mod_super = XKB_MOD_INVALID;
  bool shift_down = false;
  bool ctrl_down = false;
  bool alt_down = false;
  bool super_down = false;
  uint32_t last_key_serial = 0;

  // 按键自动重复（由 compositor 的 repeat_info 控制）。
  int32_t repeat_rate = 30;
  int32_t repeat_delay = 400;
  bool repeat_active = false;
  uint32_t repeat_keycode = 0;
  std::chrono::steady_clock::time_point repeat_next{};

  // 指针与高精度滚动（每 wl_pointer.frame 统一冲出）。
  double ptr_x = 0.0;
  double ptr_y = 0.0;
  bool ptr_moved_in_frame = false;
  bool left_down = false;
  uint32_t last_press_time = 0;
  double last_press_x = -1000.0;
  double last_press_y = -1000.0;
  bool axis_has_v120_y = false;
  bool axis_has_v120_x = false;
  double axis_v120_y = 0.0;
  double axis_v120_x = 0.0;
  double axis_cont_y = 0.0;
  double axis_cont_x = 0.0;
  bool ti_preedit_active = false;

  // 拖拽文件（wl_data_device dnd）。
  wl_data_offer* dnd_offer = nullptr;
  std::vector<std::string> dnd_mimes;

  // 窗口状态与缩放。
  int logical_w = kDefaultW;
  int logical_h = kDefaultH;
  int pending_w = kDefaultW;
  int pending_h = kDefaultH;
  bool has_configure = false;
  bool configured_once = false;
  bool fullscreen = false;
  double preferred_scale = 1.0;  // compositor 通报的显示器缩放（如 Hyprland scale=1）
  double active_scale = 1.0;     // 实际 Cairo 矢量缩放（ui_scale，如 1.5）
  double rel_scale = 1.0;        // active_scale / preferred_scale（窗口逻辑 <-> UI 逻辑换算）

  // wl_surface.frame VSync 回调状态。
  wl_callback* frame_cb = nullptr;
  bool frame_pending = false;
  bool has_last_frame_time = false;
  uint32_t last_frame_time_ms = 0;
  double pending_anim_dt_ms = -1.0;

  bool running = true;
  bool dirty = true;
  bool interactive_dirty = false;
  bool motion_dirty = false;
  bool im_dirty = false;
  bool modal_quit = false;
  std::string last_title;
  int wake_pipe[2] = {-1, -1};

  SurfaceHost host;
  WaylandShmBackend* shm_backend = nullptr;
  std::unique_ptr<ui::Workspace> ws;
  std::unique_ptr<ClipboardWayland> clipboard;
  HostServices svc;
  std::unique_ptr<Fcitx5IM> fim;
  core::FramePacer pacer;
};

std::string read_offer_mime(WlApp& app, wl_data_offer* offer, const char* mime) {
  if (!offer || !app.display || !mime) return {};
  int fds[2] = {-1, -1};
  if (::pipe(fds) != 0) return {};
  ::fcntl(fds[0], F_SETFD, FD_CLOEXEC);
  ::fcntl(fds[1], F_SETFD, FD_CLOEXEC);
  wl_data_offer_receive(offer, mime, fds[1]);
  ::close(fds[1]);
  wl_display_flush(app.display);

  std::string out;
  char buf[8192];
  for (;;) {
    struct pollfd pfd{fds[0], POLLIN, 0};
    const int pr = ::poll(&pfd, 1, 500);
    if (pr <= 0) break;
    const ssize_t n = ::read(fds[0], buf, sizeof(buf));
    if (n <= 0) break;
    out.append(buf, static_cast<size_t>(n));
    if (out.size() > 64 * 1024 * 1024) break;
  }
  ::close(fds[0]);
  return out;
}

bool has_mime(const std::vector<std::string>& mimes, const char* target) {
  for (const std::string& m : mimes) {
    if (m == target) return true;
  }
  return false;
}

void source_target(void*, wl_data_source*, const char*) {}

void source_send(void* data, wl_data_source*, const char* mime_type, int32_t fd) {
  auto* cb = static_cast<ClipboardWayland*>(data);
  if (cb && mime_type &&
      (std::strcmp(mime_type, "text/plain;charset=utf-8") == 0 ||
       std::strcmp(mime_type, "UTF8_STRING") == 0 ||
       std::strcmp(mime_type, "text/plain") == 0)) {
    const char* p = cb->content_.data();
    size_t left = cb->content_.size();
    while (left > 0) {
      const ssize_t n = ::write(fd, p, left);
      if (n <= 0) break;
      p += n;
      left -= static_cast<size_t>(n);
    }
  }
  ::close(fd);
}

void source_cancelled(void* data, wl_data_source* source) {
  auto* cb = static_cast<ClipboardWayland*>(data);
  if (cb && cb->source_ == source) cb->source_ = nullptr;
  wl_data_source_destroy(source);
}

const wl_data_source_listener kDataSourceListener = {
    source_target,
    source_send,
    source_cancelled,
    nullptr,
    nullptr,
    nullptr,
};

std::string ClipboardWayland::get() {
  // 自身拥有 Wayland 选区时直接返回本地缓存，避免 read_offer_mime 同步等待自己的 source_send 死锁超时。
  if (source_) return content_;
  if (!app_ || !sel_offer_) return content_;
  const char* mime = nullptr;
  if (has_mime(sel_mimes_, "text/plain;charset=utf-8"))
    mime = "text/plain;charset=utf-8";
  else if (has_mime(sel_mimes_, "UTF8_STRING"))
    mime = "UTF8_STRING";
  else if (has_mime(sel_mimes_, "text/plain"))
    mime = "text/plain";
  if (!mime) return {};
  return read_offer_mime(*app_, sel_offer_, mime);
}

std::string ClipboardWayland::get_image() {
  if (source_ || !app_ || !sel_offer_) return {};
  if (!has_mime(sel_mimes_, "image/png")) return {};
  return read_offer_mime(*app_, sel_offer_, "image/png");
}

void ClipboardWayland::set(std::string_view text) {
  content_.assign(text.data(), text.size());
  if (!app_ || !app_->data_mgr || !app_->data_dev) return;
  if (source_) {
    wl_data_source_destroy(source_);
    source_ = nullptr;
  }
  source_ = wl_data_device_manager_create_data_source(app_->data_mgr);
  if (!source_) return;
  wl_data_source_add_listener(source_, &kDataSourceListener, this);
  wl_data_source_offer(source_, "text/plain;charset=utf-8");
  wl_data_source_offer(source_, "UTF8_STRING");
  wl_data_source_offer(source_, "text/plain");
  wl_data_device_set_selection(app_->data_dev, source_, app_->last_key_serial);
  wl_display_flush(app_->display);
}

void offer_mime(void* data, wl_data_offer*, const char* mime_type) {
  auto* info = static_cast<WlOfferData*>(data);
  if (info && mime_type) info->mimes.emplace_back(mime_type);
}

void offer_source_actions(void*, wl_data_offer*, uint32_t) {}
void offer_action(void*, wl_data_offer*, uint32_t) {}

const wl_data_offer_listener kOfferListener = {
    offer_mime,
    offer_source_actions,
    offer_action,
};

void data_dev_offer(void*, wl_data_device*, wl_data_offer* id) {
  auto* info = new WlOfferData();
  wl_data_offer_add_listener(id, &kOfferListener, info);
}

void data_dev_enter(void* data, wl_data_device*, uint32_t serial, wl_surface*, wl_fixed_t,
                    wl_fixed_t, wl_data_offer* id) {
  auto* app = static_cast<WlApp*>(data);
  if (app->dnd_offer) {
    delete static_cast<WlOfferData*>(wl_data_offer_get_user_data(app->dnd_offer));
    wl_data_offer_destroy(app->dnd_offer);
    app->dnd_offer = nullptr;
  }
  app->dnd_mimes.clear();
  if (!id) return;
  auto* info = static_cast<WlOfferData*>(wl_data_offer_get_user_data(id));
  if (info) app->dnd_mimes = info->mimes;
  app->dnd_offer = id;
  if (has_mime(app->dnd_mimes, "text/uri-list")) {
    wl_data_offer_accept(id, serial, "text/uri-list");
  } else {
    wl_data_offer_accept(id, serial, nullptr);
  }
}

void data_dev_leave(void* data, wl_data_device*) {
  auto* app = static_cast<WlApp*>(data);
  if (app->dnd_offer) {
    delete static_cast<WlOfferData*>(wl_data_offer_get_user_data(app->dnd_offer));
    wl_data_offer_destroy(app->dnd_offer);
    app->dnd_offer = nullptr;
  }
  app->dnd_mimes.clear();
}

void data_dev_motion(void*, wl_data_device*, uint32_t, wl_fixed_t, wl_fixed_t) {}

void data_dev_drop(void* data, wl_data_device*) {
  auto* app = static_cast<WlApp*>(data);
  if (!app->dnd_offer || !app->ws) return;
  if (has_mime(app->dnd_mimes, "text/uri-list")) {
    const std::string raw = read_offer_mime(*app, app->dnd_offer, "text/uri-list");
    for (const std::string& p : drop_uri_paths(raw)) {
      app->ws->open_path(p);
      app->dirty = true;
      app->interactive_dirty = true;
    }
  }
  delete static_cast<WlOfferData*>(wl_data_offer_get_user_data(app->dnd_offer));
  wl_data_offer_destroy(app->dnd_offer);
  app->dnd_offer = nullptr;
  app->dnd_mimes.clear();
}

void data_dev_selection(void* data, wl_data_device*, wl_data_offer* id) {
  auto* app = static_cast<WlApp*>(data);
  if (!app->clipboard) return;
  if (app->clipboard->sel_offer_) {
    delete static_cast<WlOfferData*>(wl_data_offer_get_user_data(app->clipboard->sel_offer_));
    wl_data_offer_destroy(app->clipboard->sel_offer_);
    app->clipboard->sel_offer_ = nullptr;
  }
  app->clipboard->sel_mimes_.clear();
  if (!id) return;
  auto* info = static_cast<WlOfferData*>(wl_data_offer_get_user_data(id));
  if (info) app->clipboard->sel_mimes_ = info->mimes;
  app->clipboard->sel_offer_ = id;
}

const wl_data_device_listener kDataDevListener = {
    data_dev_offer,
    data_dev_enter,
    data_dev_leave,
    data_dev_motion,
    data_dev_drop,
    data_dev_selection,
};

double resolve_wayland_scale(const WlApp& app) {
  const double cfg = app.ws ? app.ws->ui_scale_setting() : 0.0;
  if (cfg > 0.0 && std::isfinite(cfg)) return std::clamp(cfg, 1.0, 3.0);
  if (const char* env = std::getenv("QUANTA_SCALE"); env && *env) {
    char* end = nullptr;
    const double v = std::strtod(env, &end);
    if (end != env && std::isfinite(v) && v > 0.0) return std::clamp(v, 1.0, 3.0);
  }
  return std::clamp(app.preferred_scale, 1.0, 3.0);
}

void apply_cursor(WlApp& app, int kind) {
  app.cursor_kind = kind;
  if (!app.pointer || !app.shm || !app.compositor || !app.pointer_enter_serial) return;
  const int want_size = std::max(24, static_cast<int>(std::lround(24.0 * app.active_scale)));
  if (!app.cursor_theme || app.cursor_theme_size != want_size) {
    if (app.cursor_theme) wl_cursor_theme_destroy(app.cursor_theme);
    app.cursor_theme = wl_cursor_theme_load(nullptr, want_size, app.shm);
    app.cursor_theme_size = want_size;
  }
  if (!app.cursor_theme) return;
  if (!app.cursor_surf) app.cursor_surf = wl_compositor_create_surface(app.compositor);
  const char* name = kind == 1   ? "ew-resize"
                     : kind == 2 ? "ns-resize"
                     : kind == 3 ? "xterm"
                     : kind == 4 ? "pointer"
                                 : "left_ptr";
  wl_cursor* cur = wl_cursor_theme_get_cursor(app.cursor_theme, name);
  if (!cur && kind == 1) cur = wl_cursor_theme_get_cursor(app.cursor_theme, "sb_h_double_arrow");
  if (!cur && kind == 2) cur = wl_cursor_theme_get_cursor(app.cursor_theme, "sb_v_double_arrow");
  if (!cur && kind == 4) cur = wl_cursor_theme_get_cursor(app.cursor_theme, "hand2");
  if (!cur) cur = wl_cursor_theme_get_cursor(app.cursor_theme, "left_ptr");
  if (!cur || cur->image_count == 0) return;
  wl_cursor_image* img = cur->images[0];
  wl_buffer* buf = wl_cursor_image_get_buffer(img);
  if (!buf) return;
  wl_pointer_set_cursor(app.pointer, app.pointer_enter_serial, app.cursor_surf,
                        static_cast<int32_t>(img->hotspot_x),
                        static_cast<int32_t>(img->hotspot_y));
  wl_surface_attach(app.cursor_surf, buf, 0, 0);
  wl_surface_damage_buffer(app.cursor_surf, 0, 0, static_cast<int32_t>(img->width),
                           static_cast<int32_t>(img->height));
  wl_surface_commit(app.cursor_surf);
}

void ensure_device(WlApp& app) {
  if (!app.ws || !app.shm_backend) return;
  const double ui_sc = resolve_wayland_scale(app);
  const double comp_sc = std::clamp(app.preferred_scale, 1.0, 3.0);
  const double rel = ui_sc / comp_sc;
  const int ws_w = std::max(1, static_cast<int>(std::lround(app.logical_w / rel)));
  const int ws_h = std::max(1, static_cast<int>(std::lround(app.logical_h / rel)));
  const int buf_w = std::max(1, static_cast<int>(std::lround(app.logical_w * comp_sc)));
  const int buf_h = std::max(1, static_cast<int>(std::lround(app.logical_h * comp_sc)));
  app.active_scale = ui_sc;
  app.rel_scale = rel;
  app.shm_backend->set_window_geometry(app.logical_w, app.logical_h, buf_w, buf_h);
  bool recreated = false;
  app.host.ensure_device(app.ws.get(), ws_w, ws_h, ui_sc, recreated);
  if (recreated) app.pacer.reset();
}

void frame_done(void* data, wl_callback* cb, uint32_t time) {
  auto* app = static_cast<WlApp*>(data);
  if (app->frame_cb == cb) app->frame_cb = nullptr;
  wl_callback_destroy(cb);
  app->frame_pending = false;
  if (app->has_last_frame_time) {
    const uint32_t diff = time - app->last_frame_time_ms;
    if (diff > 0 && diff <= 50) {
      app->pending_anim_dt_ms = static_cast<double>(diff);
    } else if (diff > 50) {
      // 刚从空闲恢复的首帧：不拿整段空闲时长当 dt，避免动画首帧大幅跳变。
      app->pending_anim_dt_ms = -1.0;
    }
  }
  app->last_frame_time_ms = time;
  app->has_last_frame_time = true;
}

const wl_callback_listener kFrameListener = {frame_done};

void request_frame_cb(WlApp& app) {
  if (app.frame_pending || !app.surface) return;
  app.frame_cb = wl_surface_frame(app.surface);
  if (app.frame_cb) {
    wl_callback_add_listener(app.frame_cb, &kFrameListener, &app);
    app.frame_pending = true;
  }
}

void set_title(WlApp& app, const std::string& text) {
  if (text == app.last_title || !app.toplevel) return;
  app.last_title = text;
  xdg_toplevel_set_title(app.toplevel, text.c_str());
}

void update_ime_rect(WlApp& app) {
  if (!app.ws) return;
  int x = 0, y = 0, h = 0;
  if (!app.ws->ime_caret_rect(x, y, h)) return;
  const double sc = std::max(0.25, app.rel_scale);
  const int rx = std::max(0, static_cast<int>(std::lround(x * sc)));
  const int ry = std::max(0, static_cast<int>(std::lround(std::max(0, y - h) * sc)));
  const int rw = 1;
  const int rh = std::max(1, static_cast<int>(std::lround(h * sc)));
  if (app.text_input) {
    if (!app.ti_focused) return;
    if (rx == app.ti_rect_x && ry == app.ti_rect_y && rw == app.ti_rect_w && rh == app.ti_rect_h) {
      return;
    }
    app.ti_rect_x = rx;
    app.ti_rect_y = ry;
    app.ti_rect_w = rw;
    app.ti_rect_h = rh;
    zwp_text_input_v3_set_cursor_rectangle(app.text_input, rx, ry, rw, rh);
    zwp_text_input_v3_commit(app.text_input);
    return;
  }
  if (!app.fim || !app.fim->available()) return;
  app.fim->set_cursor_rect(rx, ry, rw, rh);
}

// ---------- zwp_text_input_v3（原生 Wayland IME，候选窗由 compositor 精确锚定在光标下方） ----------
void ti_enable_and_commit(WlApp& app) {
  if (!app.text_input) return;
  zwp_text_input_v3_enable(app.text_input);
  zwp_text_input_v3_set_content_type(app.text_input, ZWP_TEXT_INPUT_V3_CONTENT_HINT_NONE,
                                     ZWP_TEXT_INPUT_V3_CONTENT_PURPOSE_NORMAL);
  app.ti_rect_x = -1;
  app.ti_rect_y = -1;
  app.ti_rect_w = -1;
  app.ti_rect_h = -1;
  if (app.ws) {
    int x = 0, y = 0, h = 0;
    if (app.ws->ime_caret_rect(x, y, h)) {
      const double sc = std::max(0.25, app.rel_scale);
      app.ti_rect_x = std::max(0, static_cast<int>(std::lround(x * sc)));
      app.ti_rect_y = std::max(0, static_cast<int>(std::lround(std::max(0, y - h) * sc)));
      app.ti_rect_w = 1;
      app.ti_rect_h = std::max(1, static_cast<int>(std::lround(h * sc)));
      zwp_text_input_v3_set_cursor_rectangle(app.text_input, app.ti_rect_x, app.ti_rect_y,
                                             app.ti_rect_w, app.ti_rect_h);
    }
  }
  zwp_text_input_v3_commit(app.text_input);
}

void ti_enter(void* data, zwp_text_input_v3*, wl_surface*) {
  auto* app = static_cast<WlApp*>(data);
  app->ti_focused = true;
  ti_enable_and_commit(*app);
}

void ti_leave(void* data, zwp_text_input_v3*, wl_surface*) {
  auto* app = static_cast<WlApp*>(data);
  app->ti_focused = false;
  app->ti_has_preedit = false;
  app->ti_has_commit = false;
  app->ti_preedit.clear();
  app->ti_commit.clear();
  if (app->ws && app->ti_preedit_active) {
    app->ti_preedit_active = false;
    app->ws->set_ime_preedit({}, 0);
    app->im_dirty = true;
  }
  if (app->text_input) {
    zwp_text_input_v3_disable(app->text_input);
    zwp_text_input_v3_commit(app->text_input);
  }
}

void ti_preedit_string(void* data, zwp_text_input_v3*, const char* text, int32_t cursor_begin,
                       int32_t) {
  auto* app = static_cast<WlApp*>(data);
  app->ti_has_preedit = true;
  app->ti_preedit = text ? text : "";
  app->ti_preedit_cursor = std::max(0, static_cast<int>(cursor_begin));
}

void ti_commit_string(void* data, zwp_text_input_v3*, const char* text) {
  auto* app = static_cast<WlApp*>(data);
  app->ti_has_commit = true;
  app->ti_commit = text ? text : "";
}

void ti_delete_surrounding(void*, zwp_text_input_v3*, uint32_t, uint32_t) {}

void ti_done(void* data, zwp_text_input_v3*, uint32_t) {
  auto* app = static_cast<WlApp*>(data);
  if (!app->ws) return;
  bool changed = false;
  if (app->ti_has_commit) {
    if (app->ti_preedit_active) {
      app->ws->set_ime_preedit({}, 0);
      app->ti_preedit_active = false;
    }
    if (!app->ti_commit.empty()) app->ws->text(app->ti_commit);
    changed = true;
  }
  if (app->ti_has_preedit) {
    const bool non_empty = !app->ti_preedit.empty();
    if (non_empty || app->ti_preedit_active) {
      app->ws->set_ime_preedit(app->ti_preedit, app->ti_preedit_cursor);
      app->ti_preedit_active = non_empty;
      changed = true;
    }
  } else if (!app->ti_has_commit && app->ti_preedit_active) {
    // 仅在确实存在组字态时才清空并刷新，避免空 done 与 commit 形成无限 4K 整窗重绘回路。
    app->ws->set_ime_preedit({}, 0);
    app->ti_preedit_active = false;
    changed = true;
  }
  app->ti_has_commit = false;
  app->ti_has_preedit = false;
  app->ti_commit.clear();
  app->ti_preedit.clear();
  if (changed) {
    app->im_dirty = true;
    // 在 preedit / commit 更新后同步刷新光标矩形，确保候选窗实时跟随最新输入位置。
    app->ti_rect_x = -1;
    update_ime_rect(*app);
  }
}

const zwp_text_input_v3_listener kTextInputListener = {
    ti_enter,
    ti_leave,
    ti_preedit_string,
    ti_commit_string,
    ti_delete_surrounding,
    ti_done,
#ifdef ZWP_TEXT_INPUT_V3_ACTION_SINCE_VERSION
    nullptr,
#endif
#ifdef ZWP_TEXT_INPUT_V3_LANGUAGE_SINCE_VERSION
    nullptr,
#endif
#ifdef ZWP_TEXT_INPUT_V3_PREEDIT_HINT_SINCE_VERSION
    nullptr,
#endif
};

bool render_now(WlApp& app) {
  if (!app.ws || !app.configured_once) return false;
  ensure_device(app);
  if (!app.host.has_surface()) return false;
  if (app.ws->animating() && app.pending_anim_dt_ms > 0.0) {
    app.ws->set_anim_dt_ms(app.pending_anim_dt_ms);
  }
  app.pending_anim_dt_ms = -1.0;
  set_title(app, app.ws->title());
  const bool ok = app.host.render_current(*app.ws);
  // 滚动惯性期间若无组字态，跳过每帧 zwp_text_input_v3_commit，避免 160Hz IPC 往返；动画结束再同步。
  if (ok && (!app.ws->animating() || app.ti_preedit_active)) update_ime_rect(app);
  wl_display_flush(app.display);
  return ok;
}

// ---------- wl_pointer ----------
void ptr_enter(void* data, wl_pointer*, uint32_t serial, wl_surface*, wl_fixed_t sx,
               wl_fixed_t sy) {
  auto* app = static_cast<WlApp*>(data);
  app->pointer_enter_serial = serial;
  const double inv = 1.0 / std::max(0.25, app->rel_scale);
  app->ptr_x = wl_fixed_to_double(sx) * inv;
  app->ptr_y = wl_fixed_to_double(sy) * inv;
  apply_cursor(*app, app->cursor_kind);
}

void ptr_leave(void* data, wl_pointer*, uint32_t, wl_surface*) {
  auto* app = static_cast<WlApp*>(data);
  app->pointer_enter_serial = 0;
  if (app->ws) {
    app->ws->mouse_move(-1, -1);
    if (app->ws->take_move_redraw()) {
      app->dirty = true;
      app->motion_dirty = true;
    }
  }
}

void ptr_motion(void* data, wl_pointer*, uint32_t, wl_fixed_t sx, wl_fixed_t sy) {
  auto* app = static_cast<WlApp*>(data);
  const double inv = 1.0 / std::max(0.25, app->rel_scale);
  app->ptr_x = wl_fixed_to_double(sx) * inv;
  app->ptr_y = wl_fixed_to_double(sy) * inv;
  app->ptr_moved_in_frame = true;
}

void ptr_button(void* data, wl_pointer*, uint32_t serial, uint32_t time, uint32_t button,
                uint32_t state) {
  auto* app = static_cast<WlApp*>(data);
  if (!app->ws) return;
  const bool pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED);
  if (pressed) app->last_key_serial = serial;
  if (button == BTN_LEFT) {
    if (pressed) {
      const bool dbl = (time - app->last_press_time) <= 400 &&
                       std::abs(app->ptr_x - app->last_press_x) <= 4.0 &&
                       std::abs(app->ptr_y - app->last_press_y) <= 4.0;
      app->last_press_time = time;
      app->last_press_x = app->ptr_x;
      app->last_press_y = app->ptr_y;
      app->left_down = true;
      app->ws->mouse_down(app->ptr_x, app->ptr_y, app->shift_down, app->alt_down, app->ctrl_down,
                          dbl);
    } else {
      app->left_down = false;
      app->ws->mouse_up(app->ptr_x, app->ptr_y);
    }
    app->dirty = true;
    app->interactive_dirty = true;
  } else if (button == BTN_MIDDLE && pressed) {
    app->ws->middle_click(app->ptr_x, app->ptr_y);
    app->dirty = true;
    app->interactive_dirty = true;
  } else if (button == BTN_RIGHT && pressed) {
    app->ws->right_click(app->ptr_x, app->ptr_y);
    app->dirty = true;
    app->interactive_dirty = true;
  }
}

void ptr_axis(void* data, wl_pointer*, uint32_t, uint32_t axis, wl_fixed_t value) {
  auto* app = static_cast<WlApp*>(data);
  const double v = wl_fixed_to_double(value);
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) app->axis_cont_y += v;
  if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) app->axis_cont_x += v;
}

void ptr_axis_source(void*, wl_pointer*, uint32_t) {}
void ptr_axis_stop(void*, wl_pointer*, uint32_t, uint32_t) {}
void ptr_axis_discrete(void*, wl_pointer*, uint32_t, int32_t) {}

void ptr_axis_value120(void* data, wl_pointer*, uint32_t axis, int32_t value120) {
  auto* app = static_cast<WlApp*>(data);
  if (axis == WL_POINTER_AXIS_VERTICAL_SCROLL) {
    app->axis_has_v120_y = true;
    app->axis_v120_y += static_cast<double>(value120);
  } else if (axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
    app->axis_has_v120_x = true;
    app->axis_v120_x += static_cast<double>(value120);
  }
}

void ptr_frame(void* data, wl_pointer*) {
  auto* app = static_cast<WlApp*>(data);
  if (!app->ws) return;
  if (app->ptr_moved_in_frame) {
    app->ptr_moved_in_frame = false;
    app->ws->mouse_move(app->ptr_x, app->ptr_y);
    if (app->ws->take_move_redraw()) {
      app->dirty = true;
      app->motion_dirty = true;
    }
  }
  const double lh = std::max(12.0, app->host.current_line_height());
  const double px_per_row = lh * std::max(0.25, app->rel_scale);
  // 连续滚动（触控板/无极滚轮）按 1:1 窗口像素映射到行数，不再按 /10 放大约 3 倍。
  const bool precise_y = !app->axis_has_v120_y;
  const bool precise_x = !app->axis_has_v120_x;
  const double dy_rows =
      app->axis_has_v120_y ? (app->axis_v120_y / 120.0) * 3.0 : (app->axis_cont_y / px_per_row);
  const double dx_rows = app->axis_has_v120_x ? (app->axis_v120_x / 120.0) * 3.0
                                              : (app->axis_cont_x / (px_per_row * 2.0));
  app->axis_has_v120_y = app->axis_has_v120_x = false;
  app->axis_v120_y = app->axis_v120_x = 0.0;
  app->axis_cont_y = app->axis_cont_x = 0.0;

  if (std::abs(dy_rows) > 1e-5) {
    if (app->ctrl_down) {
      app->ws->zoom(dy_rows < 0.0 ? 1 : -1);
    } else {
      app->ws->scroll_at(app->ptr_x, app->ptr_y, dy_rows, app->shift_down, app->shift_down,
                         precise_y);
    }
    app->dirty = true;
    app->interactive_dirty = true;
  }
  if (std::abs(dx_rows) > 1e-5) {
    app->ws->scroll_at(app->ptr_x, app->ptr_y, dx_rows, true, app->shift_down, precise_x);
    app->dirty = true;
    app->interactive_dirty = true;
  }
}

const wl_pointer_listener kPointerListener = {
    ptr_enter,
    ptr_leave,
    ptr_motion,
    ptr_button,
    ptr_axis,
    ptr_frame,
    ptr_axis_source,
    ptr_axis_stop,
    ptr_axis_discrete,
    ptr_axis_value120,
#ifdef WL_POINTER_AXIS_RELATIVE_DIRECTION_SINCE_VERSION
    nullptr,
#endif
#ifdef WL_POINTER_WARP_SINCE_VERSION
    nullptr,
#endif
};

// ---------- wl_keyboard + xkbcommon ----------

// KWin 的 text-input-v3 只有在 kwinrc 配了 Wayland/InputMethod（KWin 自己拉起输入法进程）
// 时才真的把按键送进 fcitx5。没配时 KWin 的 /VirtualKeyboard available=false，v3 是死路：
// 按键全变成英文。此函数只对 KDE 返回真（非 KDE / 查询失败都当作不限制，维持原有行为）。
bool kwin_input_method_unavailable() {
  GError* err = nullptr;
  GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
  if (!bus) {
    if (err) g_error_free(err);
    return false;
  }
  GVariant* r = g_dbus_connection_call_sync(
      bus, "org.kde.KWin", "/VirtualKeyboard", "org.freedesktop.DBus.Properties", "Get",
      g_variant_new("(ss)", "org.kde.kwin.VirtualKeyboard", "available"), G_VARIANT_TYPE("(v)"),
      G_DBUS_CALL_FLAGS_NONE, 300, nullptr, &err);
  g_object_unref(bus);
  if (!r) {
    if (err) g_error_free(err);
    return false;
  }
  GVariant* v = g_variant_get_child_value(r, 0);
  const bool available =
      g_variant_is_of_type(v, G_VARIANT_TYPE_BOOLEAN) && g_variant_get_boolean(v);
  g_variant_unref(v);
  g_variant_unref(r);
  return !available;
}

unsigned fcitx_state_from_app(const WlApp& app) {
  unsigned s = 0;
  if (app.shift_down) s |= 1u;
  if (app.ctrl_down) s |= 4u;
  if (app.alt_down) s |= 8u;
  // fcitx5 的全局触发键（默认 Super+Space）靠 Mod4Mask 识别，与 X11 ev.xkey.state 一致。
  if (app.super_down) s |= 64u;
  return s;
}

void dispatch_key_code(WlApp& app, uint32_t wl_key, bool pressed, uint32_t time) {
  if (!app.xkb_st || !app.ws) return;
  const xkb_keycode_t xkb_code = wl_key + 8;
  const xkb_keysym_t sym = xkb_state_key_get_one_sym(app.xkb_st, xkb_code);
  const bool keep_ctrl_grave = (wl_key == KEY_GRAVE && app.ctrl_down && !app.alt_down);
  if (app.fim && app.fim->available() && !keep_ctrl_grave) {
    if (app.fim->process_key(sym, xkb_code, fcitx_state_from_app(app), !pressed, time)) return;
  }
  if (!pressed || is_modifier_keysym(sym)) return;

  char utf8[64] = {0};
  const int n = xkb_state_key_get_utf8(app.xkb_st, xkb_code, utf8, sizeof(utf8) - 1);
  ui::KeyEvent out;
  out.key = key_from_keysym(sym);
  out.code = code_from_keysym(sym);
  out.ctrl = app.ctrl_down;
  out.shift = app.shift_down;
  out.alt = app.alt_down;
  out.super = app.super_down;
  if (out.code == 0 && out.key == ui::Key::Unknown && out.ctrl && n == 1 &&
      static_cast<unsigned char>(utf8[0]) >= 1 && static_cast<unsigned char>(utf8[0]) <= 26) {
    out.code = static_cast<char>('a' + static_cast<unsigned char>(utf8[0]) - 1);
  }
  app.ws->key(out);
  if (!out.ctrl && !out.alt && !app.ws->take_key_eaten() && n > 0) {
    std::string text;
    for (int i = 0; i < n; ++i) {
      const unsigned char c = static_cast<unsigned char>(utf8[i]);
      if (c >= 0x20 && c != 0x7F) text.push_back(static_cast<char>(c));
    }
    if (!text.empty()) app.ws->text(text);
  }
  app.dirty = true;
  app.interactive_dirty = true;
}

void kb_keymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size) {
  auto* app = static_cast<WlApp*>(data);
  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    ::close(fd);
    return;
  }
  char* map_shm = static_cast<char*>(::mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0));
  if (map_shm == MAP_FAILED) {
    ::close(fd);
    return;
  }
  if (!app->xkb_ctx) app->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
  if (app->xkb_st) {
    xkb_state_unref(app->xkb_st);
    app->xkb_st = nullptr;
  }
  if (app->xkb_map) {
    xkb_keymap_unref(app->xkb_map);
    app->xkb_map = nullptr;
  }
  app->xkb_map = xkb_keymap_new_from_string(app->xkb_ctx, map_shm, XKB_KEYMAP_FORMAT_TEXT_V1,
                                            XKB_KEYMAP_COMPILE_NO_FLAGS);
  ::munmap(map_shm, size);
  ::close(fd);
  if (app->xkb_map) {
    app->xkb_st = xkb_state_new(app->xkb_map);
    app->mod_shift = xkb_keymap_mod_get_index(app->xkb_map, XKB_MOD_NAME_SHIFT);
    app->mod_ctrl = xkb_keymap_mod_get_index(app->xkb_map, XKB_MOD_NAME_CTRL);
    app->mod_alt = xkb_keymap_mod_get_index(app->xkb_map, XKB_MOD_NAME_ALT);
    app->mod_super = xkb_keymap_mod_get_index(app->xkb_map, XKB_MOD_NAME_LOGO);
  }
}

void kb_enter(void* data, wl_keyboard*, uint32_t, wl_surface*, wl_array*) {
  auto* app = static_cast<WlApp*>(data);
  if (app->fim && app->fim->available()) app->fim->focus_in();
  update_ime_rect(*app);
}

void kb_leave(void* data, wl_keyboard*, uint32_t, wl_surface*) {
  auto* app = static_cast<WlApp*>(data);
  app->repeat_active = false;
  if (app->fim && app->fim->available()) app->fim->focus_out();
}

void kb_key(void* data, wl_keyboard*, uint32_t serial, uint32_t time, uint32_t key,
            uint32_t state) {
  auto* app = static_cast<WlApp*>(data);
  app->last_key_serial = serial;
  const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);
  dispatch_key_code(*app, key, pressed, time);
  if (pressed && app->xkb_map && xkb_keymap_key_repeats(app->xkb_map, key + 8) &&
      app->repeat_rate > 0) {
    app->repeat_active = true;
    app->repeat_keycode = key;
    app->repeat_next =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(app->repeat_delay);
  } else if (!pressed && app->repeat_keycode == key) {
    app->repeat_active = false;
  }
}

void kb_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched,
                  uint32_t locked, uint32_t group) {
  auto* app = static_cast<WlApp*>(data);
  if (!app->xkb_st) return;
  xkb_state_update_mask(app->xkb_st, depressed, latched, locked, 0, 0, group);
  app->shift_down =
      xkb_state_mod_index_is_active(app->xkb_st, app->mod_shift, XKB_STATE_MODS_EFFECTIVE) == 1;
  app->ctrl_down =
      xkb_state_mod_index_is_active(app->xkb_st, app->mod_ctrl, XKB_STATE_MODS_EFFECTIVE) == 1;
  app->alt_down =
      xkb_state_mod_index_is_active(app->xkb_st, app->mod_alt, XKB_STATE_MODS_EFFECTIVE) == 1;
  app->super_down =
      xkb_state_mod_index_is_active(app->xkb_st, app->mod_super, XKB_STATE_MODS_EFFECTIVE) == 1;
  if (app->ws) app->ws->set_nav_mod(app->ctrl_down);
}

void kb_repeat_info(void* data, wl_keyboard*, int32_t rate, int32_t delay) {
  auto* app = static_cast<WlApp*>(data);
  app->repeat_rate = std::max(0, rate);
  app->repeat_delay = std::max(0, delay);
}

const wl_keyboard_listener kKeyboardListener = {
    kb_keymap,
    kb_enter,
    kb_leave,
    kb_key,
    kb_modifiers,
    kb_repeat_info,
};

void seat_caps(void* data, wl_seat* seat, uint32_t caps) {
  auto* app = static_cast<WlApp*>(data);
  if ((caps & WL_SEAT_CAPABILITY_POINTER) && !app->pointer) {
    app->pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(app->pointer, &kPointerListener, app);
  }
  if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !app->keyboard) {
    app->keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(app->keyboard, &kKeyboardListener, app);
  }
}

void seat_name(void*, wl_seat*, const char*) {}

const wl_seat_listener kSeatListener = {seat_caps, seat_name};

// ---------- xdg_shell + fractional scale ----------
void wm_ping(void*, xdg_wm_base* wm, uint32_t serial) { xdg_wm_base_pong(wm, serial); }
const xdg_wm_base_listener kWmBaseListener = {wm_ping};

void xdg_surf_configure(void* data, xdg_surface* s, uint32_t serial) {
  auto* app = static_cast<WlApp*>(data);
  xdg_surface_ack_configure(s, serial);
  if (app->has_configure) {
    app->logical_w = std::max(200, app->pending_w);
    app->logical_h = std::max(150, app->pending_h);
    app->has_configure = false;
  }
  app->configured_once = true;
  ensure_device(*app);
  app->dirty = true;
  app->interactive_dirty = true;
}

const xdg_surface_listener kXdgSurfListener = {xdg_surf_configure};

void toplevel_configure(void* data, xdg_toplevel*, int32_t w, int32_t h, wl_array*) {
  auto* app = static_cast<WlApp*>(data);
  if (w > 0 && h > 0) {
    app->pending_w = w;
    app->pending_h = h;
    app->has_configure = true;
  }
}

void toplevel_close(void* data, xdg_toplevel*) {
  auto* app = static_cast<WlApp*>(data);
  // 关窗口统一交给 Workspace 弹确认菜单，不能在没有未保存改动时直接退出。
  if (app->ws) {
    app->dirty = true;
    app->interactive_dirty = true;
  }
  app->modal_quit = true;
}

const xdg_toplevel_listener kToplevelListener = {
    toplevel_configure,
    toplevel_close,
    nullptr,
    nullptr,
};

void frac_preferred_scale(void* data, wp_fractional_scale_v1*, uint32_t scale_120) {
  auto* app = static_cast<WlApp*>(data);
  const double next = std::clamp(static_cast<double>(scale_120) / 120.0, 1.0, 3.0);
  if (std::abs(next - app->preferred_scale) > 1e-4) {
    app->preferred_scale = next;
    ensure_device(*app);
    app->dirty = true;
    app->interactive_dirty = true;
  }
}

const wp_fractional_scale_v1_listener kFracScaleListener = {frac_preferred_scale};

void reg_global(void* data, wl_registry* reg, uint32_t name, const char* iface, uint32_t version) {
  auto* app = static_cast<WlApp*>(data);
  if (std::strcmp(iface, wl_compositor_interface.name) == 0) {
    app->compositor = static_cast<wl_compositor*>(
        wl_registry_bind(reg, name, &wl_compositor_interface, std::min(version, 5u)));
  } else if (std::strcmp(iface, wl_shm_interface.name) == 0) {
    app->shm =
        static_cast<wl_shm*>(wl_registry_bind(reg, name, &wl_shm_interface, std::min(version, 1u)));
  } else if (std::strcmp(iface, wl_seat_interface.name) == 0) {
    app->seat = static_cast<wl_seat*>(
        wl_registry_bind(reg, name, &wl_seat_interface, std::min(version, 8u)));
    wl_seat_add_listener(app->seat, &kSeatListener, app);
  } else if (std::strcmp(iface, wl_data_device_manager_interface.name) == 0) {
    app->data_mgr = static_cast<wl_data_device_manager*>(
        wl_registry_bind(reg, name, &wl_data_device_manager_interface, std::min(version, 3u)));
  } else if (std::strcmp(iface, xdg_wm_base_interface.name) == 0) {
    app->wm_base = static_cast<xdg_wm_base*>(
        wl_registry_bind(reg, name, &xdg_wm_base_interface, std::min(version, 2u)));
    xdg_wm_base_add_listener(app->wm_base, &kWmBaseListener, app);
  } else if (std::strcmp(iface, zxdg_decoration_manager_v1_interface.name) == 0) {
    app->deco_mgr = static_cast<zxdg_decoration_manager_v1*>(
        wl_registry_bind(reg, name, &zxdg_decoration_manager_v1_interface, 1u));
  } else if (std::strcmp(iface, wp_viewporter_interface.name) == 0) {
    app->viewporter = static_cast<wp_viewporter*>(
        wl_registry_bind(reg, name, &wp_viewporter_interface, 1u));
  } else if (std::strcmp(iface, wp_fractional_scale_manager_v1_interface.name) == 0) {
    app->frac_mgr = static_cast<wp_fractional_scale_manager_v1*>(
        wl_registry_bind(reg, name, &wp_fractional_scale_manager_v1_interface, 1u));
  } else if (std::strcmp(iface, zwp_text_input_manager_v3_interface.name) == 0) {
    app->ti_mgr = static_cast<zwp_text_input_manager_v3*>(
        wl_registry_bind(reg, name, &zwp_text_input_manager_v3_interface, 1u));
  } else if (std::strcmp(iface, zxdg_exporter_v2_interface.name) == 0) {
    app->exporter = static_cast<zxdg_exporter_v2*>(
        wl_registry_bind(reg, name, &zxdg_exporter_v2_interface, 1u));
  }
}

void reg_global_remove(void*, wl_registry*, uint32_t) {}
const wl_registry_listener kRegistryListener = {reg_global, reg_global_remove};

void cleanup(WlApp& app) {
  app.ws.reset();
  app.svc.shutdown();
  app.host.teardown();
  app.shm_backend = nullptr;
  app.fim.reset();
  app.clipboard.reset();
  if (app.frame_cb) wl_callback_destroy(app.frame_cb);
  if (app.cursor_surf) wl_surface_destroy(app.cursor_surf);
  if (app.cursor_theme) wl_cursor_theme_destroy(app.cursor_theme);
  if (app.pointer) wl_pointer_destroy(app.pointer);
  if (app.keyboard) wl_keyboard_destroy(app.keyboard);
  if (app.xkb_st) xkb_state_unref(app.xkb_st);
  if (app.xkb_map) xkb_keymap_unref(app.xkb_map);
  if (app.xkb_ctx) xkb_context_unref(app.xkb_ctx);
  if (app.dnd_offer) {
    delete static_cast<WlOfferData*>(wl_data_offer_get_user_data(app.dnd_offer));
    wl_data_offer_destroy(app.dnd_offer);
  }
  if (app.data_dev) wl_data_device_destroy(app.data_dev);
  if (app.data_mgr) wl_data_device_manager_destroy(app.data_mgr);
  if (app.text_input) zwp_text_input_v3_destroy(app.text_input);
  if (app.exporter) zxdg_exporter_v2_destroy(app.exporter);
  if (app.frac_scale) wp_fractional_scale_v1_destroy(app.frac_scale);
  if (app.viewport) wp_viewport_destroy(app.viewport);
  if (app.decoration) zxdg_toplevel_decoration_v1_destroy(app.decoration);
  if (app.toplevel) xdg_toplevel_destroy(app.toplevel);
  if (app.xdg_surf) xdg_surface_destroy(app.xdg_surf);
  if (app.surface) wl_surface_destroy(app.surface);
  if (app.ti_mgr) zwp_text_input_manager_v3_destroy(app.ti_mgr);
  if (app.frac_mgr) wp_fractional_scale_manager_v1_destroy(app.frac_mgr);
  if (app.viewporter) wp_viewporter_destroy(app.viewporter);
  if (app.deco_mgr) zxdg_decoration_manager_v1_destroy(app.deco_mgr);
  if (app.wm_base) xdg_wm_base_destroy(app.wm_base);
  if (app.seat) wl_seat_destroy(app.seat);
  if (app.shm) wl_shm_destroy(app.shm);
  if (app.compositor) wl_compositor_destroy(app.compositor);
  if (app.registry) wl_registry_destroy(app.registry);
  if (app.display) wl_display_disconnect(app.display);
  for (int fd : app.wake_pipe)
    if (fd >= 0) ::close(fd);
}

}  // namespace

int run_wayland_app(int argc, char** argv) {
  std::signal(SIGPIPE, SIG_IGN);
  locate_assets();
  const CliArgs cli = parse_cli_args(argc, argv, core::app_version());
  if (cli.exited) return cli.exit_code;

  WlApp app;
  app.display = wl_display_connect(nullptr);
  if (!app.display) return -1;

  app.registry = wl_display_get_registry(app.display);
  wl_registry_add_listener(app.registry, &kRegistryListener, &app);
  wl_display_roundtrip(app.display);
  if (!app.compositor || !app.shm || !app.wm_base) {
    cleanup(app);
    return -1;
  }
  if (app.data_mgr && app.seat) {
    app.data_dev = wl_data_device_manager_get_data_device(app.data_mgr, app.seat);
    wl_data_device_add_listener(app.data_dev, &kDataDevListener, &app);
  }
  wl_display_roundtrip(app.display);

  std::setvbuf(stderr, nullptr, _IONBF, 0);
  std::setlocale(LC_ALL, "");

  app.surface = wl_compositor_create_surface(app.compositor);
  if (!app.surface) {
    cleanup(app);
    return -1;
  }
  if (app.viewporter) app.viewport = wp_viewporter_get_viewport(app.viewporter, app.surface);
  if (app.frac_mgr) {
    app.frac_scale = wp_fractional_scale_manager_v1_get_fractional_scale(app.frac_mgr, app.surface);
    wp_fractional_scale_v1_add_listener(app.frac_scale, &kFracScaleListener, &app);
  }
  app.xdg_surf = xdg_wm_base_get_xdg_surface(app.wm_base, app.surface);
  xdg_surface_add_listener(app.xdg_surf, &kXdgSurfListener, &app);
  app.toplevel = xdg_surface_get_toplevel(app.xdg_surf);
  xdg_toplevel_add_listener(app.toplevel, &kToplevelListener, &app);
  xdg_toplevel_set_app_id(app.toplevel, "quanta");
  xdg_toplevel_set_title(app.toplevel, "Quanta");
  if (app.deco_mgr) {
    app.decoration =
        zxdg_decoration_manager_v1_get_toplevel_decoration(app.deco_mgr, app.toplevel);
    zxdg_toplevel_decoration_v1_set_mode(app.decoration,
                                         ZXDG_TOPLEVEL_DECORATION_V1_MODE_SERVER_SIDE);
  }
  wl_surface_commit(app.surface);

  const ui::Theme& theme = ui::resolve_theme(cli.theme_name);
  app.svc.self_exe_path = current_executable_path(argc > 0 ? argv[0] : nullptr);
  if (::pipe(app.wake_pipe) == 0) {
    for (int fd : app.wake_pipe) {
      const int f = ::fcntl(fd, F_GETFL, 0);
      if (f >= 0) ::fcntl(fd, F_SETFL, f | O_NONBLOCK);
    }
    const int wfd = app.wake_pipe[1];
    app.svc.on_remote_wake = [wfd] {
      const char b = 1;
      const ssize_t r = ::write(wfd, &b, 1);
      (void)r;
    };
  }

  app.ws = std::make_unique<ui::Workspace>(theme);
  if (cli.theme_explicit) app.ws->set_theme_override(cli.theme_name);
  bind_workspace_host(*app.ws, app.svc, "Cairo 矢量绘制 + Wayland 原生窗口",
                      std::string(core::shell::kGdb) + " -q --interpreter=dap", true);
  app.ws->set_smooth_scroll_default(true);
  app.ws->on_zoom = [&app] { ensure_device(app); };
  app.ws->on_ui_scale = [&app] {
    ensure_device(app);
    update_ime_rect(app);
    app.dirty = true;
    app.interactive_dirty = true;
  };
  app.ws->on_fullscreen = [&app] {
    if (!app.toplevel) return;
    app.fullscreen = !app.fullscreen;
    if (app.fullscreen)
      xdg_toplevel_set_fullscreen(app.toplevel, nullptr);
    else
      xdg_toplevel_unset_fullscreen(app.toplevel);
  };
  app.ws->on_cursor = [&app](int kind) { apply_cursor(app, kind); };

  app.clipboard = std::make_unique<ClipboardWayland>(&app);
  app.ws->set_clipboard(app.clipboard.get());

  auto pump_modal = [&app]() -> bool {
    wl_display_dispatch_pending(app.display);
    wl_display_flush(app.display);
    if (app.modal_quit) return false;
    struct pollfd pfd{wl_display_get_fd(app.display), POLLIN, 0};
    if (::poll(&pfd, 1, 16) > 0 && (pfd.revents & POLLIN)) {
      wl_display_dispatch(app.display);
    }
    return !app.modal_quit;
  };
  if (linux_dialogs_available()) {
    struct ExportedParent {
      zxdg_exported_v2* obj = nullptr;
      std::string handle;
      bool done = false;
      ~ExportedParent() {
        if (obj) zxdg_exported_v2_destroy(obj);
      }
    };
    static const zxdg_exported_v2_listener kExportedListener = {
        [](void* data, zxdg_exported_v2*, const char* handle) {
          auto* ep = static_cast<ExportedParent*>(data);
          if (handle && *handle) ep->handle = std::string("wayland:") + handle;
          ep->done = true;
        },
    };
    // 导出 xdg-foreign-v2 句柄传给 Portal，使 Hyprland 等 Wayland 合成器把文件选择器作为模态悬浮窗弹出。
    const auto export_parent = [&app](ExportedParent& ep) {
      if (!app.exporter || !app.surface) return;
      ep.obj = zxdg_exporter_v2_export_toplevel(app.exporter, app.surface);
      if (!ep.obj) return;
      zxdg_exported_v2_add_listener(ep.obj, &kExportedListener, &ep);
      wl_display_roundtrip(app.display);
    };
    const auto prep = [&app] {
      app.modal_quit = false;
      app.ws->cancel_drags();
      render_now(app);
    };
    app.ws->pick_folder =
        [prep, export_parent, pump_modal](const std::string& start) -> std::string {
      prep();
      ExportedParent ep;
      export_parent(ep);
      std::string chosen;
      pick_folder_dialog(0, start, chosen, pump_modal, ep.handle);
      return chosen;
    };
    app.ws->pick_file = [prep, export_parent, pump_modal](const std::string& start) -> std::string {
      prep();
      ExportedParent ep;
      export_parent(ep);
      std::string chosen;
      pick_file_dialog(0, false, start, chosen, pump_modal, ep.handle);
      return chosen;
    };
    app.ws->pick_save_file =
        [prep, export_parent, pump_modal](const std::string& suggested) -> std::string {
      prep();
      ExportedParent ep;
      export_parent(ep);
      std::string chosen;
      pick_file_dialog(0, true, suggested, chosen, pump_modal, ep.handle);
      return chosen;
    };
  }

  open_initial_workspace(*app.ws, cli.files);

  auto backend = std::make_unique<WaylandShmBackend>(app.shm, app.surface, app.viewport);
  backend->on_before_commit = [&app] { request_frame_cb(app); };
  app.shm_backend = backend.get();
  app.host.set_backend(std::move(backend));

  const char* ime_env = std::getenv("QUANTA_IME");
  const char* ime_mode = ime_env && *ime_env ? ime_env : "auto";
  const bool force_dbus_ime = std::strcmp(ime_mode, "dbus") == 0;
  const bool force_wayland_ime = std::strcmp(ime_mode, "wayland") == 0;
  // 只有真能用的 compositor 输入法才走 text-input-v3；否则退回 fcitx5 DBus 前端
  // （和 X11 后端同一套通道，不依赖 KWin 输入法进程，天然不受其状态影响）。
  const bool ti_usable =
      force_wayland_ime || (!force_dbus_ime && !kwin_input_method_unavailable());
  if (app.ti_mgr && app.seat && ti_usable) {
    app.text_input = zwp_text_input_manager_v3_get_text_input(app.ti_mgr, app.seat);
    if (app.text_input) {
      zwp_text_input_v3_add_listener(app.text_input, &kTextInputListener, &app);
    }
  }
  if (!app.text_input) {
    app.fim = std::make_unique<Fcitx5IM>();
    if (app.fim->available()) {
      app.fim->on_commit = [&app](const std::string& text) {
        app.ws->set_ime_preedit({}, 0);
        app.ws->text(text);
        app.im_dirty = true;
      };
      app.fim->on_preedit = [&app](const std::string& text, int cursor) {
        app.ws->set_ime_preedit(text, cursor);
        app.im_dirty = true;
      };
      std::fprintf(stderr, "wayland: fcitx5 DBus 输入法已连接\n");
    }
  } else {
    std::fprintf(stderr, "wayland: 已启用原生 zwp_text_input_v3 输入法\n");
  }
  const char* ime_name = app.text_input
                             ? "text-input-v3"
                             : (app.fim && app.fim->available() ? "fcitx5-dbus" : "ascii");
  std::fprintf(stderr, "wayland: 原生客户端已启动（wl_shm 双缓冲 + %s + %s + %s）\n",
               app.frac_scale ? "fractional-scale" : "integer-scale",
               app.viewport ? "wp_viewport" : "buffer-scale", ime_name);

  // 等待首次 xdg_surface.configure 并完成首帧呈现。
  while (!app.configured_once && app.running) {
    if (wl_display_dispatch(app.display) < 0) break;
  }
  render_now(app);
  app.dirty = false;
  app.interactive_dirty = false;

  const int wl_fd = wl_display_get_fd(app.display);
  bool was_animating = false;
  while (app.running) {
    if (wl_display_dispatch_pending(app.display) < 0) break;
    if (app.ws->quit()) {
      if (app.ws->dirty()) std::fprintf(stderr, "有未保存的修改，已丢弃\n");
      break;
    }
    if (app.modal_quit) {
      app.modal_quit = false;
      app.ws->request_quit();
      app.dirty = true;
      app.interactive_dirty = true;
    }

    const auto now = std::chrono::steady_clock::now();
    if (app.repeat_active && app.repeat_rate > 0 && now >= app.repeat_next) {
      dispatch_key_code(app, app.repeat_keycode, true, 0);
      app.repeat_next = now + std::chrono::milliseconds(std::max(1, 1000 / app.repeat_rate));
    }

    if (app.wake_pipe[0] >= 0) {
      char buf[64];
      while (::read(app.wake_pipe[0], buf, sizeof(buf)) > 0) {}
    }
    if (pump_workspace_runtime(*app.ws, app.svc)) app.dirty = true;
    if (app.im_dirty) {
      app.dirty = true;
      app.interactive_dirty = true;
      app.im_dirty = false;
    }
    const bool now_animating = app.ws->animating();
    if (was_animating && !now_animating) {
      update_ime_rect(app);
      wl_display_flush(app.display);
    }
    was_animating = now_animating;
    if (now_animating && !app.frame_pending) app.dirty = true;

    // 原生 Wayland 下由 wl_surface.frame 驱动 VSync，不额外硬编码 160Hz/60Hz 定时器。
    bool anim_subpixel_wait = false;
    if ((app.dirty || app.interactive_dirty || app.motion_dirty) && !app.frame_pending) {
      const bool drew = render_now(app);
      app.dirty = false;
      app.interactive_dirty = false;
      app.motion_dirty = false;
      if (drew) {
        app.pacer.mark_presented(std::chrono::steady_clock::now());
      } else if (now_animating) {
        // 弹簧尾段亚像素位移不足 0.5px 时不空转 1000Hz，等下一显示周期再步进。
        anim_subpixel_wait = true;
      }
    }

    wl_display_flush(app.display);

    // 准备非阻塞读取 Wayland 事件并统一 ppoll 所有 fd + fcitx5 DBus。
    int wait_ms = now_animating && !app.frame_pending ? (anim_subpixel_wait ? 6 : 1) : 200;
    if (app.repeat_active && app.repeat_rate > 0) {
      const auto rem =
          std::chrono::duration_cast<std::chrono::milliseconds>(app.repeat_next - now).count();
      wait_ms = std::min(wait_ms, std::max(1, static_cast<int>(rem)));
    }
    if (app.frame_pending && (app.dirty || app.interactive_dirty || app.motion_dirty)) {
      wait_ms = 200;  // 静候 compositor 的 wl_surface.frame 唤醒。
    }

    while (wl_display_prepare_read(app.display) != 0) {
      if (wl_display_dispatch_pending(app.display) < 0) {
        app.running = false;
        break;
      }
    }
    if (!app.running) {
      wl_display_cancel_read(app.display);
      break;
    }
    wl_display_flush(app.display);

    struct pollfd fds[64];
    nfds_t nfds = 0;
    fds[nfds++] = {wl_fd, POLLIN, 0};
    if (const int pfd = app.ws->process_fd(); pfd >= 0) fds[nfds++] = {pfd, POLLIN, 0};
    if (const int rfd = app.ws->repl_fd(); rfd >= 0) fds[nfds++] = {rfd, POLLIN, 0};
    if (const int dfd = app.svc.dap.fd(); dfd >= 0) fds[nfds++] = {dfd, POLLIN, 0};
    for (const int lfd : {app.svc.lsp_cpp.fd(), app.svc.lsp_py.fd(), app.svc.py_complete.fd()})
      if (lfd >= 0) fds[nfds++] = {lfd, POLLIN, 0};
    for (const auto& kv : app.svc.shells)
      if (kv.second->fd() >= 0 && nfds < 64) fds[nfds++] = {kv.second->fd(), POLLIN, 0};
    if (const int rwfd = app.svc.remote_wake_fd(); rwfd >= 0 && nfds < 64)
      fds[nfds++] = {rwfd, POLLIN, 0};
    if (app.wake_pipe[0] >= 0 && nfds < 64) fds[nfds++] = {app.wake_pipe[0], POLLIN, 0};

    GPollFD gpfds[16]{};
    gint max_prio = 0;
    int g_added = 0;
    nfds_t g_base = nfds;
    bool g_acquired = false;
    GMainContext* gctx = app.fim && app.fim->available() ? g_main_context_default() : nullptr;
    if (gctx && g_main_context_acquire(gctx)) {
      g_acquired = true;
      const gboolean ready = g_main_context_prepare(gctx, &max_prio);
      gint gtimeout = 200;
      const gint gn = g_main_context_query(gctx, max_prio, &gtimeout, gpfds, 16);
      if (ready)
        wait_ms = 0;
      else if (gtimeout >= 0 && gtimeout < wait_ms)
        wait_ms = gtimeout;
      g_added = std::min(static_cast<int>(gn), 16);
      g_base = nfds;
      for (int i = 0; i < g_added && nfds < 64; ++i) {
        short ev = 0;
        if (gpfds[i].events & G_IO_IN) ev |= POLLIN;
        if (gpfds[i].events & G_IO_OUT) ev |= POLLOUT;
        gpfds[i].revents = 0;
        fds[nfds++] = {gpfds[i].fd, ev, 0};
      }
      g_added = static_cast<int>(nfds - g_base);
    } else if (gctx) {
      wait_ms = std::min(wait_ms, 50);
    }

    const int pr = ::poll(fds, nfds, wait_ms);
    if (pr > 0 && (fds[0].revents & POLLIN)) {
      wl_display_read_events(app.display);
    } else {
      wl_display_cancel_read(app.display);
    }
    if (g_acquired) {
      for (int i = 0; i < g_added; ++i) {
        gpfds[i].revents = 0;
        if (fds[g_base + i].revents & POLLIN) gpfds[i].revents |= G_IO_IN;
        if (fds[g_base + i].revents & POLLOUT) gpfds[i].revents |= G_IO_OUT;
      }
      g_main_context_check(gctx, max_prio, gpfds, g_added);
      g_main_context_dispatch(gctx);
      g_main_context_release(gctx);
    }
    if (app.fim && app.fim->available()) app.fim->pump();
  }

  cleanup(app);
  return 0;
}

}  // namespace platform
