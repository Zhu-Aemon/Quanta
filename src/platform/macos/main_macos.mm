#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <QuartzCore/QuartzCore.h>
#include <cairo.h>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <clocale>
#include <cmath>
#include <condition_variable>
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

#include "core/frame_pacer.h"
#include "core/shell.h"
#include "platform/app_host.h"
#include "platform/macos/clipboard_macos.h"
#include "platform/macos/dialogs.h"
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

}  // namespace

@class QuantaView;
@class QuantaWindowDelegate;
@class QuantaMenuTarget;

struct MacApp {
  NSWindow* window = nil;
  QuantaView* view = nil;
  QuantaWindowDelegate* win_delegate = nil;
  QuantaMenuTarget* menu_target = nil;

  static constexpr int kMaxSurfs = 4;
  IOSurfaceRef io_surfs[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  void* io_base[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  int io_stride[kMaxSurfs]{0, 0, 0, 0};
  cairo_surface_t* io_cairo[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  cairo_t* io_cr[kMaxSurfs]{nullptr, nullptr, nullptr, nullptr};
  std::unique_ptr<ui::CairoPainter> io_painters[kMaxSurfs];
  ui::Rect surf_dirty[kMaxSurfs]{};
  int front_idx = 0;
  bool has_presented = false;
  int width = 0;
  int height = 0;
  int px_width = 0;
  int px_height = 0;
  double scale = 1.0;
  int painter_font_px = 0;

  std::unique_ptr<ui::Workspace> ws;
  platform::ClipboardMacOS clipboard;
  platform::HostServices svc;
  core::FramePacer pacer;

  std::string last_title;
  int last_cursor = 0;
  bool dirty = true;
  bool wake_armed = false;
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
  std::mutex poll_mu;
  std::condition_variable poll_cv;
  bool pump_scheduled = false;
  std::thread poller;
};

static MacApp* g_app = nullptr;

static void teardown_surfaces(MacApp& app) {
  for (int i = 0; i < MacApp::kMaxSurfs; ++i) app.io_painters[i].reset();
  for (int i = 0; i < MacApp::kMaxSurfs; ++i) {
    if (app.io_cr[i]) {
      cairo_destroy(app.io_cr[i]);
      app.io_cr[i] = nullptr;
    }
    if (app.io_cairo[i]) {
      cairo_surface_destroy(app.io_cairo[i]);
      app.io_cairo[i] = nullptr;
    }
    if (app.io_surfs[i]) {
      CFRelease(app.io_surfs[i]);
      app.io_surfs[i] = nullptr;
    }
    app.io_base[i] = nullptr;
    app.io_stride[i] = 0;
    app.surf_dirty[i] = ui::Rect{};
  }
  app.front_idx = 0;
  app.has_presented = false;
}

static void teardown_device(MacApp& app) {
  if (app.view) {
    NSView* v = reinterpret_cast<NSView*>(app.view);
    if (v.layer) {
      [CATransaction begin];
      [CATransaction setDisableActions:YES];
      v.layer.contents = nil;
      [CATransaction commit];
      [CATransaction flush];
    }
  }
  teardown_surfaces(app);
}

static bool init_surface_slot(MacApp& app, int i) {
  if (i < 0 || i >= MacApp::kMaxSurfs) return false;
  if (app.io_surfs[i]) return true;
  const int pw = app.px_width;
  const int ph = app.px_height;
  if (pw <= 0 || ph <= 0) return false;
  CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CFDataRef icc = srgb ? CGColorSpaceCopyICCData(srgb) : nullptr;
  const int bytes_per_row = ((pw * 4 + 63) / 64) * 64;
  NSDictionary* props = @{
    (id)kIOSurfaceWidth : @(pw),
    (id)kIOSurfaceHeight : @(ph),
    (id)kIOSurfaceBytesPerElement : @4,
    (id)kIOSurfaceBytesPerRow : @(bytes_per_row),
    (id)kIOSurfaceAllocSize : @(static_cast<size_t>(bytes_per_row) * static_cast<size_t>(ph)),
    (id)kIOSurfacePixelFormat : @((uint32_t)'BGRA'),
  };
  app.io_surfs[i] = IOSurfaceCreate((__bridge CFDictionaryRef)props);
  if (!app.io_surfs[i]) {
    if (icc) CFRelease(icc);
    if (srgb) CGColorSpaceRelease(srgb);
    return false;
  }
  if (icc) IOSurfaceSetValue(app.io_surfs[i], CFSTR("IOSurfaceColorSpace"), icc);
  if (icc) CFRelease(icc);
  if (srgb) CGColorSpaceRelease(srgb);
  IOSurfaceLock(app.io_surfs[i], 0, nullptr);
  app.io_base[i] = IOSurfaceGetBaseAddress(app.io_surfs[i]);
  app.io_stride[i] = static_cast<int>(IOSurfaceGetBytesPerRow(app.io_surfs[i]));
  IOSurfaceUnlock(app.io_surfs[i], 0, nullptr);
  app.io_cairo[i] = cairo_image_surface_create_for_data(
      static_cast<unsigned char*>(app.io_base[i]), CAIRO_FORMAT_ARGB32, pw, ph, app.io_stride[i]);
  cairo_surface_set_device_scale(app.io_cairo[i], app.scale, app.scale);
  app.io_cr[i] = cairo_create(app.io_cairo[i]);
  app.io_painters[i] =
      std::make_unique<ui::CairoPainter>(app.io_cr[i], app.width, app.height, app.painter_font_px);
  app.surf_dirty[i] = ui::Rect{0, 0, static_cast<double>(app.width), static_cast<double>(app.height)};
  return true;
}

static void make_device(MacApp& app, int width, int height, double scale) {
  width = std::max(1, width);
  height = std::max(1, height);
  scale = std::max(1.0, scale);
  const int pw = std::max(1, static_cast<int>(std::lround(width * scale)));
  const int ph = std::max(1, static_cast<int>(std::lround(height * scale)));
  const int want_px = app.ws ? app.ws->font_px() : kFontPx;
  if (app.io_surfs[0] && app.io_surfs[1] && app.width == width && app.height == height &&
      app.px_width == pw && app.px_height == ph && app.painter_font_px == want_px) {
    return;
  }
  // 缩放字体或改窗口大小时保留旧 layer.contents 直至新帧提交，不在中间刷出空白帧。
  teardown_surfaces(app);
  app.width = width;
  app.height = height;
  app.px_width = pw;
  app.px_height = ph;
  app.scale = scale;
  app.painter_font_px = want_px;
  if (!init_surface_slot(app, 0) || !init_surface_slot(app, 1)) {
    teardown_surfaces(app);
    return;
  }
  if (app.ws && app.io_painters[0]) {
    app.ws->set_metrics(app.io_painters[0]->advance(), app.io_painters[0]->advance_wide(),
                        app.io_painters[0]->line_height(), app.io_painters[0]->ascent());
    app.ws->resize(width, height);
  }
  app.pacer.reset();
}

static void unite_rect(ui::Rect& dst, const ui::Rect& src) {
  if (src.empty()) return;
  if (dst.empty()) {
    dst = src;
    return;
  }
  const double nx0 = std::min(dst.x, src.x);
  const double ny0 = std::min(dst.y, src.y);
  const double nx1 = std::max(dst.right(), src.right());
  const double ny1 = std::max(dst.bottom(), src.bottom());
  dst = ui::Rect{nx0, ny0, nx1 - nx0, ny1 - ny0};
}

static void copy_iosurface_rect(MacApp& app, int src_idx, int dst_idx, const ui::Rect& r) {
  if (r.empty() || !app.io_surfs[src_idx] || !app.io_surfs[dst_idx]) return;
  const int x0 = std::clamp(static_cast<int>(std::floor(r.x * app.scale)), 0, app.px_width);
  const int y0 = std::clamp(static_cast<int>(std::floor(r.y * app.scale)), 0, app.px_height);
  const int x1 = std::clamp(static_cast<int>(std::ceil(r.right() * app.scale)), 0, app.px_width);
  const int y1 = std::clamp(static_cast<int>(std::ceil(r.bottom() * app.scale)), 0, app.px_height);
  if (x1 <= x0 || y1 <= y0) return;
  IOSurfaceLock(app.io_surfs[src_idx], kIOSurfaceLockReadOnly, nullptr);
  const auto* src = static_cast<const unsigned char*>(IOSurfaceGetBaseAddress(app.io_surfs[src_idx]));
  auto* dst = static_cast<unsigned char*>(app.io_base[dst_idx]);
  const int s_stride = static_cast<int>(IOSurfaceGetBytesPerRow(app.io_surfs[src_idx]));
  const int d_stride = app.io_stride[dst_idx];
  const size_t row_bytes = static_cast<size_t>(x1 - x0) * 4;
  const size_t x_off = static_cast<size_t>(x0) * 4;
  if (src && dst) {
    for (int y = y0; y < y1; ++y) {
      std::memcpy(dst + static_cast<size_t>(y) * d_stride + x_off,
                  src + static_cast<size_t>(y) * s_stride + x_off, row_bytes);
    }
  }
  IOSurfaceUnlock(app.io_surfs[src_idx], kIOSurfaceLockReadOnly, nullptr);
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
  if (const int fd = app.svc.dap.fd(); fd >= 0) fds.push_back(fd);
  if (const int fd = app.svc.lsp_cpp.fd(); fd >= 0) fds.push_back(fd);
  if (const int fd = app.svc.lsp_py.fd(); fd >= 0) fds.push_back(fd);
  for (const auto& kv : app.svc.shells) {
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
static void pump_all(MacApp& app, bool interactive = false);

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

static void schedule_pacer_wake(MacApp& app, int delay_ms);

static void render_frame(MacApp& app) {
  if (!app.ws || !app.view) return;
  const NSRect bounds = app.view.bounds;
  const double scale = app.window ? app.window.backingScaleFactor : 1.0;
  make_device(app, static_cast<int>(bounds.size.width), static_cast<int>(bounds.size.height),
              scale);

  // 绝不覆盖 WindowServer 正在合成/扫描的 IOSurface：只选 IOSurfaceIsInUse == false 的空闲槽位，
  // 必要时按需懒分配最多第 3/4 个槽位（解决 60–120Hz 滚动时双缓冲竞态造成的整窗闪烁）。
  int back_idx = -1;
  for (int i = 0; i < MacApp::kMaxSurfs; ++i) {
    if (i != app.front_idx && app.io_surfs[i] && !IOSurfaceIsInUse(app.io_surfs[i])) {
      back_idx = i;
      break;
    }
  }
  if (back_idx < 0) {
    for (int i = 0; i < MacApp::kMaxSurfs; ++i) {
      if (!app.io_surfs[i] && init_surface_slot(app, i)) {
        back_idx = i;
        break;
      }
    }
  }
  if (back_idx < 0) {
    app.dirty = true;
    schedule_pacer_wake(app, 4);
    return;
  }
  if (!app.io_surfs[back_idx] || !app.io_painters[back_idx] || !app.io_cairo[back_idx]) return;

  IOSurfaceLock(app.io_surfs[back_idx], 0, nullptr);
  app.io_base[back_idx] = IOSurfaceGetBaseAddress(app.io_surfs[back_idx]);

  if (app.ws->needs_full_repaint() || !app.has_presented) {
    app.ws->invalidate_all();
  } else if (!app.surf_dirty[back_idx].empty()) {
    copy_iosurface_rect(app, app.front_idx, back_idx, app.surf_dirty[back_idx]);
  }

  ui::Rect dmg;
  const bool drew = app.ws->draw_retained(*app.io_painters[back_idx], dmg);
  if (!drew || dmg.empty()) {
    IOSurfaceUnlock(app.io_surfs[back_idx], 0, nullptr);
    app.surf_dirty[back_idx] = ui::Rect{};
    app.dirty = false;
    return;
  }
  cairo_surface_flush(app.io_cairo[back_idx]);
  IOSurfaceUnlock(app.io_surfs[back_idx], 0, nullptr);

  app.surf_dirty[back_idx] = ui::Rect{};
  for (int i = 0; i < MacApp::kMaxSurfs; ++i) {
    if (i != back_idx && app.io_surfs[i]) unite_rect(app.surf_dirty[i], dmg);
  }
  app.front_idx = back_idx;
  app.has_presented = true;
  sync_title(app);
  app.dirty = false;
  app.pacer.mark_presented(std::chrono::steady_clock::now());
  if (app.view.layer) {
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    app.view.layer.contentsScale = app.scale;
    app.view.layer.contents = (__bridge id)app.io_surfs[back_idx];
    [CATransaction commit];
  } else {
    [app.view setNeedsDisplay:YES];
  }
}

static void schedule_pacer_wake(MacApp& app, int delay_ms) {
  if (delay_ms < 0 || app.wake_armed) return;
  app.wake_armed = true;
  const int64_t wait_ns = static_cast<int64_t>(std::max(1, delay_ms)) * 1000000LL;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, wait_ns), dispatch_get_main_queue(), ^{
    if (!g_app) return;
    g_app->wake_armed = false;
    if (g_app->ws && g_app->ws->animating()) g_app->dirty = true;
    if (g_app->dirty || g_app->pacer.has_pending() || (g_app->ws && g_app->ws->animating())) {
      pump_all(*g_app, false);
    }
  });
}

static void pump_all(MacApp& app, bool interactive) {
  if (!app.ws) return;
  try {
    if (app.mouse_dragging && app.ws->auto_scroll(app.mouse_x, app.mouse_y)) app.dirty = true;
    if (platform::pump_workspace_runtime(*app.ws, app.svc)) app.dirty = true;
  } catch (const std::exception& e) {
    std::fprintf(stderr, "错误: %s\n", e.what());
  }

  update_watched_fds(app);
  {
    std::lock_guard<std::mutex> lock(app.poll_mu);
    app.pump_scheduled = false;
  }
  app.poll_cv.notify_one();

  if (app.ws->quit()) {
    if (app.ws->dirty()) std::fprintf(stderr, "有未保存的修改，已丢弃\n");
    stop_app_loop();
    return;
  }

  const core::FrameDecision dec = app.pacer.evaluate(
      app.dirty, interactive, app.ws->has_render_hold(), app.ws->animating(),
      std::chrono::steady_clock::now());
  if (dec.draw_now) {
    render_frame(app);
    // render_frame 内可能完成滚动动画最后一步，按绘制后的实际 animating() 决定是否继续定时唤醒。
    if (app.ws->animating()) schedule_pacer_wake(app, core::FramePacer::kAnimIntervalMs);
  } else {
    app.dirty = false;
    schedule_pacer_wake(app, dec.next_wake_ms);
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
  pump_all(app, true);
  return true;
}

@implementation QuantaView {
  NSTrackingArea* tracking_area_;
}

- (BOOL)isOpaque {
  return YES;
}

- (BOOL)acceptsFirstResponder {
  return YES;
}

- (NSPoint)viewPoint:(NSEvent*)event {
  const NSPoint p = [self convertPoint:[event locationInWindow] fromView:nil];
  return NSMakePoint(p.x, self.bounds.size.height - p.y);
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

- (void)mouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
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
  pump_all(*g_app, true);
}

- (void)mouseDragged:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  g_app->mouse_x = p.x;
  g_app->mouse_y = p.y;
  g_app->ws->mouse_move(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app, true);
}

- (void)mouseMoved:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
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
  const NSPoint p = [self viewPoint:event];
  g_app->mouse_dragging = false;
  g_app->ws->mouse_up(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app, true);
}

- (void)rightMouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  g_app->ws->right_click(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app, true);
}

- (void)otherMouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws || [event buttonNumber] != 2) return;
  const NSPoint p = [self viewPoint:event];
  g_app->ws->middle_click(p.x, p.y);
  g_app->dirty = true;
  pump_all(*g_app, true);
}

- (void)scrollWheel:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  const NSEventModifierFlags flags = [event modifierFlags];
  const double dy = [event scrollingDeltaY];
  const double dx = [event scrollingDeltaX];
  // macOS 上按住 Cmd+触控板滑动不应劫持为字体缩放（Cmd+Tab/Cmd+W 顺手轻触极易误缩），
  // 缩放统一走 Cmd+= / Cmd+- / Cmd+0。
  if ([event hasPreciseScrollingDeltas]) {
    auto* cur_p = g_app->io_painters[g_app->front_idx].get();
    const double lh = cur_p ? std::max(12.0, cur_p->line_height()) : 20.0;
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
  if (g_app->dirty) pump_all(*g_app, true);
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
  pump_all(*g_app, true);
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
  const NSRect view_rc = NSMakeRect(x, std::max(0.0, self.bounds.size.height - y), 1, std::max(1, h));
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
    pump_all(*g_app, true);
  }
  return any ? YES : NO;
}
@end

@interface QuantaMenuTarget : NSObject {
  std::vector<std::function<void()>> actions_;
}
- (NSInteger)registerAction:(std::function<void()>)fn;
- (void)invoke:(NSMenuItem*)sender;
@end

@implementation QuantaMenuTarget
- (NSInteger)registerAction:(std::function<void()>)fn {
  const NSInteger idx = static_cast<NSInteger>(actions_.size());
  actions_.push_back(std::move(fn));
  return idx;
}

- (void)invoke:(NSMenuItem*)sender {
  const NSInteger idx = [sender tag];
  if (idx < 0 || static_cast<size_t>(idx) >= actions_.size() || !g_app || !g_app->ws) return;
  actions_[static_cast<size_t>(idx)]();
  g_app->dirty = true;
  pump_all(*g_app, true);
}
@end

@interface QuantaApplication : NSApplication
@end

@implementation QuantaApplication
- (void)sendEvent:(NSEvent*)event {
  if (event.type == NSEventTypeKeyDown && ([event modifierFlags] & NSEventModifierFlagCommand) != 0 &&
      g_app && g_app->window && [NSApp keyWindow] == g_app->window) {
    const NSEventModifierFlags mods =
        [event modifierFlags] & NSEventModifierFlagDeviceIndependentFlagsMask;
    const unsigned short kc = [event keyCode];
    // Cmd+M 在非终端聚焦时保留 macOS 最小化窗口习惯；其余 Cmd+热键由编辑器统一调度，
    // 防止 NSMenuItem 的 keyEquivalent 抢走终端复制/粘贴、两段式快捷键或用户自定义按键。
    if (kc == kVK_ANSI_M && (mods & ~NSEventModifierFlagCommand) == 0 && g_app->ws &&
        !g_app->ws->term_focused()) {
      [super sendEvent:event];
      return;
    }
    if (dispatch_key_to_workspace(*g_app, event, true)) return;
  }
  [super sendEvent:event];
}
@end

static void accel_to_macos(const std::string& accel, NSString** eq_out,
                           NSEventModifierFlags* mask_out) {
  *eq_out = @"";
  *mask_out = 0;
  if (accel.empty() || accel.find(' ') != std::string::npos) return;
  NSEventModifierFlags mask = 0;
  std::string token;
  std::vector<std::string> parts;
  for (size_t i = 0; i <= accel.size(); ++i) {
    if (i == accel.size() || accel[i] == '+') {
      if (!token.empty()) parts.push_back(token);
      token.clear();
    } else {
      token.push_back(accel[i]);
    }
  }
  if (parts.empty()) return;
  for (size_t i = 0; i + 1 < parts.size(); ++i) {
    const std::string& m = parts[i];
    if (m == "Ctrl" || m == "Cmd") mask |= NSEventModifierFlagCommand;
    else if (m == "Shift") mask |= NSEventModifierFlagShift;
    else if (m == "Alt") mask |= NSEventModifierFlagOption;
    else return;
  }
  if (mask == 0) return;
  const std::string& key = parts.back();
  if (key.size() == 1) {
    unsigned char ch = static_cast<unsigned char>(key[0]);
    if (ch >= 'A' && ch <= 'Z') ch = static_cast<unsigned char>(ch - 'A' + 'a');
    char buf[2] = {static_cast<char>(ch), '\0'};
    *eq_out = [NSString stringWithUTF8String:buf];
    *mask_out = mask;
  }
}

static void build_native_macos_menu(MacApp& app) {
  if (!app.ws) return;
  app.menu_target = [[QuantaMenuTarget alloc] init];
  NSMenu* main_menu = [[NSMenu alloc] init];

  auto add_action = [&](NSMenu* target_menu, NSString* title, NSString* eq,
                        NSEventModifierFlags mask, std::function<void()> fn) {
    NSMenuItem* item = [[NSMenuItem alloc] initWithTitle:title
                                                 action:@selector(invoke:)
                                          keyEquivalent:eq];
    [item setKeyEquivalentModifierMask:mask];
    [item setTarget:app.menu_target];
    [item setTag:[app.menu_target registerAction:std::move(fn)]];
    [target_menu addItem:item];
    [item release];
  };

  // 第一个应用菜单（Quanta）：收纳关于、偏好设置、隐藏与退出，符合 macOS 菜单规范。
  NSMenuItem* app_item = [[NSMenuItem alloc] init];
  NSMenu* app_menu = [[NSMenu alloc] initWithTitle:@"Quanta"];
  add_action(app_menu, @"关于 Quanta", @"", 0, [&app] { app.ws->show_about(); });
  [app_menu addItem:[NSMenuItem separatorItem]];
  add_action(app_menu, @"设置…", @",", NSEventModifierFlagCommand,
             [&app] { app.ws->show_settings(); });
  [app_menu addItem:[NSMenuItem separatorItem]];
  NSMenuItem* hide_item = [[NSMenuItem alloc] initWithTitle:@"隐藏 Quanta"
                                                     action:@selector(hide:)
                                              keyEquivalent:@"h"];
  [app_menu addItem:hide_item];
  [hide_item release];
  NSMenuItem* hide_others = [[NSMenuItem alloc] initWithTitle:@"隐藏其他"
                                                       action:@selector(hideOtherApplications:)
                                                keyEquivalent:@"h"];
  [hide_others setKeyEquivalentModifierMask:NSEventModifierFlagCommand | NSEventModifierFlagOption];
  [app_menu addItem:hide_others];
  [hide_others release];
  NSMenuItem* show_all = [[NSMenuItem alloc] initWithTitle:@"全部显示"
                                                    action:@selector(unhideAllApplications:)
                                             keyEquivalent:@""];
  [app_menu addItem:show_all];
  [show_all release];
  [app_menu addItem:[NSMenuItem separatorItem]];
  add_action(app_menu, @"退出 Quanta", @"q", NSEventModifierFlagCommand,
             [&app] { app.ws->request_quit(); });
  [app_item setSubmenu:app_menu];
  [main_menu addItem:app_item];
  [app_menu release];
  [app_item release];

  for (const ui::Menu& m : app.ws->menus()) {
    NSString* top_title = [NSString stringWithUTF8String:m.title.c_str()];
    if (!top_title) continue;
    NSMenuItem* top_item = [[NSMenuItem alloc] init];
    NSMenu* sub = [[NSMenu alloc] initWithTitle:top_title];
    for (const ui::MenuEntry& e : m.entries) {
      if (e.separator) {
        [sub addItem:[NSMenuItem separatorItem]];
        continue;
      }
      // 「退出」与「关于」已移入应用主菜单 Quanta 下，避免在文件/帮助里重复。
      if ((m.title == "文件" && e.label == "退出") || (m.title == "帮助" && e.label == "关于")) {
        continue;
      }
      NSString* label = [NSString stringWithUTF8String:e.label.c_str()];
      if (!label) continue;
      NSString* eq = @"";
      NSEventModifierFlags mask = 0;
      accel_to_macos(e.accel, &eq, &mask);
      if (eq.length == 0 && !e.accel.empty()) {
        std::string hint = e.accel;
        for (size_t pos = 0; (pos = hint.find("Ctrl+", pos)) != std::string::npos;) {
          hint.replace(pos, 5, "⌘");
          pos += 3;
        }
        NSString* h = [NSString stringWithUTF8String:hint.c_str()];
        if (h) label = [NSString stringWithFormat:@"%@  (%@)", label, h];
      }
      add_action(sub, label, eq, mask, e.run);
    }
    // 清理因跳过条目而残留在末尾的分隔线。
    while (sub.numberOfItems > 0 && [[sub itemAtIndex:sub.numberOfItems - 1] isSeparatorItem]) {
      [sub removeItemAtIndex:sub.numberOfItems - 1];
    }
    [top_item setSubmenu:sub];
    [main_menu addItem:top_item];
    [sub release];
    [top_item release];
  }

  [NSApp setMainMenu:main_menu];
  [main_menu release];
}

int main(int argc, char** argv) {
  // 从 Finder/Dock 启动的 .app 不会继承终端的 LANG 与 Homebrew PATH，补齐默认 UTF-8 与工具链路径。
  if (const char* lang = std::getenv("LANG"); !lang || !*lang) setenv("LANG", "en_US.UTF-8", 1);
  if (const char* path = std::getenv("PATH")) {
    const std::string p(path);
    if (p.find("/opt/homebrew/bin") == std::string::npos) {
      const std::string next = "/opt/homebrew/bin:/usr/local/bin:" + p;
      setenv("PATH", next.c_str(), 1);
    }
  } else {
    setenv("PATH", "/opt/homebrew/bin:/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin", 1);
  }
  std::setlocale(LC_ALL, "");
  const platform::CliArgs cli = platform::parse_cli_args(argc, argv, QUANTA_VERSION);
  if (cli.exited) return cli.exit_code;

  const ui::Theme theme = ui::resolve_theme(cli.theme_name);
  if (!cli.png_out.empty())
    return platform::render_headless_png(theme, cli.files, cli.png_out, kDefaultW, kDefaultH,
                                         kFontPx);

  @autoreleasepool {
    MacApp app;
    g_app = &app;
    if (::pipe(app.wake_pipe) == 0) {
      const int f0 = ::fcntl(app.wake_pipe[0], F_GETFL, 0);
      if (f0 >= 0) ::fcntl(app.wake_pipe[0], F_SETFL, f0 | O_NONBLOCK);
      const int f1 = ::fcntl(app.wake_pipe[1], F_GETFL, 0);
      if (f1 >= 0) ::fcntl(app.wake_pipe[1], F_SETFL, f1 | O_NONBLOCK);
    }

    app.ws = std::make_unique<ui::Workspace>(theme);
    app.ws->set_native_menu(true);
    platform::bind_workspace_host(*app.ws, app.svc, "Cairo 矢量绘制 + Cocoa 原生窗口",
                                  "xcrun lldb-dap", false);
    app.ws->on_zoom = [&app] {
      const NSRect b = app.view ? app.view.bounds : NSMakeRect(0, 0, kDefaultW, kDefaultH);
      const double sc = app.window ? app.window.backingScaleFactor : 1.0;
      make_device(app, static_cast<int>(b.size.width), static_cast<int>(b.size.height), sc);
    };
    app.ws->on_fullscreen = [&app] {
      if (app.window) [app.window toggleFullScreen:nil];
    };
    app.ws->open_externally = [](const std::string& dir) {
      NSString* ns = [NSString stringWithUTF8String:dir.c_str()];
      if (!ns) return;
      NSURL* url = [NSURL fileURLWithPath:ns isDirectory:YES];
      if (url) [[NSWorkspace sharedWorkspace] openURL:url];
    };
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

    platform::open_initial_workspace(*app.ws, cli.files);
    app.ws->set_clipboard(&app.clipboard);

    [QuantaApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
    build_native_macos_menu(app);

    // 仅在直接运行裸二进制（非 .app 包）时用内嵌图设置图标；.app 包保留 Quanta.icns 高清多分辨率图标。
    if (![[NSBundle mainBundle] objectForInfoDictionaryKey:@"CFBundleIconFile"]) {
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
    }

    const NSRect rect = NSMakeRect(0, 0, kDefaultW, kDefaultH);
    const NSWindowStyleMask style = NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                    NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    app.window = [[NSWindow alloc] initWithContentRect:rect
                                             styleMask:style
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    [app.window setOpaque:YES];
    [app.window setColorSpace:[NSColorSpace sRGBColorSpace]];
    app.win_delegate = [[QuantaWindowDelegate alloc] init];
    [NSApp setDelegate:app.win_delegate];
    [app.window setDelegate:app.win_delegate];
    [app.window center];

    app.view = [[QuantaView alloc] initWithFrame:rect];
    [app.view setWantsLayer:YES];
    [app.view setLayerContentsRedrawPolicy:NSViewLayerContentsRedrawDuringViewResize];
    if (app.view.layer) {
      app.view.layer.opaque = YES;
      app.view.layer.contentsGravity = kCAGravityResize;
    }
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

    // 后台 poll 线程：等主线程真正消费完上一轮输出后再继续 poll，避免 btop/clangd 持续输出
    // 时向 dispatch_get_main_queue() 无限灌入积压块把主线程与点击事件卡死。
    app.poller = std::thread([&app] {
      while (!app.stop_poller.load()) {
        {
          std::unique_lock<std::mutex> lock(app.poll_mu);
          app.poll_cv.wait(lock, [&] { return !app.pump_scheduled || app.stop_poller.load(); });
        }
        if (app.stop_poller.load()) break;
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
          std::lock_guard<std::mutex> lock(app.poll_mu);
          if (!app.pump_scheduled && !app.stop_poller.load()) {
            app.pump_scheduled = true;
            dispatch_async(dispatch_get_main_queue(), ^{
              if (g_app) pump_all(*g_app);
            });
          }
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
    app.poll_cv.notify_all();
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
