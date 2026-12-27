#include "core/dap_client.h"

#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <thread>

namespace core {

void DapClient::error(const std::string& text) {
  if (on_log) on_log(text);
  else std::fprintf(stderr, "[dap] %s\n", text.c_str());
}

void DapClient::post(const Json& message) {
  if (!transport_ || !transport_->alive()) return;
  const std::string body = message.dump();
  transport_->write("Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body);
}

int DapClient::send_request(const std::string& command, Json arguments) {
  const int seq = next_seq_++;
  requests_[seq] = command;
  Json msg = Json::object();
  msg.set("seq", Json(seq));
  msg.set("type", Json("request"));
  msg.set("command", Json(command));
  msg.set("arguments", std::move(arguments));
  post(msg);
  return seq;
}

int DapClient::send_frame_request(const std::string& command, Json arguments) {
  const int seq = send_request(command, std::move(arguments));
  request_epochs_[seq] = evaluation_epoch_;
  return seq;
}

bool DapClient::start(const std::string& command, const std::string& cwd) {
  if (!transport_) throw std::runtime_error("DapClient 没有绑定传输层");
  stop();
  requests_.clear();
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  pending_evaluates_ = 0;
  ++evaluation_epoch_;
  buffer_.clear();
  next_seq_ = 1;
  selected_frame_ = 0;
  has_selected_frame_ = false;
  exception_filters_.clear();
  exception_filters_known_ = false;
  terminated_ = false;
  disconnect_reported_ = false;
  pending_attach_ = false;
  if (!transport_->start(command, cwd)) {
    disconnect_reported_ = true;
    return false;
  }

  Json args = Json::object();
  args.set("clientID", Json("quanta"));
  args.set("adapterID", Json("quanta"));
  args.set("linesStartAt1", Json(true));
  args.set("columnsStartAt1", Json(true));
  args.set("pathFormat", Json("path"));
  send_request("initialize", std::move(args));
  return true;
}

bool DapClient::start_attach(const std::string& host, int port) {
  if (!transport_) throw std::runtime_error("DapClient 没有绑定传输层");
  stop();
  requests_.clear();
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  pending_evaluates_ = 0;
  ++evaluation_epoch_;
  buffer_.clear();
  next_seq_ = 1;
  selected_frame_ = 0;
  has_selected_frame_ = false;
  exception_filters_.clear();
  exception_filters_known_ = false;
  terminated_ = false;
  disconnect_reported_ = false;
  pending_launch_ = false;
  defer_launch_ = false;
  if (!transport_->connect(host, port)) return false;
  pending_attach_ = true;
  attach_host_ = host;
  attach_port_ = port;
  Json args = Json::object();
  args.set("clientID", Json("quanta"));
  args.set("adapterID", Json("quanta"));
  args.set("linesStartAt1", Json(true));
  args.set("columnsStartAt1", Json(true));
  args.set("pathFormat", Json("path"));
  send_request("initialize", std::move(args));
  return true;
}

void DapClient::stop() {
  stopping_ = true;
  if (transport_ && transport_->alive()) {
    // 先要 adapter 主动杀掉被调试进程：debugpy 会把它放进独立会话，
    // 直接对 adapter 所在的进程组发信号打不到它，会留下孤儿。
    const bool already_done = terminated_;
    terminated_ = false;
    if (!already_done) {
      const int terminate_seq = send_request("terminate", Json::object());
      auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
      while (std::chrono::steady_clock::now() < deadline && requests_.count(terminate_seq)) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
      // 等被调试进程真的退出（terminated 事件），否则 launcher 一被杀它就成孤儿。
      // 最多再等 300ms：停止调试不该让整个界面冻结两秒。
      deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
      while (std::chrono::steady_clock::now() < deadline && !terminated_) {
        pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }

    Json args = Json::object();
    args.set("terminateDebuggee", Json(true));
    send_request("disconnect", std::move(args));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  // 进程已经退出时也要收掉管道和句柄，不然适配器崩溃后这些资源一直挂着。
  if (transport_) transport_->stop();
  requests_.clear();
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  pending_evaluates_ = 0;
  ++evaluation_epoch_;
  buffer_.clear();
  pending_launch_ = false;
  bp_pending_ = 0;
  config_queued_ = false;
  config_delayed_ = false;
  pending_ready_ = false;
  selected_frame_ = 0;
  has_selected_frame_ = false;
  exception_filters_.clear();
  exception_filters_known_ = false;
  disconnect_reported_ = true;
  stopping_ = false;
}

void DapClient::send_pending_launch() {
  if (!pending_launch_) return;
  pending_launch_ = false;
  Json args = Json::object();
  args.set("program", Json(pending_program_));
  args.set("cwd", Json(pending_cwd_));
  args.set("stopOnEntry", Json(pending_stop_on_entry_ == "true"));
  if (!pending_args_.empty()) {
    Json list = Json::array();
    for (const std::string& a : pending_args_) list.push(Json(a));
    args.set("args", std::move(list));
  }
  if (!pending_env_.empty()) {
    Json obj = Json::object();
    for (const auto& [k, v] : pending_env_) obj.set(k, Json(v));
    args.set("env", std::move(obj));
  }
  args.set("console", Json("internalConsole"));
  args.set("justMyCode", Json(pending_just_my_code_));
  send_request("launch", std::move(args));
}

void DapClient::launch(const std::string& program, const std::string& cwd,
                       const std::string& stop_on_entry,
                       const std::vector<std::string>& args,
                       const std::vector<std::pair<std::string, std::string>>& env,
                       bool just_my_code) {
  if (!running()) return;
  pending_program_ = program;
  pending_cwd_ = cwd;
  pending_stop_on_entry_ = stop_on_entry;
  pending_args_ = args;
  pending_env_ = env;
  pending_just_my_code_ = just_my_code;
  pending_launch_ = true;
  // initialize 的响应回来之前不能发 launch，先记下来；defer_launch_ 时等
  // initialized 事件触发上层装好断点后再由 configuration_done 发 launch。
  if (!defer_launch_ && requests_.empty()) send_pending_launch();
}

void DapClient::set_breakpoints(const std::string& path, const std::vector<DapBreakpoint>& points) {
  if (!running()) return;
  ++bp_pending_;
  Json list = Json::array();
  for (const DapBreakpoint& point : points) {
    Json bp = Json::object();
    bp.set("line", Json(point.line));
    if (!point.condition.empty()) bp.set("condition", Json(point.condition));
    if (!point.log_message.empty()) bp.set("logMessage", Json(point.log_message));
    list.push(std::move(bp));
  }
  Json src = Json::object();
  src.set("path", Json(path));
  Json args = Json::object();
  args.set("source", std::move(src));
  args.set("breakpoints", std::move(list));
  send_request("setBreakpoints", std::move(args));
}

void DapClient::set_exception_breakpoints(const std::vector<std::string>& filters) {
  if (!running()) return;
  Json list = Json::array();
  for (const std::string& f : filters) list.push(Json(f));
  Json args = Json::object();
  args.set("filters", std::move(list));
  send_request("setExceptionBreakpoints", std::move(args));
}

void DapClient::evaluate(const std::string& expression, const std::string& context) {
  if (!running() || expression.empty()) return;
  Json args = Json::object();
  args.set("expression", Json(expression));
  args.set("context", Json(context.empty() ? std::string("watch") : context));
  if (has_selected_frame_) args.set("frameId", Json(selected_frame_));
  ++pending_evaluates_;
  send_frame_request("evaluate", std::move(args));
}

int DapClient::evaluate_async(const std::string& expression, const std::string& context,
                              std::function<void(const std::string&, bool)> callback) {
  if (!running() || expression.empty()) return -1;
  Json args = Json::object();
  args.set("expression", Json(expression));
  args.set("context", Json(context.empty() ? std::string("hover") : context));
  if (has_selected_frame_) args.set("frameId", Json(selected_frame_));
  ++pending_evaluates_;
  const int seq = send_frame_request("evaluate", std::move(args));
  if (callback) async_eval_cbs_[seq] = std::move(callback);
  return seq;
}

int DapClient::fetch_variables(int variables_reference,
                               std::function<void(const std::vector<DapVar>&)> callback) {
  if (!running() || variables_reference <= 0) return -1;
  Json args = Json::object();
  args.set("variablesReference", Json(variables_reference));
  const int seq = send_frame_request("variables", std::move(args));
  if (callback) async_var_cbs_[seq] = std::move(callback);
  return seq;
}

void DapClient::select_frame(int frame_id) {
  if (!running()) return;
  // 换帧后旧帧的 scopes/variables/evaluate 都作废；代次一变，在途响应自动丢弃。
  ++evaluation_epoch_;
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  selected_frame_ = frame_id;
  has_selected_frame_ = true;
  Json args = Json::object();
  args.set("frameId", Json(frame_id));
  send_frame_request("scopes", std::move(args));
}

void DapClient::configuration_done() {
  // 断点响应还没回来就发 configurationDone，gdb 会先跑起来，
  // 那些还没绑定的断点就永远不生效；等断点响应到齐再宣告配置完成。
  if (bp_pending_ > 0) {
    config_queued_ = true;
    return;
  }
  if (defer_launch_ && pending_launch_) {
    // 没有断点：先 launch；gdb 15 会立即运行，gdb 16 等 configurationDone。
    send_pending_launch();
  }
  send_request("configurationDone", Json::object());
}

void DapClient::continue_() {
  ++evaluation_epoch_;
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  // 继续执行后旧栈帧就失效了，求值不能再带旧 frameId。
  has_selected_frame_ = false;
  selected_frame_ = 0;
  Json args = Json::object();
  args.set("threadId", Json(thread_id_));
  args.set("singleThread", Json(false));
  send_request("continue", std::move(args));
}

void DapClient::next() {
  ++evaluation_epoch_;
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  has_selected_frame_ = false;
  selected_frame_ = 0;
  Json args = Json::object();
  args.set("threadId", Json(thread_id_));
  send_request("next", std::move(args));
}

void DapClient::step_in() {
  ++evaluation_epoch_;
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  has_selected_frame_ = false;
  selected_frame_ = 0;
  Json args = Json::object();
  args.set("threadId", Json(1));
  send_request("stepIn", std::move(args));
}

void DapClient::step_out() {
  ++evaluation_epoch_;
  request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
  has_selected_frame_ = false;
  selected_frame_ = 0;
  Json args = Json::object();
  args.set("threadId", Json(1));
  send_request("stepOut", std::move(args));
}

void DapClient::pause() {
  Json args = Json::object();
  args.set("threadId", Json(thread_id_));
  send_request("pause", std::move(args));
}

void DapClient::pump() {
  if (!transport_) return;
  // gdb 的 DAP 在 configurationDone 之后才真正 exec；断点响应刚回来就宣告配置完成，
  // pending 断点来不及绑到符号上，程序会直接跑完。给适配器留一点处理窗口。
  if (pending_ready_ && std::chrono::steady_clock::now() >= ready_at_) {
    pending_ready_ = false;
    if (on_ready) on_ready();
  }
  if (config_delayed_ && std::chrono::steady_clock::now() >= config_at_) {
    config_delayed_ = false;
    send_request("configurationDone", Json::object());
  }
  buffer_ += transport_->read_available();
  for (;;) {
    const size_t head_end = buffer_.find("\r\n\r\n");
    if (head_end == std::string::npos) break;
    const size_t colon = buffer_.find(':');
    if (colon == std::string::npos || colon > head_end) {
      buffer_.clear();
      break;
    }
    size_t length = 0;
    try {
      length = static_cast<size_t>(std::stoul(buffer_.substr(colon + 1, head_end - colon - 1)));
    } catch (const std::exception&) {
      buffer_.clear();
      break;
    }
    const size_t body_start = head_end + 4;
    if (buffer_.size() < body_start + length) break;
    std::string body = buffer_.substr(body_start, length);
    buffer_.erase(0, body_start + length);
    Json message;
    try {
      message = Json::parse(body);
    } catch (const std::exception& e) {
      error(std::string("消息解析失败: ") + e.what());
      continue;
    }
    handle(message);
  }
  // 适配器进程自己没了（崩溃或被外部杀掉）：正常退出会先发 terminated 事件，
  // 这里兜住没有事件的那条路径，否则界面会一直以为调试还在进行。
  if (!stopping_ && !transport_->alive() && !terminated_ && !disconnect_reported_) {
    disconnect_reported_ = true;
    error("调试适配器已退出");
    if (on_disconnect) on_disconnect();
    stop();
  }
}

void DapClient::handle(const Json& message) {
  const Json* type = message.find("type");
  if (!type || !type->is_string()) return;

  if (type->str() == "response") {
    const Json* seq = message.find("request_seq");
    const Json* success = message.find("success");
    const Json* msg = message.find("message");
    const Json* body = message.find("body");
    handle_response(seq ? static_cast<int>(seq->number()) : 0, body ? *body : Json(),
                    success ? success->boolean() : false, msg ? msg->str() : std::string());
    return;
  }
  if (type->str() == "event") {
    const Json* event = message.find("event");
    const Json* body = message.find("body");
    if (event && event->is_string()) handle_event(event->str(), body ? *body : Json());
  }
}

void DapClient::handle_response(int request_seq, const Json& body, bool success,
                                const std::string& message) {
  auto it = requests_.find(request_seq);
  if (it == requests_.end()) return;
  const std::string command = it->second;
  requests_.erase(it);
  std::function<void(const std::string&, bool)> async_eval_cb;
  if (auto cb = async_eval_cbs_.find(request_seq); cb != async_eval_cbs_.end()) {
    async_eval_cb = std::move(cb->second);
    async_eval_cbs_.erase(cb);
  }
  std::function<void(const std::vector<DapVar>&)> async_var_cb;
  if (auto cb = async_var_cbs_.find(request_seq); cb != async_var_cbs_.end()) {
    async_var_cb = std::move(cb->second);
    async_var_cbs_.erase(cb);
  }
  if (command == "evaluate" && pending_evaluates_ > 0) --pending_evaluates_;
  // 停止过程中只处理 terminate/disconnect 的响应；栈/变量/求值回调会把界面又拉回调试态。
  if (stopping_ && (command == "stackTrace" || command == "scopes" || command == "variables" ||
                    command == "evaluate" || command == "launch"))
    return;
  if (command == "evaluate" || command == "stackTrace" || command == "scopes" ||
      command == "variables") {
    const auto request = request_epochs_.find(request_seq);
    if (request == request_epochs_.end()) return;
    const bool current = request->second == evaluation_epoch_;
    request_epochs_.erase(request);
    if (!current) return;
  }
  if (command == "setBreakpoints") {
    if (bp_pending_ > 0) --bp_pending_;
    if (const Json* list = body.find("breakpoints"); list && list->is_array()) {
      for (const Json& bp : *list->array_items()) {
        if (!bp.is_object()) continue;
        const Json* verified = bp.find("verified");
        if (!verified || !verified->is_bool() || verified->boolean()) continue;
        const Json* msg = bp.find("message");
        if (!msg || !msg->is_string() || msg->str().empty()) continue;
        const Json* line = bp.find("line");
        std::string where;
        if (line && line->is_number())
          where = "（第 " + std::to_string(static_cast<int>(line->number())) + " 行）";
        error("断点未验证" + where + ": " + msg->str());
      }
    }
    if (bp_pending_ == 0 && config_queued_) {
      config_queued_ = false;
      if (defer_launch_) {
        // 断点已装好：先发 launch，再立即 configurationDone（gdb 15/16 都能在 2 行源程序上命中）
        send_pending_launch();
        send_request("configurationDone", Json::object());
      } else {
        config_delayed_ = true;
        config_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
      }
    }
  }
  if (!success) {
    if (async_eval_cb) {
      async_eval_cb(message.empty() ? "<不可用>" : message, false);
      return;
    }
    error(command + " 失败: " + message);
    return;
  }

  if (command == "initialize") {
    exception_filters_.clear();
    if (const Json* filters = body.find("exceptionBreakpointFilters");
        filters && filters->is_array()) {
      for (const Json& item : *filters->array_items()) {
        if (!item.is_object()) continue;
        // DAP 规范字段名是 filter；兼容个别用 id 的实现。
        const Json* id = item.find("filter");
        if (!id) id = item.find("id");
        if (!id || !id->is_string() || id->str().empty()) continue;
        DapExceptionFilter filter;
        filter.id = id->str();
        if (const Json* label = item.find("label"); label && label->is_string())
          filter.label = label->str();
        if (const Json* def = item.find("default"); def && def->is_bool())
          filter.is_default = def->boolean();
        exception_filters_.push_back(std::move(filter));
      }
    }
    exception_filters_known_ = true;
    if (pending_attach_) {
      pending_attach_ = false;
      Json args = Json::object();
      args.set("name", Json("attach"));
      args.set("type", Json("python"));
      args.set("request", Json("attach"));
      Json connect_args = Json::object();
      connect_args.set("host", Json(attach_host_));
      connect_args.set("port", Json(attach_port_));
      args.set("connect", std::move(connect_args));
      args.set("justMyCode", Json(true));
      args.set("pathMappings", Json::array());
      send_request("attach", std::move(args));
    }
    if (pending_launch_ && !defer_launch_) send_pending_launch();
    return;
  }

  if (command == "stackTrace") {
    std::vector<DapFrame> frames;
    const Json* list = body.find("stackFrames");
    if (list && list->is_array()) {
      for (size_t i = 0; i < list->size(); ++i) {
        const Json& f = (*list)[i];
        DapFrame frame;
        if (const Json* id = f.find("id")) frame.id = static_cast<int>(id->number());
        if (const Json* n = f.find("name")) frame.name = n->str();
        if (const Json* l = f.find("line")) frame.line = static_cast<int>(l->number());
        if (const Json* src = f.find("source")) {
          if (const Json* p = src->find("path")) frame.path = p->str();
        }
        frames.push_back(std::move(frame));
      }
    }
    if (!frames.empty()) {
      selected_frame_ = frames.front().id;
      has_selected_frame_ = true;
      if (on_stack) on_stack(frames);
      Json args = Json::object();
      args.set("frameId", Json(selected_frame_));
      send_frame_request("scopes", std::move(args));
    } else {
      // 线程没有栈帧（程序已跑完/未停住）时必须清掉旧帧，否则界面继续显示上一帧。
      has_selected_frame_ = false;
      selected_frame_ = 0;
      if (on_stack) on_stack(frames);
    }
    return;
  }

  if (command == "scopes") {
    int args_ref = -1;
    int locals_ref = -1;
    int fallback_ref = -1;
    const Json* list = body.find("scopes");
    if (list && list->is_array()) {
      for (size_t i = 0; i < list->size(); ++i) {
        const Json& s = (*list)[i];
        const Json* vr = s.find("variablesReference");
        if (!vr || !vr->is_number()) continue;
        const Json* name = s.find("name");
        const std::string scope_name = name && name->is_string() ? name->str() : std::string();
        const int ref = static_cast<int>(vr->number());
        if (ref <= 0) continue;
        if (scope_name == "Local" || scope_name == "Locals")
          locals_ref = ref;
        else if (scope_name == "Arguments")
          args_ref = ref;
        else if (fallback_ref < 0)
          fallback_ref = ref;
      }
    }
    std::vector<int> refs;
    if (args_ref > 0 || locals_ref > 0) {
      if (args_ref > 0) refs.push_back(args_ref);
      if (locals_ref > 0 && locals_ref != args_ref) refs.push_back(locals_ref);
    } else if (fallback_ref > 0) {
      refs.push_back(fallback_ref);
    }
    scope_var_seqs_.clear();
    scope_vars_accum_.clear();
    scope_vars_pending_ = 0;
    for (const int ref : refs) {
      Json args = Json::object();
      args.set("variablesReference", Json(ref));
      const int seq = send_frame_request("variables", std::move(args));
      scope_var_seqs_.insert(seq);
      ++scope_vars_pending_;
    }
    if (refs.empty() && on_variables) on_variables({});
    return;
  }

  if (command == "variables") {
    std::vector<DapVar> out;
    const Json* list = body.find("variables");
    if (list && list->is_array()) {
      for (size_t i = 0; i < list->size(); ++i) {
        const Json& v = (*list)[i];
        DapVar item;
        if (const Json* n = v.find("name")) item.name = n->str();
        if (const Json* val = v.find("value")) item.value = val->str();
        if (const Json* t = v.find("type")) item.type = t->str();
        if (const Json* ref = v.find("variablesReference"); ref && ref->is_number())
          item.variables_reference = static_cast<int>(ref->number());
        out.push_back(std::move(item));
      }
    }
    if (async_var_cb) {
      async_var_cb(out);
      return;
    }
    if (scope_var_seqs_.erase(request_seq) > 0) {
      for (DapVar& item : out) {
        bool duplicate = false;
        for (const DapVar& existing : scope_vars_accum_)
          if (existing.name == item.name) {
            duplicate = true;
            break;
          }
        if (!duplicate) scope_vars_accum_.push_back(std::move(item));
      }
      if (--scope_vars_pending_ <= 0) {
        scope_vars_pending_ = 0;
        std::vector<DapVar> merged = std::move(scope_vars_accum_);
        scope_vars_accum_.clear();
        if (on_variables) on_variables(merged);
      }
      return;
    }
    if (on_variables) on_variables(out);
    return;
  }

  if (command == "evaluate") {
    std::string value;
    if (const Json* r = body.find("result")) value = r->str();
    if (async_eval_cb) {
      async_eval_cb(value.empty() ? "<无结果>" : value, true);
      return;
    }
    if (on_evaluate) on_evaluate(value.empty() ? "<无结果>" : value);
    return;
  }
}

void DapClient::handle_event(const std::string& event, const Json& body) {
  if (event == "initialized") {
    if (defer_launch_) {
      // gdb 15 在 launch 请求到达时就运行程序；必须先在 initialized 里装好断点，
      // 再由 configuration_done 发 launch + configurationDone。
      if (on_ready) on_ready();
      return;
    }
    // gdb 的 DAP 在 launch 还没处理完时收到 setBreakpoints 会把它丢掉，
    // 断点永远 pending；等一会儿再让上层来设断点。
    pending_ready_ = true;
    ready_at_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(600);
    return;
  }
  if (event == "stopped") {
    const Json* thread = body.find("threadId");
    const Json* reason = body.find("reason");
    const std::string reason_s = reason && reason->is_string() ? reason->str() : std::string();
    // gdb 在对函数调用求值（p foo()）时会发一个 reason=function call 的临时吗 stop 事件；
    // 不能按用户断点/单步停住处理，否则会清空求值队列/在途响应，结果丢失。
    if (reason_s == "function call") return;
    thread_id_ = thread ? static_cast<int>(thread->number()) : 1;
    // 新 stop 默认回到栈顶；上一轮在途响应不能污染新停止点。
    ++evaluation_epoch_;
    request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
    has_selected_frame_ = false;
    selected_frame_ = 0;
    Json args = Json::object();
    args.set("threadId", Json(thread_id_));
    send_frame_request("stackTrace", std::move(args));
    if (on_stopped) {
      // 具体位置等 stackTrace 回来再报，这里先给出原因
      on_stopped(std::string(), 0, reason_s);
    }
    return;
  }
  if (event == "continued") {
    // gdb 对函数调用求值（p foo()）会先发一个临时 continued，随后 stopped reason=function call
    // 和 evaluate 响应；这不是用户点继续，不能清掉在途求值/帧状态。
    if (pending_evaluates_ > 0) return;
    ++evaluation_epoch_;
    request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
    has_selected_frame_ = false;
    selected_frame_ = 0;
    if (on_continued) on_continued();
    return;
  }
  if (event == "output") {
    const Json* text = body.find("output");
    const Json* cat = body.find("category");
    const std::string category = cat && cat->is_string() ? cat->str() : std::string();
    if (text && text->is_string()) {
      if (on_output_category)
        on_output_category(text->str(), category);
      else if (on_output)
        on_output(text->str());
    }
    return;
  }
  if (event == "terminated" || event == "exited") {
    // 有的适配器 exited 和 terminated 都发；只处理一次，避免界面状态被清理两遍。
    if (terminated_) return;
    terminated_ = true;
    ++evaluation_epoch_;
    request_epochs_.clear();
  async_eval_cbs_.clear();
  async_var_cbs_.clear();
  scope_var_seqs_.clear();
  scope_vars_pending_ = 0;
  scope_vars_accum_.clear();
    has_selected_frame_ = false;
    selected_frame_ = 0;
    if (on_terminated) on_terminated();
    return;
  }
}

}  // namespace core
