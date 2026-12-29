#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace platform {

/// 在 main() 最开头调用：若进程是被 OpenSSH 通过 QUANTA_ASKPASS_IPC 拉起的 askpass 助手，
/// 则向主进程回环 socket 请求口令/确认后直接退出（返回退出码 0/1）；否则返回 std::nullopt。
std::optional<int> maybe_run_ssh_askpass_helper(int argc, char** argv);
std::optional<int> maybe_run_ssh_askpass_helper(const std::vector<std::string>& args);

struct AskpassPrompt {
  uint64_t id = 0;
  std::string prompt;
  bool masked = true;
};

/// 供 OpenSSH `SSH_ASKPASS` + `SSH_ASKPASS_REQUIRE=force` 使用的回环 IPC 服务端。
/// 主进程非阻塞拉取请求并交给 ui::Prompt::open_auth 弹窗，不会卡死 GUI 事件循环。
class SshAskpassServer {
 public:
  SshAskpassServer();
  ~SshAskpassServer();
  SshAskpassServer(const SshAskpassServer&) = delete;
  SshAskpassServer& operator=(const SshAskpassServer&) = delete;

  bool start(const std::string& self_exe_path, std::function<void()> on_wake = {});
  void stop();

  bool running() const;
  std::string ipc_env() const;
  std::string helper_command() const;

  bool poll_request(AskpassPrompt& out);
  void respond(uint64_t id, bool accepted, const std::string& secret);
  /// 是否有等待用户输入的口令/确认提示（排队中或已弹出尚未响应）。
  bool pending() const;

  struct State;

 private:
  std::unique_ptr<State> state_;
};

/// 查找当前可执行文件的绝对路径（用于生成 SSH_ASKPASS 命令及定位同级 quanta-agent）。
std::string current_executable_path(const char* argv0 = nullptr);

}  // namespace platform
