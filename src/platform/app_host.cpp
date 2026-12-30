#include "platform/app_host.h"

#include <cairo.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <system_error>

#include "core/document.h"
#include "core/file.h"
#include "core/json.h"
#include "core/paths.h"
#include "core/shell.h"
#include "core/vfs.h"
#include "platform/encoding.h"
#include "platform/exec.h"
#include "platform/file_ops.h"
#include "platform/font_provider.h"
#include "platform/path_alias.h"
#include "platform/pdf.h"
#include "platform/ports.h"
#include "platform/remote/ssh_config.h"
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

/// 远端 agent 在另一台机器的 /bin/sh 里跑命令，本地前缀带不过去，用同一份 POSIX 前缀。
std::string with_git_environment(const std::string& cmd) {
  return platform::git_command_posix(cmd);
}

struct RecentRemoteHost {
  std::string host;
  std::string folder;
  std::vector<std::string> folders;
};

std::string remote_hosts_file() { return core::config_dir() + "/remote_hosts.json"; }

std::vector<RecentRemoteHost> load_recent_remote_hosts() {
  std::vector<RecentRemoteHost> out;
  const std::string raw = core::read_all(remote_hosts_file());
  if (raw.empty()) return out;
  std::string err;
  const core::Json j = core::Json::parse(raw, &err);
  if (!err.empty() || !j.array_items()) return out;
  for (const core::Json& it : *j.array_items()) {
    const core::Json* h = it.find("host");
    if (!h || !h->is_string() || h->str().empty()) continue;
    RecentRemoteHost rec;
    rec.host = h->str();
    if (const core::Json* f = it.find("folder"); f && f->is_string() && !f->str().empty()) {
      rec.folder = f->str();
      rec.folders.push_back(rec.folder);
    }
    if (const core::Json* arr = it.find("folders"); arr && arr->array_items()) {
      for (const core::Json& fp : *arr->array_items()) {
        if (!fp.is_string() || fp.str().empty()) continue;
        if (std::find(rec.folders.begin(), rec.folders.end(), fp.str()) == rec.folders.end())
          rec.folders.push_back(fp.str());
      }
    }
    out.push_back(std::move(rec));
  }
  return out;
}

void write_recent_remote_hosts(const std::vector<RecentRemoteHost>& items) {
  core::Json arr = core::Json::array();
  for (const RecentRemoteHost& e : items) {
    core::Json obj = core::Json::object();
    obj.set("host", core::Json(e.host));
    obj.set("folder", core::Json(e.folder));
    core::Json f_arr = core::Json::array();
    for (const std::string& fp : e.folders) f_arr.push(core::Json(fp));
    obj.set("folders", std::move(f_arr));
    arr.push(std::move(obj));
  }
  std::error_code ec;
  std::filesystem::create_directories(core::io_path(core::config_dir()), ec);
  core::write_all(remote_hosts_file(), arr.dump());
}

void save_recent_remote_host(const std::string& host, const std::string& folder) {
  if (host.empty()) return;
  std::vector<RecentRemoteHost> items = load_recent_remote_hosts();
  std::vector<std::string> prev_folders;
  for (const RecentRemoteHost& e : items) {
    if (e.host == host) {
      prev_folders = e.folders;
      break;
    }
  }
  items.erase(std::remove_if(items.begin(), items.end(),
                             [&](const RecentRemoteHost& e) { return e.host == host; }),
              items.end());
  if (!folder.empty()) {
    prev_folders.erase(std::remove(prev_folders.begin(), prev_folders.end(), folder),
                       prev_folders.end());
    prev_folders.insert(prev_folders.begin(), folder);
    if (prev_folders.size() > 12) prev_folders.resize(12);
  }
  const std::string top = !folder.empty() ? folder
                                          : (prev_folders.empty() ? std::string{} : prev_folders.front());
  items.insert(items.begin(), RecentRemoteHost{host, top, std::move(prev_folders)});
  if (items.size() > 16) items.resize(16);
  write_recent_remote_hosts(items);
}

void remove_recent_remote_folder(const std::string& host, const std::string& folder) {
  if (host.empty() || folder.empty()) return;
  std::vector<RecentRemoteHost> items = load_recent_remote_hosts();
  for (RecentRemoteHost& e : items) {
    if (e.host != host) continue;
    e.folders.erase(std::remove(e.folders.begin(), e.folders.end(), folder), e.folders.end());
    if (e.folder == folder) e.folder = e.folders.empty() ? std::string{} : e.folders.front();
  }
  write_recent_remote_hosts(items);
}

}  // namespace

struct PendingRemotePrefetch {
  uint64_t gen = 0;
  std::shared_ptr<RemoteSession> session;
  std::string folder;
  RemoteOpenMode mode = RemoteOpenMode::SmartPicker;
  std::string home_dir;
  std::vector<core::DirEntry> home_dirs;
  core::FileStat browse_stat;
  std::vector<core::DirEntry> browse_entries;
  ui::Workspace::RemoteFolderPrefetch folder_data;
};

struct PendingRepoPickerDirs {
  uint64_t gen = 0;
  std::shared_ptr<RemoteSession> session;
  std::string home_dir;
  std::vector<core::DirEntry> home_dirs;
};

namespace {

void enqueue_remote_bg(HostServices& svc, std::function<void()> fn) {
  if (!fn) return;
  {
    std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
    if (svc.remote_bg_stop) return;
    if (!svc.remote_bg_started) {
      svc.remote_bg_started = true;
      svc.remote_bg_thread = std::thread([&svc]() {
        while (true) {
          std::function<void()> task;
          {
            std::unique_lock<std::mutex> lk2(svc.remote_bg_mu);
            svc.remote_bg_cv.wait(lk2, [&svc]() {
              return svc.remote_bg_stop || !svc.remote_bg_queue.empty();
            });
            if (svc.remote_bg_stop && svc.remote_bg_queue.empty()) return;
            task = std::move(svc.remote_bg_queue.front());
            svc.remote_bg_queue.pop_front();
          }
          if (task) task();
        }
      });
    }
    svc.remote_bg_queue.push_back(std::move(fn));
  }
  svc.remote_bg_cv.notify_one();
}

void retire_remote_async(HostServices& svc, std::shared_ptr<RemoteSession> old,
                         bool stop_watch = true) {
  if (!old) return;
  old->clear_wake_callback();
  enqueue_remote_bg(svc, [old = std::move(old), stop_watch]() {
    if (stop_watch && old->state() == RemoteConnState::Ready) old->watch_stop();
    old->disconnect();
  });
}

void open_remote_repo_picker_with_dirs(ui::Workspace& ws, HostServices& svc,
                                       const std::vector<core::DirEntry>& preloaded_home_dirs) {
  if (!svc.active_remote) return;
  RemoteSession* rs = svc.active_remote.get();
  core::Vfs& rvfs = rs->vfs();
  const std::string host = rs->target_host();
  const std::string home = rs->home_dir().empty() ? std::string("/") : rs->home_dir();

  std::vector<ui::Picker::Item> items;
  items.push_back({"浏览远端目录…", "打开远端文件选择框定位仓库路径", [&ws] { ws.show_open_folder(); }});

  std::vector<std::string> seen;
  for (const RecentRemoteHost& rec : load_recent_remote_hosts()) {
    if (rec.host != host) continue;
    for (const std::string& f : rec.folders) {
      if (f.empty() || f == home) continue;
      if (std::find(seen.begin(), seen.end(), f) != seen.end()) continue;
      seen.push_back(f);
      items.push_back({rvfs.filename(f), "最近打开 · " + f,
                       [&ws, f] { ws.open_folder_ui(f); }});
    }
  }

  std::vector<std::string> home_dirs;
  for (const core::DirEntry& e : preloaded_home_dirs) {
    if (!e.dir || e.name.empty() || e.name.front() == '.') continue;
    home_dirs.push_back(rvfs.join_path(home, e.name));
  }
  std::sort(home_dirs.begin(), home_dirs.end());
  for (const std::string& d : home_dirs) {
    if (std::find(seen.begin(), seen.end(), d) != seen.end()) continue;
    seen.push_back(d);
    items.push_back({rvfs.filename(d), d, [&ws, d] { ws.open_folder_ui(d); }});
  }
  items.push_back({"打开远端家目录", home, [&ws, home] { ws.open_folder_ui(home); }});
  ws.open_picker("选择远端项目目录 (" + host + ")", std::move(items));
}

void start_remote_repo_picker_async(ui::Workspace& ws, HostServices& svc) {
  if (!svc.active_remote) return;
  std::shared_ptr<RemoteSession> rs = svc.active_remote;
  const std::string home = rs->home_dir().empty() ? std::string("/") : rs->home_dir();
  const uint64_t gen = svc.pending_picker_gen.fetch_add(1) + 1;
  ws.notify("正在读取远端目录列表…");
  enqueue_remote_bg(svc, [&svc, rs, home, gen]() {
    auto res = std::make_shared<PendingRepoPickerDirs>();
    res->gen = gen;
    res->session = rs;
    res->home_dir = home;
    res->home_dirs = rs->vfs().list_dir(home);
    {
      std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
      if (svc.pending_picker_gen.load() == gen) svc.pending_picker_dirs = std::move(res);
    }
    if (svc.on_remote_wake) svc.on_remote_wake();
  });
}

void open_port_forward_picker(ui::Workspace& ws, HostServices& svc) {
  if (!svc.active_remote) return;
  std::vector<ui::Picker::Item> pitems;
  for (const ForwardedPort& fp : svc.active_remote->forwarded_ports()) {
    const int rport = fp.remote_port;
    pitems.push_back({"停止转发 :" + std::to_string(rport),
                      "127.0.0.1:" + std::to_string(fp.local_port) + " -> 远端 :" +
                          std::to_string(rport),
                      [&ws, &svc, rport] {
                        if (svc.active_remote) svc.active_remote->unforward_port(rport);
                        sync_remote_panel(ws, svc);
                        ws.notify("已停止转发端口 :" + std::to_string(rport));
                      }});
  }
  for (const core::PortInfo& pi : svc.active_remote->list_ports()) {
    const int rport = pi.port;
    pitems.push_back({"转发远端端口 :" + std::to_string(rport),
                      pi.process.empty() ? pi.address : pi.process,
                      [&ws, rport] {
                        if (ws.on_forward_port) ws.on_forward_port(rport);
                      }});
  }
  pitems.push_back({"输入自定义端口号…", "ssh -N -L 127.0.0.1:<port>", [&ws] {
                     ws.open_prompt("输入要转发的远端端口号", "8000",
                                    [&ws](const std::string& text) {
                                      const int p = std::atoi(text.c_str());
                                      if (p > 0 && ws.on_forward_port) ws.on_forward_port(p);
                                    });
                   }});
  ws.open_picker("远端端口转发 (" + svc.active_remote->target_host() + ")", std::move(pitems));
}

void bind_local_callbacks(ui::Workspace& ws, HostServices& svc) {
  ws.set_cpp_debugger(svc.local_cpp_dap_cmd, svc.local_warn_non_ascii_dap);
  ws.tool_probe = [](const std::string& name, core::ToolProbeMode mode) {
    if (mode == core::ToolProbeMode::ExistsInPath) {
#ifdef _WIN32
      return exec("where " + core::shell::quote(name)).code == 0;
#else
      return exec("command -v " + core::shell::quote(name)).code == 0;
#endif
    }
    return exec(name + " --version").code == 0;
  };
  ws.tool_checker = [](const std::string& name) { return exec(name + " --version").code == 0; };
  ws.ascii_alias_factory = [](const std::string& dir) { return ascii_alias_dir(dir); };
  ws.remove_tree = [](const std::string& path) { return remove_tree(path); };
#if !defined(_WIN32) && !defined(__APPLE__)
  ws.trash_path = [](const std::string& path) {
    if (path.empty()) return false;
    std::string quoted = "'";
    for (char c : path) {
      if (c == '\'') quoted += "'\\''";
      else quoted.push_back(c);
    }
    quoted.push_back('\'');
    return exec("gio trash -- " + quoted).code == 0;
  };
#endif
  ws.copy_tree = [](const std::string& source, const std::string& target) {
    return copy_tree(source, target);
  };
  ws.process_host_factory = [] {
    return std::unique_ptr<ui::ProcessHost>(new ProcessHost());
  };
  ws.remote_search = nullptr;
  ws.remote_disk_probe = nullptr;
  svc.shell_factory = {};
  ws.set_port_lister([] { return list_listen_ports(); });
  ws.set_git_runner([](const std::string& cmd) { return exec(git_command(cmd)).out; });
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
  svc.py_complete.set_remote_mode(false);
  svc.py_complete.attach(&svc.py_complete_transport);
  ws.set_python_completer(&svc.py_complete);
  svc.dap.attach(std::make_unique<Subprocess>());
  ws.set_dap_attach(
      [](core::DapClient& dap, const std::string& host, int port) {
        dap.attach(std::make_unique<TcpTransport>());
        return dap.start_attach(host, port);
      },
      [](core::DapClient& dap) { dap.attach(std::make_unique<Subprocess>()); });
  ws.set_lsp_servers(&svc.lsp_cpp, &svc.lsp_py);
}

void apply_remote_session(ui::Workspace& ws, HostServices& svc,
                          std::shared_ptr<PendingRemotePrefetch> prefetched) {
  if (!prefetched || !prefetched->session) return;
  std::shared_ptr<RemoteSession> session = std::move(prefetched->session);
  const std::string& requested_folder = prefetched->folder;
  const RemoteOpenMode mode = prefetched->mode;

  if (!ws.root_dir().empty()) ws.save_settings();
  retire_remote_async(svc, std::move(svc.active_remote), true);
  svc.watcher.stop();
  svc.watched_roots_key.clear();
  svc.fs_changed.store(false);
  for (auto& [id, sh] : svc.shells) {
    if (sh) sh->stop();
  }
  svc.shells.clear();
  svc.lsp_cpp.stop();
  svc.lsp_py.stop();
  svc.py_complete.stop();
  svc.dap.stop();
  svc.proc.kill();
  svc.repl.kill();
  if (svc.remote_proc) svc.remote_proc->kill();

  svc.active_remote = std::move(session);
  svc.remote_disconnect_notified = false;
  RemoteSession* rs = svc.active_remote.get();
  core::Vfs* rvfs = &rs->vfs();

  // 远端调试由 agent 执行 gdb DAP；不能把命令改写成裸 "gdb"，否则会启动交互式 gdb 让断点全失效。
  ws.set_cpp_debugger("", false);
  ws.tool_probe = [rs](const std::string& name, core::ToolProbeMode mode) {
    return rs->tool_available(name, mode == core::ToolProbeMode::ExistsInPath);
  };
  ws.tool_checker = [rs](const std::string& name) { return rs->tool_available(name, false); };
  ws.ascii_alias_factory = nullptr;
  ws.remove_tree = [rvfs](const std::string& path) { return rvfs->remove_tree(path); };
  ws.trash_path = nullptr;
  ws.copy_tree = [rvfs](const std::string& s, const std::string& d) {
    return rvfs->copy_tree(s, d);
  };
  ws.process_host_factory = [rs] { return rs->create_process_host(); };
  ws.remote_search = [rs](const std::vector<std::string>& roots, const std::string& query,
                          const core::SearchOptions& options, size_t max_results,
                          const std::vector<std::string>& excludes,
                          const std::vector<std::string>& includes) {
    return rs->search(roots, query, max_results, excludes, includes, options);
  };
  ws.remote_disk_probe = [rs](const std::vector<std::string>& dirs,
                              const std::vector<std::string>& files,
                              std::map<std::string, std::vector<core::DirEntry>>& dirs_out,
                              std::map<std::string, core::FileStat>& files_out) {
    return rs->probe_disk(dirs, files, dirs_out, files_out);
  };
  ws.set_port_lister([rs] { return rs->list_ports(); });
  ws.set_git_runner([rs](const std::string& cmd) {
    return rs->exec(with_git_environment(cmd));
  });
  ws.set_formatter([rs, rvfs](const std::string& path, const std::string& text, int first,
                              int last) -> std::string {
    const std::string name = rvfs->filename(path);
    const size_t dot = name.rfind('.');
    const std::string ext = (dot == std::string::npos || dot == 0) ? std::string{} : name.substr(dot);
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
    const std::string tmp =
        "/tmp/quanta-fmt-" + std::to_string(++seq) + ext;
    if (!rvfs->write_file_atomic(tmp, text)) return {};
    int code = -1;
    rs->exec(tool + core::shell::posix_quote(tmp), &code);
    std::string result;
    if (code == 0) rvfs->read_file(tmp, result);
    rvfs->remove_file(tmp);
    return result;
  });

  svc.shell_factory = [rs] { return rs->create_shell(); };
  svc.remote_proc = rs->create_process_host();
  ws.set_process_host(svc.remote_proc.get());
  svc.lsp_cpp_remote_transport = rs->create_lsp_transport(false);
  svc.lsp_py_remote_transport = rs->create_lsp_transport(false);
  svc.py_complete_remote_transport = rs->create_lsp_transport(false);
  svc.lsp_cpp.attach(svc.lsp_cpp_remote_transport.get());
  svc.lsp_py.attach(svc.lsp_py_remote_transport.get());
  svc.py_complete.set_remote_mode(true);
  svc.py_complete.attach(svc.py_complete_remote_transport.get());
  ws.set_python_completer(&svc.py_complete);
  svc.dap.attach(rs->create_lsp_transport(true));
  ws.set_dap_attach(
      [rs](core::DapClient& dap, const std::string& host, int port) {
        dap.attach(rs->create_lsp_transport(true));
        return dap.start_attach(host, port);
      },
      [rs](core::DapClient& dap) { dap.attach(rs->create_lsp_transport(true)); });
  ws.set_lsp_servers(&svc.lsp_cpp, &svc.lsp_py);

  // 只有显式指定了目标工程目录且后台预取确认是目录时才立即挂载；零主线程 RPC。
  const bool valid_direct = mode == RemoteOpenMode::DirectFolder && !requested_folder.empty() &&
                            prefetched->folder_data.folder_stat.is_dir;
  const std::string folder = valid_direct ? prefetched->folder_data.folder : std::string{};

  ws.set_vfs(rvfs);
  if (valid_direct) {
    ws.reset_for_remote_switch("");
    ws.set_remote_status(rs->target_host(), true, false);
    ws.apply_preloaded_remote_folder(std::move(prefetched->folder_data));
  } else {
    ws.reset_for_remote_switch("");
    ws.set_remote_status(rs->target_host(), true, false);
  }
  svc.active_remote_last_folder = ws.root_dir();
  save_recent_remote_host(rs->target_host(),
                          valid_direct ? svc.active_remote_last_folder : std::string{});
  sync_remote_panel(ws, svc);
  ws.notify("已连接到 SSH: " + rs->target_host());
  if (mode == RemoteOpenMode::BrowseDialog) {
    ws.open_remote_sidebar();
    ws.open_remote_file_dialog_preloaded(ui::FileMode::Folder, prefetched->home_dir,
                                         prefetched->browse_stat,
                                         std::move(prefetched->browse_entries));
  } else if (mode == RemoteOpenMode::SmartPicker) {
    ws.open_remote_sidebar();
    open_remote_repo_picker_with_dirs(ws, svc, prefetched->home_dirs);
  }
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
      out.theme_explicit = true;
    } else if (arg == "--light") {
      out.theme_name = "Quanta Light";
      out.theme_explicit = true;
    } else if (arg == "--dark") {
      out.theme_name = "Quanta Dark";
      out.theme_explicit = true;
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
  double scale = 1.0;
  if (const char* sc_env = std::getenv("QUANTA_SCALE"); sc_env && *sc_env) {
    char* end = nullptr;
    const double v = std::strtod(sc_env, &end);
    if (end != sc_env && std::isfinite(v) && v >= 1.0) scale = std::clamp(v, 1.0, 3.0);
  }
  const int px_w = std::max(1, static_cast<int>(std::lround(width * scale)));
  const int px_h = std::max(1, static_cast<int>(std::lround(height * scale)));
  cairo_surface_t* img = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, px_w, px_h);
  cairo_surface_set_device_scale(img, scale, scale);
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
    ws.set_persist_enabled(false);
    ws.set_pdf_loader(make_platform_pdf_loader());
    ws.set_pdf_async_render(false);
    // 显式 --png 渲染的主题不能被已保存的工作区/项目配置覆盖。
    if (theme.name && *theme.name) ws.set_theme_override(theme.name);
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

int HostServices::remote_wake_fd() const {
  if (pending_remote) {
    const int fd = pending_remote->wake_fd();
    if (fd >= 0) return fd;
  }
  if (active_remote) return active_remote->wake_fd();
  return -1;
}

void HostServices::drain_remote_wake() {
  if (pending_remote) pending_remote->drain_wake();
  if (active_remote) active_remote->drain_wake();
}

bool HostServices::has_activity(const ui::Workspace& ws) const {
  if (ws.process_running()) {
    if (active_remote && remote_proc) {
      // 远端进程由 reader 线程置位 wake_pipe，避免遗漏轮询
      if (remote_proc->running()) return true;
    } else if (proc.has_output()) {
      return true;
    }
  }
  if (repl.has_output()) return true;
  for (const auto& kv : shells) {
    if (kv.second && kv.second->has_output()) return true;
  }
  if (lsp_cpp_transport.has_output() || lsp_py_transport.has_output() ||
      py_complete_transport.has_output())
    return true;
  if (pending_remote) return true;
  return false;
}

void HostServices::shutdown() {
  if (shutdown_done) return;
  shutdown_done = true;
  on_remote_wake = nullptr;
  pending_init_gen.fetch_add(1);
  pending_picker_gen.fetch_add(1);
  if (pending_init_thread.joinable()) pending_init_thread.join();
  pending_init_session.reset();
  watcher.stop();
  {
    std::lock_guard<std::mutex> lk(remote_bg_mu);
    remote_bg_stop = true;
    pending_init_result.reset();
    pending_picker_dirs.reset();
  }
  remote_bg_cv.notify_all();
  if (remote_bg_thread.joinable()) remote_bg_thread.join();
  if (pending_remote) {
    pending_remote->disconnect();
    pending_remote.reset();
  }
  if (active_remote) {
    active_remote->watch_stop();
    active_remote->disconnect();
  }
  for (auto& [id, sh] : shells) {
    if (sh) sh->stop();
  }
  shells.clear();
  lsp_cpp.stop();
  lsp_py.stop();
  py_complete.stop();
  // 释放远端 transport 前必须先解绑 client 裸指针，防止二次 stop()/析构触发悬垂虚表崩溃。
  lsp_cpp.attach(nullptr);
  lsp_py.attach(nullptr);
  py_complete.attach(nullptr);
  dap.stop();
  proc.kill();
  repl.kill();
  if (remote_proc) {
    remote_proc->kill();
    remote_proc.reset();
  }
  lsp_cpp_remote_transport.reset();
  lsp_py_remote_transport.reset();
  py_complete_remote_transport.reset();
  active_remote.reset();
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
  ws.set_async_remote_ui(true);
  ws.set_pdf_loader(make_platform_pdf_loader());
  svc.local_cpp_dap_cmd = cpp_dap_command;
  svc.local_warn_non_ascii_dap = warn_non_ascii_dap;
  bind_local_callbacks(ws, svc);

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

  ws.on_remote_action = [&ws, &svc] { open_remote_menu(ws, svc); };
  ws.on_remote_panel_open = [&ws, &svc] { sync_remote_panel(ws, svc); };
  ws.on_async_wake = [&svc] {
    if (svc.on_remote_wake) svc.on_remote_wake();
  };
  ws.on_connect_ssh = [&ws, &svc](const std::string& host) {
    start_remote_connect(ws, svc, host);
  };
  ws.on_disconnect_ssh = [&ws, &svc] { switch_to_local(ws, svc); };
  ws.on_forward_port = [&ws, &svc](int port) {
    if (!svc.active_remote) {
      ws.notify("当前未连接远端 SSH");
      return;
    }
    int local_port = 0;
    std::string err;
    if (svc.active_remote->forward_port(port, local_port, err)) {
      sync_remote_panel(ws, svc);
      ws.notify("已转发远端端口 " + std::to_string(port) + " -> 127.0.0.1:" +
                std::to_string(local_port));
    } else {
      ws.notify("端口转发失败：" + err);
    }
  };

  ui::RemotePanel::Actions ract;
  ract.on_add_host = [&ws, &svc] {
    ws.open_prompt("连接 SSH 主机（支持 ~/.ssh/config 别名、user@host:port 或 ssh 命令）", "",
                   [&ws, &svc](const std::string& host) {
                     if (!host.empty())
                       start_remote_connect(ws, svc, host, "", RemoteOpenMode::SmartPicker);
                   });
  };
  ract.on_refresh = [&ws, &svc] { sync_remote_panel(ws, svc); };
  ract.on_connect_host = [&ws, &svc](const std::string& host, const std::string& folder) {
    if (svc.active_remote && svc.active_remote->state() == RemoteConnState::Ready &&
        svc.active_remote->target_host() == host) {
      if (!folder.empty()) {
        if (ws.root_dir() != folder) ws.open_folder_ui(folder);
      } else {
        start_remote_repo_picker_async(ws, svc);
      }
      return;
    }
    start_remote_connect(ws, svc, host, folder,
                         folder.empty() ? RemoteOpenMode::SmartPicker : RemoteOpenMode::DirectFolder);
  };
  ract.on_browse_folder = [&ws, &svc](const std::string& host) {
    if (svc.active_remote && svc.active_remote->state() == RemoteConnState::Ready &&
        (host.empty() || svc.active_remote->target_host() == host)) {
      ws.show_open_folder();
      return;
    }
    if (!host.empty())
      start_remote_connect(ws, svc, host, "", RemoteOpenMode::BrowseDialog);
  };
  ract.on_disconnect = [&ws, &svc] { switch_to_local(ws, svc); };
  ract.on_add_forward = [&ws, &svc] { open_port_forward_picker(ws, svc); };
  ract.on_remove_forward = [&ws, &svc](int port) {
    if (!svc.active_remote) return;
    svc.active_remote->unforward_port(port);
    sync_remote_panel(ws, svc);
    ws.notify("已停止转发端口 :" + std::to_string(port));
  };
  ract.on_remove_folder = [&ws, &svc](const std::string& host, const std::string& folder) {
    remove_recent_remote_folder(host, folder);
    sync_remote_panel(ws, svc);
  };
  ws.remote_panel().set_actions(std::move(ract));
  sync_remote_panel(ws, svc);
}

void sync_remote_panel(ui::Workspace& ws, HostServices& svc) {
  const std::vector<RecentRemoteHost> recents = load_recent_remote_hosts();
  const std::vector<SshHostEntry> cfg_hosts = parse_ssh_config_hosts();

  std::vector<ui::RemotePanel::HostItem> items;
  auto folders_for = [&](const std::string& alias) {
    for (const RecentRemoteHost& r : recents) {
      if (r.host == alias) return r.folders;
    }
    return std::vector<std::string>{};
  };

  for (const RecentRemoteHost& rec : recents) {
    ui::RemotePanel::HostItem item;
    item.alias = rec.host;
    for (const SshHostEntry& c : cfg_hosts) {
      if (c.alias == rec.host) {
        std::string d = c.hostname;
        if (!c.user.empty()) d = c.user + "@" + (d.empty() ? c.alias : d);
        if (!c.port.empty()) d += ":" + c.port;
        item.detail = std::move(d);
        break;
      }
    }
    if (item.detail.empty()) item.detail = "最近连接";
    item.folders = rec.folders;
    const bool is_cur = (svc.active_remote && svc.active_remote->target_host() == item.alias) ||
                        (svc.pending_remote && svc.pending_remote->target_host() == item.alias);
    item.expanded = is_cur || !item.folders.empty();
    items.push_back(std::move(item));
  }
  for (const SshHostEntry& c : cfg_hosts) {
    const bool exists = std::any_of(items.begin(), items.end(),
                                    [&](const ui::RemotePanel::HostItem& it) {
                                      return it.alias == c.alias;
                                    });
    if (exists) continue;
    ui::RemotePanel::HostItem item;
    item.alias = c.alias;
    std::string d = c.hostname;
    if (!c.user.empty()) d = c.user + "@" + (d.empty() ? c.alias : d);
    if (!c.port.empty()) d += ":" + c.port;
    if (d.empty()) d = "~/.ssh/config";
    item.detail = std::move(d);
    item.folders = folders_for(c.alias);
    const bool is_cur = (svc.active_remote && svc.active_remote->target_host() == item.alias) ||
                        (svc.pending_remote && svc.pending_remote->target_host() == item.alias);
    item.expanded = is_cur || !item.folders.empty();
    items.push_back(std::move(item));
  }
  ws.remote_panel().set_hosts(std::move(items));

  std::vector<ui::RemotePanel::ForwardItem> fwds;
  if (svc.active_remote) {
    for (const ForwardedPort& fp : svc.active_remote->forwarded_ports()) {
      fwds.push_back(ui::RemotePanel::ForwardItem{fp.remote_port, fp.local_port});
    }
    ws.remote_panel().set_connection(
        svc.active_remote->target_host(), ws.root_dir(),
        svc.active_remote->state() == RemoteConnState::Ready, false);
  } else if (svc.pending_remote) {
    ws.remote_panel().set_connection(svc.pending_remote->target_host(), "", false, true,
                                     svc.pending_remote->progress());
  } else {
    ws.remote_panel().set_connection("", "", false, false);
  }
  ws.remote_panel().set_forwards(std::move(fwds));
}

void start_remote_connect(ui::Workspace& ws, HostServices& svc, std::string host,
                          std::string initial_folder, RemoteOpenMode mode) {
  if (host.empty()) return;
  // 若同主机正处于 SSH 握手中，直接复用并更新待打开目标目录，避免连续点击/双击打断第一条连接再起第二条
  if (svc.pending_remote &&
      svc.pending_remote->state() == RemoteConnState::Connecting &&
      svc.pending_remote->target_host() == host) {
    if (!initial_folder.empty()) {
      svc.pending_remote_folder = initial_folder;
      svc.pending_remote_mode = RemoteOpenMode::DirectFolder;
    } else if (svc.pending_remote_folder.empty()) {
      svc.pending_remote_mode = mode;
    }
    return;
  }
  if (svc.pending_remote) {
    svc.pending_init_gen.fetch_add(1);
    svc.pending_init_session.reset();
    {
      std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
      svc.pending_init_result.reset();
    }
    retire_remote_async(svc, std::move(svc.pending_remote), false);
  }
  svc.askpass_active = false;
  svc.pending_remote_folder = initial_folder;
  svc.pending_remote_mode =
      !initial_folder.empty() ? RemoteOpenMode::DirectFolder : mode;
  std::shared_ptr<RemoteSession> session = RemoteSession::create();
  svc.pending_remote = session;
  svc.pending_remote_progress.clear();
  ws.set_remote_status(host, false, true);
  sync_remote_panel(ws, svc);
  ws.notify("正在连接 SSH: " + host + "…");
  ws.remote_log("[SSH] 正在连接 " + host + "…\n");
  ws.show_remote_log();
  if (!session->start_connect(host, svc.self_exe_path, svc.on_remote_wake)) {
    const std::string err = session->last_error();
    svc.pending_remote.reset();
    svc.pending_remote_progress.clear();
    if (svc.active_remote)
      ws.set_remote_status(svc.active_remote->target_host(),
                           svc.active_remote->state() == RemoteConnState::Ready, false);
    else
      ws.set_remote_status("", false, false);
    sync_remote_panel(ws, svc);
    ws.remote_log("[SSH] 连接失败：" + (err.empty() ? std::string("启动 OpenSSH 失败") : err) +
                  "\n");
    ws.notify(err.empty() ? "启动 OpenSSH 失败" : err);
  } else {
    const std::string stage = session->progress();
    svc.pending_remote_progress = stage;
    ws.set_remote_progress(stage);
    ws.remote_log("[SSH] " + stage + "\n");
    sync_remote_panel(ws, svc);
  }
}

void switch_to_local(ui::Workspace& ws, HostServices& svc) {
  if (!ws.root_dir().empty()) ws.save_settings();
  svc.pending_init_gen.fetch_add(1);
  svc.pending_picker_gen.fetch_add(1);
  svc.pending_init_session.reset();
  {
    std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
    svc.pending_init_result.reset();
    svc.pending_picker_dirs.reset();
  }
  svc.pending_remote_progress.clear();
  if (svc.pending_remote) retire_remote_async(svc, std::move(svc.pending_remote), false);
  if (svc.active_remote) {
    if (!ws.root_dir().empty())
      save_recent_remote_host(svc.active_remote->target_host(), ws.root_dir());
    retire_remote_async(svc, std::move(svc.active_remote), true);
  }
  svc.watcher.stop();
  svc.watched_roots_key.clear();
  svc.fs_changed.store(false);
  for (auto& [id, sh] : svc.shells) {
    if (sh) sh->stop();
  }
  svc.shells.clear();
  svc.lsp_cpp.stop();
  svc.lsp_py.stop();
  svc.py_complete.stop();
  svc.lsp_cpp.attach(nullptr);
  svc.lsp_py.attach(nullptr);
  svc.py_complete.attach(nullptr);
  svc.dap.stop();
  svc.lsp_cpp_remote_transport.reset();
  svc.lsp_py_remote_transport.reset();
  svc.py_complete_remote_transport.reset();
  if (svc.remote_proc) {
    svc.remote_proc->kill();
    svc.remote_proc.reset();
  }
  svc.active_remote.reset();
  svc.askpass_active = false;
  svc.remote_disconnect_notified = false;

  bind_local_callbacks(ws, svc);
  ws.set_vfs(&core::local_vfs());
  std::string local_root = ws.last_workspace();
  std::error_code ec;
  if (local_root.empty() || !std::filesystem::is_directory(core::io_path(local_root), ec)) {
    const std::string cwd = core::from_path(std::filesystem::current_path(ec));
    local_root = ec ? std::string{} : cwd;
  }
  ws.reset_for_remote_switch(local_root);
  ws.set_remote_status("", false, false);
  ws.restore_session();
  sync_remote_panel(ws, svc);
  ws.notify("已切回本地工作区");
}

void open_remote_menu(ui::Workspace& ws, HostServices& svc) {
  std::vector<ui::Picker::Item> items;
  if (svc.active_remote) {
    const std::string host = svc.active_remote->target_host();
    const bool ready = svc.active_remote->state() == RemoteConnState::Ready;
    if (ready) {
      items.push_back({"端口转发 (ssh -N -L)…", "",
                       [&ws, &svc] { open_port_forward_picker(ws, svc); }});
    } else {
      items.push_back({"重新连接 SSH: " + host, "", [&ws, &svc, host] {
                         start_remote_connect(ws, svc, host, ws.root_dir(),
                                              ws.root_dir().empty() ? RemoteOpenMode::SmartPicker
                                                                    : RemoteOpenMode::DirectFolder);
                       }});
    }
    items.push_back({"断开 SSH 并切回本地", "",
                     [&ws, &svc] { switch_to_local(ws, svc); }});
    ws.open_picker("Remote SSH · " + host, std::move(items));
    return;
  }

  items.push_back({"打开远程开发侧边栏", "",
                   [&ws] { ws.open_remote_sidebar(); }});
  items.push_back({"+ 输入新的 SSH 主机…", "", [&ws, &svc] {
                     ws.open_prompt("连接到远端 Linux（user@host 或 ~/.ssh/config 别名）", "",
                                    [&ws, &svc](const std::string& host) {
                                      if (!host.empty())
                                        start_remote_connect(ws, svc, host, "",
                                                             RemoteOpenMode::SmartPicker);
                                    });
                   }});
  for (const RecentRemoteHost& rec : load_recent_remote_hosts()) {
    const std::string h = rec.host;
    const std::string f = rec.folder;
    items.push_back({h, f,
                     [&ws, &svc, h, f] {
                       start_remote_connect(ws, svc, h, f,
                                            f.empty() ? RemoteOpenMode::SmartPicker
                                                      : RemoteOpenMode::DirectFolder);
                     }});
  }
  for (const SshHostEntry& e : parse_ssh_config_hosts()) {
    std::string detail = e.hostname;
    if (!e.user.empty()) detail = e.user + "@" + (detail.empty() ? e.alias : detail);
    if (!e.port.empty()) detail += ":" + e.port;
    const std::string alias = e.alias;
    items.push_back({alias, std::move(detail),
                     [&ws, &svc, alias] {
                       start_remote_connect(ws, svc, alias, "", RemoteOpenMode::SmartPicker);
                     }});
  }
  ws.open_picker("Remote SSH · 选择主机", std::move(items));
}

void open_initial_workspace(ui::Workspace& ws, const std::vector<std::string>& files) {
  if (files.empty()) {
    std::error_code ec;
    const std::string last = ws.last_workspace();
    if (!last.empty() && std::filesystem::is_directory(core::io_path(last), ec)) {
      ws.open_folder(last);
      ws.restore_session();
    } else if (ws.recent_workspaces().empty()) {
      const std::string cwd = core::from_path(std::filesystem::current_path(ec));
      const std::string home = core::local_vfs().home_dir();
      // Finder / LaunchServices 启动进程 cwd 常为 "/" 或用户主目录；此时停在干净欢迎屏，不乱开根目录。
      if (!ec && !cwd.empty() && cwd != "/" && cwd != home) {
        ws.open_folder(cwd);
        ws.restore_session();
      }
    }
  } else {
    ws.open_arguments(files);
  }
}

bool pump_workspace_runtime(ui::Workspace& ws, HostServices& svc) {
  bool dirty = false;
  svc.drain_remote_wake();

  auto pump_askpass = [&](const std::shared_ptr<RemoteSession>& sess) {
    if (!sess || svc.askpass_active) return;
    AskpassPrompt req;
    if (sess->askpass().poll_request(req)) {
      svc.askpass_active = true;
      const std::weak_ptr<RemoteSession> wsess = sess;
      const uint64_t req_id = req.id;
      ws.open_auth_prompt(
          req.prompt, req.masked,
          [&svc, wsess, req_id](const std::string& secret) {
            svc.askpass_active = false;
            if (auto s = wsess.lock()) s->askpass().respond(req_id, true, secret);
          },
          [&svc, wsess, req_id]() {
            svc.askpass_active = false;
            if (auto s = wsess.lock()) s->askpass().respond(req_id, false, "");
          });
      dirty = true;
    }
  };

  if (svc.pending_remote) {
    pump_askpass(svc.pending_remote);
    const std::string stage = svc.pending_remote->progress();
    if (stage != svc.pending_remote_progress) {
      svc.pending_remote_progress = stage;
      ws.set_remote_progress(stage);
      if (!stage.empty())
        ws.remote_log("[SSH] " + svc.pending_remote->target_host() + " · " + stage + "\n");
      sync_remote_panel(ws, svc);
      dirty = true;
    }
    const RemoteConnState st = svc.pending_remote->state();
    if (st == RemoteConnState::Ready) {
      if (svc.pending_init_session != svc.pending_remote) {
        if (svc.pending_init_thread.joinable()) svc.pending_init_thread.join();
        svc.pending_init_session = svc.pending_remote;
        const uint64_t gen = svc.pending_init_gen.fetch_add(1) + 1;
        std::shared_ptr<RemoteSession> sess = svc.pending_remote;
        const std::string folder = svc.pending_remote_folder;
        const RemoteOpenMode mode = svc.pending_remote_mode;
        std::vector<std::string> expanded;
        std::vector<std::string> session_files;
        if (mode == RemoteOpenMode::DirectFolder && !folder.empty()) {
          ws.peek_local_remote_state(sess->vfs().target_label(), folder, expanded, session_files);
        }
        svc.pending_init_thread = std::thread(
            [&svc, gen, sess, folder, mode, expanded = std::move(expanded),
             session_files = std::move(session_files)]() {
              auto res = std::make_shared<PendingRemotePrefetch>();
              res->gen = gen;
              res->session = sess;
              res->folder = folder;
              res->mode = mode;
              res->home_dir = sess->home_dir().empty() ? std::string("/") : sess->home_dir();
              if (mode == RemoteOpenMode::DirectFolder && !folder.empty()) {
                res->folder_data = ui::Workspace::prefetch_remote_folder(
                    sess->vfs(), folder, expanded, session_files);
              } else if (mode == RemoteOpenMode::SmartPicker) {
                res->home_dirs = sess->vfs().list_dir(res->home_dir);
              } else if (mode == RemoteOpenMode::BrowseDialog) {
                res->browse_stat = sess->vfs().stat(res->home_dir);
                if (res->browse_stat.is_dir)
                  res->browse_entries = sess->vfs().list_dir(res->home_dir);
              }
              {
                std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
                if (svc.pending_init_gen.load() == gen) svc.pending_init_result = std::move(res);
              }
              if (svc.on_remote_wake) svc.on_remote_wake();
            });
      }
      std::shared_ptr<PendingRemotePrefetch> ready_res;
      {
        std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
        if (svc.pending_init_result &&
            svc.pending_init_result->gen == svc.pending_init_gen.load() &&
            svc.pending_init_result->session == svc.pending_remote) {
          ready_res = std::move(svc.pending_init_result);
        }
      }
      if (ready_res) {
        if (svc.pending_init_thread.joinable()) svc.pending_init_thread.join();
        const std::string host = ready_res->session ? ready_res->session->target_host() : "";
        const std::string folder_label =
            ready_res->folder.empty() ? ready_res->home_dir : ready_res->folder;
        svc.pending_init_session.reset();
        svc.pending_remote.reset();
        svc.pending_remote_folder.clear();
        svc.pending_remote_mode = RemoteOpenMode::SmartPicker;
        svc.pending_remote_progress.clear();
        apply_remote_session(ws, svc, std::move(ready_res));
        ws.set_remote_progress("");
        // 切换工作区时 reset_for_remote_switch 会清空输出面板，因此成功行在切换后补写。
        ws.remote_log("[SSH] 已连接 " + host +
                      (folder_label.empty() ? std::string() : "（" + folder_label + "）") + "\n");
        dirty = true;
      }
    } else if (st == RemoteConnState::Failed || st == RemoteConnState::Disconnected) {
      const std::string err = svc.pending_remote->last_error();
      const std::string host = svc.pending_remote->target_host();
      svc.pending_init_gen.fetch_add(1);
      svc.pending_init_session.reset();
      {
        std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
        svc.pending_init_result.reset();
      }
      retire_remote_async(svc, std::move(svc.pending_remote), false);
      svc.pending_remote_progress.clear();
      svc.pending_remote_folder.clear();
      svc.pending_remote_mode = RemoteOpenMode::SmartPicker;
      if (svc.active_remote)
        ws.set_remote_status(svc.active_remote->target_host(),
                             svc.active_remote->state() == RemoteConnState::Ready, false);
      else
        ws.set_remote_status("", false, false);
      sync_remote_panel(ws, svc);
      ws.set_remote_progress("");
      const std::string msg = err.empty() ? "SSH 连接失败" : err;
      ws.remote_log("[SSH] 连接 " + host + " 失败：" + msg + "\n");
      ws.notify(msg);
      dirty = true;
    }
  }

  {
    std::shared_ptr<PendingRepoPickerDirs> picker_res;
    {
      std::lock_guard<std::mutex> lk(svc.remote_bg_mu);
      if (svc.pending_picker_dirs &&
          svc.pending_picker_dirs->gen == svc.pending_picker_gen.load()) {
        picker_res = std::move(svc.pending_picker_dirs);
      }
    }
    if (picker_res && picker_res->session == svc.active_remote) {
      open_remote_repo_picker_with_dirs(ws, svc, picker_res->home_dirs);
      dirty = true;
    }
  }

  if (ws.poll_remote_async()) {
    dirty = true;
  }

  if (svc.active_remote) {
    pump_askpass(svc.active_remote);
    if (svc.active_remote->state() == RemoteConnState::Disconnected &&
        !svc.remote_disconnect_notified) {
      svc.remote_disconnect_notified = true;
      ws.set_remote_status(svc.active_remote->target_host(), false, false);
      sync_remote_panel(ws, svc);
      ws.remote_log("[SSH] 与 " + svc.active_remote->target_host() + " 的连接已断开\n");
      ws.notify("SSH 连接已断开，点击左下角 SSH 或远程侧边栏可重新连接");
      dirty = true;
    }
    if (svc.active_remote->take_fs_dirty()) svc.fs_changed.store(true);
    if (!ws.root_dir().empty() && ws.root_dir() != svc.active_remote_last_folder &&
        svc.active_remote->state() == RemoteConnState::Ready) {
      svc.active_remote_last_folder = ws.root_dir();
      if (ws.root_dir() != svc.active_remote->home_dir()) {
        save_recent_remote_host(svc.active_remote->target_host(), svc.active_remote_last_folder);
      }
      sync_remote_panel(ws, svc);
    }
  }

  if (ws.poll_process()) dirty = true;
  if (ws.poll_git_marks()) dirty = true;

  const int tabs = ws.term_tab_count();
  const int ipy_count = ws.ipython_console_count();
  std::vector<int> ipy_ids;
  ipy_ids.reserve(static_cast<size_t>(std::max(0, ipy_count)));
  for (int i = 0; i < ipy_count; ++i) {
    const int id = ws.ipython_shell_id_at(i);
    if (id > 0) ipy_ids.push_back(id);
  }
  for (auto it = svc.shells.begin(); it != svc.shells.end();) {
    bool alive = false;
    for (int i = 0; i < tabs; ++i) {
      if (ws.term_tab_id(i) == it->first) {
        alive = true;
        break;
      }
    }
    for (int id : ipy_ids)
      if (it->first == id) {
        alive = true;
        break;
      }
    if (!alive) {
      it->second->stop();
      it = svc.shells.erase(it);
      dirty = true;
    } else {
      ++it;
    }
  }
  for (int i = 0; i < tabs; ++i) {
    std::unique_ptr<IShell>& slot = svc.shells[ws.term_tab_id(i)];
    if (!slot) slot = svc.shell_factory ? svc.shell_factory() : std::make_unique<Shell>();
    IShell& sh = *slot;
    std::string dir;
    if (ws.term_wants_kill(i) && sh.running()) {
      sh.stop();
      ws.term_set_running(i, false);
      dirty = true;
    }
    if (ws.term_wants_start(i, dir)) {
      const std::string venv = ws.active_python_venv_dir();
      if (!venv.empty()) {
        sh.start_with_venv(dir, ws.term_cols(i), ws.term_rows(i), venv);
      } else {
        sh.start(dir, ws.term_cols(i), ws.term_rows(i));
      }
      ws.term_set_running(i, sh.running());
      dirty = true;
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
      }
    } else if (ws.term_running(i)) {
      // shell 在两次 tick 之间自己退出（IPython exit() 后 exec 顶替的 shell 结束）：
      // 必须把 UI 侧 running 也置 false，下一次发送才能发现并重启控制台。
      ws.term_set_running(i, false);
      dirty = true;
    }
  }
  // 右侧 IPython 多控制台：每个控制台独立 shell id，与底部终端共用同一套 PTY 泵。
  for (int ipy_idx = 0; ipy_idx < ipy_count; ++ipy_idx) {
    const int ipy_id = ws.ipython_shell_id_at(ipy_idx);
    if (ipy_id <= 0) continue;
    std::unique_ptr<IShell>& slot = svc.shells[ipy_id];
    if (!slot) slot = svc.shell_factory ? svc.shell_factory() : std::make_unique<Shell>();
    IShell& sh = *slot;
    std::string dir;
    std::string ipy_cmd;
    if (ws.ipython_wants_kill_at(ipy_idx) && sh.running()) {
      sh.stop();
      ws.ipython_set_running_at(ipy_idx, false);
      dirty = true;
    }
    if (ws.ipython_wants_start_at(ipy_idx, dir, ipy_cmd)) {
      sh.start(dir, ws.ipython_cols_at(ipy_idx), ws.ipython_rows_at(ipy_idx), ipy_cmd);
      ws.ipython_set_running_at(ipy_idx, sh.running());
      dirty = true;
    }
    if (sh.running()) {
      int cols = 0, rows = 0;
      if (ws.ipython_take_resize_at(ipy_idx, cols, rows)) sh.resize(cols, rows);
      const std::string out = sh.read();
      if (!out.empty()) {
        ws.ipython_feed_at(ipy_idx, out);
        if (ws.ipython_panel_visible()) dirty = true;
      }
      std::string in;
      if (ws.ipython_take_input_at(ipy_idx, in)) sh.write(in);
      if (!sh.running()) {
        ws.ipython_set_running_at(ipy_idx, false);
        dirty = true;
      }
    } else if (ws.ipython_running_at(ipy_idx)) {
      ws.ipython_set_running_at(ipy_idx, false);
      dirty = true;
    }
  }

  ws.repl_tick();
  svc.lsp_cpp.pump();
  svc.lsp_py.pump();
  svc.py_complete.pump();
  svc.dap.pump();
  if (ws.lsp_tick()) dirty = true;
  if (ws.data_tick()) dirty = true;
  if (ws.image_browser_tick()) dirty = true;
  if (ws.ports_tick()) dirty = true;
  if (ws.hover_tick()) dirty = true;
  if (ws.toast_tick()) dirty = true;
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
      if (std::shared_ptr<RemoteSession> rs = svc.active_remote) {
        enqueue_remote_bg(svc, [rs]() {
          if (rs->state() == RemoteConnState::Ready) rs->watch_stop();
        });
      }
      svc.watched_roots_key = key;
      if (roots.size() == 1) {
        if (std::shared_ptr<RemoteSession> rs = svc.active_remote) {
          const std::string root = roots.front();
          enqueue_remote_bg(svc, [rs, root]() {
            if (rs->state() == RemoteConnState::Ready) rs->watch_start(root);
          });
        } else {
          svc.watcher.start(roots.front(), [&svc] { svc.fs_changed.store(true); });
        }
      }
    }
  }
  if (svc.fs_changed.exchange(false)) ws.force_disk_refresh();
  if (ws.disk_tick()) dirty = true;
  if (ws.poll_search()) dirty = true;
  if (ws.poll_scm()) dirty = true;
  if (ws.poll_git_marks()) dirty = true;
  if (ws.poll_git_log()) dirty = true;
  if (ws.poll_git_commit()) dirty = true;
  if (ws.poll_timeline()) dirty = true;
  if (ws.needs_highlight()) {
    ws.invalidate_editors();
    dirty = true;
  }
  if (ws.animating()) dirty = true;
  return dirty;
}

}  // namespace platform
