#include <windows.h>
#include <windowsx.h>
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
#include "ui/cairo_painter.h"
#include "ui/keys.h"
#include "ui/theme.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"

namespace {

constexpr int kFontPx = 15;
constexpr int kDefaultW = 1280;
constexpr int kDefaultH = 860;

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
  HDC dc = nullptr;
  HDC mem_dc = nullptr;
  HBITMAP bitmap = nullptr;
  HBITMAP old_bitmap = nullptr;
  void* bits = nullptr;
  cairo_surface_t* surface = nullptr;
  cairo_t* cr = nullptr;
  std::unique_ptr<ui::CairoPainter> painter;
  std::unique_ptr<ui::Workspace> ws;
  platform::ClipboardWin32 clipboard;
  platform::HostServices svc;
  core::FramePacer pacer;
  int width = 0;
  int height = 0;
  bool fullscreen = false;
  bool dirty = true;
  bool interactive_dirty = false;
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
  if (app.cr) {
    cairo_destroy(app.cr);
    app.cr = nullptr;
  }
  if (app.surface) {
    cairo_surface_destroy(app.surface);
    app.surface = nullptr;
  }
  app.painter.reset();
  if (app.mem_dc && app.old_bitmap) ::SelectObject(app.mem_dc, app.old_bitmap);
  if (app.bitmap) {
    ::DeleteObject(app.bitmap);
    app.bitmap = nullptr;
  }
  if (app.mem_dc) {
    ::DeleteDC(app.mem_dc);
    app.mem_dc = nullptr;
  }
  app.bits = nullptr;
}

/// 用一个与窗口等大的 DIBSection 做 cairo 目标：画完 BitBlt 上去，省掉一次拷贝。
void make_device(App& app, int width, int height) {
  teardown_device(app);
  if (width <= 0 || height <= 0) return;

  BITMAPINFO bi{};
  bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  bi.bmiHeader.biWidth = width;
  bi.bmiHeader.biHeight = -height;  // 负数 = 自顶向下，和 cairo 的行序一致
  bi.bmiHeader.biPlanes = 1;
  bi.bmiHeader.biBitCount = 32;
  bi.bmiHeader.biCompression = BI_RGB;

  if (!app.dc) app.dc = ::GetDC(app.hwnd);
  app.mem_dc = ::CreateCompatibleDC(app.dc);
  app.bitmap = ::CreateDIBSection(app.dc, &bi, DIB_RGB_COLORS, &app.bits, nullptr, 0);
  if (!app.bitmap || !app.bits) return;
  // DIBSection 初始是全 0（= 全透明黑）。32 位 DIB 走 BitBlt 时 Windows 会认 alpha，
  // 透明区就露出窗口底色（黑）。先把 alpha 全部置成不透明，任何没画到的地方也不会发黑。
  std::memset(app.bits, 0xFF, static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
  app.old_bitmap = static_cast<HBITMAP>(::SelectObject(app.mem_dc, app.bitmap));

  // BitBlt 要求预乘 alpha 的 32 位位图用 BI_RGB；cairo 默认就是预乘 ARGB32
  app.surface = cairo_image_surface_create_for_data(static_cast<unsigned char*>(app.bits),
                                                    CAIRO_FORMAT_ARGB32, width, height, width * 4);
  app.cr = cairo_create(app.surface);
  app.width = width;
  app.height = height;
  app.painter = std::make_unique<ui::CairoPainter>(app.cr, width, height, app.ws->font_px(),
                                                   app.ws->glyph_mode());
  app.ws->set_metrics(app.painter->advance(), app.painter->advance_wide(), app.painter->line_height(),
                      app.painter->ascent());
  app.ws->resize(width, height);
  app.pacer.reset();
}

void render(App& app) {
  if (!app.painter || !app.mem_dc) return;
  ui::FrameUpdate upd;
  if (!app.ws->draw_retained(*app.painter, upd) || upd.empty()) return;
  cairo_surface_flush(app.surface);
  auto blit_rect = [&](const ui::Rect& r) {
    const int dx = std::clamp(static_cast<int>(std::floor(r.x)), 0, app.width);
    const int dy = std::clamp(static_cast<int>(std::floor(r.y)), 0, app.height);
    const int dw = std::clamp(static_cast<int>(std::ceil(r.right())) - dx, 0, app.width - dx);
    const int dh = std::clamp(static_cast<int>(std::ceil(r.bottom())) - dy, 0, app.height - dy);
    if (dw > 0 && dh > 0) ::BitBlt(app.dc, dx, dy, dw, dh, app.mem_dc, dx, dy, SRCCOPY);
  };
  if (!upd.has_scroll && !upd.dirty_rects.empty()) {
    for (const ui::Rect& dr : upd.dirty_rects) blit_rect(dr);
  } else {
    blit_rect(upd.bounds);
  }
  app.pacer.mark_presented(std::chrono::steady_clock::now());
}

void set_title(App& app, const std::string& text) {
  if (text == app.last_title) return;
  app.last_title = text;
  ::SetWindowTextW(app.hwnd, to_wide(text).c_str());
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
  COMPOSITIONFORM comp{};
  comp.dwStyle = CFS_POINT;
  comp.ptCurrentPos = POINT{x, y};
  ::ImmSetCompositionWindow(context, &comp);
  CANDIDATEFORM cand{};
  cand.dwIndex = 0;
  cand.dwStyle = CFS_CANDIDATEPOS;
  cand.ptCurrentPos = POINT{x, y};
  ::ImmSetCandidateWindow(context, &cand);
  ::ImmReleaseContext(app.hwnd, context);
}

LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  App* app = reinterpret_cast<App*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
  if (msg == WM_CREATE) return 0;
  if (app == nullptr) return ::DefWindowProcW(hwnd, msg, wparam, lparam);

  switch (msg) {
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
      if (app->ws->dirty()) {
        app->ws->request_quit();  // 弹确认菜单，用户在菜单里决定是否退出
        app->dirty = true;        // 非输入消息也必须立即显示确认菜单
      } else {
        ::PostQuitMessage(0);
      }
      return 0;
    case WM_SIZE:
      if (LOWORD(lparam) > 0 && HIWORD(lparam) > 0) {
        make_device(*app, LOWORD(lparam), HIWORD(lparam));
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
    case WM_MOUSEMOVE:
      // 只记录，不立即重绘：主循环每帧取最新位置处理一次
      app->ws->set_nav_mod((wparam & MK_CONTROL) != 0);
      app->mouse_x = static_cast<double>(GET_X_LPARAM(lparam));
      app->mouse_y = static_cast<double>(GET_Y_LPARAM(lparam));
      app->mouse_moved = true;
      return 0;
    case WM_LBUTTONDBLCLK:
    case WM_LBUTTONDOWN:
    case WM_RBUTTONDOWN:
    case WM_MBUTTONDOWN: {
      ::SetFocus(hwnd);
      const double x = static_cast<double>(GET_X_LPARAM(lparam));
      const double y = static_cast<double>(GET_Y_LPARAM(lparam));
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
    case WM_MBUTTONUP:
      if (msg == WM_LBUTTONUP)
        app->ws->mouse_up(static_cast<double>(GET_X_LPARAM(lparam)), static_cast<double>(GET_Y_LPARAM(lparam)));
      ::ReleaseCapture();
      app->mouse_dragging = false;
      app->dirty = true;
      return 0;
    case WM_MOUSEWHEEL: {
      const int delta = GET_WHEEL_DELTA_WPARAM(wparam);
      // WM_MOUSEWHEEL 的坐标是屏幕坐标；滚动要按“鼠标下面那个面板”分派，
      // 不能依赖上一次 WM_MOUSEMOVE 留下的位置。
      POINT pt{GET_X_LPARAM(lparam), GET_Y_LPARAM(lparam)};
      ::ScreenToClient(hwnd, &pt);
      if ((::GetKeyState(VK_CONTROL) & 0x8000) != 0)
        app->ws->zoom(delta > 0 ? 1 : -1);
      else if ((::GetKeyState(VK_SHIFT) & 0x8000) != 0)
        app->ws->scroll_at(pt.x, pt.y, delta > 0 ? -3 : 3, true, true);
      else
        app->ws->scroll_at(pt.x, pt.y, delta > 0 ? -3 : 3);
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
        ::SetCursor(::LoadCursorW(nullptr, cursor_name(app->cursor_kind)));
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
  if (!cli.png_out.empty())
    return platform::render_headless_png(theme, cli.files, cli.png_out, kDefaultW, kDefaultH,
                                         kFontPx);

  std::setvbuf(stderr, nullptr, _IONBF, 0);
  std::setlocale(LC_ALL, "");

  App app;
  app.svc.self_exe_path = platform::current_executable_path();
  app.svc.on_remote_wake = [&app] {
    if (app.hwnd) ::PostMessageW(app.hwnd, WM_APP + 1, 0, 0);
  };
  app.ws = std::make_unique<ui::Workspace>(theme);
  platform::bind_workspace_host(*app.ws, app.svc, "Cairo 矢量绘制 + Win32 原生窗口",
                                std::string(core::shell::kGdb) + " -q --interpreter=dap", true);
  profile("工作区对象初始化");
  app.ws->on_zoom = [&app] { make_device(app, app.width, app.height); };
  app.ws->on_fullscreen = [&app] {
    if (!app.hwnd) return;
    app.fullscreen = !app.fullscreen;
    ::SetWindowLongPtrW(app.hwnd, GWL_STYLE,
                        app.fullscreen ? WS_POPUP | WS_VISIBLE : WS_OVERLAPPEDWINDOW | WS_VISIBLE);
    ::ShowWindow(app.hwnd, SW_MAXIMIZE);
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
    // 独立进程 + 不阻塞编辑器
    ::ShellExecuteW(nullptr, L"open", to_wide(dir).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  };

  platform::open_initial_workspace(*app.ws, cli.files);
  profile("初始工作区与文档");

  // 注册窗口类并建窗口
  const HINSTANCE inst = ::GetModuleHandleW(nullptr);
  WNDCLASSEXW wc{};
  wc.cbSize = sizeof(wc);
  wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
  wc.lpfnWndProc = wnd_proc;
  wc.hInstance = inst;
  wc.hCursor = reinterpret_cast<HCURSOR>(::LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW)));
  wc.hIcon = ::LoadIconW(nullptr, reinterpret_cast<LPCWSTR>(IDI_APPLICATION));
  wc.lpszClassName = L"QuantaWindow";
  if (!::RegisterClassExW(&wc)) {
    std::fprintf(stderr, "注册窗口类失败: %lu\n", ::GetLastError());
    return 1;
  }

  app.hwnd = ::CreateWindowExW(0, wc.lpszClassName, L"Quanta", WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT,
                               CW_USEDEFAULT, kDefaultW, kDefaultH, nullptr, nullptr, inst, nullptr);
  if (!app.hwnd) {
    std::fprintf(stderr, "建窗口失败: %lu\n", ::GetLastError());
    return 1;
  }
  profile("原生窗口创建");
  ::SetWindowLongPtrW(app.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&app));
  ::DragAcceptFiles(app.hwnd, TRUE);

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
        app.interactive_dirty = true;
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

    const bool has_work = app.dirty || app.svc.has_activity(*app.ws);
    const core::FrameDecision dec =
        app.pacer.evaluate(has_work, app.interactive_dirty, app.ws->has_render_hold(),
                           app.ws->animating(), std::chrono::steady_clock::now());
    if (dec.draw_now) {
      set_title(app, app.ws->title());
      render(app);
      app.dirty = false;
      app.interactive_dirty = false;
    } else if (has_work) {
      app.dirty = false;
    }

    const DWORD wait_ms =
        dec.next_wake_ms >= 0 ? static_cast<DWORD>(std::max(1, dec.next_wake_ms)) : 16u;
    ::MsgWaitForMultipleObjects(0, nullptr, FALSE, wait_ms, QS_ALLINPUT);
  }

  ::KillTimer(app.hwnd, kTickId);
  teardown_device(app);
  return 0;
}
