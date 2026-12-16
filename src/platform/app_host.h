#pragma once

#include <atomic>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/dap_client.h"
#include "core/lsp_client.h"
#include "core/python_complete.h"
#include "platform/process.h"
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

/// 三端共享的后端宿主资源（构建进程、REPL、LSP、DAP、终端 PTY 池）。
struct HostServices {
  ProcessHost proc;
  ProcessHost repl;
  Subprocess lsp_cpp_transport;
  Subprocess lsp_py_transport;
  core::LspClient lsp_cpp;
  core::LspClient lsp_py;
  Subprocess py_complete_transport;
  core::PythonCompleter py_complete;
  core::DapClient dap;
  std::unordered_map<int, std::unique_ptr<Shell>> shells;
  // 目录监听：有变化就尽早刷新，轮询仍保留作为兜底（POSIX 侧暂无实现）。
  DirectoryWatcher watcher;
  std::string watched_roots_key;
  std::atomic<bool> fs_changed{false};

  bool has_activity(const ui::Workspace& ws) const;
};

/// 绑定与窗口系统无关的服务回调（编解码、原子写、端口扫描、git、格式化、LSP/DAP/ProcessHost）。
void bind_workspace_host(ui::Workspace& ws, HostServices& svc, const std::string& renderer_name,
                         const std::string& cpp_dap_command, bool warn_non_ascii_dap);

/// 打开命令行参数或恢复上次工作区/会话。
void open_initial_workspace(ui::Workspace& ws, const std::vector<std::string>& files);

/// 同步终端 PTY 读写、构建/REPL/LSP/DAP 轮询与 Workspace 定时器；返回是否需要重绘。
bool pump_workspace_runtime(ui::Workspace& ws, HostServices& svc);

}  // namespace platform
