#pragma once

#include <chrono>

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/json.h"
#include "core/lsp_transport.h"

namespace core {

struct DapFrame {
  int id = 0;
  std::string name;
  std::string path;
  int line = 1;  // 1 基
};

struct DapBreakpoint {
  int line = 1;
  std::string condition;
  /// 日志点：命中时打印这条消息而不停下（用 {表达式} 插值）。
  std::string log_message;
};

struct DapVar {
  std::string name;
  std::string value;
  std::string type;
};

/// 极简 DAP 客户端：initialize/launch/断点/继续/单步/栈与变量。
/// 与 LspClient 一样单线程，由事件循环在 fd 可读时调 pump()。
class DapClient {
 public:
  void attach(std::unique_ptr<LspTransport> transport) {
    owned_ = std::move(transport);
    transport_ = owned_.get();
  }
  bool start(const std::string& command, const std::string& cwd);
  /// 附加到已经 `debugpy.listen(host, port)` 的目标：直接连它的 DAP 端口。
  bool start_attach(const std::string& host, int port);
  void stop();
  bool running() const { return transport_ && transport_->alive(); }
  int fd() const { return transport_ ? transport_->fd() : -1; }
  void pump();

  /// 发起启动会话；等 initialized 事件到达后由 UI 补断点再 configuration_done()。
  void launch(const std::string& program, const std::string& cwd,
              const std::string& stop_on_entry = "false",
              const std::vector<std::string>& args = {},
              const std::vector<std::pair<std::string, std::string>>& env = {});
  void set_breakpoints(const std::string& path, const std::vector<DapBreakpoint>& points);
  /// filters 取 "uncaught" / "caught"，空表示都不在异常处停下。
  void set_exception_breakpoints(const std::vector<std::string>& filters);
  /// 在当前栈顶帧里求值，结果通过 on_evaluate 回来。
  void evaluate(const std::string& expression);
  void configuration_done();
  void continue_();
  void next();
  void step_in();
  void step_out();
  void pause();

  std::function<void()> on_ready;
  std::function<void(const std::string& path, int line, const std::string& reason)> on_stopped;
  std::function<void()> on_continued;
  std::function<void(const std::string& text)> on_output;
  std::function<void()> on_terminated;
  /// 适配器进程自己没了（崩溃或被外部杀掉），且没有 terminated 事件；只报一次。
  std::function<void()> on_disconnect;
  std::function<void(const std::vector<DapFrame>&)> on_stack;
  std::function<void(const std::vector<DapVar>&)> on_variables;
  std::function<void(const std::string& value)> on_evaluate;
  std::function<void(const std::string& text)> on_log;

 private:
  void post(const Json& message);
  void handle(const Json& message);
  void handle_response(int request_seq, const Json& body, bool success, const std::string& message);
  void handle_event(const std::string& event, const Json& body);
  int send_request(const std::string& command, Json arguments);
  int send_frame_request(const std::string& command, Json arguments);
  void error(const std::string& text);

  core::LspTransport* transport_ = nullptr;
  std::unique_ptr<core::LspTransport> owned_;
  std::map<int, std::string> requests_;  // seq -> command
  std::map<int, unsigned> request_epochs_;  // 求值/栈/作用域/变量请求 -> 栈帧代次
  unsigned evaluation_epoch_ = 0;
  std::string buffer_;
  std::string pending_program_;
  std::string pending_cwd_;
  std::string pending_stop_on_entry_ = "false";
  std::vector<std::string> pending_args_;
  std::vector<std::pair<std::string, std::string>> pending_env_;
  int bp_pending_ = 0;      // 还没回的 setBreakpoints 请求数
  bool config_queued_ = false;
  bool config_delayed_ = false;
  std::chrono::steady_clock::time_point config_at_;
  bool pending_ready_ = false;
  std::chrono::steady_clock::time_point ready_at_;
  bool pending_launch_ = false;
  bool pending_attach_ = false;
  std::string attach_host_;
  int attach_port_ = 0;
  int next_seq_ = 1;
  int top_frame_ = 0;
  bool has_top_frame_ = false;
  int thread_id_ = 1;
  bool terminated_ = false;
  bool disconnect_reported_ = false;
  bool stopping_ = false;
};

}  // namespace core
