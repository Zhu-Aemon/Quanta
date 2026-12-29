#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "core/dap_client.h"
#include "core/lsp_client.h"
#include "core/python_complete.h"
#include "platform/process.h"
#include "platform/remote/remote_host.h"
#include "platform/shell.h"
#include "platform/subprocess.h"
#include "platform/watch.h"
#include "ui/theme.h"

namespace ui {
class Workspace;
}

namespace platform {

/// 三端共享的命令行解析结果（--help / --version / --theme / --light / --dark / --png）。
struct CliArgs {
  std::string theme_name;
  bool theme_explicit = false;
  std::string png_out;
  std::vector<std::string> files;
  bool exited = false;
  int exit_code = 0;
};

CliArgs parse_cli_args(const std::vector<std::string>& raw_args, const char* version);
CliArgs parse_cli_args(int argc, char** argv, const char* version);

/// 无头出图入口：--png 参数共用同一套 Cairo 离屏渲染逻辑。
int render_headless_png(const ui::Theme& theme, const std::vector<std::string>& files,
                        const std::string& out, int width, int height, int font_px);

enum class RemoteOpenMode {
  SmartPicker,
  DirectFolder,
  BrowseDialog,
};

struct PendingRemotePrefetch;
struct PendingRepoPickerDirs;

/// 三端共享的后端宿主资源（构建进程、REPL、LSP、DAP、终端 PTY 池）。
struct HostServices {
  ProcessHost proc;
  ProcessHost repl;
  std::unique_ptr<ui::ProcessHost> remote_proc;
  Subprocess lsp_cpp_transport;
  Subprocess lsp_py_transport;
  std::unique_ptr<core::LspTransport> lsp_cpp_remote_transport;
  std::unique_ptr<core::LspTransport> lsp_py_remote_transport;
  std::unique_ptr<core::LspTransport> py_complete_remote_transport;
  core::LspClient lsp_cpp;
  core::LspClient lsp_py;
  Subprocess py_complete_transport;
  core::PythonCompleter py_complete;
  core::DapClient dap;
  std::unordered_map<int, std::unique_ptr<IShell>> shells;
  std::function<std::unique_ptr<IShell>()> shell_factory;
  // 目录监听：有变化就尽早刷新，轮询仍保留作为兜底（POSIX 侧暂无实现）。
  DirectoryWatcher watcher;
  std::string watched_roots_key;
  std::atomic<bool> fs_changed{false};

  std::string self_exe_path;
  std::function<void()> on_remote_wake;
  std::string local_cpp_dap_cmd;
  bool local_warn_non_ascii_dap = false;
  std::shared_ptr<RemoteSession> pending_remote;
  std::string pending_remote_progress;
  std::string pending_remote_folder;
  RemoteOpenMode pending_remote_mode = RemoteOpenMode::SmartPicker;
  std::shared_ptr<RemoteSession> active_remote;
  std::string active_remote_last_folder;
  bool askpass_active = false;
  bool remote_disconnect_notified = false;

  std::mutex remote_bg_mu;
  std::condition_variable remote_bg_cv;
  std::deque<std::function<void()>> remote_bg_queue;
  std::thread remote_bg_thread;
  bool remote_bg_started = false;
  bool remote_bg_stop = false;

  std::shared_ptr<RemoteSession> pending_init_session;
  std::thread pending_init_thread;
  std::atomic<uint64_t> pending_init_gen{0};
  std::shared_ptr<PendingRemotePrefetch> pending_init_result;
  std::shared_ptr<PendingRepoPickerDirs> pending_picker_dirs;
  std::atomic<uint64_t> pending_picker_gen{0};

  int remote_wake_fd() const;
  void drain_remote_wake();
  bool has_activity(const ui::Workspace& ws) const;
  /// 退出前同步断开远端连接与后端子进程，避免后台线程在宿主互斥量销毁后触发回调。
  void shutdown();
  bool shutdown_done = false;
  ~HostServices() { shutdown(); }
};

/// 弹出远程 SSH 连接/断开/端口转发菜单。
void open_remote_menu(ui::Workspace& ws, HostServices& svc);
/// 刷新左侧“远程开发 (SSH)”侧边栏的主机、历史项目与端口转发列表。
void sync_remote_panel(ui::Workspace& ws, HostServices& svc);
/// 发起异步 OpenSSH 连接并在就绪后原地切换工作区（按值传参防止回调刷新列表造成悬垂引用）。
void start_remote_connect(ui::Workspace& ws, HostServices& svc, std::string host,
                          std::string initial_folder = {},
                          RemoteOpenMode mode = RemoteOpenMode::SmartPicker);
/// 断开远端会话并原地切回本地工作区。
void switch_to_local(ui::Workspace& ws, HostServices& svc);

/// 绑定与窗口系统无关的服务回调（编解码、原子写、端口扫描、git、格式化、LSP/DAP/ProcessHost）。
void bind_workspace_host(ui::Workspace& ws, HostServices& svc, const std::string& renderer_name,
                         const std::string& cpp_dap_command, bool warn_non_ascii_dap);

/// 打开命令行参数或恢复上次工作区/会话。
void open_initial_workspace(ui::Workspace& ws, const std::vector<std::string>& files);

/// 同步终端 PTY 读写、构建/REPL/LSP/DAP 轮询与 Workspace 定时器；返回是否需要重绘。
bool pump_workspace_runtime(ui::Workspace& ws, HostServices& svc);

}  // namespace platform
