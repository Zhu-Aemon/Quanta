#include "platform/app_host.h"

#include <cairo.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include "core/document.h"
#include "core/file.h"
#include "core/paths.h"
#include "core/shell.h"
#include "platform/encoding.h"
#include "platform/exec.h"
#include "platform/file_ops.h"
#include "platform/font_provider.h"
#include "platform/path_alias.h"
#include "platform/ports.h"
#include "platform/tcp.h"
#include "ui/cairo_painter.h"
#include "ui/font_provider.h"
#include "ui/themes/themes.h"
#include "ui/workspace.h"

namespace platform {

namespace {
void ensure_font_provider() {
  if (!ui::font_provider()) ui::set_font_provider(make_platform_font_provider());
}
}  // namespace

CliArgs parse_cli_args(const std::vector<std::string>& raw_args, const char* version) {
  CliArgs out;
  out.theme_name = ui::default_theme_name();
  for (size_t i = 0; i < raw_args.size(); ++i) {
    const std::string& arg = raw_args[i];
    if (arg == "--help" || arg == "-h") {
      std::printf(
          "用法: quanta [--theme <名字>] [--png <输出.png>] [文件或目录...]\n"
          "内置主题:");
      for (const ui::ThemeEntry& e : ui::all_themes()) std::printf(" \"%s\"", e.name);
      std::printf("\n");
      out.exited = true;
      return out;
    }
    if (arg == "--version" || arg == "-v") {
      std::printf("quanta %s\n", version ? version : "");
      out.exited = true;
      return out;
    }
    if (arg == "--theme" && i + 1 < raw_args.size()) {
      out.theme_name = raw_args[++i];
    } else if (arg == "--light") {
      out.theme_name = "Quanta Light";
    } else if (arg == "--dark") {
      out.theme_name = "Quanta Dark";
    } else if (arg == "--png" && i + 1 < raw_args.size()) {
      out.png_out = raw_args[++i];
    } else if (arg.rfind("-psn_", 0) == 0) {
      // macOS LaunchServices 有时会向 GUI 进程附加 -psn_0_... 进程号参数。
      continue;
    } else if (arg.rfind("--", 0) == 0) {
      std::fprintf(stderr, "未知参数: %s\n用法: quanta [--theme 主题名] [--png 输出.png] [文件…]\n",
                   arg.c_str());
      out.exited = true;
      out.exit_code = 2;
      return out;
    } else {
      out.files.push_back(arg);
    }
  }
  return out;
}

CliArgs parse_cli_args(int argc, char** argv, const char* version) {
  std::vector<std::string> raw;
  raw.reserve(argc > 1 ? static_cast<size_t>(argc - 1) : 0);
  for (int i = 1; i < argc; ++i) raw.emplace_back(argv[i]);
  return parse_cli_args(raw, version);
}

int render_headless_png(const ui::Theme& theme, const std::vector<std::string>& files,
                        const std::string& out, int width, int height, int font_px) {
  ensure_font_provider();
  cairo_surface_t* img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
  cairo_t* cr = cairo_create(img);
  {
    ui::GlyphRasterMode gm = ui::GlyphRasterMode::Default;
    const char* ov = std::getenv("QUANTA_GLYPH_MODE");
    if (!ov || !*ov) ov = std::getenv("QUANTA_VNC_GLYPH_MODE");
    if (ov && *ov) {
      if (std::string_view(ov) == "subpixel_quantized" || std::string_view(ov) == "quantized")
        gm = ui::GlyphRasterMode::SubpixelQuantized;
      if (std::string_view(ov) == "aliased") gm = ui::GlyphRasterMode::Aliased;
    }
    ui::CairoPainter painter(cr, width, height, font_px, gm);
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

bool HostServices::has_activity(const ui::Workspace& ws) const {
  if (ws.process_running() && proc.has_output()) return true;
  if (repl.has_output()) return true;
  for (const auto& kv : shells) {
    if (kv.second && kv.second->has_output()) return true;
  }
  if (lsp_cpp_transport.has_output() || lsp_py_transport.has_output() ||
      py_complete_transport.has_output())
    return true;
  return false;
}

void bind_workspace_host(ui::Workspace& ws, HostServices& svc, const std::string& renderer_name,
                         const std::string& cpp_dap_command, bool warn_non_ascii_dap) {
  ensure_font_provider();
  core::Document::set_codec([](const std::string& enc, const std::string& data, bool to_utf8) {
    return to_utf8 ? iconv_to_utf8(enc, data) : iconv_from_utf8(enc, data);
  });
  core::Document::set_replacer(replace_file);
  core::Document::set_syncer(sync_file);
  core::set_dir_lister(list_dir);

  ws.set_renderer_name(renderer_name);
  ws.set_cpp_debugger(cpp_dap_command, warn_non_ascii_dap);
  ws.tool_checker = [](const std::string& name) { return exec(name + " --version").code == 0; };
  ws.ascii_alias_factory = [](const std::string& dir) { return ascii_alias_dir(dir); };
  ws.remove_tree = [](const std::string& path) { return remove_tree(path); };
  ws.copy_tree = [](const std::string& source, const std::string& target) {
    return copy_tree(source, target);
  };
  ws.process_host_factory = [] {
    return std::unique_ptr<ui::ProcessHost>(new ProcessHost());
  };

  ws.set_port_lister([] { return list_listen_ports(); });
  ws.set_git_runner([](const std::string& cmd) { return exec(cmd).out; });
  ws.set_formatter([](const std::string& path, const std::string& text, int first,
                      int last) -> std::string {
    const std::string ext = core::from_path(core::to_path(path).extension());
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
    static std::atomic<unsigned long long> seq{0};
    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::temp_directory_path(ec);
    if (ec) return {};
    const std::filesystem::path tmp =
        dir / ("quanta-fmt-" + std::to_string(++seq) + ext);
    const std::string tmp_utf8 = core::from_path(tmp);
    if (!core::write_all(tmp_utf8, text)) return {};
    const ExecResult r = exec(tool + core::shell::quote(tmp_utf8));
    std::string result;
    if (r.code == 0) result = core::read_all(tmp_utf8);
    std::filesystem::remove(tmp, ec);
    return result;
  });

  ws.set_process_host(&svc.proc);
  svc.lsp_cpp.attach(&svc.lsp_cpp_transport);
  svc.lsp_py.attach(&svc.lsp_py_transport);
  svc.py_complete.attach(&svc.py_complete_transport);
  ws.set_python_completer(&svc.py_complete);
  svc.dap.attach(std::make_unique<Subprocess>());
  svc.dap.on_log = [&ws](const std::string& text) { ws.debug_log(text); };
  svc.dap.on_ready = [&ws] { ws.debug_on_ready(); };
  svc.dap.on_stopped = [&ws](const std::string&, int, const std::string& reason) {
    ws.debug_on_stopped(reason);
  };
  svc.dap.on_stack = [&ws](const std::vector<core::DapFrame>& frames) {
    ws.debug_on_stack(frames);
  };
  svc.dap.on_variables = [&ws](const std::vector<core::DapVar>& vars) {
    ws.debug_on_variables(vars);
  };
  svc.dap.on_evaluate = [&ws](const std::string& value) { ws.debug_show_value(value); };
  svc.dap.on_continued = [&ws] { ws.debug_on_continued(); };
  svc.dap.on_terminated = [&ws] { ws.debug_on_terminated(); };
  svc.dap.on_disconnect = [&ws] { ws.debug_on_adapter_exit(); };
  svc.dap.on_output_category = [&ws](const std::string& text, const std::string& category) {
    ws.debug_output(text, category);
  };
  ws.set_dap_client(&svc.dap);
  // Python attach：连到 debugpy.listen 暴露的 DAP 端口；失败时退回子进程适配器。
  ws.set_dap_attach(
      [](core::DapClient& dap, const std::string& host, int port) {
        dap.attach(std::make_unique<TcpTransport>());
        return dap.start_attach(host, port);
      },
      [](core::DapClient& dap) { dap.attach(std::make_unique<Subprocess>()); });
  ws.set_lsp_servers(&svc.lsp_cpp, &svc.lsp_py);
}

void open_initial_workspace(ui::Workspace& ws, const std::vector<std::string>& files) {
  if (files.empty()) {
    std::error_code ec;
    const std::string last = ws.last_workspace();
    if (!last.empty() && std::filesystem::is_directory(core::io_path(last), ec)) {
      ws.open_folder(last);
    } else {
      const std::string cwd = core::from_path(std::filesystem::current_path(ec));
      if (!ec) ws.open_folder(cwd);
    }
    ws.restore_session();
  } else {
    ws.open_arguments(files);
  }
}

bool pump_workspace_runtime(ui::Workspace& ws, HostServices& svc) {
  bool dirty = false;
  bool non_term_dirty = false;
  if (ws.poll_process()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.poll_git_marks()) {
    dirty = true;
    non_term_dirty = true;
  }

  const int tabs = ws.term_tab_count();
  const int ipy_id = ws.ipython_shell_id();
  for (auto it = svc.shells.begin(); it != svc.shells.end();) {
    bool alive = false;
    for (int i = 0; i < tabs; ++i) {
      if (ws.term_tab_id(i) == it->first) {
        alive = true;
        break;
      }
    }
    if (ipy_id > 0 && it->first == ipy_id) alive = true;
    if (!alive) {
      it->second->stop();
      it = svc.shells.erase(it);
      dirty = true;
      non_term_dirty = true;
    } else {
      ++it;
    }
  }
  for (int i = 0; i < tabs; ++i) {
    std::unique_ptr<Shell>& slot = svc.shells[ws.term_tab_id(i)];
    if (!slot) slot = std::make_unique<Shell>();
    Shell& sh = *slot;
    std::string dir;
    if (ws.term_wants_kill(i) && sh.running()) {
      sh.stop();
      ws.term_set_running(i, false);
      dirty = true;
      non_term_dirty = true;
    }
    if (ws.term_wants_start(i, dir)) {
      sh.start(dir, ws.term_cols(i), ws.term_rows(i));
      ws.term_set_running(i, sh.running());
      dirty = true;
      non_term_dirty = true;
    }
    if (sh.running()) {
      int cols = 0, rows = 0;
      if (ws.term_take_resize(i, cols, rows)) sh.resize(cols, rows);
      const std::string out = sh.read();
      if (!out.empty()) {
        ws.term_feed(i, out);
        dirty = true;
      }
      std::string in;
      if (ws.term_take_input(i, in)) sh.write(in);
      if (!sh.running()) {
        ws.term_set_running(i, false);
        dirty = true;
        non_term_dirty = true;
      }
    } else if (ws.term_running(i)) {
      // shell 在两次 tick 之间自己退出（IPython exit() 后 exec 顶替的 shell 结束）：
      // 必须把 UI 侧 running 也置 false，下一次发送才能发现并重启控制台。
      ws.term_set_running(i, false);
      dirty = true;
      non_term_dirty = true;
    }
  }
  // 右侧 IPython 控制台：独立 shell id，与底部终端共用同一套 PTY 泵。
  if (ipy_id > 0) {
    std::unique_ptr<Shell>& slot = svc.shells[ipy_id];
    if (!slot) slot = std::make_unique<Shell>();
    Shell& sh = *slot;
    std::string dir;
    if (ws.ipython_wants_kill() && sh.running()) {
      sh.stop();
      ws.ipython_set_running(false);
      dirty = true;
      non_term_dirty = true;
    }
    if (ws.ipython_wants_start(dir)) {
      sh.start(dir, ws.ipython_cols(), ws.ipython_rows());
      ws.ipython_set_running(sh.running());
      dirty = true;
      non_term_dirty = true;
    }
    if (sh.running()) {
      int cols = 0, rows = 0;
      if (ws.ipython_take_resize(cols, rows)) sh.resize(cols, rows);
      const std::string out = sh.read();
      if (!out.empty()) {
        ws.ipython_feed(out);
        if (ws.ipython_panel_visible()) {
          dirty = true;
          non_term_dirty = true;
        }
      }
      std::string in;
      if (ws.ipython_take_input(in)) sh.write(in);
      if (!sh.running()) {
        ws.ipython_set_running(false);
        dirty = true;
        non_term_dirty = true;
      }
    } else if (ws.ipython_running()) {
      ws.ipython_set_running(false);
      dirty = true;
      non_term_dirty = true;
    }
  }

  ws.repl_tick();
  if (ws.repl_active()) non_term_dirty = true;
  svc.lsp_cpp.pump();
  svc.lsp_py.pump();
  svc.py_complete.pump();
  svc.dap.pump();
  if (ws.lsp_tick()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.data_tick()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.ports_tick()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.hover_tick()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.toast_tick()) {
    dirty = true;
    non_term_dirty = true;
  }
  // 目录监听：根目录一变就重启 watcher；通知到了就绕过 2s 节流立刻检查。
  {
    const std::vector<std::string> roots = ws.workspace_roots();
    std::string key;
    for (const std::string& root : roots) {
      key += root;
      key.push_back('\n');
    }
    if (key != svc.watched_roots_key) {
      svc.watcher.stop();
      svc.watched_roots_key = key;
      if (roots.size() == 1)
        svc.watcher.start(roots.front(), [&svc] { svc.fs_changed.store(true); });
    }
  }
  if (svc.fs_changed.exchange(false)) ws.force_disk_refresh();
  if (ws.disk_tick()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.poll_search()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.poll_scm()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.needs_highlight()) {
    dirty = true;
    non_term_dirty = true;
  }
  if (ws.animating()) dirty = true;
  if (non_term_dirty) ws.invalidate_all();
  return dirty;
}

}  // namespace platform
