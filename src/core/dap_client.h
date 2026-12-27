#pragma once

#include <chrono>

#include <functional>
#include <map>
#include <memory>
#include <set>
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
  int variables_reference = 0;
};

/// initialize 响应里异常断点过滤器的声明。
struct DapExceptionFilter {
  std::string id;
  std::string label;
  bool is_default = false;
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
  /// gdb（尤其 15）收到 launch 请求就立即运行被调程序；设为 true 时把 launch 推迟到
  /// 上层在 initialized 事件里发完 setBreakpoints 之后，避免短程序在断点装好前跑完。
  void set_defer_launch(bool defer) { defer_launch_ = defer; }
  bool has_real_process() const { return transport_ && transport_->is_process(); }
  void launch(const std::string& program, const std::string& cwd,
              const std::string& stop_on_entry = "false",
              const std::vector<std::string>& args = {},
              const std::vector<std::pair<std::string, std::string>>& env = {},
              bool just_my_code = true);
  void set_breakpoints(const std::string& path, const std::vector<DapBreakpoint>& points);
  /// filters 必须是适配器声明的过滤器 id，空表示不在异常处停下。
  void set_exception_breakpoints(const std::vector<std::string>& filters);
  /// 适配器声明的异常断点过滤器；未声明时为空。
  const std::vector<DapExceptionFilter>& exception_filters() const {
    return exception_filters_;
  }
  bool supports_exception_filter(const std::string& id) const {
    for (const DapExceptionFilter& filter : exception_filters_)
      if (filter.id == id) return true;
    return false;
  }
  /// initialize 响应是否已经回来；没回来时不能断言适配器不支持异常过滤器。
  bool exception_filters_known() const { return exception_filters_known_; }
  /// 在当前选中帧里求值，结果通过 on_evaluate 回来。
  /// context 默认 "watch"；调试控制台传 "repl"（gdb 也接受 bt / info locals 等 CLI 命令）。
  void evaluate(const std::string& expression, const std::string& context = "watch");
  /// 带独立回调的求值（用于调试悬停/行内等并发请求，避免与 watch/控制台响应串台）。
  int evaluate_async(const std::string& expression, const std::string& context,
                     std::function<void(const std::string& value, bool ok)> callback);
  /// 请求某个 variablesReference 的子变量（左侧变量树展开用）。
  int fetch_variables(int variables_reference,
                      std::function<void(const std::vector<DapVar>&)> callback);
  /// 切换当前选中帧并请求它的作用域；旧帧在途响应按代次丢弃。
  void select_frame(int frame_id);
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
  /// 带 category 的 output 事件（stdout/stderr/console/important...）；设置后优先于 on_output。
  std::function<void(const std::string& text, const std::string& category)> on_output_category;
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
  void send_pending_launch();

  core::LspTransport* transport_ = nullptr;
  std::unique_ptr<core::LspTransport> owned_;
  std::map<int, std::string> requests_;  // seq -> command
  std::map<int, unsigned> request_epochs_;  // 求值/栈/作用域/变量请求 -> 栈帧代次
  std::map<int, std::function<void(const std::string&, bool)>> async_eval_cbs_;
  std::map<int, std::function<void(const std::vector<DapVar>&)>> async_var_cbs_;
  std::set<int> scope_var_seqs_;
  int scope_vars_pending_ = 0;
  std::vector<DapVar> scope_vars_accum_;
  unsigned evaluation_epoch_ = 0;
  int pending_evaluates_ = 0;  // 在途 evaluate 数：gdb 函数调用求值会夹临时 continued，不能被当用户继续执行。
  std::vector<DapExceptionFilter> exception_filters_;
  bool exception_filters_known_ = false;
  std::string buffer_;
  std::string pending_program_;
  std::string pending_cwd_;
  std::string pending_stop_on_entry_ = "false";
  std::vector<std::string> pending_args_;
  std::vector<std::pair<std::string, std::string>> pending_env_;
  bool pending_just_my_code_ = true;
  int bp_pending_ = 0;      // 还没回的 setBreakpoints 请求数
  bool config_queued_ = false;
  bool config_delayed_ = false;
  std::chrono::steady_clock::time_point config_at_;
  bool pending_ready_ = false;
  std::chrono::steady_clock::time_point ready_at_;
  bool pending_launch_ = false;
  bool defer_launch_ = false;
  bool pending_attach_ = false;
  std::string attach_host_;
  int attach_port_ = 0;
  int next_seq_ = 1;
  int selected_frame_ = 0;
  bool has_selected_frame_ = false;
  int thread_id_ = 1;
  bool terminated_ = false;
  bool disconnect_reported_ = true;
  bool stopping_ = false;
};

}  // namespace core
