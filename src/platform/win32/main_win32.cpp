#include <windows.h>
#include <windowsx.h>
#include <dwmapi.h>
#include <imm.h>
#include <shobjidl.h>

#include <cairo.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <clocale>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#include "core/frame_pacer.h"
#include "core/shell.h"
#include "core/version.h"
#include "platform/app_host.h"
#include "platform/pdf.h"
#include "platform/encoding.h"
#include "platform/exec.h"
#include "platform/path_alias.h"
#include "platform/file_ops.h"
#include "platform/ports.h"
#include "platform/process.h"
#include "platform/remote/ssh_askpass.h"
#include "platform/shell.h"
#include "platform/subprocess.h"
#include "platform/tcp.h"
#include "platform/win32/clipboard_win32.h"
#include "platform/win32/dialogs.h"
#include "platform/win32/drop_files.h"
#include "platform/win32/quanta_rc.h"
#include "platform/win32/win32_surface.h"
#include "ui/keys.h"
#include "ui/theme.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"

namespace {

constexpr int kFontPx = 15;
constexpr int kDefaultW = 1280;
constexpr int kDefaultH = 860;
// Windows 10 的 DWM 不支持逐窗口标题栏取色，只能在普通窗口内自绘标题栏，才能让标题栏颜色跟随主题。
constexpr int kTitleBarH = 32;
constexpr int kTitleButtonW = 46;

std::string to_utf8(const std::wstring& w) {
  if (w.empty()) return {};
  const int n = ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr,
                                      nullptr);
  std::string out(static_cast<size_t>(n), '\0');
  ::WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), n, nullptr, nullptr);
  return out;
}

std::wstring to_wide(const std::string& utf8) {
  if (utf8.empty()) return {};
  const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
  std::wstring out(static_cast<size_t>(n), L'\0');
  ::MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), n);
  return out;
}

/// 与 X11 版一一对应的按键映射：虚拟键 → ui::Key。
ui::Key key_from_vk(WPARAM vk) {
  switch (vk) {
    case VK_LEFT: return ui::Key::Left;
    case VK_RIGHT: return ui::Key::Right;
    case VK_UP: return ui::Key::Up;
    case VK_DOWN: return ui::Key::Down;
    case VK_HOME: return ui::Key::Home;
    case VK_END: return ui::Key::End;
    case VK_PRIOR: return ui::Key::PageUp;
    case VK_NEXT: return ui::Key::PageDown;
    case VK_BACK: return ui::Key::Backspace;
    case VK_DELETE: return ui::Key::Delete;
    case VK_RETURN: return ui::Key::Enter;
    case VK_TAB: return ui::Key::Tab;
    case VK_ESCAPE: return ui::Key::Escape;
    case VK_F1: return ui::Key::F1;
    case VK_F2: return ui::Key::F2;
    case VK_F3: return ui::Key::F3;
    case VK_F5: return ui::Key::F5;
    case VK_F6: return ui::Key::F6;
  case VK_F7: return ui::Key::F7;
    case VK_F8: return ui::Key::F8;
    case VK_F9: return ui::Key::F9;
    case VK_F10: return ui::Key::F10;
    case VK_F11: return ui::Key::F11;
    case VK_F12: return ui::Key::F12;
    default: return ui::Key::Unknown;
  }
}

/// Ctrl+S 这类快捷键只认「字母/数字/符号键」，用虚拟键换算成小写字符。
char code_from_vk(WPARAM vk) {
  if (vk >= 'A' && vk <= 'Z') return static_cast<char>('a' + (vk - 'A'));
  if (vk >= '0' && vk <= '9') return static_cast<char>(vk);
  switch (vk) {
    case VK_OEM_3: return '`';
    case VK_OEM_2: return '/';
    case VK_OEM_MINUS: return '-';
    case VK_OEM_PLUS: return '=';
    case VK_OEM_4: return '[';
    case VK_OEM_6: return ']';
    case VK_OEM_5: return '\\';
    case VK_OEM_1: return ';';
    case VK_OEM_7: return '\'';
    case VK_OEM_COMMA: return ',';
    case VK_OEM_PERIOD: return '.';
    case VK_SPACE: return ' ';
    default: return 0;
  }
}

bool is_modifier_vk(WPARAM vk) {
  switch (vk) {
    case VK_SHIFT: case VK_LSHIFT: case VK_RSHIFT:
    case VK_CONTROL: case VK_LCONTROL: case VK_RCONTROL:
    case VK_MENU: case VK_LMENU: case VK_RMENU:
    case VK_LWIN: case VK_RWIN:
    case VK_CAPITAL: case VK_NUMLOCK: case VK_SCROLL:
      return true;
    default:
      return false;
  }
}

struct App {
  HWND hwnd = nullptr;
  platform::Win32SurfacePresenter surf;
  std::unique_ptr<ui::Workspace> ws;
  platform::ClipboardWin32 clipboard;
  platform::HostServices svc;
  core::FramePacer pacer;
  bool fullscreen = false;
  bool dirty = true;
  bool interactive_dirty = false;
  bool motion_dirty = false;
  bool window_active = true;
  HICON app_icon = nullptr;
  HFONT title_font = nullptr;
  int titlebar_hot = -1;      // 0 最小化 / 1 最大化 / 2 关闭 / -1 无
  int titlebar_pressed = -1;
  double refresh_hz = 60.0;
  HMONITOR last_monitor = nullptr;
  std::string last_title;
  // 鼠标位置先记下来，主循环每帧只处理最新一次：拖动时消息以 1kHz 到达，
  // 每条都触发重绘（1.9ms/帧）会把界面拖到卡死。
  double mouse_x = -1;
  double mouse_y = -1;
  bool mouse_moved = false;
  bool mouse_dragging = false;
  int cursor_kind = 0;
  // Windows 在 Alt+Shift 切输入法时会先合成一次 Shift 抬起，导致紧接着的
  // Shift+Alt+方向键被当成 Alt+方向键。这里在 Alt 还按着时先记住 Shift。
  bool shift_latched = false;
};

void teardown_device(App& app) {
  app.surf.teardown_device();
}

void make_device(App& app, int width, int height) {
  if (!app.ws) return;
  app.surf.make_device(app.hwnd, *app.ws, width, height);
  app.pacer.reset();
}

void paint_titlebar(App& app);

void render(App& app) {
  if (!app.ws) return;
  if (app.surf.render(*app.ws)) app.pacer.mark_presented(std::chrono::steady_clock::now());
  // 工作区只负责内容区；标题栏用 GDI 直接画在窗口 DC 上（位于 Workspace 上方，不进入 DIB）。
  paint_titlebar(app);
}

void set_title(App& app, const std::string& text) {
  if (text == app.last_title) return;
  app.last_title = text;
  ::SetWindowTextW(app.hwnd, to_wide(text).c_str());
}

/// 让 Win32 原生标题栏跟随 Quanta 主题：Win11 用 DWMWA_CAPTION_COLOR/TEXT_COLOR 精确取主题色，
/// Win10 至少通过沉浸式深色模式切换亮暗；不修改系统全局设置，只作用于本窗口。
void apply_titlebar_theme(HWND hwnd, const ui::Theme& t) {
  if (!hwnd) return;
  auto rgb = [](const ui::Color& c) {
    return RGB(static_cast<BYTE>(std::lround(std::clamp(c.r, 0.0, 1.0) * 255.0)),
               static_cast<BYTE>(std::lround(std::clamp(c.g, 0.0, 1.0) * 255.0)),
               static_cast<BYTE>(std::lround(std::clamp(c.b, 0.0, 1.0) * 255.0)));
  };
  const BOOL dark = ui::is_light_theme(t) ? FALSE : TRUE;
  // 20 = Win10 20H1+ / Win11；19 = 更早的 Win10 1809/1909；失败时系统会忽略。
  (void)::DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
  (void)::DwmSetWindowAttribute(hwnd, 19, &dark, sizeof(dark));
  const COLORREF caption = rgb(t.window);
  const COLORREF text = rgb(t.text_primary);
  const COLORREF border = rgb(t.border);
  (void)::DwmSetWindowAttribute(hwnd, 35, &caption, sizeof(caption));  // DWMWA_CAPTION_COLOR
  (void)::DwmSetWindowAttribute(hwnd, 36, &text, sizeof(text));        // DWMWA_TEXT_COLOR
  (void)::DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));    // DWMWA_BORDER_COLOR
  // 部分 Win10/11 版本改属性后不会主动重绘非客户区，SWP_FRAMECHANGED 让标题栏立即刷新。
  ::SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

COLORREF title_colorref(const ui::Color& c) {
  return RGB(static_cast<BYTE>(std::lround(std::clamp(c.r, 0.0, 1.0) * 255.0)),
             static_cast<BYTE>(std::lround(std::clamp(c.g, 0.0, 1.0) * 255.0)),
             static_cast<BYTE>(std::lround(std::clamp(c.b, 0.0, 1.0) * 255.0)));
}

/// 命中自绘标题栏上的按钮；返回 0=最小化 1=最大化/还原 2=关闭，-1=非按钮。
int titlebar_button_at(const App& app, int x, int y) {
  if (!app.hwnd || y < 0 || y >= kTitleBarH) return -1;
  RECT rc{};
  ::GetClientRect(app.hwnd, &rc);
  for (int i = 0; i < 3; ++i) {
    const int left = rc.right - (3 - i) * kTitleButtonW;
    if (x >= left && x < left + kTitleButtonW) return i;
  }
  return -1;
}

void paint_titlebar(App& app) {
  if (!app.hwnd || app.fullscreen) return;
  RECT rc{};
  ::GetClientRect(app.hwnd, &rc);
  const int w = rc.right;
  if (w <= 0) return;
  HDC dc = ::GetDC(app.hwnd);
  if (!dc) return;
  const ui::Theme& t = app.ws->theme();
  const bool active = app.window_active;
  auto fill = [&](const RECT& r, const ui::Color& c) {
    HBRUSH brush = ::CreateSolidBrush(title_colorref(c));
    if (brush) {
      ::FillRect(dc, &r, brush);
      ::DeleteObject(brush);
    }
  };
  fill(RECT{0, 0, w, kTitleBarH}, t.window);
  fill(RECT{0, kTitleBarH - 1, w, kTitleBarH}, t.hairline);
  if (app.app_icon)
    ::DrawIconEx(dc, 10, (kTitleBarH - 16) / 2, app.app_icon, 16, 16, 0, nullptr, DI_NORMAL);

  RECT buttons[3]{};
  for (int i = 0; i < 3; ++i) {
    const int left = w - (3 - i) * kTitleButtonW;
    buttons[i] = RECT{left, 0, left + kTitleButtonW, kTitleBarH};
    if (app.titlebar_hot == i) {
      const ui::Color hover =
          i == 2 ? ui::Color::hex(0xE81123) : (app.titlebar_pressed == i ? t.panel : t.elevated);
      fill(buttons[i], hover);
    }
  }

  HFONT old_font = app.title_font ? static_cast<HFONT>(::SelectObject(dc, app.title_font)) : nullptr;
  ::SetBkMode(dc, TRANSPARENT);
  ::SetTextColor(dc, title_colorref(active ? t.text_primary : t.text_tertiary));
  RECT tr{10 + 16 + 8, 0, w - 3 * kTitleButtonW - 8, kTitleBarH};
  if (tr.right > tr.left) {
    const std::wstring title = to_wide(app.last_title);
    ::DrawTextW(dc, title.c_str(), -1, &tr,
                DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
  }

  for (int i = 0; i < 3; ++i) {
    const bool hot = app.titlebar_hot == i;
    ui::Color fg = hot && i == 2 ? ui::Color{1, 1, 1, 1}
                                 : (active ? t.text_primary : t.text_tertiary);
    HPEN pen = ::CreatePen(PS_SOLID, 1, title_colorref(fg));
    HGDIOBJ old_pen = pen ? ::SelectObject(dc, pen) : nullptr;
    HGDIOBJ old_brush = ::SelectObject(dc, ::GetStockObject(NULL_BRUSH));
    const int cx = (buttons[i].left + buttons[i].right) / 2;
    const int cy = kTitleBarH / 2;
    if (i == 0) {
      ::MoveToEx(dc, cx - 5, cy, nullptr);
      ::LineTo(dc, cx + 6, cy);
    } else if (i == 1) {
      if (::IsZoomed(app.hwnd)) {
        ::Rectangle(dc, cx - 4, cy - 3, cx + 5, cy + 6);
        ::MoveToEx(dc, cx - 2, cy - 5, nullptr);
        ::LineTo(dc, cx + 6, cy - 5);
        ::LineTo(dc, cx + 6, cy + 3);
      } else {
        ::Rectangle(dc, cx - 5, cy - 5, cx + 6, cy + 6);
      }
    } else {
      ::MoveToEx(dc, cx - 5, cy - 5, nullptr);
      ::LineTo(dc, cx + 6, cy + 6);
      ::MoveToEx(dc, cx + 5, cy - 5, nullptr);
      ::LineTo(dc, cx - 6, cy + 6);
    }
    if (old_brush) ::SelectObject(dc, old_brush);
    if (old_pen) ::SelectObject(dc, old_pen);
    if (pen) ::DeleteObject(pen);
  }
  if (old_font) ::SelectObject(dc, old_font);
  ::ReleaseDC(app.hwnd, dc);
}

LPCWSTR cursor_name(int kind) {
  return kind == 1 ? reinterpret_cast<LPCWSTR>(IDC_SIZEWE)
         : kind == 2 ? reinterpret_cast<LPCWSTR>(IDC_SIZENS)
         : kind == 3 ? reinterpret_cast<LPCWSTR>(IDC_IBEAM)
         : kind == 4 ? reinterpret_cast<LPCWSTR>(IDC_HAND)
                     : reinterpret_cast<LPCWSTR>(IDC_ARROW);
}

/// 发布包里 assets 与可执行文件同级；源码树里没有就沿用编译期路径。
void locate_assets() {
  if (const char* env = std::getenv("QUANTA_ASSET_DIR"); env && *env) return;
  wchar_t exe[MAX_PATH] = {};
  if (::GetModuleFileNameW(nullptr, exe, MAX_PATH) == 0) return;
  std::filesystem::path dir = std::filesystem::path(exe).parent_path();
  for (const auto& cand : {dir / "assets", dir / ".." / "assets"}) {
    std::error_code ec;
    if (std::filesystem::exists(cand / "fonts" / "QuantaIcons.ttf", ec)) {
      const std::string utf8 = to_utf8(cand.lexically_normal().wstring());
      _putenv_s("QUANTA_ASSET_DIR", utf8.c_str());
      return;
    }
  }
}

void handle_key(App& app, WPARAM vk, bool ctrl, bool shift, bool alt) {
  if (is_modifier_vk(vk)) return;

  ui::KeyEvent out;
  out.key = key_from_vk(vk);
  out.code = code_from_vk(vk);
  out.ctrl = ctrl;
  out.shift = shift;
  out.alt = alt;

  app.ws->key(out);
  // 字母键的具体字符交给 WM_CHAR（那条路带输入法和键盘布局），这里只负责非字符组合
  app.dirty = true;
}

/// WM_CHAR 拿到的已经是 UTF-16，转成 UTF-8 交给编辑器。
void handle_char(App& app, WPARAM ch) {
  if (ch < 0x20 || ch == 0x7F) return;
  wchar_t buf[2] = {static_cast<wchar_t>(ch), L'\0'};
  // 代理对：高位单独到达时先缓存，等低位配对
  static wchar_t high = 0;
  if (ch >= 0xD800 && ch <= 0xDBFF) {
    high = static_cast<wchar_t>(ch);
    return;
  }
  if (ch >= 0xDC00 && ch <= 0xDFFF && high != 0) {
    buf[0] = high;
    buf[1] = static_cast<wchar_t>(ch);
    high = 0;
    app.ws->text(to_utf8(std::wstring(buf, 2)));
    app.dirty = true;
    return;
  }
  high = 0;
  app.ws->text(to_utf8(std::wstring(buf, 1)));
  app.dirty = true;
}

void update_ime_position(App& app) {
  int x = 0, y = 0, h = 0;
  if (!app.ws || !app.ws->ime_caret_rect(x, y, h)) return;
  (void)h;
  HIMC context = ::ImmGetContext(app.hwnd);
  if (!context) return;
  // Workspace 坐标原点在自绘标题栏下方；IME 候选框需要窗口客户区坐标。
  const int title_h = app.fullscreen ? 0 : kTitleBarH;
  COMPOSITIONFORM comp{};
  comp.dwStyle = CFS_POINT;
  comp.ptCurrentPos = POINT{x, y + title_h};
  ::ImmSetCompositionWindow(context, &comp);
  CANDIDATEFORM cand{};
  cand.dwIndex = 0;
  cand.dwStyle = CFS_CANDIDATEPOS;
  cand.ptCurrentPos = POINT{x, y + title_h};
  ::ImmSetCandidateWindow(context, &cand);
  ::ImmReleaseContext(app.hwnd, context);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (msg == WM_ERASEBKGND) return 1;
  // 这两个消息在 CreateWindow 期间（GWLP_USERDATA 尚未写入）就会到达，不能依赖 App*。
  if (msg == WM_NCCALCSIZE && wparam) {
    // 去掉系统标题栏/边框的非客户区，客户区覆盖整窗，由 Quanta 自绘主题标题栏。
    // 最大化时窗口矩形比工作区大一圈边框，收回到显示器工作区，避免标题栏与内容被裁掉。
    auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lparam);
    if (::IsZoomed(hwnd)) {
      MONITORINFO mi{};
      mi.cbSize = sizeof(mi);
      if (::GetMonitorInfoW(::MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &mi))
        params->rgrc[0] = mi.rcWork;
    }
    return 0;
  }
  if (msg == WM_NCHITTEST) {
    POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
    ::ScreenToClient(hwnd, &pt);
    RECT rc{};
    ::GetClientRect(hwnd, &rc);
    if (!::IsZoomed(hwnd)) {
      constexpr int kResizeBorder = 6;
      const bool left = pt.x < kResizeBorder;
      const bool right = pt.x >= rc.right - kResizeBorder;
      const bool top = pt.y < kResizeBorder;
      const bool bottom = pt.y >= rc.bottom - kResizeBorder;
      if (top && left) return HTTOPLEFT;
      if (top && right) return HTTOPRIGHT;
      if (bottom && left) return HTBOTTOMLEFT;
      if (bottom && right) return HTBOTTOMRIGHT;
      if (left) return HTLEFT;
      if (right) return HTRIGHT;
      if (top) return HTTOP;
      if (bottom) return HTBOTTOM;
    }
    return HTCLIENT;
  }
  App* app = reinterpret_cast<App*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_CREATE) return 0;
  if (app == nullptr) return ::DefWindowProcW(hwnd, msg, wparam, lparam);

  switch (msg) {
    case WM_NCACTIVATE:
      app->dirty = true;
      return TRUE;
    case WM_DROPFILES: {
      HDROP drop = reinterpret_cast<HDROP>(wparam);
      const std::vector<std::wstring> dropped = platform::query_dropped_files(drop);
      for (const std::wstring& wide : dropped) {
        const std::string path = to_utf8(wide);
        try {
          app->ws->open_dropped_path(path, dropped.size() == 1);
        } catch (const std::exception& e) {
          app->ws->notify("拖放打开失败：" + path + "；" + e.what());
        }
      }
      ::DragFinish(drop);
      app->dirty = true;
      return 0;
    }
    case WM_CLOSE:
      app->ws->request_quit();  // 无论是否有未保存改动，都由 Workspace 弹确认菜单
      app->dirty = true;        // 非输入消息也必须立即显示确认菜单
      return 0;
    case WM_ACTIVATE:
      app->window_active = LOWORD(wparam) != WA_INACTIVE;
      app->dirty = true;
      break;
    case WM_SIZE:
      if (LOWORD(lparam) > 0 && HIWORD(lparam) > 0) {
        // make_device 收到的是含自绘标题栏的窗口客户区尺寸，SurfaceHost 负责把 Workspace 高度减去标题栏。
        make_device(*app, LOWORD(lparam), HIWORD(lparam));
        app->dirty = true;
      }
      return 0;
    case WM_MOUSELEAVE:
      if (app->titlebar_hot != -1) {
        app->titlebar_hot = -1;
        app->dirty = true;
      }
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      ::BeginPaint(hwnd, &ps);
      ::EndPaint(hwnd, &ps);
      app->dirty = true;
      return 0;
    }
    case WM_MOUSEMOVE: {
      // 只记录，不立即重绘：主循环每帧取最新位置处理一次
      app->ws->set_nav_mod((wparam & MK_CONTROL) != 0);
      const int raw_x = GET_X_LPARAM(lparam);
      const int raw_y = GET_Y_LPARAM(lparam);
      const int title_top = app->fullscreen ? 0 : kTitleBarH;
      int hot = -1;
      if (raw_y < title_top) {
        const int hit = titlebar_button_at(*app, raw_x, raw_y);
        if (app->titlebar_pressed >= 0) hot = hit == app->titlebar_pressed ? hit : -1;
        else hot = hit;
        TRACKMOUSEEVENT tme{};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        ::TrackMouseEvent(&tme);
        ::SetCursor(::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
      }
      if (hot != app->titlebar_hot) {
        app->titlebar_hot = hot;
        app->dirty = true;
      }
      app->mouse_x = static_cast<double>(raw_x);
      app->mouse_y = static_cast<double>(raw_y - title_top);
      app->mouse_moved = true;
      return 0;
    }
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN: {
      ::SetFocus(hwnd);
      const int raw_x = GET_X_LPARAM(lparam);
      const int raw_y = GET_Y_LPARAM(lparam);
      const int title_top = app->fullscreen ? 0 : kTitleBarH;
      if (raw_y >= 0 && raw_y < title_top) {
        if (msg == WM_RBUTTONDOWN) {
          ::SetForegroundWindow(hwnd);
          if (HMENU menu = ::GetSystemMenu(hwnd, FALSE)) {
            POINT pt{raw_x, raw_y};
            ::ClientToScreen(hwnd, &pt);
            const int cmd = ::TrackPopupMenu(
                menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_LEFTALIGN, pt.x, pt.y, 0, hwnd, nullptr);
            if (cmd) ::PostMessageW(hwnd, WM_SYSCOMMAND, static_cast<WPARAM>(cmd), 0);
          }
          return 0;
        }
        if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK) {
          const int hit = titlebar_button_at(*app, raw_x, raw_y);
          if (hit >= 0) {
            app->titlebar_pressed = hit;
            app->titlebar_hot = hit;
            ::SetCapture(hwnd);
            app->dirty = true;
            return 0;
          }
          if (msg == WM_LBUTTONDBLCLK) {
            ::ShowWindow(hwnd, ::IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
            app->dirty = true;
            return 0;
          }
          app->titlebar_pressed = -1;
          app->titlebar_hot = -1;
          app->dirty = true;
          ::ReleaseCapture();
          ::SendMessageW(hwnd, WM_NCLBUTTONDOWN, HTCAPTION, lparam);
          return 0;
        }
        return 0;
      }
      const double x = static_cast<double>(raw_x);
      const double y = static_cast<double>(raw_y - title_top);
      const bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
      const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
      const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
      if (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONDBLCLK)
        app->ws->mouse_down(x, y, shift, alt, ctrl, msg == WM_LBUTTONDBLCLK);
      else if (msg == WM_RBUTTONDOWN)
        app->ws->right_click(x, y);
      else
        app->ws->middle_click(x, y);
      ::SetCapture(hwnd);
      app->mouse_dragging = true;  // 拖动期间鼠标位置按帧合并处理
      app->dirty = true;
      return 0;
    }
    case WM_LBUTTONUP:
    case WM_RBUTTONUP:
    case WM_MBUTTONUP: {
      if (msg == WM_LBUTTONUP && app->titlebar_pressed >= 0) {
        const int pressed = app->titlebar_pressed;
        const int hit = titlebar_button_at(*app, GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam));
        app->titlebar_pressed = -1;
        app->titlebar_hot = hit >= 0 ? hit : -1;
        ::ReleaseCapture();
        if (hit == pressed) {
          if (pressed == 0) {
            ::ShowWindow(hwnd, SW_MINIMIZE);
          } else if (pressed == 1) {
            ::ShowWindow(hwnd, ::IsZoomed(hwnd) ? SW_RESTORE : SW_MAXIMIZE);
          } else if (pressed == 2) {
            ::PostMessageW(hwnd, WM_CLOSE, 0, 0);
          }
        }
        app->dirty = true;
        return 0;
      }
      const int title_top = app->fullscreen ? 0 : kTitleBarH;
      if (msg == WM_LBUTTONUP) {
        const int raw_y = GET_Y_LPARAM(lparam);
        if (raw_y >= 0 && raw_y < title_top) return 0;
        app->ws->mouse_up(static_cast<double>(GET_X_LPARAM(lparam)),
                          static_cast<double>(raw_y - title_top));
      }
      ::ReleaseCapture();
      app->mouse_dragging = false;
      app->dirty = true;
      return 0;
    }
    case WM_MOUSEWHEEL: {
      const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
      // WM_MOUSEWHEEL 的坐标是屏幕坐标；滚动要按“鼠标下面那个面板”分派，
      // 不能依赖上一次 WM_MOUSEMOVE 留下的位置。
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ::ScreenToClient(hwnd, &pt);
      const int title_top = app->fullscreen ? 0 : kTitleBarH;
      if (pt.y >= 0 && pt.y < title_top) return 0;
      const double wy = static_cast<double>(pt.y - title_top);
      if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0)
        app->ws->zoom(delta > 0 ? 1 : -1);
      else if ((::GetKeyState(VK_SHIFT) & 0x8000) != 0)
        app->ws->scroll_at(pt.x, wy, delta > 0 ? -3 : 3, true, true);
      else
        app->ws->scroll_at(pt.x, wy, delta > 0 ? -3 : 3);
      app->dirty = true;
      return 0;
    }
    case WM_KEYUP:
    case WM_SYSKEYUP:
      if (wparam == VK_MENU) {
        app->shift_latched = false;
      } else if (wparam == VK_SHIFT && (::GetKeyState(VK_MENU) & 0x8000) == 0) {
        app->shift_latched = false;
      } else if (wparam == VK_CONTROL) {
        app->ws->set_nav_mod(false);
        if (app->ws->take_move_redraw()) app->interactive_dirty = true;
      }
      return 0;
    case WM_KEYDOWN:
    case WM_SYSKEYDOWN: {
      const bool ctrl = (::GetKeyState(VK_CONTROL) & 0x8000) != 0;
      if (wparam == VK_CONTROL) {
        app->ws->set_nav_mod(true);
        if (app->ws->take_move_redraw()) app->interactive_dirty = true;
      }
      bool shift = (::GetKeyState(VK_SHIFT) & 0x8000) != 0;
      const bool alt = (::GetKeyState(VK_MENU) & 0x8000) != 0;
      if (wparam == VK_SHIFT) app->shift_latched = true;
      if (!shift && alt && app->shift_latched) shift = true;
      // Alt 组合要拦住系统菜单；F10 虽然不带 Alt，也会走 WM_SYSKEYDOWN，不能漏掉单步。
      if (msg == WM_SYSKEYDOWN && !alt && wparam != VK_F10) break;
      handle_key(*app, wparam, ctrl, shift, alt);
      return 0;
    }
    case WM_CHAR:
      // 带 Ctrl/Alt 的按键不进正文（那是快捷键）
      if ((::GetKeyState(VK_CONTROL) & 0x8000) == 0 && (::GetKeyState(VK_MENU) & 0x8000) == 0)
        handle_char(*app, wparam);
      return 0;
    case WM_SETCURSOR:
      if (LOWORD(lparam) == HTCLIENT) {
        POINT pt{};
        ::GetCursorPos(&pt);
        ::ScreenToClient(hwnd, &pt);
        const bool on_titlebar = !app->fullscreen && pt.y >= 0 && pt.y < kTitleBarH;
        ::SetCursor(::LoadCursorW(nullptr,
                                  on_titlebar ? reinterpret_cast<LPCWSTR>(IDC_ARROW)
                                              : cursor_name(app->cursor_kind)));
        return TRUE;
      }
      break;
    case WM_IME_STARTCOMPOSITION:
    case WM_IME_COMPOSITION:
      // 先让输入法把候选框摆到当前 caret，再交给 DefWindowProc 处理组字。
      update_ime_position(*app);
      break;
    case WM_SETFOCUS:
      update_ime_position(*app);
      app->dirty = true;
      return 0;
    case WM_KILLFOCUS:
      return 0;
    default:
      break;
  }
  return ::DefWindowProcW(hwnd, msg, wparam, lparam);
}

}  // namespace

int WINAPI WinMain(HINSTANCE instance, HINSTANCE, LPSTR, int) {
  int argc = 0;
  wchar_t** argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
  std::vector<std::string> full_args;
  std::vector<std::string> raw_args;
  for (int i = 0; i < argc && argv; ++i) {
    std::string s = to_utf8(argv[i]);
    if (i > 0) raw_args.push_back(s);
    full_args.push_back(std::move(s));
  }
  if (argv) ::LocalFree(argv);

  if (const auto ask_rc = platform::maybe_run_ssh_askpass_helper(full_args)) return *ask_rc;

  const auto profile_start = std::chrono::steady_clock::now();
  auto profile_previous = profile_start;
  const bool profile_enabled = std::getenv("QUANTA_PROFILE_STARTUP") != nullptr;
  auto profile = [&](const char* phase) {
    if (!profile_enabled) return;
    const auto now = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double, std::milli>(now - profile_previous).count();
    const double total = std::chrono::duration<double, std::milli>(now - profile_start).count();
    std::fprintf(stderr, "[启动] %s %.2f ms，累计 %.2f ms\n", phase, elapsed, total);
    profile_previous = now;
  };
  locate_assets();
  profile("资源定位");

  const platform::CliArgs cli = platform::parse_cli_args(raw_args, core::app_version());
  if (cli.exited) return cli.exit_code;

  const ui::Theme& theme = ui::resolve_theme(cli.theme_name);
  profile("参数与主题");
  if (!cli.png_out.empty()) {
    const int rc =
        platform::render_headless_png(theme, cli.files, cli.png_out, kDefaultW, kDefaultH, kFontPx);
    platform::finalize_pdf_process_exit(rc);
    return rc;
  }

  std::setvbuf(stderr, nullptr, _IONBF, 0);
  std::setlocale(LC_ALL, "");

  App app;
  app.surf.set_content_top(kTitleBarH);
  app.svc.self_exe_path = platform::current_executable_path();
  app.svc.on_remote_wake = [&app] {
    if (app.hwnd) ::PostMessageW(app.hwnd, WM_APP + 1, 0, 0);
  };
  app.ws = std::make_unique<ui::Workspace>(theme);
  app.ws->on_theme_changed = [&app](const ui::Theme& t) {
    apply_titlebar_theme(app.hwnd, t);
    app.dirty = true;
    if (app.hwnd) ::InvalidateRect(app.hwnd, nullptr, FALSE);
  };
  if (cli.theme_explicit) app.ws->set_theme_override(cli.theme_name);
  platform::bind_workspace_host(*app.ws, app.svc, "Cairo 矢量绘制 + Win32 原生窗口",
                                std::string(core::shell::kGdb) + " -q --interpreter=dap", true);
  profile("工作区对象初始化");
  app.ws->on_zoom = [&app] { make_device(app, app.surf.width(), app.surf.height()); };
  app.ws->on_fullscreen = [&app] {
    if (!app.hwnd) return;
    app.fullscreen = !app.fullscreen;
    app.surf.set_content_top(app.fullscreen ? 0 : kTitleBarH);
    ::SetWindowLongPtrW(app.hwnd, GWL_STYLE,
                        app.fullscreen ? WS_POPUP | WS_VISIBLE : WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    ::ShowWindow(app.hwnd, SW_MAXIMIZE);
    ::SetWindowPos(app.hwnd, nullptr, 0, 0, 0, 0,
                   SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_FRAMECHANGED);
    app.dirty = true;
  };
  app.ws->on_cursor = [&app](int kind) {
    if (!app.hwnd) return;
    app.cursor_kind = kind;
    // IDC_* 是 MAKEINTRESOURCE 出来的序数指针，类型固定是 LPCWSTR
    ::SetCursor(::LoadCursorW(nullptr, cursor_name(kind)));
  };
  app.ws->pick_folder = [&app](const std::string& start) {
    return platform::pick_folder_dialog(app.hwnd, start);
  };
  app.ws->pick_file = [&app](const std::string& start) {
    return platform::pick_file_dialog(app.hwnd, false, start);
  };
  app.ws->pick_save_file = [&app](const std::string& suggested) {
    return platform::pick_file_dialog(app.hwnd, true, suggested);
  };
  app.ws->open_externally = [](const std::string& dir) {
    // 目录的 "open" 关联依赖 Explorer 已运行且 Shell 路由可用。直接从受限/非桌面上
    // 下文启动时会返回 access denied，显式拉起 explorer.exe 更稳（仍不阻塞编辑器）。
    const std::wstring wide_dir = to_wide(dir);
    std::wstring explorer_args = L"\"" + wide_dir + L"\"";
    const auto result = reinterpret_cast<INT_PTR>(::ShellExecuteW(
        nullptr, L"open", L"explorer.exe", explorer_args.c_str(), nullptr, SW_SHOWNORMAL));
    if (result <= 32) {
      ::ShellExecuteW(nullptr, L"open", wide_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }
  };

  platform::open_initial_workspace(*app.ws, cli.files);
  profile("初始工作区与文档");

  // 注册窗口类并建窗口
  const HINSTANCE inst = ::GetModuleHandleW(nullptr);
  app.app_icon = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 16, 16,
                                                 LR_SHARED));
  app.title_font = ::CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = inst;
  wc.hCursor = reinterpret_cast<HCURSOR>(::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
  wc.hIcon = static_cast<HICON>(::LoadImageW(inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, 0, 0,
                                             LR_DEFAULTSIZE | LR_SHARED));
  if (!wc.hIcon) wc.hIcon = ::LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
  wc.hIconSm = static_cast<HICON>(::LoadImageW(
      inst, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON, ::GetSystemMetrics(SM_CXSMICON),
      ::GetSystemMetrics(SM_CYSMICON), LR_SHARED));
  wc.lpszClassName = L"QuantaWindow";
  if (!::RegisterClassExW(&wc)) {
    std::fprintf(stderr, "注册窗口类失败: %lu\n", ::GetLastError());
    return 1;
  }

  app.hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"Quanta", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                               CW_USEDEFAULT, kDefaultW, kDefaultH, nullptr, nullptr, inst, nullptr);
  if (!app.hwnd) {
    std::fprintf(stderr, "建窗口失败: %lu\n", ::GetLastError());
    return 1;
  }
  profile("原生窗口创建");
  ::SetWindowLongPtrW(app.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&app));
  ::DragAcceptFiles(app.hwnd, TRUE);
  // 先设置 DWM 标题栏颜色再显示，避免启动时闪一下系统默认标题栏。
  apply_titlebar_theme(app.hwnd, app.ws->theme());
  ::ShowWindow(app.hwnd, SW_SHOW);

  app.clipboard = platform::ClipboardWin32();
  app.ws->set_clipboard(&app.clipboard);

  set_title(app, app.ws->title());
  RECT rc{};
  ::GetClientRect(app.hwnd, &rc);
  make_device(app, rc.right, rc.bottom);
  profile("绘图设备初始化");
  render(app);
  profile("首帧绘制");
  app.dirty = false;

  // 30Hz 上限的定时器：终端滚动、光标闪烁这类定时状态靠它推进
  constexpr UINT_PTR kTickId = 1;
  ::SetTimer(app.hwnd, kTickId, 33, nullptr);

  bool running = true;
  while (running) {
    MSG msg;
    while (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
      if (msg.message == WM_QUIT) {
        running = false;
        break;
      }
      if (msg.message != WM_TIMER && msg.message != WM_PAINT && msg.message != WM_MOUSEMOVE) {
        app.interactive_dirty = true;
      }
      ::TranslateMessage(&msg);
      ::DispatchMessageW(&msg);
    }
    if (!running) break;

    // 一帧只处理一次鼠标最新位置（拖动时消息 1kHz 到达，逐条重绘必然卡）
    if (app.mouse_moved) {
      app.mouse_moved = false;
      app.ws->mouse_move(app.mouse_x, app.mouse_y);
      if (app.ws->take_move_redraw()) {
        app.dirty = true;
        app.motion_dirty = true;
      }
    }
    // 拖选到编辑区边缘外时持续滚屏，不要求鼠标继续移动。
    if (app.mouse_dragging && app.ws->auto_scroll(app.mouse_x, app.mouse_y)) {
      app.dirty = true;
      app.interactive_dirty = true;
    }
    if (platform::pump_workspace_runtime(*app.ws, app.svc)) app.dirty = true;
    if (app.ws->quit()) {
      if (app.ws->dirty()) std::fprintf(stderr, "有未保存的修改，已丢弃\n");
      break;
    }

    if (app.hwnd) {
      HMONITOR mon = ::MonitorFromWindow(app.hwnd, MONITOR_DEFAULTTONEAREST);
      if (mon && mon != app.last_monitor) {
        app.last_monitor = mon;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (::GetMonitorInfoW(mon, &mi) &&
            ::EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 360) {
          app.refresh_hz = static_cast<double>(dm.dmDisplayFrequency);
        } else {
          app.refresh_hz = 60.0;
        }
      }
    }
    const long long anim_interval_us =
        std::max(2700LL, static_cast<long long>(std::llround(1000000.0 / app.refresh_hz)));
    const long long motion_interval_us =
        std::max(anim_interval_us, core::FramePacer::kMotionIntervalUs);

    const bool has_work = app.dirty || app.svc.has_activity(*app.ws);
    const core::FrameUrgency urgency = app.interactive_dirty
                                           ? core::FrameUrgency::Discrete
                                           : (app.motion_dirty ? core::FrameUrgency::Motion
                                                               : core::FrameUrgency::Passive);
    const core::FrameDecision dec =
        app.pacer.evaluate(has_work, urgency, app.ws->has_render_hold(), app.ws->animating(),
                           std::chrono::steady_clock::now(), anim_interval_us,
                           motion_interval_us);
    if (dec.draw_now) {
      set_title(app, app.ws->title());
      render(app);
      app.dirty = false;
      app.interactive_dirty = false;
      app.motion_dirty = false;
    } else if (has_work) {
      app.dirty = false;
      app.motion_dirty = false;
    }

    const DWORD wait_ms =
        dec.next_wake_ms >= 0 ? static_cast<DWORD>(std::max(1, dec.next_wake_ms)) : 16u;
    ::MsgWaitForMultipleObjects(0, nullptr, FALSE, wait_ms, QS_ALLINPUT);
  }

  ::KillTimer(app.hwnd, kTickId);
  app.ws.reset();
  app.svc.shutdown();
  teardown_device(app);
  if (app.title_font) ::DeleteObject(app.title_font);
  platform::finalize_pdf_process_exit(0);
  return 0;
}
