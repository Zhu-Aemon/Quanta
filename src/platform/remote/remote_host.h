#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "core/file.h"
#include "core/lsp_transport.h"
#include "core/ports.h"
#include "core/search.h"
#include "core/vfs.h"
#include "platform/remote/ssh_askpass.h"
#include "platform/shell.h"
#include "ui/process_host.h"

namespace platform {

enum class RemoteConnState {
  Idle,
  Connecting,
  Ready,
  Disconnected,
  Failed,
};

struct ForwardedPort {
  int remote_port = 0;
  int local_port = 0;
};

/// 通过单个 OpenSSH (`ssh -T`) 会话管理远端 Linux 主机上的 `quanta-agent`：
/// 负责按需自动部署/复用远端 agent、非阻塞 askpass 弹窗、RPC 与多路流转发。
class RemoteSession : public std::enable_shared_from_this<RemoteSession> {
 public:
  static std::shared_ptr<RemoteSession> create();
  ~RemoteSession();
  RemoteSession(const RemoteSession&) = delete;
  RemoteSession& operator=(const RemoteSession&) = delete;

  bool start_connect(const std::string& target_host, const std::string& self_exe_path,
                     std::function<void()> on_wake = {});
  /// 测试或本地管道桥接用：直接启动给定 argv（例如本地 quanta-agent 可执行文件），不走 ssh。
  bool start_command(const std::vector<std::string>& argv, const std::string& display_host,
                     std::function<void()> on_wake = {});
  void clear_wake_callback();
  void disconnect();

  RemoteConnState state() const;
  std::string target_host() const;
  std::string home_dir() const;
  std::string remote_arch() const;
  std::string last_error() const;
  /// 当前连接阶段文案（连接/上传 agent/握手等，供界面实时显示）。
  std::string progress() const;

  SshAskpassServer& askpass();
  int wake_fd() const;
  void drain_wake();
  bool take_fs_dirty();

  core::Vfs& vfs();
  std::unique_ptr<IShell> create_shell();
  std::unique_ptr<ui::ProcessHost> create_process_host();
  std::unique_ptr<core::LspTransport> create_lsp_transport(bool is_dap);

  std::string exec(const std::string& cmd, int* exit_code = nullptr, int timeout_ms = 15000);
  /// 探测远端命令是否可用：exists_only 为 true 时仅查 PATH（如无 --version 的 langserver）。
  bool tool_available(const std::string& name, bool exists_only = false);
  std::vector<core::PortInfo> list_ports();
  bool probe_disk(const std::vector<std::string>& dirs, const std::vector<std::string>& files,
                  std::map<std::string, std::vector<core::DirEntry>>& dirs_out,
                  std::map<std::string, core::FileStat>& files_out);
  core::SearchResult search(const std::vector<std::string>& roots, const std::string& query,
                            size_t max_results, const std::vector<std::string>& excludes,
                            const std::vector<std::string>& includes,
                            const core::SearchOptions& opt);
  bool watch_start(const std::string& root);
  void watch_stop();

  bool forward_port(int remote_port, int& out_local_port, std::string& err);
  void unforward_port(int remote_port);
  std::vector<ForwardedPort> forwarded_ports() const;

  struct Impl;

 private:
  RemoteSession();
  std::shared_ptr<Impl> impl_;
};

}  // namespace platform
