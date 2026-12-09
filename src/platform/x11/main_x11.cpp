#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/cursorfont.h>
#include <X11/extensions/sync.h>
#include <X11/keysym.h>
#include <cairo-xlib.h>
#include <glib.h>

#include <poll.h>

#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <unistd.h>
#include <iterator>
#include <memory>
#include <map>
#include <vector>
#include <string>
#include <utility>

#include "core/document.h"
#include "core/lsp_client.h"
#include "platform/file_ops.h"
#include "platform/linux/dialogs.h"
#include "platform/linux/fcitx5_im.h"
#include "platform/ports.h"
#include "platform/process.h"
#include "platform/exec.h"
#include "platform/shell.h"
#include "platform/encoding.h"
#include "platform/subprocess.h"
#include "platform/x11/clipboard_x11.h"
#include "ui/cairo_painter.h"
#include "ui/embedded_assets.h"
#include "ui/keys.h"
#include "ui/theme.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"

namespace {

constexpr int kFontPx = 15;
constexpr int kDefaultW = 1280;
constexpr int kDefaultH = 860;

struct App {
  Display* dpy = nullptr;
  Window win = 0;
  Atom wm_delete = 0;
  // KWin 改窗口大小后要等客户端把这几帧画完才继续转发输入，不回它就等于一直等
  Atom wm_protocols = 0;
  Atom wm_sync_request = 0;
  Atom wm_sync_counter = 0;
  XSyncCounter sync_counter = 0;
  XSyncValue sync_value = {};
  bool sync_pending = false;
  Pixmap back_pix = 0;
  GC blit_gc = nullptr;
  cairo_surface_t* surface = nullptr;
  cairo_t* cr = nullptr;
  int last_cursor = -1;
  std::unique_ptr<ui::CairoPainter> painter;
  std::unique_ptr<ui::Workspace> ws;
  platform::ClipboardX11 clipboard;
  platform::ProcessHost proc;
  platform::ProcessHost repl;
  std::map<int, std::unique_ptr<platform::Shell>> shells;  // 终端标签 id → shell
  platform::Subprocess lsp_cpp_transport;
  platform::Subprocess lsp_py_transport;
  core::DapClient dap;
  core::LspClient lsp_cpp;
  core::LspClient lsp_py;
  // 文件拖放（XDND）：源窗口把 URI 列表塞进来，我们转成 open_path
  Atom xdnd_aware = 0;
  Atom xdnd_enter = 0;
  Atom xdnd_position = 0;
  Atom xdnd_status = 0;
  Atom xdnd_drop = 0;
  Atom xdnd_finished = 0;
  Atom xdnd_leave = 0;
  Atom xdnd_selection = 0;
  Atom uri_list = 0;
  Atom xdnd_action_copy = 0;
  Atom drop_prop = 0;
  Window drop_src = 0;
  XIM im = nullptr;
  std::unique_ptr<platform::Fcitx5IM> fim;
  XIC ic = nullptr;
  // XOpenIM 找不到 XIM 服务器会阻塞到超时，只允许在焦点变化时重试一次。
  bool xim_retried = false;
  int width = 0;
  int height = 0;
  int win_root_x = 0;
  int win_root_y = 0;
  bool win_root_valid = false;
  bool focused = false;
  bool fullscreen = false;
  bool modal_quit = false;
  bool im_dirty = false;
  Atom utf8_string = 0;
  Atom net_wm_name = 0;
  std::string last_title;
};

/// 把 file:// URI 还原成本地路径（%XX 反转义）。
std::string uri_to_path(const std::string& uri) {
  std::string p = uri;
  if (p.rfind("file://", 0) == 0) {
    p = p.substr(7);
    if (!p.empty() && p[0] != '/') {  // file://host/path 里去掉主机名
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
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
        continue;
      }
    }
    out.push_back(p[i]);
  }
  return out;
}

/// XDND 的 text/uri-list：一行一个 URI，file:// 开头的才处理。
std::vector<std::string> drop_uri_paths(const std::string& text) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos < text.size()) {
    size_t nl = text.find_first_of("\r\n", pos);
    const std::string line =
        text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
    pos = nl == std::string::npos ? text.size() : nl + 1;
    if (line.rfind("file://", 0) != 0) continue;
    std::string p = uri_to_path(line);
    if (!p.empty()) out.push_back(std::move(p));
  }
  return out;
}

void teardown_device(App& app) {
  if (app.cr) {
    cairo_destroy(app.cr);
    app.cr = nullptr;
  }
  if (app.surface) {
    cairo_surface_destroy(app.surface);
    app.surface = nullptr;
  }
  if (app.back_pix && app.dpy) {
    XFreePixmap(app.dpy, app.back_pix);
    app.back_pix = 0;
  }
  app.painter.reset();
}

void set_title(App& app, const std::string& text) {
  if (text == app.last_title) return;
  app.last_title = text;
  if (!app.utf8_string) app.utf8_string = XInternAtom(app.dpy, "UTF8_STRING", False);
  if (!app.net_wm_name) app.net_wm_name = XInternAtom(app.dpy, "_NET_WM_NAME", False);
  XChangeProperty(app.dpy, app.win, app.net_wm_name, app.utf8_string, 8, PropModeReplace,
                  reinterpret_cast<const unsigned char*>(text.data()), static_cast<int>(text.size()));
  XStoreName(app.dpy, app.win, text.c_str());
}

void set_window_icon(Display* dpy, Window win) {
  std::vector<unsigned long> net_icon;
  auto append_png = [&](ui::assets::Blob blob) {
    if (!blob.data || blob.size == 0) return;
    struct Cursor {
      const unsigned char* data;
      size_t size;
      size_t pos;
    } cur{blob.data, blob.size, 0};
    auto reader = [](void* closure, unsigned char* out, unsigned int length) -> cairo_status_t {
      auto* c = static_cast<Cursor*>(closure);
      if (c->pos + length > c->size) return CAIRO_STATUS_READ_ERROR;
      std::memcpy(out, c->data + c->pos, length);
      c->pos += length;
      return CAIRO_STATUS_SUCCESS;
    };
    cairo_surface_t* surf = cairo_image_surface_create_from_png_stream(reader, &cur);
    if (cairo_surface_status(surf) == CAIRO_STATUS_SUCCESS &&
        cairo_image_surface_get_format(surf) == CAIRO_FORMAT_ARGB32) {
      cairo_surface_flush(surf);
      const int w = cairo_image_surface_get_width(surf);
      const int h = cairo_image_surface_get_height(surf);
      const int stride = cairo_image_surface_get_stride(surf);
      const unsigned char* px = cairo_image_surface_get_data(surf);
      net_icon.push_back(static_cast<unsigned long>(w));
      net_icon.push_back(static_cast<unsigned long>(h));
      for (int y = 0; y < h; ++y) {
        const uint32_t* row = reinterpret_cast<const uint32_t*>(px + y * stride);
        for (int x = 0; x < w; ++x) {
          const uint32_t p = row[x];
          const uint32_t a = (p >> 24) & 0xFFu;
          uint32_t argb = p;
          if (a > 0 && a < 255) {
            const uint32_t r = std::min(255u, (((p >> 16) & 0xFFu) * 255u) / a);
            const uint32_t g = std::min(255u, (((p >> 8) & 0xFFu) * 255u) / a);
            const uint32_t b = std::min(255u, ((p & 0xFFu) * 255u) / a);
            argb = (a << 24) | (r << 16) | (g << 8) | b;
          }
          net_icon.push_back(static_cast<unsigned long>(argb));
        }
      }
    }
    cairo_surface_destroy(surf);
  };
  append_png(ui::assets::icon_logo_32());
  append_png(ui::assets::icon_logo_64());
  if (!net_icon.empty()) {
    Atom prop = XInternAtom(dpy, "_NET_WM_ICON", False);
    XChangeProperty(dpy, win, prop, XA_CARDINAL, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(net_icon.data()),
                    static_cast<int>(net_icon.size()));
  }
}

void make_device(App& app, int width, int height) {
  width = std::max(1, width);
  height = std::max(1, height);
  teardown_device(app);
  const int screen = DefaultScreen(app.dpy);
  // 离屏 Pixmap 双缓冲：整帧画完后再用 XCopyArea 一次拷贝到窗口，避免鼠标移动/重绘时清背景导致的闪烁
  app.back_pix = XCreatePixmap(app.dpy, app.win, static_cast<unsigned>(width),
                               static_cast<unsigned>(height),
                               static_cast<unsigned>(DefaultDepth(app.dpy, screen)));
  if (!app.blit_gc) app.blit_gc = XCreateGC(app.dpy, app.win, 0, nullptr);
  app.surface =
      cairo_xlib_surface_create(app.dpy, app.back_pix, DefaultVisual(app.dpy, screen), width, height);
  app.cr = cairo_create(app.surface);
  app.width = width;
  app.height = height;
  app.painter = std::make_unique<ui::CairoPainter>(app.cr, width, height, app.ws->font_px());
  app.ws->set_metrics(app.painter->advance(), app.painter->advance_wide(), app.painter->line_height(),
                      app.painter->ascent());
  app.ws->resize(width, height);
}

void blit_backbuffer(App& app) {
  if (!app.dpy || !app.win || !app.back_pix || !app.blit_gc) return;
  XCopyArea(app.dpy, app.back_pix, app.win, app.blit_gc, 0, 0, static_cast<unsigned>(app.width),
            static_cast<unsigned>(app.height), 0, 0);
  XFlush(app.dpy);
}

void update_ime_rect(App& app) {
  if (!app.fim || !app.fim->available() || !app.dpy || !app.win || !app.ws) return;
  int x = 0, y = 0, h = 0;
  if (!app.ws->ime_caret_rect(x, y, h)) return;
  if (!app.win_root_valid) {
    Window child = 0;
    XTranslateCoordinates(app.dpy, app.win, DefaultRootWindow(app.dpy), 0, 0,
                          &app.win_root_x, &app.win_root_y, &child);
    app.win_root_valid = true;
  }
  const int rx = app.win_root_x + x;
  const int ry = app.win_root_y + std::max(0, y - h);
  app.fim->set_cursor_rect(rx, ry, 1, std::max(1, h));
}

void render(App& app) {
  if (!app.painter || !app.back_pix || !app.blit_gc) return;
  app.ws->draw(*app.painter);
  cairo_surface_flush(app.surface);
  blit_backbuffer(app);
  update_ime_rect(app);
}

/// 用同一套绘制代码离屏渲一张 PNG，用于在没有窗口的场合验证外观。
int render_png(const ui::Theme& theme, const std::vector<std::string>& files,
               const std::string& out, int width, int height) {
  cairo_surface_t* img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  cairo_t* cr = cairo_create(img);
  {
    ui::CairoPainter painter(cr, width, height, kFontPx);
    ui::Workspace ws(theme);
    ws.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(), painter.ascent());
    ws.resize(width, height);
    if (files.empty())
      ws.new_blank();
    else
      ws.open_arguments(files);
    ws.draw(painter);
  }
  const cairo_status_t st = cairo_surface_write_to_png(img, out.c_str());
  cairo_destroy(cr);
  cairo_surface_destroy(img);
  if (st != CAIRO_STATUS_SUCCESS) {
    std::fprintf(stderr, "写 PNG 失败: %s\n", cairo_status_to_string(st));
    return 1;
  }
  std::printf("已写出 %s\n", out.c_str());
  return 0;
}

char code_from_keysym(KeySym sym) {
  if (sym >= XK_a && sym <= XK_z) return static_cast<char>(sym);
  if (sym >= XK_A && sym <= XK_Z) return static_cast<char>(sym - XK_A + 'a');
  if (sym >= XK_0 && sym <= XK_9) return static_cast<char>(sym);
  if (sym == XK_grave) return '`';
  if (sym == XK_asciitilde) return '`';  // Ctrl+Shift+`
  if (sym == XK_space) return ' ';
  if (sym == XK_slash) return '/';
  if (sym == XK_question) return '/';  // Ctrl+Shift+/
  if (sym == XK_minus) return '-';
  if (sym == XK_underscore) return '-';  // Ctrl+Shift+-
  if (sym == XK_equal) return '=';
  if (sym == XK_bracketleft) return '[';
  if (sym == XK_bracketright) return ']';
  if (sym == XK_braceleft) return '[';   // Ctrl+Shift+[
  if (sym == XK_braceright) return ']';  // Ctrl+Shift+]
  if (sym == XK_backslash) return '\\';
  if (sym == XK_bar) return '\\';   // Ctrl+Shift+backslash
  if (sym == XK_plus) return '=';    // Ctrl+Shift+=
  if (sym == XK_percent) return '5';  // Ctrl+Shift+5
  if (sym == XK_semicolon) return ';';
  if (sym == XK_apostrophe) return '\'';
  if (sym == XK_comma) return ',';
  if (sym == XK_period) return '.';
  return 0;
}

ui::Key key_from_keysym(KeySym sym) {
  switch (sym) {
    case XK_Left: return ui::Key::Left;
    case XK_Right: return ui::Key::Right;
    case XK_Up: return ui::Key::Up;
    case XK_Down: return ui::Key::Down;
    case XK_Home: return ui::Key::Home;
    case XK_End: return ui::Key::End;
    case XK_Page_Up: return ui::Key::PageUp;
    case XK_Page_Down: return ui::Key::PageDown;
    case XK_BackSpace: return ui::Key::Backspace;
    case XK_Delete: return ui::Key::Delete;
    case XK_Return:
    case XK_KP_Enter: return ui::Key::Enter;
    case XK_Tab:
    case XK_ISO_Left_Tab: return ui::Key::Tab;  // Shift+Tab
    case XK_Escape: return ui::Key::Escape;
    case XK_F1: return ui::Key::F1;
    case XK_F2: return ui::Key::F2;
    case XK_F3: return ui::Key::F3;
    case XK_F5: return ui::Key::F5;
    case XK_F6: return ui::Key::F6;
    case XK_F8: return ui::Key::F8;
    case XK_F9: return ui::Key::F9;
    case XK_F10: return ui::Key::F10;
    case XK_F11: return ui::Key::F11;
    case XK_F12: return ui::Key::F12;
    default: return ui::Key::Unknown;
  }
}

/// 纯修饰键：Shift/Ctrl/Alt/Super/CapsLock 自己按下时不要当成编辑器按键。
bool is_modifier_keysym(KeySym sym) {
  switch (sym) {
    case XK_Shift_L: case XK_Shift_R: case XK_Control_L: case XK_Control_R:
    case XK_Alt_L: case XK_Alt_R: case XK_Super_L: case XK_Super_R:
    case XK_Meta_L: case XK_Meta_R: case XK_Hyper_L: case XK_Hyper_R:
    case XK_Caps_Lock: case XK_Num_Lock: case XK_Scroll_Lock:
      return true;
    default:
      return false;
  }
}

void handle_key(App& app, XKeyEvent& ev) {
  char buf[128] = {0};
  KeySym sym = 0;
  int n = 0;
  if (app.ic) {
    // XIM：中文/日文提交的整串 UTF-8 也走这里拿（status == XLookupChars）
    Status status = 0;
    n = Xutf8LookupString(app.ic, &ev, buf, sizeof(buf) - 1, &sym, &status);
    if (status == XBufferOverflow) {
      Xutf8ResetIC(app.ic);
      n = 0;
      sym = 0;
    }
  } else {
    n = XLookupString(&ev, buf, sizeof(buf) - 1, &sym, nullptr);
  }

  // 修饰键自己按下的那次（以及 XIM 的空事件）既没有键值也没有字符，
  // 传下去会把「Ctrl+K 等第二个键」这类组合键状态冲掉。
  if (sym == 0 && n <= 0) return;
  if (is_modifier_keysym(sym)) return;

  ui::KeyEvent out;
  out.key = key_from_keysym(sym);
  out.code = code_from_keysym(sym);
  out.ctrl = (ev.state & ControlMask) != 0;
  out.shift = (ev.state & ShiftMask) != 0;
  out.alt = (ev.state & Mod1Mask) != 0;
  if (out.code == 0 && out.ctrl && n == 1 && static_cast<unsigned char>(buf[0]) >= 1 &&
      static_cast<unsigned char>(buf[0]) <= 26) {
    out.code = static_cast<char>('a' + static_cast<unsigned char>(buf[0]) - 1);
  }

  app.ws->key(out);
  if (!out.ctrl && !out.alt && !app.ws->take_key_eaten()) {
    std::string text;
    for (int i = 0; i < n; ++i) {
      const unsigned char c = static_cast<unsigned char>(buf[i]);
      // 只滤掉控制字符；>= 0x80 的字节是 UTF-8 多字节序列，必须原样交给上层
      if (c >= 0x20 && c != 0x7F) text.push_back(static_cast<char>(c));
    }
    if (!text.empty()) app.ws->text(text);
  }
}

/// 发布包里 assets 与可执行文件同级；源码树里没有就沿用编译期路径。
/// fontconfig 只吃绝对路径（相对路径会静默失败），所以这里先算成绝对目录再交给上层。
void locate_assets() {
  if (const char* env = std::getenv("QUANTA_ASSET_DIR"); env && *env) return;
  char buf[4096];
  const ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n <= 0) return;
  buf[n] = '\0';
  const std::string exe = buf;
  const std::string dir = exe.substr(0, exe.rfind('/'));
  for (const std::string& cand : {dir + "/assets", dir + "/../assets"}) {
    if (access((cand + "/fonts/QuantaIcons.ttf").c_str(), R_OK) == 0) {
      setenv("QUANTA_ASSET_DIR", cand.c_str(), 1);
      return;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  locate_assets();
  std::vector<std::string> files;
  std::string png;
  std::string theme_name;  // --theme/--light/--dark 指定的初始主题
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    if (a == "--png" && i + 1 < argc) {
      png = argv[++i];
    } else if (a == "--theme" && i + 1 < argc) {
      theme_name = argv[++i];
    } else if (a == "--light") {
      theme_name = "Quanta Light";
    } else if (a == "--dark") {
      theme_name = "Quanta Dark";
    } else if (a.rfind("--", 0) == 0) {
      std::fprintf(stderr, "未知参数: %s\n用法: quanta [--theme 主题名] [--png 输出.png] [文件…]\n", a.c_str());
      return 2;
    } else {
      files.push_back(a);
    }
  }

  // 首帧按 --theme（缺省亮色）画；打开工作区后 apply_settings 会切到配置文件里的主题
  const ui::Theme& theme = ui::resolve_theme(theme_name);

  if (!png.empty()) return render_png(theme, files, png, kDefaultW, kDefaultH);

  std::setvbuf(stderr, nullptr, _IONBF, 0);
  std::setlocale(LC_ALL, "");  // XIM 要求进程 locale 生效，否则打不开输入法

  App app;
  // 编码转换交给 platform（iconv）；core 只认「编码名 + 字节 + 方向」这套接口
  core::Document::set_codec([](const std::string& enc, const std::string& data, bool to_utf8) {
    return to_utf8 ? platform::iconv_to_utf8(enc, data) : platform::iconv_from_utf8(enc, data);
  });
  core::Document::set_replacer(platform::replace_file);
  app.ws = std::make_unique<ui::Workspace>(theme);
  app.ws->on_zoom = [&app] { make_device(app, app.width, app.height); };
  app.ws->on_fullscreen = [&app] {
    if (!app.dpy || !app.win) return;
    const bool on = !app.fullscreen;
    XEvent ev = {};
    ev.xclient.type = ClientMessage;
    ev.xclient.window = app.win;
    ev.xclient.message_type = XInternAtom(app.dpy, "_NET_WM_STATE", False);
    ev.xclient.format = 32;
    ev.xclient.data.l[0] = on ? 1 : 0;  // _NET_WM_STATE_ADD / _NET_WM_STATE_REMOVE
    ev.xclient.data.l[1] = XInternAtom(app.dpy, "_NET_WM_STATE_FULLSCREEN", False);
    ev.xclient.data.l[2] = 0;
    XSendEvent(app.dpy, DefaultRootWindow(app.dpy), False,
               SubstructureNotifyMask | SubstructureRedirectMask, &ev);
    XFlush(app.dpy);
    app.fullscreen = on;
  };
  app.ws->open_externally = [](const std::string& dir) {
    std::string quoted = "'";
    for (char c : dir) {
      if (c == '\'') quoted += "'\\''";
      else quoted += c;
    }
    quoted += "'";
    // 独立进程 + 不阻塞编辑器；没有文件管理器时 xdg-open 自己会退
    std::string cmd = "cd " + quoted + " && (xdg-open . || nautilus . || thunar .) >/dev/null 2>&1 &";
    if (std::system(cmd.c_str()) == -1) std::fprintf(stderr, "OPENFAIL %s\n", dir.c_str());
  };
  app.ws->set_port_lister([] { return platform::list_listen_ports(); });
  app.ws->set_git_runner([](const std::string& cmd) { return platform::exec(cmd).out; });
  // Linux 优先走 xdg-desktop-portal（带当前窗口 XID，在 Hyprland 等平铺 WM 下自动作为模态浮窗）；
  // 不可用时退回非阻塞 zenity / kdialog；两者都没有时不注入，工作区自动退回自绘 FileDialog。
  const auto pump_modal = [&app]() -> bool {
    if (!app.dpy || !app.win) return true;
    bool modal_dirty = false;
    while (XPending(app.dpy) > 0) {
      XEvent ev;
      XNextEvent(app.dpy, &ev);
      switch (ev.type) {
        case Expose:
          if (ev.xexpose.count == 0) {
            if (app.back_pix && !modal_dirty)
              blit_backbuffer(app);
            else {
              if (!app.back_pix) make_device(app, app.width, app.height);
              modal_dirty = true;
            }
          }
          break;
        case ConfigureNotify:
          if (ev.xconfigure.width != app.width || ev.xconfigure.height != app.height) {
            make_device(app, ev.xconfigure.width, ev.xconfigure.height);
            modal_dirty = true;
          }
          break;
        case SelectionRequest:
          app.clipboard.serve_request(ev);
          break;
        case FocusIn:
          if (app.fim && app.fim->available()) app.fim->focus_in();
          if (app.ic) XSetICFocus(app.ic);
          break;
        case FocusOut:
          if (app.fim && app.fim->available()) app.fim->focus_out();
          if (app.ic) XUnsetICFocus(app.ic);
          break;
        case ClientMessage: {
          const Atom mt = ev.xclient.message_type;
          if (mt == app.wm_protocols &&
              static_cast<Atom>(ev.xclient.data.l[0]) == app.wm_delete) {
            app.modal_quit = true;
            return false;
          }
          if (mt == app.wm_protocols &&
              static_cast<Atom>(ev.xclient.data.l[0]) == app.wm_sync_request) {
            XSyncIntsToValue(&app.sync_value, static_cast<unsigned>(ev.xclient.data.l[2]),
                             static_cast<int>(ev.xclient.data.l[3]));
            app.sync_pending = true;
            modal_dirty = true;
          }
          break;
        }
        default:
          break;
      }
    }
    if (modal_dirty) {
      render(app);
    }
    if (app.sync_pending) {
      XSyncSetCounter(app.dpy, app.sync_counter, app.sync_value);
      XSync(app.dpy, False);
      app.sync_pending = false;
    }
    if (XPending(app.dpy) == 0) {
      struct pollfd pfd{ConnectionNumber(app.dpy), POLLIN, 0};
      ::poll(&pfd, 1, 16);
    }
    return true;
  };
  if (platform::linux_dialogs_available()) {
    const auto prepare_modal = [&app] {
      app.modal_quit = false;
      app.ws->cancel_drags();
      render(app);
    };
    app.ws->pick_folder = [&app, prepare_modal, pump_modal](const std::string& start) -> std::string {
      prepare_modal();
      std::string chosen;
      platform::pick_folder_dialog(static_cast<unsigned long>(app.win), start, chosen, pump_modal);
      return chosen;
    };
    app.ws->pick_file = [&app, prepare_modal, pump_modal](const std::string& start) -> std::string {
      prepare_modal();
      std::string chosen;
      platform::pick_file_dialog(static_cast<unsigned long>(app.win), false, start, chosen,
                                 pump_modal);
      return chosen;
    };
    app.ws->pick_save_file =
        [&app, prepare_modal, pump_modal](const std::string& suggested) -> std::string {
      prepare_modal();
      std::string chosen;
      platform::pick_file_dialog(static_cast<unsigned long>(app.win), true, suggested, chosen,
                                 pump_modal);
      return chosen;
    };
  }
  app.ws->set_formatter([](const std::string& path, const std::string& text, int first, int last) -> std::string {
    const std::string ext = std::filesystem::path(path).extension().string();
    std::string tool;
    if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".h" ||
        ext == ".hh" || ext == ".hpp" || ext == ".hxx") {
      tool = "clang-format -i ";
      // 只格式化选区所在的行，其余原样保留
      if (first > 0 && last >= first) {
        tool = "clang-format -i --lines=" + std::to_string(first) + ":" +
               std::to_string(last) + " ";
      }
    } else if (ext == ".py") {
      tool = "black -q ";
    } else {
      return {};
    }
    const std::string tmp =
        "/tmp/quanta-fmt-" + std::to_string(::getpid()) + ext;
    {
      std::ofstream out(tmp, std::ios::binary);
      if (!out) return {};
      out.write(text.data(), static_cast<std::streamsize>(text.size()));
    }
    const std::string quoted = "'" + tmp + "'";
    const platform::ExecResult r = platform::exec(tool + quoted);
    std::string result;
    if (r.code == 0) {
      std::ifstream in(tmp, std::ios::binary);
      result.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    std::filesystem::remove(tmp);
    return result;
  });
  if (files.empty()) {
    // 不带参数启动：先回到上次的工作区（全局记在 ~/.config/quanta/state.json），
    // 没有记录或目录已不在就用当前目录；然后恢复该目录上次留下的标签，都没了就停在欢迎屏
    std::error_code ec;
    const std::string last = app.ws->last_workspace();
    if (!last.empty() && std::filesystem::is_directory(last, ec)) {
      app.ws->open_folder(last);
    } else {
      const std::string cwd = std::filesystem::current_path(ec).string();
      if (!ec) app.ws->open_folder(cwd);
    }
    app.ws->restore_session();
  } else {
    app.ws->open_arguments(files);
  }

  app.dpy = XOpenDisplay(nullptr);
  if (!app.dpy) {
    std::fprintf(stderr, "打不开 X display（DISPLAY 未设置？）\n");
    return 1;
  }
  const int screen = DefaultScreen(app.dpy);
  unsigned long bg_pixel = WhitePixel(app.dpy, screen);
  {
    XColor xc{};
    xc.red = static_cast<unsigned short>(theme.window.r * 257);
    xc.green = static_cast<unsigned short>(theme.window.g * 257);
    xc.blue = static_cast<unsigned short>(theme.window.b * 257);
    xc.flags = DoRed | DoGreen | DoBlue;
    if (XAllocColor(app.dpy, DefaultColormap(app.dpy, screen), &xc)) bg_pixel = xc.pixel;
  }
  XSetWindowAttributes swa{};
  swa.background_pixel = bg_pixel;
  swa.bit_gravity = NorthWestGravity;
  app.win = XCreateWindow(app.dpy, RootWindow(app.dpy, screen), 0, 0, kDefaultW, kDefaultH, 0,
                          CopyFromParent, InputOutput, CopyFromParent,
                          CWBackPixel | CWBitGravity, &swa);
  {
    XClassHint ch{};
    char name[] = "quanta";
    char cls[] = "Quanta";
    ch.res_name = name;
    ch.res_class = cls;
    XSetClassHint(app.dpy, app.win, &ch);
    set_window_icon(app.dpy, app.win);
  }
  XSelectInput(app.dpy, app.win, ExposureMask | KeyPressMask | KeyReleaseMask |
                                    ButtonPressMask | ButtonReleaseMask | PointerMotionMask |
                                    StructureNotifyMask | FocusChangeMask);
  // 悬停在可拖动分界线上时换指针形状；ui 层只回报形状编号，具体光标由平台层建
  {
    const Cursor arrow = XCreateFontCursor(app.dpy, XC_left_ptr);
    const Cursor horiz = XCreateFontCursor(app.dpy, XC_sb_h_double_arrow);
    const Cursor vert = XCreateFontCursor(app.dpy, XC_sb_v_double_arrow);
    const Cursor text = XCreateFontCursor(app.dpy, XC_xterm);
    app.ws->on_cursor = [&app, arrow, horiz, vert, text](int kind) {
      if (kind == app.last_cursor) return;
      app.last_cursor = kind;
      XDefineCursor(app.dpy, app.win,
                    kind == 1 ? horiz : kind == 2 ? vert : kind == 3 ? text : arrow);
      XFlush(app.dpy);
    };
  }
  app.wm_protocols = XInternAtom(app.dpy, "WM_PROTOCOLS", False);
  app.wm_delete = XInternAtom(app.dpy, "WM_DELETE_WINDOW", False);
  // 声明 _NET_WM_SYNC_REQUEST：KWin 缩放/最大化窗口时会发这个消息并等计数器递增，
  // 不回它就认为这一帧还没画完，把输入全扣住 —— 界面完整却点哪都没反应。
  // 不认这个属性的窗口管理器不会有任何影响。
  app.wm_sync_request = XInternAtom(app.dpy, "_NET_WM_SYNC_REQUEST", False);
  app.wm_sync_counter = XInternAtom(app.dpy, "_NET_WM_SYNC_REQUEST_COUNTER", False);
  XSyncValue zero{};  // 高位/低位都是 0，就是计数器初始值
  app.sync_counter = XSyncCreateCounter(app.dpy, zero);
  XChangeProperty(app.dpy, app.win, app.wm_sync_counter, XA_CARDINAL, 32, PropModeReplace,
                  reinterpret_cast<const unsigned char*>(&app.sync_counter), 1);
  {
    Atom protocols[2] = {app.wm_delete, app.wm_sync_request};
    XSetWMProtocols(app.dpy, app.win, protocols, 2);
  }
  // 声明支持 XDND 第 5 版，文件管理器才肯把拖过来的文件交给我们
  app.xdnd_aware = XInternAtom(app.dpy, "XdndAware", False);
  {
    const Atom version = 5;
    XChangeProperty(app.dpy, app.win, app.xdnd_aware, XA_ATOM, 32, PropModeReplace,
                    reinterpret_cast<const unsigned char*>(&version), 1);
  }
  app.xdnd_enter = XInternAtom(app.dpy, "XdndEnter", False);
  app.xdnd_position = XInternAtom(app.dpy, "XdndPosition", False);
  app.xdnd_status = XInternAtom(app.dpy, "XdndStatus", False);
  app.xdnd_drop = XInternAtom(app.dpy, "XdndDrop", False);
  app.xdnd_finished = XInternAtom(app.dpy, "XdndFinished", False);
  app.xdnd_leave = XInternAtom(app.dpy, "XdndLeave", False);
  app.xdnd_selection = XInternAtom(app.dpy, "XdndSelection", False);
  app.uri_list = XInternAtom(app.dpy, "text/uri-list", False);
  app.xdnd_action_copy = XInternAtom(app.dpy, "XdndActionCopy", False);
  app.drop_prop = XInternAtom(app.dpy, "QUANTA_DROP", False);

  XClassHint hint{};
  hint.res_name = const_cast<char*>("quanta");
  hint.res_class = const_cast<char*>("Quanta");
  XSetClassHint(app.dpy, app.win, &hint);

  app.clipboard.bind(app.dpy, app.win);
  app.ws->set_clipboard(&app.clipboard);
  app.ws->set_process_host(&app.proc);
  app.ws->set_repl_host(&app.repl);
  app.lsp_cpp.attach(&app.lsp_cpp_transport);
  app.lsp_py.attach(&app.lsp_py_transport);
  app.dap.attach(std::make_unique<platform::Subprocess>());
  app.dap.on_log = [&](const std::string& text) { app.ws->debug_log(text); };
  app.dap.on_ready = [&] { app.ws->debug_on_ready(); };
  app.dap.on_stopped = [&](const std::string&, int, const std::string& reason) {
    app.ws->debug_on_stopped(reason);
  };
  app.dap.on_stack = [&](const std::vector<core::DapFrame>& frames) { app.ws->debug_on_stack(frames); };
  app.dap.on_variables = [&](const std::vector<core::DapVar>& vars) { app.ws->debug_on_variables(vars); };
  app.dap.on_evaluate = [&](const std::string& value) { app.ws->debug_show_value(value); };
  app.dap.on_continued = [&] { app.ws->debug_on_continued(); };
  app.dap.on_terminated = [&] { app.ws->debug_on_terminated(); };
  app.dap.on_disconnect = [&] { app.ws->debug_on_adapter_exit(); };
  app.dap.on_output = [&](const std::string& text) { app.ws->debug_output(text); };
  app.fim = std::make_unique<platform::Fcitx5IM>();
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
    std::fprintf(stderr, "fcitx5: 已连接（DBus 输入法）\n");
  } else {
    std::fprintf(stderr, "fcitx5: 未运行，退回 XIM\n");
  }
  app.ws->set_dap_client(&app.dap);
  app.ws->set_lsp_servers(&app.lsp_cpp, &app.lsp_py);

  set_title(app, app.ws->title());
  XMapWindow(app.dpy, app.win);
  make_device(app, kDefaultW, kDefaultH);

  // 输入法：XIM 失败就退回 XLookupString（只能是 ASCII），不影响启动。
  // IC 必须在窗口映射之后创建：映射前建的 IC 拿不到焦点，fcitx5 会把键全吃掉又不转发。
  XSetLocaleModifiers("");
  if (std::getenv("WAYLAND_DISPLAY")) {
    // Wayland 会话里 fcitx5 没有 XIM 前端，XOpenIM 只会阻塞到超时再失败；
    // 输入走下面的 fcitx5 DBus 客户端协议即可。
    app.xim_retried = true;
  } else {
    app.im = XOpenIM(app.dpy, nullptr, nullptr, nullptr);
    if (app.im) {
      app.ic = XCreateIC(app.im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing, XNClientWindow, app.win,
                         XNFocusWindow, app.win, nullptr);
    }
  }
  std::fprintf(stderr, "XIM: %s\n", app.ic ? "已启用（支持中文输入）" : "不可用，仅 ASCII 输入");
  render(app);

  bool running = true;
  bool dirty = true;
  while (running) {
    // 把队列里的 X 事件一次处理完，再轮询子进程，最后统一重绘一次
    if (app.fim) app.fim->pump();
    if (app.im_dirty) {
      dirty = true;
      app.im_dirty = false;
    }
    while (running && XPending(app.dpy) > 0) {
      XEvent ev;
      XNextEvent(app.dpy, &ev);
      // 事件先过 XIM：组字键和上屏键被 fcitx5 接走，返回 true 就跳过本次分发。
      // 第二参数必须传 None（xterm 同款），传具体窗口 fcitx5 会认为事件不属于它的上下文。
      try {
        switch (ev.type) {
          case Expose:
            if (ev.xexpose.count == 0) {
              if (app.back_pix && !dirty)
                blit_backbuffer(app);
              else {
                if (!app.back_pix) make_device(app, app.width, app.height);
                dirty = true;
              }
            }
            break;
          case ConfigureNotify:
            if (ev.xconfigure.width != app.width || ev.xconfigure.height != app.height) {
              make_device(app, ev.xconfigure.width, ev.xconfigure.height);
              // 窗口放大后只重建 surface 不重画，屏幕上就是「左上角一块界面 + 其余全白」，
              // 点哪里都不变，看起来就是卡死。
              dirty = true;
            }
            app.win_root_valid = false;
            update_ime_rect(app);
            break;
          case KeyPress: {
            // 把按键（含 Alt+M / Ctrl+Space / Super+Space / 独立 Shift 等输入法热键）交给 fcitx5；
            // 仅保留 Ctrl+` 给编辑器开关终端，避免被 Rime 方案选单劫持。
            const unsigned keysym = XLookupKeysym(&ev.xkey, 0);
            const bool ctrl_grave = keysym == XK_grave && (ev.xkey.state & ControlMask) != 0;
            if (app.fim && app.fim->available() && !ctrl_grave) {
              if (app.fim->process_key(keysym, ev.xkey.keycode, ev.xkey.state, false, ev.xkey.time))
                break;
            }
            handle_key(app, ev.xkey);
            break;
          }
          case KeyRelease: {
            // 独立修饰键切换（如 Shift_L）依赖 KeyPress + KeyRelease 配对才触发。
            if (app.fim && app.fim->available()) {
              const unsigned keysym = XLookupKeysym(&ev.xkey, 0);
              app.fim->process_key(keysym, ev.xkey.keycode, ev.xkey.state, true, ev.xkey.time);
            }
            break;
          }
          case SelectionRequest:
            app.clipboard.serve_request(ev);
            break;
          case FocusIn:
            app.focused = true;
            app.win_root_valid = false;
            if (app.fim && app.fim->available()) app.fim->focus_in();
            update_ime_rect(app);
            if (app.ic) {
              XSetICFocus(app.ic);
            } else if (!app.xim_retried) {
              // fcitx5 可能比编辑器后启动：拿到焦点时再开一次 XIM。
              // 只试这一次 —— 反复 XOpenIM 会在点来点去时把窗口卡死。
              app.xim_retried = true;
              app.im = XOpenIM(app.dpy, nullptr, nullptr, nullptr);
              if (app.im) {
                app.ic = XCreateIC(app.im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                                   XNClientWindow, app.win, XNFocusWindow, app.win, nullptr);
                if (app.ic) XSetICFocus(app.ic);
              }
            }
            break;
          case FocusOut:
            app.focused = false;
            if (app.fim && app.fim->available()) app.fim->focus_out();
            if (app.ic) XUnsetICFocus(app.ic);
            break;
          case ButtonPress:
            // 仅在尚未获焦时抢一次焦点（无 WM 兜底），避免每次点击都在 XWayland 下触发焦点切换。
            if (!app.focused) {
              XSetInputFocus(app.dpy, app.win, RevertToParent, CurrentTime);
              XFlush(app.dpy);
            }
            // 上次拖拽是在窗口外松的手，ButtonRelease 永远不会来，不在这里清掉，
            // 之后每一次点击都会被当成「继续拖」，界面完整却点哪都没反应。
            if ((ev.xbutton.state & Button1Mask) == 0) app.ws->cancel_drags();
            if (ev.xbutton.button == Button1)
              app.ws->mouse_down(ev.xbutton.x, ev.xbutton.y, (ev.xbutton.state & ShiftMask) != 0,
                                 (ev.xbutton.state & Mod1Mask) != 0,
                                 (ev.xbutton.state & ControlMask) != 0);
            else if (ev.xbutton.button == Button2)
              app.ws->middle_click(ev.xbutton.x, ev.xbutton.y);
            else if (ev.xbutton.button == Button3)
              app.ws->right_click(ev.xbutton.x, ev.xbutton.y);
            else if (ev.xbutton.button == Button4) {
              if (ev.xbutton.state & ControlMask)
                app.ws->zoom(1);
              else
                app.ws->scroll_at(ev.xbutton.x, ev.xbutton.y, -3,
                                  (ev.xbutton.state & ShiftMask) != 0);
            } else if (ev.xbutton.button == Button5) {
              if (ev.xbutton.state & ControlMask)
                app.ws->zoom(-1);
              else
                app.ws->scroll_at(ev.xbutton.x, ev.xbutton.y, 3,
                                  (ev.xbutton.state & ShiftMask) != 0);
            }
            break;
          case ButtonRelease:
            if (ev.xbutton.button == Button1) app.ws->mouse_up(ev.xbutton.x, ev.xbutton.y);
            break;
          case MotionNotify: {
            // 合并紧邻的连续 MotionNotify，避免高回报率鼠标在慢帧时堆积重绘把 XWayland/桌面拖卡。
            if (XPending(app.dpy) > 0) {
              XEvent peek{};
              XPeekEvent(app.dpy, &peek);
              if (peek.type == MotionNotify) break;
            }
            // 鼠标移动事件的 state 带着当前按住的键：左键没按住却还留着拖拽状态，
            // 就是上次在窗口外松手丢了 ButtonRelease，先清掉再动，否则拖到窗口外
            // 松一次手，界面就会跟着鼠标乱变，看着像卡死。
            if ((ev.xmotion.state & Button1Mask) == 0) app.ws->cancel_drags();
            app.ws->mouse_move(ev.xmotion.x, ev.xmotion.y);
            if (app.ws->take_move_redraw()) dirty = true;
            break;
          }
          case ClientMessage: {
            const Atom mt = ev.xclient.message_type;
            if (mt == app.wm_protocols &&
                static_cast<Atom>(ev.xclient.data.l[0]) == app.wm_delete) {
              if (app.ws->dirty())
                app.ws->request_quit();  // 弹确认菜单，用户在菜单里决定是否退出
              else
                running = false;
            } else if (mt == app.wm_protocols &&
                       static_cast<Atom>(ev.xclient.data.l[0]) == app.wm_sync_request) {
              // 记下窗口管理器要的帧号，这一帧画完再回给它
              XSyncIntsToValue(&app.sync_value, static_cast<unsigned>(ev.xclient.data.l[2]),
                               static_cast<int>(ev.xclient.data.l[3]));
              app.sync_pending = true;
              dirty = true;
            } else if (mt == app.xdnd_enter) {
              app.drop_src = static_cast<Window>(ev.xclient.data.l[0]);
            } else if (mt == app.xdnd_position) {
              // 回 XdndStatus：接受这次拖放，整个窗口都算有效区域
              XEvent reply = {};
              reply.xclient.type = ClientMessage;
              reply.xclient.window = app.drop_src;
              reply.xclient.message_type = app.xdnd_status;
              reply.xclient.format = 32;
              reply.xclient.data.l[0] = static_cast<long>(app.win);
              reply.xclient.data.l[1] = 1;
              reply.xclient.data.l[2] = 0;
              reply.xclient.data.l[3] = 0;
              reply.xclient.data.l[4] = static_cast<long>(app.xdnd_action_copy);
              XSendEvent(app.dpy, app.drop_src, False, NoEventMask, &reply);
              XFlush(app.dpy);
            } else if (mt == app.xdnd_drop) {
              app.drop_src = static_cast<Window>(ev.xclient.data.l[0]);
              XConvertSelection(app.dpy, app.xdnd_selection, app.uri_list, app.drop_prop, app.win,
                                static_cast<Time>(ev.xclient.data.l[2]));
            } else if (mt == app.xdnd_leave) {
              app.drop_src = 0;
            }
            break;
          }
          case SelectionNotify: {
            if (ev.xselection.property != app.drop_prop || app.drop_src == 0) break;
            Atom type = None;
            int fmt = 0;
            unsigned long n = 0, after = 0;
            unsigned char* data = nullptr;
            if (XGetWindowProperty(app.dpy, app.win, app.drop_prop, 0, 1 << 20, False, AnyPropertyType,
                                   &type, &fmt, &n, &after, &data) == Success &&
                data) {
              // 有些拖放源把结尾的 NUL 也算进长度，先截到第一个 NUL 再解析
              const std::string text(reinterpret_cast<const char*>(data),
                                     strnlen(reinterpret_cast<const char*>(data), n));
              XFree(data);
              for (const std::string& path : drop_uri_paths(text)) app.ws->open_path(path);
            }
            XDeleteProperty(app.dpy, app.win, app.drop_prop);
            XEvent fin = {};
            fin.xclient.type = ClientMessage;
            fin.xclient.window = app.drop_src;
            fin.xclient.message_type = app.xdnd_finished;
            fin.xclient.format = 32;
            fin.xclient.data.l[0] = static_cast<long>(app.win);
            fin.xclient.data.l[1] = 1;
            fin.xclient.data.l[2] = static_cast<long>(app.xdnd_action_copy);
            XSendEvent(app.dpy, app.drop_src, False, NoEventMask, &fin);
            XFlush(app.dpy);
            app.drop_src = 0;
            break;
          }
            default:
              break;
        }
      } catch (const std::exception& e) {
        // 文件读写失败是用户可见错误：打印后继续，不静默吞掉。
        std::fprintf(stderr, "错误: %s\n", e.what());
      }
      if (app.ws->quit()) {
        if (app.ws->dirty()) std::fprintf(stderr, "有未保存的修改，已丢弃\n");
        running = false;
      }
      if (ev.type != Expose && ev.type != MotionNotify && ev.type != KeyRelease &&
          ev.type != SelectionRequest)
        dirty = true;
    }
    if (app.modal_quit) {
      app.modal_quit = false;
      if (app.ws->dirty())
        app.ws->request_quit();
      else
        running = false;
      dirty = true;
    }
    if (!running) break;

    if (app.ws->poll_process()) dirty = true;
    if (app.ws->poll_git_marks()) dirty = true;
    // 终端：每个标签一个 shell，按需拉起，输出喂回 UI，输入写给对应 shell
    {
      const int tabs = app.ws->term_tab_count();
      // 标签按 id 认领 shell：关掉中间的标签时，剩下的标签不会串到别人的 shell 上
      for (auto it = app.shells.begin(); it != app.shells.end();) {
        bool alive = false;
        for (int i = 0; i < tabs; ++i) {
          if (app.ws->term_tab_id(i) == it->first) {
            alive = true;
            break;
          }
        }
        if (!alive) {
          it->second->stop();
          it = app.shells.erase(it);
          dirty = true;
        } else {
          ++it;
        }
      }
      for (int i = 0; i < tabs; ++i) {
        std::unique_ptr<platform::Shell>& slot = app.shells[app.ws->term_tab_id(i)];
        if (!slot) slot = std::make_unique<platform::Shell>();
        platform::Shell& sh = *slot;
        std::string dir;
        if (app.ws->term_wants_kill(i) && sh.running()) {
          sh.stop();
          app.ws->term_set_running(i, false);
          dirty = true;
        }
        if (app.ws->term_wants_start(i, dir)) {
          sh.start(dir, app.ws->term_cols(i), app.ws->term_rows(i));
          app.ws->term_set_running(i, sh.running());
          dirty = true;
        }
        if (sh.running()) {
          int cols = 0, rows = 0;
          if (app.ws->term_take_resize(i, cols, rows)) sh.resize(cols, rows);
          const std::string out = sh.read();
          if (!out.empty()) {
            app.ws->term_feed(i, out);
            dirty = true;
          }
          std::string in;
          if (app.ws->term_take_input(i, in)) sh.write(in);
          if (!sh.running()) app.ws->term_set_running(i, false);
        }
      }
    }
    app.ws->repl_tick();
    app.lsp_cpp.pump();
    app.lsp_py.pump();
    app.dap.pump();
    if (app.ws->lsp_tick()) dirty = true;
    if (app.ws->ports_tick()) dirty = true;
    if (app.ws->hover_tick()) dirty = true;
    if (app.ws->toast_tick()) dirty = true;
    if (app.ws->disk_tick()) dirty = true;
    if (app.ws->poll_search()) dirty = true;
    if (app.im_dirty) {
      dirty = true;
      app.im_dirty = false;
    }

    if (dirty) {
      set_title(app, app.ws->title());
      render(app);
      dirty = false;
    }
    // 这一帧已经落到窗口上，回 sync 计数器告诉窗口管理器可以继续了
    if (app.sync_pending) {
      XSyncSetCounter(app.dpy, app.sync_counter, app.sync_value);
      XSync(app.dpy, False);
      app.sync_pending = false;
    }

    // 等 X 事件、DBus(GLib) 信号或子进程输出；200ms 兜底一次，避免漏掉边角状态
    struct pollfd fds[64];
    nfds_t nfds = 0;
    fds[nfds++] = {ConnectionNumber(app.dpy), POLLIN, 0};
    const int pfd = app.ws->process_fd();
    if (pfd >= 0) fds[nfds++] = {pfd, POLLIN, 0};
    const int rfd = app.ws->repl_fd();
    if (rfd >= 0) fds[nfds++] = {rfd, POLLIN, 0};
    const int dfd = app.dap.fd();
    if (dfd >= 0) fds[nfds++] = {dfd, POLLIN, 0};
    for (const int lfd : {app.lsp_cpp.fd(), app.lsp_py.fd()})
      if (lfd >= 0) fds[nfds++] = {lfd, POLLIN, 0};
    for (const auto& kv : app.shells)
      if (kv.second->fd() >= 0 && nfds < 64) fds[nfds++] = {kv.second->fd(), POLLIN, 0};
    int wait_ms = 200;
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
    ::poll(fds, nfds, wait_ms);
    if (g_acquired) {
      for (int i = 0; i < g_added; ++i) {
        const short re = fds[g_base + static_cast<nfds_t>(i)].revents;
        gushort gre = 0;
        if (re & POLLIN) gre |= G_IO_IN;
        if (re & POLLOUT) gre |= G_IO_OUT;
        if (re & POLLERR) gre |= G_IO_ERR;
        if (re & POLLHUP) gre |= G_IO_HUP;
        if (re & POLLNVAL) gre |= G_IO_NVAL;
        gpfds[i].revents = gre;
      }
      if (g_main_context_check(gctx, max_prio, gpfds, g_added)) {
        g_main_context_dispatch(gctx);
      }
      g_main_context_release(gctx);
    }
  }

  teardown_device(app);
  if (app.blit_gc) XFreeGC(app.dpy, app.blit_gc);
  if (app.ic) XDestroyIC(app.ic);
  if (app.im) XCloseIM(app.im);
  XDestroyWindow(app.dpy, app.win);
  XCloseDisplay(app.dpy);
  return 0;
}
