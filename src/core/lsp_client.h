#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "core/document.h"
#include "core/json.h"
#include "core/lsp_transport.h"

namespace core {

struct LspPosition {
  int line = 0;       // 0 基
  int character = 0;  // 0 基，按 UTF-16 计（ASCII 场景等价于字节）
};

struct LspRange {
  LspPosition start;
  LspPosition end;
};

struct LspDiagnostic {
  LspRange range;
  int severity = 1;  // 1 错误 2 警告 3 提示 4 消息
  std::string message;
};

/// LSP 默认按 UTF-16 报列；编辑器内部统一使用 UTF-8 字节偏移。
size_t lsp_utf16_to_byte(std::string_view line, int character);

struct ResolvedLspDiagnostic {
  int row = 0;
  int character = 0;  // 保留原始 UTF-16 列，尚未打开的文件也能在打开后准确定位
  size_t col = 0;     // 有文档时是 UTF-8 字节列，否则暂用 UTF-16 列展示
  size_t begin = 0;
  size_t end = 0;
  int severity = 1;
  std::string message;
  bool resolved = false;
};

/// 诊断先按协议原样保存；有对应文档时再换算编辑器的字节范围。
std::vector<ResolvedLspDiagnostic> resolve_lsp_diagnostics(
    const Document* doc, const std::vector<LspDiagnostic>& diagnostics);

struct LspCompletion {
  std::string label;
  std::string insert_text;
  std::string detail;
  int kind = 1;
};

struct LspLocation {
  std::string path;
  LspRange range;
};

/// workspace/symbol 的一条结果：名字 + 所属容器 + 定义位置。
struct LspSymbol {
  std::string name;
  std::string container;
  int kind = 1;
  LspLocation loc;
};

/// 极简 LSP 客户端：握手、全量同步、补全、定义、诊断推送。
/// 单线程：由事件循环在 fd 可读时调 pump()。
class LspClient {
 public:
  void attach(LspTransport* transport) { transport_ = transport; }
  void attach(std::unique_ptr<LspTransport> transport) { owned_ = std::move(transport); transport_ = owned_.get(); }
  bool start(const std::string& command, const std::string& root_dir);
  void stop();
  bool running() const { return transport_ && transport_->alive(); }
  int fd() const { return transport_ ? transport_->fd() : -1; }

  void pump();

  void did_open(const std::string& path, const std::string& text);
  void did_change(const std::string& path, const std::string& text);
  void did_save(const std::string& path);
  void did_close(const std::string& path);
  /// trigger 为 0 表示手动触发（Ctrl+Space），否则是自动触发字符（如 '.'）
  int completion(const std::string& path, LspPosition pos, char trigger = 0);
  int definition(const std::string& path, LspPosition pos);
  int declaration(const std::string& path, LspPosition pos);
  int type_definition(const std::string& path, LspPosition pos);
  int implementation(const std::string& path, LspPosition pos);
  /// 查找符号被引用的所有位置。
  int references(const std::string& path, LspPosition pos);
  /// 全工作区按名字找符号（VS Code 的 Ctrl+T）。
  int workspace_symbols(const std::string& query);
  /// 悬停提示；结果内容已抽成纯文本，空串表示这里没有可说的。
  int hover(const std::string& path, LspPosition pos);
  /// 参数提示：光标在函数调用的实参里时，返回签名和当前参数。
  int signature_help(const std::string& path, LspPosition pos);
  /// 重命名符号；结果是一份 WorkspaceEdit。
  int rename(const std::string& path, LspPosition pos, const std::string& new_name);
  /// 代码操作（Quick Fix / 重构）；范围一般给光标所在整行，服务器按范围里的诊断回动作。
  int code_action(const std::string& path, LspRange range);
  /// 执行服务器给的命令（clangd 的重构以命令形式返回，结果才是 WorkspaceEdit）。
  int execute_command(const Json& command);

  /// 任意状态变化（诊断/补全到达），UI 据此重绘。
  std::function<void()> on_change;
  std::function<void(const std::string& path, std::vector<LspDiagnostic> diags)> on_diagnostics;
  std::function<void(int id, std::vector<LspCompletion> items)> on_completion;
  std::function<void(int id, std::vector<LspLocation> locs)> on_definition;
  std::function<void(int id, std::vector<LspLocation> locs)> on_references;
  std::function<void(int id, std::vector<LspSymbol> syms)> on_symbols;
  std::function<void(int id, std::string text)> on_hover;
  std::function<void(int id, std::string text)> on_signature;
  std::function<void(int id, Json edit)> on_rename;
  std::function<void(int id, Json actions)> on_code_action;
  std::function<void(int id, Json edit)> on_command_done;
  /// 服务器反过来要求客户端应用编辑（clangd 的 applyTweak 走这条路）。
  std::function<bool(Json edit)> on_apply_edit;
  std::function<void(const std::string& message)> on_log;

 private:
  void post(const Json& message);
  void send_notification(const std::string& method, Json params);
  int send_request(const std::string& method, Json params);
  void handle(const Json& msg);
  void handle_notification(const std::string& method, const Json& params);
  void handle_response(int id, const Json& result);
  void drain();

  std::unique_ptr<LspTransport> owned_;
  LspTransport* transport_ = nullptr;
  std::string buffer_;
  int next_id_ = 1;
  bool initialized_ = false;
  std::string root_dir_;
  std::vector<std::pair<std::string, Json>> queued_;  // 握手前缓存的通知
  std::map<int, std::string> requests_;               // id → 请求种类
  std::map<std::string, std::string> docs_;           // 打开过的文档 → 上次文本
  std::map<std::string, int> versions_;
};

/// file:///... 互转，路径里的空格与中文按百分号编码。
std::string path_to_uri(const std::string& path);
std::string uri_to_path(const std::string& uri);
std::string language_of(const std::string& path);

}  // namespace core
