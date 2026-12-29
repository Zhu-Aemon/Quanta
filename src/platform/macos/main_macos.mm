#import <AppKit/AppKit.h>
#import <Carbon/Carbon.h>
#import <QuartzCore/QuartzCore.h>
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
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/frame_pacer.h"
#include "core/version.h"
#include "platform/app_host.h"
#include "platform/macos/clipboard_macos.h"
#include "platform/macos/dialogs.h"
#include "platform/macos/macos_menu.h"
#include "platform/macos/macos_surface.h"
#include "platform/remote/ssh_askpass.h"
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

void apply_macos_cursor(int kind) {
  if (kind == 1)
    [[NSCursor resizeLeftRightCursor] set];
  else if (kind == 2)
    [[NSCursor resizeUpDownCursor] set];
  else if (kind == 3)
    [[NSCursor IBeamCursor] set];
  else if (kind == 4)
    [[NSCursor pointingHandCursor] set];
  else
    [[NSCursor arrowCursor] set];
}
}  // namespace

@interface QuantaView : NSView <NSTextInputClient>
@end

@interface QuantaWindowDelegate : NSObject <NSWindowDelegate, NSApplicationDelegate>
@end

struct MacApp {
  NSWindow* window = nil;
  QuantaView* view = nil;
  QuantaWindowDelegate* win_delegate = nil;
  id menu_target = nil;

  platform::MacSurfacePresenter surface;
  std::unique_ptr<ui::Workspace> ws;
  platform::ClipboardMacOS clipboard;
  platform::HostServices svc;
  core::FramePacer pacer;

  std::string last_title;
  int last_cursor = 0;
  bool dirty = true;
  bool interactive_dirty = false;
  bool motion_dirty = false;
  bool presented_this_vsync = false;
  bool wake_armed = false;
  int idle_vsyncs = 0;
  id display_link = nil;
  double last_dl_ts = 0.0;
  bool momentum_os_active = false;
  CFRunLoopObserverRef runloop_observer = nullptr;
  bool mouse_dragging = false;
  double mouse_x = 0;
  double mouse_y = 0;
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
  if (const int rwfd = app.svc.remote_wake_fd(); rwfd >= 0) fds.push_back(rwfd);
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

static void render_frame(MacApp& app);
static void pump_all(MacApp& app, core::FrameUrgency urgency = core::FrameUrgency::Passive);

static void request_interactive_render(MacApp& app) {
  app.dirty = true;
  app.interactive_dirty = true;
  app.idle_vsyncs = 0;
  if (@available(macOS 14.0, *)) {
    CADisplayLink* dl = static_cast<CADisplayLink*>(app.display_link);
    if (dl && dl.paused) {
      app.presented_this_vsync = false;
      dl.paused = NO;
    }
  }
}

static void request_motion_render(MacApp& app) {
  app.dirty = true;
  app.motion_dirty = true;
  app.idle_vsyncs = 0;
  if (@available(macOS 14.0, *)) {
    CADisplayLink* dl = static_cast<CADisplayLink*>(app.display_link);
    if (dl && dl.paused) {
      app.presented_this_vsync = false;
      dl.paused = NO;
    }
  }
}

static void flush_runloop_pass(MacApp& app) {
  if (!app.ws || (!app.dirty && !app.interactive_dirty && !app.motion_dirty)) return;
  if (app.interactive_dirty) {
    if (app.presented_this_vsync && app.display_link) return;
    app.interactive_dirty = false;
    app.motion_dirty = false;
    pump_all(app, core::FrameUrgency::Discrete);
  } else if (app.motion_dirty) {
    if (app.presented_this_vsync && app.display_link) return;
    app.motion_dirty = false;
    pump_all(app, core::FrameUrgency::Motion);
  } else if (app.dirty) {
    pump_all(app, core::FrameUrgency::Passive);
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
      pump_all(*g_app, core::FrameUrgency::Passive);
    }
  });
}

static void render_frame(MacApp& app) {
  if (!app.ws || !app.view) return;
  const double scale = app.window ? app.window.backingScaleFactor : 1.0;
  bool presented = false;
  if (!app.surface.render_and_present(app.view, *app.ws, scale, presented)) {
    app.dirty = true;
    schedule_pacer_wake(app, 4);
    return;
  }
  app.dirty = false;
  if (presented) {
    app.presented_this_vsync = true;
    sync_title(app);
    app.pacer.mark_presented(std::chrono::steady_clock::now());
  }
}

static void pump_all(MacApp& app, core::FrameUrgency urgency) {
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
      app.dirty, urgency, app.ws->has_render_hold(), app.ws->animating(),
      std::chrono::steady_clock::now());
  if (dec.draw_now) {
    render_frame(app);
    if (app.ws->animating()) {
      if (@available(macOS 14.0, *)) {
        CADisplayLink* dl = static_cast<CADisplayLink*>(app.display_link);
        if (dl) {
          if (dl.paused) dl.paused = NO;
        } else {
          schedule_pacer_wake(app, core::FramePacer::kAnimIntervalMs);
        }
      } else {
        schedule_pacer_wake(app, core::FramePacer::kAnimIntervalMs);
      }
    }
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
  out.super = phys_cmd;
  // 终端模式下物理 Ctrl+键直接送 PTY（如 Ctrl+C），Cmd 保留为 super 供复制/粘贴/清行与全局快捷键区分。
  out.ctrl = app.ws->term_focused() ? phys_ctrl : (phys_cmd || phys_ctrl);

  if (allow_ime_bypass && app.ws->term_focused() && phys_ctrl && !phys_cmd && out.code >= 'a' &&
      out.code <= 'z') {
    const char ch = static_cast<char>(out.code - 'a' + 1);
    app.ws->text(std::string_view(&ch, 1));
    request_interactive_render(app);
    return true;
  }

  if (out.key == ui::Key::Unknown && out.code == 0) return false;
  app.ws->key(out);
  const bool eaten = app.ws->take_key_eaten();
  // 特殊功能键（如方向键在 macOS 编码为 U+F700..U+F8FF）已由 ws->key 送往终端/编辑器，
  // 绝不能再落入 ws->text()，否则会在终端命令行末尾拼出不可见 PUA 字符破坏历史导航。
  if (!eaten && out.key == ui::Key::Unknown && !out.ctrl && !phys_cmd && !phys_alt) {
    NSString* chars = [event characters];
    if (chars && chars.length > 0) {
      const unichar uc = [chars characterAtIndex:0];
      if (uc >= 0x20 && uc != 0x7F && !(uc >= 0xF700 && uc <= 0xF8FF)) {
        const char* utf8 = [chars UTF8String];
        if (utf8 && *utf8) app.ws->text(utf8);
      }
    }
  }
  if (app.ws->quit()) {
    if (app.ws->dirty()) std::fprintf(stderr, "有未保存的修改，已丢弃\n");
    stop_app_loop();
    return true;
  }
  request_interactive_render(app);
  return true;
}

@implementation QuantaWindowDelegate
- (BOOL)windowShouldClose:(NSWindow*)sender {
  if (!g_app || !g_app->ws) return YES;
  g_app->ws->request_quit();
  g_app->dirty = true;
  render_frame(*g_app);
  return NO;
}

- (void)windowWillClose:(NSNotification*)notification {
  stop_app_loop();
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication*)sender {
  if (g_app && g_app->ws) {
    g_app->ws->request_quit();
    g_app->dirty = true;
    render_frame(*g_app);
  }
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
  pump_all(*g_app, core::FrameUrgency::Discrete);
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
  bool recreated = false;
  g_app->surface.ensure_device(g_app->view, g_app->ws.get(),
                               static_cast<int>(bounds.size.width),
                               static_cast<int>(bounds.size.height), scale, recreated);
  if (recreated) g_app->pacer.reset();
  g_app->dirty = true;
  render_frame(*g_app);
}

- (void)windowDidChangeBackingProperties:(NSNotification*)notification {
  [self windowDidResize:notification];
}
@end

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
           options:NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                   NSTrackingCursorUpdate | NSTrackingActiveInKeyWindow |
                   NSTrackingInVisibleRect
             owner:self
          userInfo:nil];
  [self addTrackingArea:tracking_area_];
}

- (void)cursorUpdate:(NSEvent*)event {
  (void)event;
  if (!g_app) return;
  apply_macos_cursor(g_app->last_cursor);
}

- (void)mouseEntered:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  const NSEventModifierFlags flags = [event modifierFlags];
  g_app->last_cursor = -1;
  g_app->ws->set_nav_mod((flags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0);
  g_app->ws->mouse_move(p.x, p.y);
  apply_macos_cursor(g_app->last_cursor);
}

- (void)mouseExited:(NSEvent*)event {
  (void)event;
  if (!g_app) return;
  g_app->last_cursor = -1;
  [[NSCursor arrowCursor] set];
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
  request_interactive_render(*g_app);
}

- (void)mouseDragged:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  g_app->mouse_x = p.x;
  g_app->mouse_y = p.y;
  g_app->ws->mouse_move(p.x, p.y);
  request_motion_render(*g_app);
}

- (void)mouseMoved:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  const NSEventModifierFlags flags = [event modifierFlags];
  g_app->ws->set_nav_mod((flags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0);
  g_app->mouse_x = p.x;
  g_app->mouse_y = p.y;
  g_app->ws->mouse_move(p.x, p.y);
  if (g_app->ws->take_move_redraw()) request_motion_render(*g_app);
}

- (void)flagsChanged:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSEventModifierFlags flags = [event modifierFlags];
  g_app->ws->set_nav_mod((flags & (NSEventModifierFlagCommand | NSEventModifierFlagControl)) != 0);
  if (g_app->ws->take_move_redraw()) request_interactive_render(*g_app);
}

- (void)mouseUp:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  g_app->mouse_dragging = false;
  g_app->ws->mouse_up(p.x, p.y);
  request_interactive_render(*g_app);
}

- (void)rightMouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSPoint p = [self viewPoint:event];
  g_app->ws->right_click(p.x, p.y);
  request_interactive_render(*g_app);
}

- (void)otherMouseDown:(NSEvent*)event {
  if (!g_app || !g_app->ws || [event buttonNumber] != 2) return;
  const NSPoint p = [self viewPoint:event];
  g_app->ws->middle_click(p.x, p.y);
  request_interactive_render(*g_app);
}

- (void)scrollWheel:(NSEvent*)event {
  if (!g_app || !g_app->ws) return;
  const NSEventPhase phase = [event phase];
  const NSEventPhase mphase = [event momentumPhase];
  if (phase == NSEventPhaseBegan) g_app->ws->reset_scroll_accum();
  if (mphase == NSEventPhaseBegan || mphase == NSEventPhaseChanged) {
    g_app->momentum_os_active = true;
  } else if (mphase == NSEventPhaseEnded || mphase == NSEventPhaseCancelled ||
             phase == NSEventPhaseMayBegin || phase == NSEventPhaseBegan ||
             phase == NSEventPhaseChanged) {
    g_app->momentum_os_active = false;
  }
  const NSPoint p = [self viewPoint:event];
  const NSEventModifierFlags flags = [event modifierFlags];
  const bool shift = (flags & NSEventModifierFlagShift) != 0;
  const double dy = [event scrollingDeltaY];
  const double dx = [event scrollingDeltaX];
  // 触控板精准滚动与惯性（momentumPhase）直接转成连续亚行偏移（precise=true），
  // 全程 1:1 跟随系统动量流，不误触弹簧也不拼接第二套曲线。
  bool scrolled = false;
  if ([event hasPreciseScrollingDeltas]) {
    const double lh = g_app->surface.current_line_height();
    // 纵向触控板滚动时总是伴随极小的横向手指微漂移；屏蔽它避免不断触发水平滚动而废掉 scroll_copy。
    const bool ignore_micro_dx =
        !shift && std::abs(dy) >= std::abs(dx) * 2.5 && std::abs(dx) < 4.0;
    if (std::abs(dy) > 1e-4) {
      g_app->ws->scroll_at(p.x, p.y, -dy / lh, shift, shift, true);
      scrolled = true;
    }
    if (!ignore_micro_dx && std::abs(dx) > 1e-4) {
      g_app->ws->scroll_at(p.x, p.y, -dx / (lh * 2.0), true, false, true);
      scrolled = true;
    }
  } else {
    g_app->momentum_os_active = false;
    if (std::abs(dy) > 0.01) {
      g_app->ws->scroll_at(p.x, p.y, dy > 0 ? -3.0 : 3.0, shift, shift);
      scrolled = true;
    }
    if (std::abs(dx) > 0.01) {
      g_app->ws->scroll_at(p.x, p.y, dx > 0 ? -3.0 : 3.0, true, false);
      scrolled = true;
    }
  }
  // 不在回调里同步直画：只标脏并交给 RunLoop BeforeWaiting + CADisplayLink 对齐硬件 VSync 出帧。
  if (scrolled) request_interactive_render(*g_app);
}

- (void)onDisplayLink:(id)sender {
  if (!g_app) return;
  g_app->presented_this_vsync = false;
  if (@available(macOS 14.0, *)) {
    CADisplayLink* dl = static_cast<CADisplayLink*>(sender);
    const double ts = dl.timestamp;
    if (g_app->last_dl_ts > 0.0 && ts > g_app->last_dl_ts) {
      const double dt_ms = std::clamp((ts - g_app->last_dl_ts) * 1000.0, 2.0, 60.0);
      if (g_app->ws && g_app->ws->animating()) g_app->ws->set_anim_dt_ms(dt_ms);
    }
    g_app->last_dl_ts = ts;
  }
  if (g_app->ws && g_app->ws->animating()) {
    g_app->dirty = true;
    g_app->interactive_dirty = true;
  }
  if (g_app->dirty || g_app->interactive_dirty || g_app->motion_dirty ||
      g_app->pacer.motion_pending()) {
    const core::FrameUrgency urg = g_app->interactive_dirty
                                       ? core::FrameUrgency::Discrete
                                       : (g_app->motion_dirty ? core::FrameUrgency::Motion
                                                              : core::FrameUrgency::Passive);
    g_app->interactive_dirty = false;
    g_app->motion_dirty = false;
    pump_all(*g_app, urg);
    g_app->idle_vsyncs = 0;
  } else if (!g_app->momentum_os_active &&
             (!g_app->ws || (!g_app->ws->animating() && !g_app->pacer.has_pending()))) {
    if (++g_app->idle_vsyncs >= 3) {
      if (@available(macOS 14.0, *)) {
        static_cast<CADisplayLink*>(sender).paused = YES;
        g_app->last_dl_ts = 0.0;
      }
    }
  }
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
  ui::KeyEvent probe;
  probe.code = code_from_event(event);
  probe.shift = (flags & NSEventModifierFlagShift) != 0;
  if (probe.code != 0) {
    g_app->ws->key(probe);
    if (g_app->ws->take_key_eaten()) {
      request_interactive_render(*g_app);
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
  request_interactive_render(*g_app);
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
  request_interactive_render(*g_app);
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
  const NSRect view_rc =
      NSMakeRect(x, std::max(0.0, self.bounds.size.height - y), 1, std::max(1, h));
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
    pump_all(*g_app, core::FrameUrgency::Discrete);
  }
  return any ? YES : NO;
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
    // Cmd+M 在非终端聚焦时保留 macOS 最小化窗口习惯；其余 Cmd+热键由编辑器统一调度。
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

int main(int argc, char** argv) {
  if (const auto ask_rc = platform::maybe_run_ssh_askpass_helper(argc, argv)) return *ask_rc;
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
  const platform::CliArgs cli = platform::parse_cli_args(argc, argv, core::app_version());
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

    app.svc.self_exe_path = platform::current_executable_path(argc > 0 ? argv[0] : nullptr);
    app.svc.on_remote_wake = [&app] {
      // 只在主队列触发泵循环，绝不在 SSH reader_thread 里直接读 app.ws / app.svc.shells。
      std::lock_guard<std::mutex> lock(app.poll_mu);
      if (!app.pump_scheduled && !app.stop_poller.load()) {
        app.pump_scheduled = true;
        dispatch_async(dispatch_get_main_queue(), ^{
          if (g_app) pump_all(*g_app);
        });
      }
    };
    app.ws = std::make_unique<ui::Workspace>(theme);
    app.ws->set_native_menu(true);
    platform::bind_workspace_host(*app.ws, app.svc, "Cairo 矢量绘制 + Cocoa 原生窗口",
                                  "xcrun lldb-dap", false);
    app.ws->on_zoom = [&app] {
      const NSRect b = app.view ? app.view.bounds : NSMakeRect(0, 0, kDefaultW, kDefaultH);
      const double sc = app.window ? app.window.backingScaleFactor : 1.0;
      bool recreated = false;
      app.surface.ensure_device(app.view, app.ws.get(), static_cast<int>(b.size.width),
                                static_cast<int>(b.size.height), sc, recreated);
      if (recreated) app.pacer.reset();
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
    app.menu_target = platform::build_native_macos_menu(*app.ws, [&app] {
      app.dirty = true;
      pump_all(app, core::FrameUrgency::Discrete);
    });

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
      apply_macos_cursor(kind);
    };

    sync_title(app);
    [app.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];

    bool recreated = false;
    app.surface.ensure_device(app.view, app.ws.get(), kDefaultW, kDefaultH,
                              app.window.backingScaleFactor, recreated);
    render_frame(app);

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

    if (@available(macOS 14.0, *)) {
      CADisplayLink* dl = [app.view displayLinkWithTarget:app.view selector:@selector(onDisplayLink:)];
      dl.paused = YES;
      [dl addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSRunLoopCommonModes];
      app.display_link = [dl retain];
    }
    CFRunLoopObserverContext obs_ctx{};
    app.runloop_observer = CFRunLoopObserverCreate(
        kCFAllocatorDefault, kCFRunLoopBeforeWaiting, true, 0,
        [](CFRunLoopObserverRef, CFRunLoopActivity, void*) {
          if (g_app) flush_runloop_pass(*g_app);
        },
        &obs_ctx);
    if (app.runloop_observer) {
      CFRunLoopAddObserver(CFRunLoopGetMain(), app.runloop_observer, kCFRunLoopCommonModes);
    }

    NSTimer* timer = [NSTimer scheduledTimerWithTimeInterval:0.15
                                                     repeats:YES
                                                       block:^(NSTimer*) {
                                                         if (g_app) pump_all(*g_app);
                                                       }];
    [NSApp run];
    [timer invalidate];

    if (app.runloop_observer) {
      CFRunLoopRemoveObserver(CFRunLoopGetMain(), app.runloop_observer, kCFRunLoopCommonModes);
      CFRunLoopObserverInvalidate(app.runloop_observer);
      CFRelease(app.runloop_observer);
      app.runloop_observer = nullptr;
    }
    if (@available(macOS 14.0, *)) {
      CADisplayLink* dl = static_cast<CADisplayLink*>(app.display_link);
      [dl invalidate];
      [dl release];
      app.display_link = nil;
    }

    app.stop_poller.store(true);
    app.poll_cv.notify_all();
    if (app.wake_pipe[1] >= 0) {
      const char b = 1;
      (void)::write(app.wake_pipe[1], &b, 1);
    }
    if (app.poller.joinable()) app.poller.join();
    // 先释放工作区与远端会话的后台线程，确保在 MacApp 成员（如 poll_mu）析构前全部 join 结束。
    app.ws.reset();
    app.svc.shutdown();
    if (app.wake_pipe[0] >= 0) ::close(app.wake_pipe[0]);
    if (app.wake_pipe[1] >= 0) ::close(app.wake_pipe[1]);
    app.surface.teardown_device(app.view);
    if (app.menu_target) {
      [app.menu_target release];
      app.menu_target = nil;
    }
    g_app = nullptr;
  }
  return 0;
}
