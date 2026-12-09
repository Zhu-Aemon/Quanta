#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#include <cairo.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/document.h"
#include "core/file.h"
#include "core/lsp_client.h"
#include "core/paths.h"
#include "core/shell.h"
#include "platform/encoding.h"
#include "platform/exec.h"
#include "platform/file_ops.h"
#include "platform/macos/clipboard_macos.h"
#include "platform/macos/dialogs.h"
#include "platform/ports.h"
#include "platform/process.h"
#include "platform/shell.h"
#include "platform/subprocess.h"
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

ui::Key key_from_keycode(unsigned short kc) {
  switch (kc) {
    case kVK_LeftArrow: return ui::Key::Left;
    case kVK_RightArrow: return ui::Key::Right;
    case kVK_UpArrow: return ui::Key::Up;
    case kVK_DownArrow: return ui::Key::Down;
    case kVK_Home: return ui::Key::Home;
    case kVK_End: return ui::Key::End;
    case kVK_PageUp: return ui::Key::PageUp;
    case kVK_PageDown: return ui::Key::PageDown;
    case kVK_Delete: return ui::Key::Backspace;
    case kVK_ForwardDelete: return ui::Key::Delete;
    case kVK_Return:
    case kVK_ANSI_KeypadEnter: return ui::Key::Enter;
    case kVK_Tab: return ui::Key::Tab;
    case kVK_Escape: return ui::Key::Escape;
    case kVK_F1: return ui::Key::F1;
    case kVK_F2: return ui::Key::F2;
    case kVK_F3: return ui::Key::F3;
    case kVK_F5: return ui::Key::F5;
    case kVK_F6: return ui::Key::F6;
    case kVK_F8: return ui::Key::F8;
    case kVK_F9: return ui::Key::F9;
    case kVK_F10: return ui::Key::F10;
    case kVK_F11: return ui::Key::F11;
    case kVK_F12: return ui::Key::F12;
    default: return ui::Key::Unknown;
  }
}

char code_from_event(NSEvent* event) {
  NSString* chars = [event charactersIgnoringModifiers];
  if (!chars || chars.length == 0) return 0;
  unichar ch = [chars characterAtIndex:0];
  if (ch >= 'A' && ch <= 'Z') return static_cast<char>(ch - 'A' + 'a');
  if (ch >= 32 && ch < 127) {
    switch (ch) {
      case '~': return '`';
      case '?': return '/';
      case '_': return '-';
      case '+': return '=';
      case '{': return '[';
      case '}': return ']';
      case '|': return '\\';
      case '%': return '5';
      default: return static_cast<char>(ch);
    }
  }
  return 0;
}

int render_png(const ui::Theme& theme, const std::vector<std::string>& files,
               const std::string& out, int width, int height) {
  cairo_surface_t* img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  cairo_t* cr = cairo_create(img);
  {
    ui::CairoPainter painter(cr, width, height, kFontPx);
    ui::Workspace ws(theme);
    ws.set_metrics(painter.advance(), painter.advance_wide(), painter.line_height(),
                   painter.ascent());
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

}  // namespace

@class QuantaView;
@class QuantaWindowDelegate;

struct MacApp {
  NSWindow* window = nil;
  QuantaView* view = nil;
  QuantaWindowDelegate* win_delegate = nil;

  cairo_surface_t* surface = nullptr;
  cairo_t* cr = nullptr;
  CGImageRef back_image = nullptr;
  int width = 0;
  int height = 0;
  int px_width = 0;
  int px_height = 0;
  double scale = 1.0;
  int painter_font_px = 0;
  std::unique_ptr<ui::CairoPainter> painter;

  std::unique_ptr<ui::Workspace> ws;
  platform::ClipboardMacOS clipboard;
  platform::ProcessHost proc;
  platform::ProcessHost repl;
  std::unordered_map<int, std::unique_ptr<platform::Shell>> shells;
  platform::Subprocess lsp_cpp_transport;
  platform::Subprocess lsp_py_transport;
  core::DapClient dap;
  core::LspClient lsp_cpp;
  core::LspClient lsp_py;

  std::string last_title;
  int last_cursor = 0;
  bool dirty = true;
  bool mouse_dragging = false;
  double mouse_x = 0;
  double mouse_y = 0;
  double scroll_accum_y = 0;
  double scroll_accum_x = 0;
  std::string marked_text;

  // 后台管道轮询线程：任何 PTY / LSP / DAP / 构建输出到达时立刻唤醒主线程。
  int wake_pipe[2]{-1, -1};
  std::atomic<bool> stop_poller{false};
  std::mutex fd_mu;
  std::vector<int> watched_fds;
  std::thread poller;
};

static MacApp* g_app = nullptr;

static void teardown_device(MacApp& app) {
  app.painter.reset();
  if (app.back_image) {
    CGImageRelease(app.back_image);
    app.back_image = nullptr;
  }
  if (app.cr) {
    cairo_destroy(app.cr);
    app.cr = nullptr;
  }
  if (app.surface) {
    cairo_surface_destroy(app.surface);
    app.surface = nullptr;
  }
}

static void make_device(MacApp& app, int width, int height, double scale) {
  width = std::max(1, width);
  height = std::max(1, height);
  scale = std::max(1.0, scale);
  const int pw = std::max(1, static_cast<int>(std::lround(width * scale)));
  const int ph = std::max(1, static_cast<int>(std::lround(height * scale)));
  const int want_px = app.ws ? app.ws->font_px() : kFontPx;
  if (app.surface && app.width == width && app.height == height && app.px_width == pw &&
      app.px_height == ph && app.painter_font_px == want_px) {
    return;
  }
  teardown_device(app);
  app.surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
  cairo_surface_set_device_scale(app.surface, scale, scale);
  app.cr = cairo_create(app.surface);
  app.width = width;
  app.height = height;
  app.px_width = pw;
  app.px_height = ph;
  app.scale = scale;
  app.painter_font_px = want_px;
  app.painter = std::make_unique<ui::CairoPainter>(app.cr, width, height, want_px);
  if (app.ws) {
    app.ws->set_metrics(app.painter->advance(), app.painter->advance_wide(),
                        app.painter->line_height(), app.painter->ascent());
    app.ws->resize(width, height);
  }
}

static void refresh_back_image(MacApp& app) {
  if (app.back_image) {
    CGImageRelease(app.back_image);
    app.back_image = nullptr;
  }
  if (!app.surface) return;
  cairo_surface_flush(app.surface);
  const unsigned char* data = cairo_image_surface_get_data(app.surface);
  const int stride = cairo_image_surface_get_stride(app.surface);
  if (!data || app.px_width <= 0 || app.px_height <= 0) return;
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGDataProviderRef provider = CGDataProviderCreateWithData(
      nullptr, data, static_cast<size_t>(stride) * static_cast<size_t>(app.px_height), nullptr);
  app.back_image = CGImageCreate(
      static_cast<size_t>(app.px_width), static_cast<size_t>(app.px_height), 8, 32,
      static_cast<size_t>(stride), cs,
      static_cast<CGBitmapInfo>(static_cast<uint32_t>(kCGBitmapByteOrder32Little) |
                                static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst)),
      provider, nullptr, false, kCGRenderingIntentDefault);
  CGDataProviderRelease(provider);
  CGColorSpaceRelease(cs);
}

static void sync_title(MacApp& app) {
  if (!app.window || !app.ws) return;
  const std::string t = app.ws->title();
  if (t == app.last_title) return;
  app.last_title = t;
  NSString* ns = [NSString stringWithUTF8String:t.c_str()];
  if (ns) [app.window setTitle:ns];
}

static void update_watched_fds(MacApp& app) {
  std::vector<int> fds;
  if (const int fd = app.ws->process_fd(); fd >= 0) fds.push_back(fd);
  if (const int fd = app.ws->repl_fd(); fd >= 0) fds.push_back(fd);
  if (const int fd = app.dap.fd(); fd >= 0) fds.push_back(fd);
  if (const int fd = app.lsp_cpp.fd(); fd >= 0) fds.push_back(fd);
  if (const int fd = app.lsp_py.fd(); fd >= 0) fds.push_back(fd);
  for (const auto& kv : app.shells) {
    if (kv.second->fd() >= 0) fds.push_back(kv.second->fd());
  }
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(app.fd_mu);
    if (fds != app.watched_fds) {
      app.watched_fds = std::move(fds);
      changed = true;
    }
  }
  if (changed && app.wake_pipe[1] >= 0) {
    const char b = 1;
    (void)::write(app.wake_pipe[1], &b, 1);
  }
}

static void render_frame(MacApp& app);
static void pump_all(MacApp& app);

@interface QuantaView : NSView <NSTextInputClient>
@end

@interface QuantaWindowDelegate : NSObject <NSWindowDelegate, NSApplicationDelegate>
@end

@implementation QuantaWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
  if (!g_app || !g_app->ws) return YES;
  if (g_app->ws->dirty()) {
    g_app->ws->request_quit();
    g_app->dirty = true;
    render_frame(*g_app);
    return NO;
  }
  return YES;
}

static void stop_app_loop() {
  [NSApp stop:nil];
  // NSApp stop: 需要再投递一个空事件才会立刻从 nextEventMatchingMask 醒来并退出 run。
  NSEvent* wakeup = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                       location:NSZeroPoint
                                  modifierFlags:0
                                      timestamp:0
                                   windowNumber:0
                                        context:nil
                                        subtype:0
                                          data1:0
                                          data2:0];
  [NSApp postEvent:wakeup atStart:YES];
}

- (void)windowWillClose:(NSNotification*)notification {
  stop_app_loop();
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
  if (g_app && g_app->ws && g_app->ws->dirty()) {
    g_app->ws->request_quit();
    g_app->dirty = true;
    render_frame(*g_app);
    return NSTerminateCancel;
  }
  stop_app_loop();
  return NSTerminateCancel;
}

- (void)application:(NSApplication*)sender openFiles:(NSArray<NSString*>*)filenames {
  if (!g_app || !g_app->ws) {
    [sender replyToOpenOrPrint:NSApplicationDelegateReplyFailure];
    return;
  }
  for (NSString* p in filenames) {
    const char* utf8 = [p UTF8String];
    if (utf8 && *utf8) g_app->ws->open_path(utf8);
  }
  g_app->dirty = true;
  pump_all(*g_app);
  [sender replyToOpenOrPrint:NSApplicationDelegateReplySuccess];
}

- (BOOL)applicationShouldHandleReopen:(NSApplication*)sender hasVisibleWindows:(BOOL)flag {
  if (g_app && g_app->window) [g_app->window makeKeyAndOrderFront:nil];
  return YES;
}

- (void)windowDidResize:(NSNotification*)notification {
  if (!g_app || !g_app->view) return;
  const NSRect bounds = g_app->view.bounds;
  const double scale = g_app->window ? g_app->window.backingScaleFactor : 1.0;
  make_device(*g_app, static_cast<int>(bounds.size.width),
              static_cast<int>(bounds.size.height), scale);
  g_app->dirty = true;
  render_frame(*g_app);
}

- (void)windowDidChangeBackingProperties:(NSNotification*)notification {
  if (!g_app || !g_app->view) return;
  const NSRect bounds = g_app->view.bounds;
  const double scale = g_app->window ? g_app->window.backingScaleFactor : 1.0;
  make_device(*g_app, static_cast<int>(bounds.size.width),
              static_cast<int>(bounds.size.height), scale);
  g_app->dirty = true;
  render_frame(*g_app);
}
@end

static void render_frame(MacApp& app) {
  if (!app.ws || !app.view) return;
  const NSRect bounds = app.view.bounds;
  const double scale = app.window ? app.window.backingScaleFactor : 1.0;
  make_device(app, static_cast<int>(bounds.size.width), static_cast<int>(bounds.size.height),
              scale);
  if (!app.painter || !app.surface) return;
  app.ws->draw(*app.painter);
  refresh_back_image(app);
  sync_title(app);
  app.dirty = false;
  [app.view setNeedsDisplay:YES];
}

static void pump_all(MacApp& app) {
  if (!app.ws) return;
  try {
    if (app.mouse_dragging && app.ws->auto_scroll(app.mouse_x, app.mouse_y)) app.dirty = true;
    if (app.ws->poll_process()) app.dirty = true;
    if (app.ws->poll_git_marks()) app.dirty = true;

    // 终端：按稳定 id 管理 shell，输出喂回 UI，输入写回 PTY
    const int tabs = app.ws->term_tab_count();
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
        app.dirty = true;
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
        app.dirty = true;
      }
      if (app.ws->term_wants_start(i, dir)) {
        sh.start(dir, app.ws->term_cols(i), app.ws->term_rows(i));
        app.ws->term_set_running(i, sh.running());
        app.dirty = true;
      }
      if (sh.running()) {
        int cols = 0, rows = 0;
        if (app.ws->term_take_resize(i, cols, rows)) sh.resize(cols, rows);
        const std::string out = sh.read();
        if (!out.empty()) {
          app.ws->term_feed(i, out);
          app.dirty = true;
        }
        std::string in;
        if (app.ws->term_take_input(i, in)) sh.write(in);
        if (!sh.running()) app.ws->term_set_running(i, false);
      }
    }
    app.ws->repl_tick();
    app.lsp_cpp.pump();
    app.lsp_py.pump();
    app.dap.pump();
    if (app.ws->lsp_tick()) app.dirty = true;
    if (app.ws->ports_tick()) app.dirty = true;
    if (app.ws->hover_tick()) app.dirty = true;
    if (app.ws->toast_tick()) app.dirty = true;
    if (app.ws->disk_tick()) app.dirty = true;
    if (app.ws->poll_search()) app.dirty = true;
    if (app.ws->needs_highlight() || app.ws->animating()) app.dirty = true;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "错误: %s\n", e.what());
  }

  update_watched_fds(app);

  if (app.ws->quit()) {
    if (app.ws->dirty()) std::fprintf(stderr, "有未保存的修改，已丢弃\n");
    stop_app_loop();
    return;
  }
  if (app.dirty) {
    render_frame(app);
  }
}

static bool dispatch_key_to_workspace(MacApp& app, NSEvent* event, bool allow_ime_bypass) {
  if (!app.ws) return false;
  const NSEventModifierFlags flags = [event modifierFlags];
  const bool phys_ctrl = (flags & NSEventModifierFlagControl) != 0;
  const bool phys_cmd = (flags & NSEventModifierFlagCommand) != 0;
  const bool phys_shift = (flags & NSEventModifierFlagShift) != 0;
  const bool phys_alt = (flags & NSEventModifierFlagOption) != 0;

  ui::KeyEvent out;
  out.key = key_from_keycode([event keyCode]);
  out.code = code_from_event(event);
  out.shift = phys_shift;
  out.alt = phys_alt;

  if (app.ws->term_focused()) {
    if (phys_cmd) {
      // macOS 终端内 Cmd+C/V 映射为复制选区/粘贴（Ctrl+Shift+C/V），Cmd+其余键作为工作区快捷键；
      // 物理 Control 键原样作为终端 Ctrl（例如 Ctrl+C 发 0x03 SIGINT）。
      out.ctrl = true;
      if (out.code == 'c' || out.code == 'v') out.shift = true;
    } else {
      out.ctrl = phys_ctrl;
    }
  } else {
    out.ctrl = phys_ctrl || phys_cmd;
  }

  if (out.key == ui::Key::Unknown && out.code == 0 && !phys_ctrl && !phys_cmd) return false;
  if (!allow_ime_bypass && out.key == ui::Key::Unknown && !out.ctrl && !out.alt) return false;

  app.ws->key(out);
  if (app.ws->quit()) {
    stop_app_loop();
    return true;
  }
  app.dirty = true;
  pump_all(app);
  return true;
}

@implementation QuantaView {
  NSTrackingArea* tracking_area_;
}

- (BOOL)isFlipped {
  return YES;
}

- (BOOL)acceptsFirstResponder {
  return YES;
}

- (void)updateTrackingAreas {
  [super updateTrackingAreas];
  if (tracking_area_) {
    [self removeTrackingArea:tracking_area_];
    [tracking_area_ release];
  }
  tracking_area_ = [[NSTrackingArea alloc]
      initWithRect:self.bounds
           options:NSTrackingMouseMoved | NSTrackingActiveInKeyWindow | NSTrackingInVisibleRect
             owner:self
          userInfo:nil];
  [self addTrackingArea:tracking_area_];
}

- (void)drawRect:(NSRect)dirtyRect {
  if (!g_app || !g_app->back_image) return;
  CGContextRef cg = [[NSGraphicsContext currentContext] CGContext];
  if (!cg) return;
  const NSRect bounds = self.bounds;
  CGContextSaveGState(cg);
  CGContextTranslateCTM(cg, 0, bounds.size.height);
  CGContextScaleCTM(cg, 1.0, -1.0);
  CGContextDrawImage(cg, CGRectMake(0, 0, bounds.size.width, bounds.size.height),
                     g_app->back_image);
  CGContextRestoreGState(cg);
}

- (void)mouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  const NSEventModifierFlags flags = [event modifierFlags];
  g_app->mouse_dragging = true;
  g_app->mouse_x = p.x;
  g_app->mouse_y = p.y;
  g_app->ws->mouse_down(p.x, p.y, (flags & NSEventModifierFlagShift) != 0,
                        (flags & NSEventModifierFlagOption) != 0,
                        ((flags & NSEventModifierFlagControl) != 0) ||
                            ((flags & NSEventModifierFlagCommand) != 0),
                        [event clickCount] >= 2);
  g_app->dirty = true;
  pump_all(*g_app);
}

- (void)mouseDragged:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  g_app->mouse_x = p.x;
  g_app->mouse_y = p.y;
  g_app->ws->mouse_move(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app);
}

- (void)mouseMoved:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  g_app->mouse_x = p.x;
  g_app->mouse_y = p.y;
  g_app->ws->mouse_move(p.x, p.y);
  if (g_app->ws->take_move_redraw()) {
    g_app->dirty = true;
    render_frame(*g_app);
  }
}

- (void)mouseUp:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  g_app->mouse_dragging = false;
  g_app->ws->mouse_up(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app);
}

- (void)rightMouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  g_app->ws->right_click(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app);
}

- (void)otherMouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws || [event buttonNumber] != 2) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  g_app->ws->middle_click(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app);
}

- (void)scrollWheel:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  const NSEventModifierFlags flags = [event modifierFlags];
  const double dy = [event scrollingDeltaY];
  const double dx = [event scrollingDeltaX];
  if ((flags & NSEventModifierFlagCommand) != 0 || (flags & NSEventModifierFlagControl) != 0) {
    if (std::abs(dy) > 0.1) {
      g_app->ws->zoom(dy > 0 ? 1 : -1);
      g_app->dirty = true;
      render_frame(*g_app);
    }
    return;
  }
  if ([event hasPreciseScrollingDeltas]) {
    const double lh = g_app->painter ? std::max(12.0, g_app->painter->line_height()) : 20.0;
    g_app->scroll_accum_y += -dy;
    g_app->scroll_accum_x += -dx;
    const int ry = static_cast<int>(g_app->scroll_accum_y / lh);
    const int rx = static_cast<int>(g_app->scroll_accum_x / lh);
    if (ry != 0) {
      g_app->scroll_accum_y -= ry * lh;
      g_app->ws->scroll_at(p.x, p.y, ry, (flags & NSEventModifierFlagShift) != 0);
      g_app->dirty = true;
    }
    if (rx != 0) {
      g_app->scroll_accum_x -= rx * lh;
      g_app->ws->scroll_at(p.x, p.y, rx, true);
      g_app->dirty = true;
    }
  } else {
    if (std::abs(dy) > 0.01) {
      g_app->ws->scroll_at(p.x, p.y, dy > 0 ? -3.0 : 3.0,
                           (flags & NSEventModifierFlagShift) != 0);
      g_app->dirty = true;
    }
    if (std::abs(dx) > 0.01) {
      g_app->ws->scroll_at(p.x, p.y, dx > 0 ? -3.0 : 3.0, true);
      g_app->dirty = true;
    }
  }
  if (g_app->dirty) pump_all(*g_app);
}

- (BOOL)performKeyEquivalent:(NSEvent*)event {
  if (!g_app || !g_app->ws) return NO;
  const NSEventModifierFlags flags = [event modifierFlags];
  if ((flags & NSEventModifierFlagCommand) != 0) {
    return dispatch_key_to_workspace(*g_app, event, true) ? YES : NO;
  }
  return [super performKeyEquivalent:event];
}

- (void)keyDown:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSEventModifierFlags flags = [event modifierFlags];
  const bool phys_ctrl = (flags & NSEventModifierFlagControl) != 0;
  const bool phys_cmd = (flags & NSEventModifierFlagCommand) != 0;
  const bool phys_alt = (flags & NSEventModifierFlagOption) != 0;
  if (phys_ctrl || phys_cmd) {
    dispatch_key_to_workspace(*g_app, event, true);
    return;
  }
  if (!g_app->marked_text.empty()) {
    [self interpretKeyEvents:@[ event ]];
    return;
  }
  const ui::Key special = key_from_keycode([event keyCode]);
  if (special != ui::Key::Unknown || phys_alt) {
    dispatch_key_to_workspace(*g_app, event, true);
    return;
  }
  // 先走单键快捷键映射；未被吃掉的普通按键交由 NSTextInputClient 完成输入法与文本提交。
  ui::KeyEvent probe;
  probe.code = code_from_event(event);
  probe.shift = (flags & NSEventModifierFlagShift) != 0;
  if (probe.code != 0) {
    g_app->ws->key(probe);
    if (g_app->ws->take_key_eaten()) {
      g_app->dirty = true;
      pump_all(*g_app);
      return;
    }
  }
  [self interpretKeyEvents:@[ event ]];
}

// ---- NSTextInputClient ----
- (void)insertText:(id)string replacementRange:(NSRange)replacementRange {
  if (!g_app || !g_app->ws) return;
  NSString* ns = [string isKindOfClass:[NSAttributedString class]]
                     ? [(NSAttributedString*)string string]
                     : (NSString*)string;
  g_app->marked_text.clear();
  g_app->ws->set_ime_preedit({}, 0);
  if (ns && ns.length > 0) {
    const char* utf8 = [ns UTF8String];
    if (utf8 && *utf8) g_app->ws->text(utf8);
  }
  g_app->dirty = true;
  pump_all(*g_app);
}

- (void)setMarkedText:(id)string
        selectedRange:(NSRange)selectedRange
     replacementRange:(NSRange)replacementRange {
  if (!g_app || !g_app->ws) return;
  NSString* ns = [string isKindOfClass:[NSAttributedString class]]
                     ? [(NSAttributedString*)string string]
                     : (NSString*)string;
  std::string preedit;
  int caret_bytes = 0;
  if (ns && ns.length > 0) {
    const char* utf8 = [ns UTF8String];
    if (utf8) preedit = utf8;
    const NSUInteger sel_end = std::min<NSUInteger>(ns.length, selectedRange.location);
    NSString* prefix = [ns substringToIndex:sel_end];
    const char* p8 = [prefix UTF8String];
    caret_bytes = p8 ? static_cast<int>(std::strlen(p8)) : 0;
  }
  g_app->marked_text = preedit;
  g_app->ws->set_ime_preedit(preedit, caret_bytes);
  g_app->dirty = true;
  render_frame(*g_app);
}

- (void)unmarkText {
  if (!g_app || !g_app->ws) return;
  g_app->marked_text.clear();
  g_app->ws->set_ime_preedit({}, 0);
  g_app->dirty = true;
  render_frame(*g_app);
}

- (BOOL)hasMarkedText {
  return g_app && !g_app->marked_text.empty();
}

- (NSRange)markedRange {
  if (g_app && !g_app->marked_text.empty()) return NSMakeRange(0, g_app->marked_text.size());
  return NSMakeRange(NSNotFound, 0);
}

- (NSRange)selectedRange {
  return NSMakeRange(NSNotFound, 0);
}

- (NSAttributedString*)attributedSubstringForProposedRange:(NSRange)range
                                               actualRange:(NSRangePointer)actualRange {
  return nil;
}

- (NSArray<NSAttributedStringKey>*)validAttributesForMarkedText {
  return @[];
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(NSRangePointer)actualRange {
  if (!g_app || !g_app->ws || !g_app->window) return NSZeroRect;
  int x = 0, y = 0, h = 20;
  if (!g_app->ws->ime_caret_rect(x, y, h)) return NSZeroRect;
  const NSRect view_rc = NSMakeRect(x, std::max(0, y - h), 1, std::max(1, h));
  const NSRect win_rc = [self convertRect:view_rc toView:nil];
  return [g_app->window convertRectToScreen:win_rc];
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
  return NSNotFound;
}

- (void)doCommandBySelector:(SEL)selector {
  // 导航与编辑命令已由 keyDown: 直接处理，避免 AppKit 默认响铃。
}

// ---- Drag & Drop ----
- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
  return NSDragOperationCopy;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
  if (!g_app || !g_app->ws) return NO;
  NSPasteboard* pb = [sender draggingPasteboard];
  NSArray<NSURL*>* urls =
      [pb readObjectsForClasses:@[ [NSURL class] ]
                        options:@{NSPasteboardURLReadingFileURLsOnlyKey : @YES}];
  bool any = false;
  for (NSURL* url in urls) {
    const char* utf8 = [url.path UTF8String];
    if (utf8 && *utf8) {
      g_app->ws->open_path(utf8);
      any = true;
    }
  }
  if (any) {
    g_app->dirty = true;
    pump_all(*g_app);
  }
  return any ? YES : NO;
}
@end

int main(int argc, char** argv) {
  std::setlocale(LC_ALL, "");
  std::string theme_name = ui::default_theme_name();
  std::string png_out;
  std::vector<std::string> files;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--help" || arg == "-h") {
      std::printf(
          "用法: quanta [--theme <名字>] [--png <输出.png>] [文件或目录...]\n"
          "内置主题:");
      for (const ui::ThemeEntry& e : ui::all_themes()) std::printf(" \"%s\"", e.name);
      std::printf("\n");
      return 0;
    }
    if (arg == "--version" || arg == "-v") {
      std::printf("quanta %s\n", QUANTA_VERSION);
      return 0;
    }
    if (arg == "--theme" && i + 1 < argc) {
      theme_name = argv[++i];
    } else if (arg == "--png" && i + 1 < argc) {
      png_out = argv[++i];
    } else if (arg.rfind("-psn_", 0) == 0) {
      continue;
    } else {
      files.push_back(arg);
    }
  }

  const ui::Theme theme = ui::resolve_theme(theme_name);
  if (!png_out.empty()) return render_png(theme, files, png_out, kDefaultW, kDefaultH);

  @autoreleasepool {
    core::Document::set_replacer(platform::replace_file);
    core::Document::set_codec([](const std::string& enc, const std::string& data, bool to_utf8) {
      return to_utf8 ? platform::iconv_to_utf8(enc, data) : platform::iconv_from_utf8(enc, data);
    });

    MacApp app;
    g_app = &app;
    if (::pipe(app.wake_pipe) == 0) {
      const int f0 = ::fcntl(app.wake_pipe[0], F_GETFL, 0);
      if (f0 >= 0) ::fcntl(app.wake_pipe[0], F_SETFL, f0 | O_NONBLOCK);
      const int f1 = ::fcntl(app.wake_pipe[1], F_GETFL, 0);
      if (f1 >= 0) ::fcntl(app.wake_pipe[1], F_SETFL, f1 | O_NONBLOCK);
    }

    app.ws = std::make_unique<ui::Workspace>(theme);
    app.ws->on_zoom = [&app] {
      const NSRect b = app.view ? app.view.bounds : NSMakeRect(0, 0, kDefaultW, kDefaultH);
      const double sc = app.window ? app.window.backingScaleFactor : 1.0;
      make_device(app, static_cast<int>(b.size.width), static_cast<int>(b.size.height), sc);
    };
    app.ws->on_fullscreen = [&app] {
      if (app.window) [app.window toggleFullScreen:nil];
    };
    app.ws->open_externally = [](const std::string& dir) {
      const std::string quoted = core::shell::quote(dir);
      const std::string cmd = "open " + quoted + " >/dev/null 2>&1 &";
      (void)std::system(cmd.c_str());
    };
    app.ws->set_port_lister([] { return platform::list_listen_ports(); });
    app.ws->set_git_runner([](const std::string& cmd) {
      const platform::ExecResult r = platform::exec(cmd + " 2>&1");
      return r.out;
    });
    app.ws->pick_folder = [&app](const std::string& start) -> std::string {
      app.ws->cancel_drags();
      render_frame(app);
      std::string chosen;
      platform::pick_folder_dialog(start, chosen);
      return chosen;
    };
    app.ws->pick_file = [&app](const std::string& start) -> std::string {
      app.ws->cancel_drags();
      render_frame(app);
      std::string chosen;
      platform::pick_file_dialog(false, start, chosen);
      return chosen;
    };
    app.ws->pick_save_file = [&app](const std::string& suggested) -> std::string {
      app.ws->cancel_drags();
      render_frame(app);
      std::string chosen;
      platform::pick_file_dialog(true, suggested, chosen);
      return chosen;
    };
    app.ws->set_formatter([](const std::string& path, const std::string& text, int first,
                             int last) -> std::string {
      const std::string ext = std::filesystem::path(path).extension().string();
      std::string tool;
      if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".h" ||
          ext == ".hh" || ext == ".hpp" || ext == ".hxx" || ext == ".mm") {
        tool = "clang-format -i ";
        if (first > 0 && last >= first) {
          tool = "clang-format -i --lines=" + std::to_string(first) + ":" +
                 std::to_string(last) + " ";
        }
      } else if (ext == ".py") {
        tool = "black -q ";
      } else {
        return {};
      }
      const std::string tmp = "/tmp/quanta-fmt-" + std::to_string(::getpid()) + ext;
      if (!core::write_all(tmp, text)) return {};
      const platform::ExecResult r = platform::exec(tool + std::string(core::shell::quote(tmp)));
      std::string result;
      if (r.code == 0) result = core::read_all(tmp);
      std::error_code ec;
      std::filesystem::remove(tmp, ec);
      return result;
    });

    if (files.empty()) {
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
    app.dap.on_stack = [&](const std::vector<core::DapFrame>& frames) {
      app.ws->debug_on_stack(frames);
    };
    app.dap.on_variables = [&](const std::vector<core::DapVar>& vars) {
      app.ws->debug_on_variables(vars);
    };
    app.dap.on_evaluate = [&](const std::string& value) { app.ws->debug_show_value(value); };
    app.dap.on_continued = [&] { app.ws->debug_on_continued(); };
    app.dap.on_terminated = [&] { app.ws->debug_on_terminated(); };
    app.dap.on_disconnect = [&] { app.ws->debug_on_adapter_exit(); };
    app.dap.on_output = [&](const std::string& text) { app.ws->debug_output(text); };
    app.ws->set_dap_client(&app.dap);
    app.ws->set_lsp_servers(&app.lsp_cpp, &app.lsp_py);

    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

    // 最小化应用菜单栏，确保窗口支持隐藏/最小化而不劫持编辑器自身 Cmd+W/C/V/S 等热键。
    NSMenu* main_menu = [[NSMenu alloc] init];
    NSMenuItem* app_item = [[NSMenuItem alloc] init];
    NSMenu* app_menu = [[NSMenu alloc] initWithTitle:@"Quanta"];
    [app_menu addItemWithTitle:@"隐藏 Quanta" action:@selector(hide:) keyEquivalent:@""];
    [app_menu addItemWithTitle:@"退出 Quanta" action:@selector(terminate:) keyEquivalent:@""];
    [app_item setSubmenu:app_menu];
    [main_menu addItem:app_item];
    [NSApp setMainMenu:main_menu];

    const ui::assets::Blob logo = ui::assets::icon_logo_64();
    if (logo.data && logo.size > 0) {
      NSData* data = [NSData dataWithBytesNoCopy:const_cast<unsigned char*>(logo.data)
                                          length:logo.size
                                    freeWhenDone:NO];
      NSImage* icon = [[NSImage alloc] initWithData:data];
      if (icon) {
        [NSApp setApplicationIconImage:icon];
        [icon release];
      }
    }

    const NSRect rect = NSMakeRect(0, 0, kDefaultW, kDefaultH);
    const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    app.window = [[NSWindow alloc] initWithContentRect:rect
                                             styleMask:style
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    app.win_delegate = [[QuantaWindowDelegate alloc] init];
    [NSApp setDelegate:app.win_delegate];
    [app.window setDelegate:app.win_delegate];
    [app.window center];

    app.view = [[QuantaView alloc] initWithFrame:rect];
    [app.view registerForDraggedTypes:@[ NSPasteboardTypeFileURL ]];
    [app.window setContentView:app.view];
    [app.window makeFirstResponder:app.view];

    app.ws->on_cursor = [&app](int kind) {
      if (kind == app.last_cursor) return;
      app.last_cursor = kind;
      if (kind == 1)
        [[NSCursor resizeLeftRightCursor] set];
      else if (kind == 2)
        [[NSCursor resizeUpDownCursor] set];
      else if (kind == 3)
        [[NSCursor IBeamCursor] set];
      else
        [[NSCursor arrowCursor] set];
    };

    sync_title(app);
    [app.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    make_device(app, kDefaultW, kDefaultH, app.window.backingScaleFactor);
    render_frame(app);

    // 后台 poll 线程：子进程/终端有输出即刻 dispatch 回主线程刷新，空闲时零 CPU 消耗。
    app.poller = std::thread([&app] {
      while (!app.stop_poller.load()) {
        std::vector<int> snap;
        {
          std::lock_guard<std::mutex> lock(app.fd_mu);
          snap = app.watched_fds;
        }
        std::vector<pollfd> pfds;
        pfds.reserve(snap.size() + 1);
        if (app.wake_pipe[0] >= 0) pfds.push_back(pollfd{app.wake_pipe[0], POLLIN, 0});
        for (int fd : snap) pfds.push_back(pollfd{fd, POLLIN, 0});
        const int rc = ::poll(pfds.data(), static_cast<nfds_t>(pfds.size()), 200);
        if (app.stop_poller.load()) break;
        if (rc > 0 && app.wake_pipe[0] >= 0 && (pfds[0].revents & POLLIN)) {
          char drain[64];
          while (::read(app.wake_pipe[0], drain, sizeof(drain)) > 0) {
          }
        }
        bool io_ready = false;
        const size_t start = app.wake_pipe[0] >= 0 ? 1 : 0;
        for (size_t i = start; i < pfds.size(); ++i) {
          if (pfds[i].revents != 0) {
            io_ready = true;
            break;
          }
        }
        if (io_ready) {
          dispatch_async(dispatch_get_main_queue(), ^{
            if (g_app) pump_all(*g_app);
          });
        }
      }
    });

    // 150ms 兜底定时器：推进光标悬停/自动保存/LSP 防抖/Toast 等纯时间状态，同时省电。
    NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:0.15
                                                     repeats:YES
                                                       block:^(NSTimer*) {
                                                         if (g_app) pump_all(*g_app);
                                                       }];
    [NSApp run];
    [timer invalidate];

    app.stop_poller.store(true);
    if (app.wake_pipe[1] >= 0) {
      const char b = 1;
      (void)::write(app.wake_pipe[1], &b, 1);
    }
    if (app.poller.joinable()) app.poller.join();
    if (app.wake_pipe[0] >= 0) ::close(app.wake_pipe[0]);
    if (app.wake_pipe[1] >= 0) ::close(app.wake_pipe[1]);
    teardown_device(app);
    g_app = nullptr;
  }
  return 0;
}
