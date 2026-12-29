#include "core/lsp_client.h"

#include <algorithm>
#include <cstdlib>
#include <cctype>
#include <filesystem>
#include <stdexcept>

namespace core {
namespace {

std::string uri_escape(const std::string& s) {
  static const char* kHex = "0123456789ABCDEF";
  std::string out;
  for (const unsigned char c : s) {
    const bool safe = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                      c == '-' || c == '_' || c == '.' || c == '~' || c == '/' || c == ':';
    if (safe) {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0xF]);
    }
  }
  return out;
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string uri_unescape(const std::string& s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_value(s[i + 1]);
      const int lo = hex_value(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>(hi * 16 + lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

LspPosition read_position(const Json& j) {
  LspPosition p;
  if (const Json* l = j.find("line")) p.line = static_cast<int>(l->number());
  if (const Json* c = j.find("character")) p.character = static_cast<int>(c->number());
  return p;
}

LspRange read_range(const Json& j) {
  LspRange r;
  if (const Json* s = j.find("start")) r.start = read_position(*s);
  if (const Json* e = j.find("end")) r.end = read_position(*e);
  return r;
}

}  // namespace

size_t lsp_utf16_to_byte(std::string_view line, int character) {
  size_t bytes = 0;
  int units = 0;
  while (bytes < line.size() && units < character) {
    const unsigned char c = static_cast<unsigned char>(line[bytes]);
    size_t len = 1;
    int width = 1;
    if ((c & 0xE0) == 0xC0) {
      len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      len = 4;
      width = 2;  // 辅助平面在 UTF-16 里占两个码元
    }
    bytes = std::min(line.size(), bytes + len);
    units += width;
  }
  return bytes;
}

std::vector<ResolvedLspDiagnostic> resolve_lsp_diagnostics(
    const Document* doc, const std::vector<LspDiagnostic>& diagnostics) {
  std::vector<ResolvedLspDiagnostic> resolved;
  resolved.reserve(diagnostics.size());
  for (const LspDiagnostic& diagnostic : diagnostics) {
    ResolvedLspDiagnostic out;
    out.row = diagnostic.range.start.line;
    out.character = std::max(0, diagnostic.range.start.character);
    out.col = static_cast<size_t>(out.character);
    out.severity = diagnostic.severity;
    out.message = diagnostic.message;
    if (doc && out.row >= 0 && out.row < doc->line_count()) {
      const size_t line_begin = doc->line_begin(out.row);
      const std::string_view line(doc->text().data() + line_begin,
                                  doc->line_end(out.row) - line_begin);
      const size_t begin = lsp_utf16_to_byte(line, diagnostic.range.start.character);
      const size_t end = diagnostic.range.end.line == out.row
                             ? lsp_utf16_to_byte(line, diagnostic.range.end.character)
                             : line.size();
      out.col = begin;
      out.begin = line_begin + begin;
      out.end = line_begin + std::max(begin, end);
      out.resolved = true;
    }
    resolved.push_back(std::move(out));
  }
  return resolved;
}

namespace {

/// definition / references 的返回体都是 Location 数组（或单个 Location）。
std::vector<LspLocation> parse_locations(const Json& result) {
  std::vector<LspLocation> locs;
  auto add_location = [&locs](const Json& loc) {
    LspLocation out;
    const Json* uri = loc.find("uri");
    const Json* target = loc.find("targetUri");
    const Json* range = loc.find("range");
    if (uri && uri->is_string()) out.path = uri_to_path(uri->str());
    if (target && target->is_string()) out.path = uri_to_path(target->str());
    if (range) {
      out.range = read_range(*range);
    } else if (const Json* selection = loc.find("targetSelectionRange")) {
      // LocationLink 的精确符号范围比覆盖整个定义的 targetRange 更适合落光标。
      out.range = read_range(*selection);
    } else if (const Json* target_range = loc.find("targetRange")) {
      out.range = read_range(*target_range);
    }
    if (!out.path.empty()) locs.push_back(std::move(out));
  };
  if (result.is_array()) {
    for (size_t i = 0; i < result.size(); ++i) add_location(result[i]);
  } else if (result.is_object()) {
    add_location(result);
  }
  return locs;
}

Json make_position(LspPosition p) {
  Json j = Json::object();
  j.set("line", Json(p.line));
  j.set("character", Json(p.character));
  return j;
}

LspCallItem parse_call_item(const Json& v) {
  LspCallItem item;
  item.raw = v;
  if (const Json* name = v.find("name")) item.name = name->str();
  if (const Json* detail = v.find("detail")) item.detail = detail->str();
  if (const Json* kind = v.find("kind")) item.kind = static_cast<int>(kind->number());
  if (const Json* uri = v.find("uri")) item.path = uri_to_path(uri->str());
  if (const Json* range = v.find("range")) item.range = read_range(*range);
  return item;
}

/// incomingCalls 的每条是 {"from": item, "fromRanges": [...]}；outgoing 用 "to"。
std::vector<LspCall> parse_calls(const Json& result, const char* key) {
  std::vector<LspCall> calls;
  if (!result.is_array()) return calls;
  for (size_t i = 0; i < result.size(); ++i) {
    const Json& entry = result[i];
    const Json* item = entry.find(key);
    if (!item) continue;
    LspCall call;
    call.item = parse_call_item(*item);
    if (call.item.name.empty() && call.item.path.empty()) continue;
    if (const Json* ranges = entry.find("fromRanges")) {
      if (ranges->is_array()) {
        for (size_t k = 0; k < ranges->size(); ++k)
          call.call_ranges.push_back(read_range((*ranges)[k]));
      }
    }
    calls.push_back(std::move(call));
  }
  return calls;
}

Json text_document(const std::string& path) {
  Json j = Json::object();
  j.set("uri", Json(path_to_uri(path)));
  return j;
}

}  // namespace

/// file URI：POSIX 是 file:///abs/path；Windows 盘符写成 file:///D:/path。
/// 盘符里的冒号**不能**百分号编码，否则 LSP 服务器认不出这是本地路径。
std::string path_to_uri(const std::string& path) {
  // 远端 Linux 路径以 '/' 开头；即使在 Windows 客户端上也不能走 std::filesystem::current_path()
  // 当成相对路径拼上盘符，直接按 POSIX 路径编成 file:///... 即可。
  if (!path.empty() && path.front() == '/') return "file://" + uri_escape(path);
  std::filesystem::path abs(path);
  if (abs.is_relative()) abs = std::filesystem::current_path() / abs;
  std::string text = abs.generic_string();  // 统一正斜杠
  if (!text.empty() && text[0] != '/') text.insert(text.begin(), '/');  // D:/x → /D:/x
  return "file://" + uri_escape(text);
}

std::string uri_to_path(const std::string& uri) {
  const std::string prefix = "file://";
  if (uri.rfind(prefix, 0) != 0) return uri;
  std::string path = uri_unescape(uri.substr(prefix.size()));
#ifdef _WIN32
  // /D:/dir/file → D:/dir/file；UNC 的 //host/share 原样保留
  if (path.size() >= 3 && path[0] == '/' && std::isalpha(static_cast<unsigned char>(path[1])) != 0 &&
      path[2] == ':')
    path.erase(path.begin());
#endif
  return path;
}

std::string language_of(const std::string& path) {
  const size_t dot = path.rfind('.');
  const std::string ext = dot == std::string::npos ? std::string() : path.substr(dot);
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".c" || ext == ".h" || ext == ".hpp")
    return "cpp";
  if (ext == ".py") return "python";
  if (ext == ".js" || ext == ".mjs") return "javascript";
  if (ext == ".ts" || ext == ".tsx") return "typescript";
  if (ext == ".json") return "json";
  if (ext == ".html" || ext == ".htm") return "html";
  if (ext == ".css") return "css";
  return "plaintext";
}

bool LspClient::start(const std::string& command, const std::string& root_dir,
                      const std::string& uri_root) {
  if (!transport_) throw std::runtime_error("LspClient 没有绑定传输层");
  stop();
  root_dir_ = uri_root.empty() ? root_dir : uri_root;
  initialized_ = false;
  incremental_sync_ = false;
  requests_.clear();
  docs_.clear();
  versions_.clear();
  queued_.clear();
  buffer_.clear();
  next_id_ = 1;
  if (!transport_->start(command, root_dir)) return false;

  Json caps = Json::object();
  Json td = Json::object();
  Json sync = Json::object();
  sync.set("dynamicRegistration", Json(false));
  td.set("synchronization", std::move(sync));
  Json completion = Json::object();
  Json item = Json::object();
  item.set("snippetSupport", Json(false));
  completion.set("completionItem", std::move(item));
  td.set("completion", std::move(completion));
  td.set("definition", Json::object());
  td.set("declaration", Json::object());
  td.set("typeDefinition", Json::object());
  td.set("implementation", Json::object());
  // 声明 CodeAction literal 支持，服务器才会返回带 edit 的 CodeAction 对象，
  // 而不是退化成需要 executeCommand + applyEdit 的 Command 形式。
  Json code_action = Json::object();
  Json literal_support = Json::object();
  Json action_kind = Json::object();
  Json action_kinds = Json::array();
  for (const char* kind : {"quickfix", "refactor", "refactor.extract", "refactor.inline",
                           "refactor.rewrite", "source", "source.organizeImports"})
    action_kinds.push(Json(kind));
  action_kind.set("valueSet", std::move(action_kinds));
  literal_support.set("codeActionKind", std::move(action_kind));
  code_action.set("codeActionLiteralSupport", std::move(literal_support));
  td.set("codeAction", std::move(code_action));
  caps.set("textDocument", std::move(td));
  // 服务器只有在客户端声明支持时才走 workspace/applyEdit（clangd 的 quickfix 命令依赖它）。
  Json workspace = Json::object();
  workspace.set("applyEdit", Json(true));
  Json workspace_edit = Json::object();
  workspace_edit.set("documentChanges", Json(true));
  workspace.set("workspaceEdit", std::move(workspace_edit));
  caps.set("workspace", std::move(workspace));

  Json params = Json::object();
  params.set("processId", Json());
  params.set("rootUri", Json(path_to_uri(root_dir)));
  params.set("capabilities", std::move(caps));
  send_request("initialize", std::move(params));
  return true;
}

void LspClient::stop() {
  if (transport_) transport_->stop();
  initialized_ = false;
  incremental_sync_ = false;
  queued_.clear();
  buffer_.clear();
}

void LspClient::cancel_request(int id) {
  if (id <= 0) return;
  const bool removed = requests_.erase(id) > 0;
  if (!removed || !initialized_) return;
  Json params = Json::object();
  params.set("id", Json(id));
  send_notification("$/cancelRequest", std::move(params));
}

void LspClient::post(const Json& message) {
  if (!transport_ || !transport_->alive()) return;
  std::string body = message.dump();
  std::string frame = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  transport_->write(frame);
}

int LspClient::send_request(const std::string& method, Json params) {
  const int id = next_id_++;
  requests_[id] = method;
  Json msg = Json::object();
  msg.set("jsonrpc", Json("2.0"));
  msg.set("id", Json(id));
  msg.set("method", Json(method));
  msg.set("params", std::move(params));
  post(msg);
  return id;
}

void LspClient::send_notification(const std::string& method, Json params) {
  // 握手前先排队，initialized 之后按序补发
  if (!initialized_ && method != "initialized" && method != "exit") {
    queued_.emplace_back(method, std::move(params));
    return;
  }
  Json msg = Json::object();
  msg.set("jsonrpc", Json("2.0"));
  msg.set("method", Json(method));
  msg.set("params", std::move(params));
  post(msg);
}

void LspClient::did_open(const std::string& path, const std::string& text) {
  docs_[path] = text;
  versions_[path] = 1;
  Json td = text_document(path);
  td.set("languageId", Json(language_of(path)));
  td.set("version", Json(1));
  td.set("text", Json(text));
  Json params = Json::object();
  params.set("textDocument", std::move(td));
  send_notification("textDocument/didOpen", std::move(params));
}

void LspClient::did_change(const std::string& path, const std::string& text) {
  auto it = docs_.find(path);
  if (it == docs_.end()) {
    did_open(path, text);
    return;
  }
  if (it->second == text) return;
  const std::string prev = std::move(it->second);
  it->second = text;
  const int version = ++versions_[path];
  Json td = text_document(path);
  td.set("version", Json(version));
  Json change = Json::object();
  if (incremental_sync_) {
    // 最小单区间增量同步：大文件在 SSH 下每改一字只发 ~120B 而不是整文几十~几百 KB。
    const size_t min_len = std::min(prev.size(), text.size());
    size_t pre = 0;
    while (pre < min_len && prev[pre] == text[pre]) ++pre;
    while (pre > 0 && pre < prev.size() &&
           (static_cast<unsigned char>(prev[pre]) & 0xC0) == 0x80)
      --pre;
    if (pre > 0 && pre < prev.size() && prev[pre - 1] == '\r' && prev[pre] == '\n') --pre;
    size_t suf = 0;
    const size_t max_suf = min_len - pre;
    while (suf < max_suf && prev[prev.size() - 1 - suf] == text[text.size() - 1 - suf]) ++suf;
    while (suf > 0 && (static_cast<unsigned char>(prev[prev.size() - suf]) & 0xC0) == 0x80) --suf;
    if (suf > 0 && prev.size() - suf > pre && prev[prev.size() - suf - 1] == '\r' &&
        prev[prev.size() - suf] == '\n')
      --suf;
    auto advance_pos = [&](size_t from, size_t to, int& line, int& col) {
      size_t i = from;
      while (i < to) {
        const unsigned char b = static_cast<unsigned char>(prev[i]);
        if (b == '\n') {
          ++line;
          col = 0;
          ++i;
        } else if (b < 0x80) {
          ++col;
          ++i;
        } else if ((b & 0xE0) == 0xC0) {
          ++col;
          i += std::min<size_t>(2, to - i);
        } else if ((b & 0xF0) == 0xE0) {
          ++col;
          i += std::min<size_t>(3, to - i);
        } else {
          col += 2;  // 4 字节 UTF-8 码点在 LSP 中占 2 个 UTF-16 码元
          i += std::min<size_t>(4, to - i);
        }
      }
    };
    int s_line = 0, s_col = 0;
    advance_pos(0, pre, s_line, s_col);
    int e_line = s_line, e_col = s_col;
    advance_pos(pre, prev.size() - suf, e_line, e_col);
    Json range = Json::object();
    range.set("start", make_position({s_line, s_col}));
    range.set("end", make_position({e_line, e_col}));
    change.set("range", std::move(range));
    change.set("text", Json(text.substr(pre, text.size() - pre - suf)));
  } else {
    change.set("text", Json(text));
  }
  Json changes = Json::array();
  changes.push(std::move(change));
  Json params = Json::object();
  params.set("textDocument", std::move(td));
  params.set("contentChanges", std::move(changes));
  send_notification("textDocument/didChange", std::move(params));
}

void LspClient::did_save(const std::string& path) {
  auto it = docs_.find(path);
  if (it == docs_.end()) return;
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  send_notification("textDocument/didSave", std::move(params));
}

void LspClient::did_close(const std::string& path) {
  if (docs_.erase(path) == 0) return;
  versions_.erase(path);
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  send_notification("textDocument/didClose", std::move(params));
}

int LspClient::completion(const std::string& path, LspPosition pos, char trigger) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  Json ctx = Json::object();
  if (trigger) {
    ctx.set("triggerKind", Json(2));
    ctx.set("triggerCharacter", Json(std::string(1, trigger)));
  } else {
    ctx.set("triggerKind", Json(1));  // Invoked：手动请求
  }
  params.set("context", std::move(ctx));
  return send_request("textDocument/completion", std::move(params));
}

int LspClient::definition(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/definition", std::move(params));
}

int LspClient::declaration(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/declaration", std::move(params));
}

int LspClient::type_definition(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/typeDefinition", std::move(params));
}

int LspClient::implementation(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/implementation", std::move(params));
}

int LspClient::references(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  Json ctx = Json::object();
  ctx.set("includeDeclaration", Json(true));
  params.set("context", std::move(ctx));
  return send_request("textDocument/references", std::move(params));
}

int LspClient::prepare_call_hierarchy(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/prepareCallHierarchy", std::move(params));
}

int LspClient::incoming_calls(const LspCallItem& item) {
  Json params = Json::object();
  params.set("item", item.raw);
  return send_request("callHierarchy/incomingCalls", std::move(params));
}

int LspClient::outgoing_calls(const LspCallItem& item) {
  Json params = Json::object();
  params.set("item", item.raw);
  return send_request("callHierarchy/outgoingCalls", std::move(params));
}

int LspClient::prepare_type_hierarchy(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/prepareTypeHierarchy", std::move(params));
}

int LspClient::supertypes(const LspCallItem& item) {
  Json params = Json::object();
  params.set("item", item.raw);
  return send_request("typeHierarchy/supertypes", std::move(params));
}

int LspClient::subtypes(const LspCallItem& item) {
  Json params = Json::object();
  params.set("item", item.raw);
  return send_request("typeHierarchy/subtypes", std::move(params));
}

int LspClient::workspace_symbols(const std::string& query) {
  Json params = Json::object();
  params.set("query", Json(query));
  return send_request("workspace/symbol", std::move(params));
}

int LspClient::document_symbols(const std::string& path) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  return send_request("textDocument/documentSymbol", std::move(params));
}

int LspClient::folding_ranges(const std::string& path) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  return send_request("textDocument/foldingRange", std::move(params));
}

int LspClient::hover(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/hover", std::move(params));
}

int LspClient::signature_help(const std::string& path, LspPosition pos) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  return send_request("textDocument/signatureHelp", std::move(params));
}

int LspClient::rename(const std::string& path, LspPosition pos, const std::string& new_name) {
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("position", make_position(pos));
  params.set("newName", Json(new_name));
  return send_request("textDocument/rename", std::move(params));
}

int LspClient::code_action(const std::string& path, LspRange range_in,
                               Json diagnostics) {
  Json range = Json::object();
  range.set("start", make_position(range_in.start));
  range.set("end", make_position(range_in.end));
  Json context = Json::object();
  context.set("diagnostics", diagnostics.is_array() ? std::move(diagnostics) : Json::array());
  Json params = Json::object();
  params.set("textDocument", text_document(path));
  params.set("range", std::move(range));
  params.set("context", std::move(context));
  return send_request("textDocument/codeAction", std::move(params));
}

int LspClient::execute_command(const Json& command) {
  const Json* name = command.find("command");
  const Json* args = command.find("arguments");
  Json params = Json::object();
  params.set("command", name ? Json(name->str()) : Json(""));
  params.set("arguments", args ? *args : Json::array());
  return send_request("workspace/executeCommand", std::move(params));
}

void LspClient::pump() {
  if (!transport_) return;
  const std::string data = transport_->read_available();
  if (!data.empty()) {
    buffer_ += data;
    drain();
  }
  if (!transport_->alive() && !buffer_.empty()) {
    buffer_.clear();
    if (on_log) on_log("语言服务器已退出");
  }
}

void LspClient::drain() {
  constexpr size_t kMaxMessage = 64u * 1024u * 1024u;  // 单条消息上限，防止垃圾长度把缓冲撑爆
  constexpr size_t kMaxBuffer = 96u * 1024u * 1024u;
  auto is_cancelled_large_response = [&](std::string_view body) -> bool {
    // 已被取消/顶替的超大响应（如 ty 返回的 250KB 补全包）直接跳过 JSON 解析，避免卡主线程。
    if (body.size() <= 4096) return false;
    const std::string_view head = body.substr(0, std::min<size_t>(body.size(), 256));
    if (head.find("\"method\"") != std::string_view::npos) return false;
    if (head.find("\"result\"") == std::string_view::npos &&
        head.find("\"error\"") == std::string_view::npos)
      return false;
    const size_t id_pos = head.find("\"id\"");
    if (id_pos == std::string_view::npos) return false;
    size_t p = head.find(':', id_pos + 4);
    if (p == std::string_view::npos) return false;
    ++p;
    while (p < head.size() && (head[p] == ' ' || head[p] == '\t')) ++p;
    if (p >= head.size() || head[p] < '0' || head[p] > '9') return false;
    int id = 0;
    while (p < head.size() && head[p] >= '0' && head[p] <= '9') {
      if (id > 100000000) return false;
      id = id * 10 + (head[p] - '0');
      ++p;
    }
    return requests_.find(id) == requests_.end();
  };
  size_t cursor = 0;
  for (;;) {
    const std::string_view rem(buffer_.data() + cursor, buffer_.size() - cursor);
    // 协议流前面混进日志（stderr 合并、第三方库写 stdout）时先丢到第一个帧头。
    if (rem.rfind("Content-Length:", 0) != 0) {
      const size_t at = rem.find("Content-Length:");
      if (at == std::string_view::npos) {
        if (rem.size() > 4096) cursor = buffer_.size() - 32;
        break;  // 可能是半个头，等更多数据
      }
      if (on_log && at > 0) on_log("丢弃协议流前的非帧数据 " + std::to_string(at) + " 字节");
      cursor += at;
      continue;
    }
    const size_t sep = rem.find("\r\n\r\n");
    if (sep == std::string_view::npos) {
      if (rem.size() > kMaxBuffer) {
        cursor = buffer_.size();
        if (on_log) on_log("LSP 头部过长，丢弃缓冲区");
      }
      break;
    }
    const std::string_view header = rem.substr(0, sep);
    const size_t pos = header.find("Content-Length:");
    if (pos == std::string_view::npos) {
      cursor += sep + 4;  // 头不对，丢一帧继续
      continue;
    }
    // 头部可能不止 Content-Length 一行（pylsp 会带 Content-Type），只解析长度字段那一行。
    const size_t value_begin = pos + 15;
    const size_t value_end = header.find("\r\n", value_begin);
    const std::string_view digits =
        header.substr(value_begin, value_end == std::string_view::npos ? std::string_view::npos
                                                                       : value_end - value_begin);
    size_t length = 0;
    bool valid = !digits.empty();
    for (const char ch : digits) {
      if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
      if (ch < '0' || ch > '9') {
        valid = false;
        break;
      }
      if (length > kMaxMessage / 10) {
        valid = false;
        break;
      }
      length = length * 10 + static_cast<size_t>(ch - '0');
    }
    if (!valid || length > kMaxMessage) {
      if (on_log) on_log("LSP Content-Length 非法，丢弃当前帧头");
      cursor += sep + 4;
      continue;
    }
    const size_t body_start = sep + 4;
    if (rem.size() < body_start + length) break;  // 等更多数据
    const std::string_view body_sv = rem.substr(body_start, length);
    cursor += body_start + length;
    if (is_cancelled_large_response(body_sv)) continue;

    std::string err;
    const Json msg = Json::parse(std::string(body_sv), &err);
    if (!err.empty()) {
      if (on_log) on_log("LSP 消息解析失败: " + err);
      continue;
    }
    handle(msg);
  }
  if (cursor > 0) buffer_.erase(0, cursor);
}

void LspClient::handle(const Json& msg) {
  const Json* method = msg.find("method");
  const Json* id = msg.find("id");
  if (method && method->is_string()) {
    if (id && id->is_number()) {
      // clangd 的重构先发 workspace/applyEdit 把结果交回来，等客户端确认
      if (method->str() == "workspace/applyEdit") {
        const Json* params = msg.find("params");
        const Json* edit = params ? params->find("edit") : nullptr;
        std::string failure;
        const bool applied = edit && on_apply_edit && on_apply_edit(*edit, &failure);
        Json ok = Json::object();
        ok.set("applied", Json(applied));
        if (!applied)
          ok.set("failureReason", Json(failure.empty() ? "没有可应用到当前工作区的编辑" : failure));
        Json reply = Json::object();
        reply.set("jsonrpc", Json("2.0"));
        reply.set("id", Json(id->number()));
        reply.set("result", std::move(ok));
        post(reply);
        return;
      }
      // 其它服务器请求（如 window/workDoneProgress/create），一律回空结果
      Json reply = Json::object();
      reply.set("jsonrpc", Json("2.0"));
      reply.set("id", Json(id->number()));
      reply.set("result", Json());
      post(reply);
      return;
    }
    const Json* params = msg.find("params");
    handle_notification(method->str(), params ? *params : Json());
    return;
  }
  if (id && id->is_number()) {
    const Json* result = msg.find("result");
    handle_response(static_cast<int>(id->number()), result ? *result : Json());
  }
}

void LspClient::handle_notification(const std::string& method, const Json& params) {
  if (method == "textDocument/publishDiagnostics") {
    const Json* uri = params.find("uri");
    const Json* diags = params.find("diagnostics");
    if (!uri || !uri->is_string()) return;
    std::vector<LspDiagnostic> out;
    if (diags && diags->is_array()) {
      for (size_t i = 0; i < diags->size(); ++i) {
        const Json& d = (*diags)[i];
        LspDiagnostic item;
        if (const Json* r = d.find("range")) item.range = read_range(*r);
        if (const Json* s = d.find("severity")) item.severity = static_cast<int>(s->number());
        if (const Json* m = d.find("message")) item.message = m->str();
        out.push_back(std::move(item));
      }
    }
    if (on_diagnostics) on_diagnostics(uri_to_path(uri->str()), std::move(out));
    return;
  }
  if (method == "window/logMessage" || method == "window/showMessage") {
    const Json* m = params.find("message");
    if (m && m->is_string() && on_log) on_log(m->str());
    return;
  }
  if (method == "textDocument/publishDiagnostics") return;
  // 其余通知（索引进度、日志）不处理
}

void LspClient::handle_response(int id, const Json& result) {
  auto it = requests_.find(id);
  if (it == requests_.end()) return;
  const std::string kind = it->second;
  requests_.erase(it);

  if (kind == "initialize") {
    initialized_ = true;
    incremental_sync_ = false;
    if (const Json* caps = result.find("capabilities"); caps && caps->is_object()) {
      if (const Json* sync = caps->find("textDocumentSync")) {
        if (sync->is_number()) {
          incremental_sync_ = static_cast<int>(sync->number()) == 2;
        } else if (sync->is_object()) {
          if (const Json* ch = sync->find("change"); ch && ch->is_number())
            incremental_sync_ = static_cast<int>(ch->number()) == 2;
        }
      }
    }
    Json init = Json::object();
    send_notification("initialized", std::move(init));
    auto pending = std::move(queued_);
    queued_.clear();
    for (auto& p : pending) {
      Json msg = Json::object();
      msg.set("jsonrpc", Json("2.0"));
      msg.set("method", Json(p.first));
      msg.set("params", std::move(p.second));
      post(msg);
    }
    if (on_change) on_change();
    return;
  }

  if (kind == "textDocument/completion") {
    std::vector<LspCompletion> items;
    const Json* list = &result;
    if (result.is_object()) {
      if (const Json* l = result.find("items")) list = l;
    }
    // clangd 给局部变量的 label 可能带前导空格（用于对齐），展示和插入都要去掉。
    const auto trim = [](std::string text) {
      const size_t begin = text.find_first_not_of(" \t\r\n");
      if (begin == std::string::npos) return std::string();
      const size_t end = text.find_last_not_of(" \t\r\n");
      return text.substr(begin, end - begin + 1);
    };
    if (list->is_array()) {
      for (size_t i = 0; i < list->size() && i < 300; ++i) {
        const Json& c = (*list)[i];
        LspCompletion item;
        if (const Json* l = c.find("label")) item.label = trim(l->str());
        if (const Json* t = c.find("insertText")) item.insert_text = t->str();
        if (item.insert_text.empty()) {
          // 新版服务器只给 textEdit.newText，insertText 可能缺失。
          if (const Json* te = c.find("textEdit")) {
            if (const Json* value = te->find("newText"))
              item.insert_text = value->str();
            else if (const Json* value = te->find("text"))
              item.insert_text = value->str();
          }
        }
        if (item.insert_text.empty()) item.insert_text = item.label;
        if (const Json* d = c.find("detail")) item.detail = d->str();
        if (const Json* k = c.find("kind")) item.kind = static_cast<int>(k->number());
        if (!item.label.empty()) items.push_back(std::move(item));
      }
    }
    if (on_completion) on_completion(id, std::move(items));
    return;
  }

  if (kind == "workspace/symbol") {
    std::vector<LspSymbol> syms;
    if (result.is_array()) {
      for (size_t i = 0; i < result.size() && i < 300; ++i) {
        const Json& s = result[i];
        LspSymbol sym;
        if (const Json* n = s.find("name")) sym.name = n->str();
        if (const Json* c = s.find("containerName")) sym.container = c->str();
        if (const Json* k = s.find("kind")) sym.kind = static_cast<int>(k->number());
        // clangd 给 SymbolInformation（location 里带 uri+range）
        const Json* loc = s.find("location");
        if (!loc) continue;
        if (const Json* u = loc->find("uri")) sym.loc.path = uri_to_path(u->str());
        if (const Json* r = loc->find("range")) {
          if (const Json* st = r->find("start")) {
            if (const Json* l = st->find("line")) sym.loc.range.start.line = static_cast<int>(l->number());
            if (const Json* ch = st->find("character"))
              sym.loc.range.start.character = static_cast<int>(ch->number());
          }
        }
        if (!sym.name.empty() && !sym.loc.path.empty()) syms.push_back(std::move(sym));
      }
    }
    if (on_symbols) on_symbols(id, std::move(syms));
    return;
  }

  if (kind == "textDocument/documentSymbol") {
    std::vector<LspDocumentSymbol> syms;
    std::function<void(const Json&, int)> walk = [&](const Json& node, int depth) {
      if (!node.is_object()) return;
      LspDocumentSymbol sym;
      sym.depth = depth;
      if (const Json* n = node.find("name")) sym.name = n->str();
      if (const Json* k = node.find("kind")) sym.kind = static_cast<int>(k->number());
      const Json* range = node.find("selectionRange");
      if (!range) range = node.find("range");
      if (range) {
        if (const Json* start = range->find("start")) {
          if (const Json* line = start->find("line"))
            sym.row = static_cast<int>(line->number());
        }
      }
      if (const Json* location = node.find("location")) {
        if (const Json* loc_range = location->find("range")) {
          if (const Json* start = loc_range->find("start")) {
            if (const Json* line = start->find("line"))
              sym.row = static_cast<int>(line->number());
          }
        }
      }
      if (!sym.name.empty()) syms.push_back(sym);
      if (const Json* children = node.find("children"); children && children->is_array()) {
        for (const Json& child : *children->array_items()) walk(child, depth + 1);
      }
    };
    if (result.is_array()) {
      for (const Json& node : *result.array_items()) walk(node, 0);
    }
    if (on_document_symbols) on_document_symbols(id, std::move(syms));
    return;
  }

  if (kind == "textDocument/foldingRange") {
    std::vector<LspFoldingRange> ranges;
    if (result.is_array()) {
      for (const Json& item : *result.array_items()) {
        LspFoldingRange range;
        if (const Json* start = item.find("startLine"))
          range.start_line = static_cast<int>(start->number());
        if (const Json* end = item.find("endLine"))
          range.end_line = static_cast<int>(end->number());
        if (const Json* k = item.find("kind")) range.kind = k->str();
        ranges.push_back(std::move(range));
      }
    }
    if (on_folding_ranges) on_folding_ranges(id, std::move(ranges));
    return;
  }

  if (kind == "textDocument/rename") {
    if (on_rename) on_rename(id, result);
    return;
  }

  if (kind == "textDocument/codeAction") {
    if (on_code_action) on_code_action(id, result);
    return;
  }

  if (kind == "workspace/executeCommand") {
    if (on_command_done) on_command_done(id, result);
    return;
  }

  if (kind == "textDocument/hover") {
    std::string text;
    auto take = [&text](const Json& value) {
      if (value.is_string()) {
        text += value.str();
      } else if (value.is_object()) {
        if (const Json* v = value.find("value")) text += v->str();
      }
    };
    if (const Json* contents = result.find("contents")) {
      if (contents->is_array()) {
        for (size_t i = 0; i < contents->size(); ++i) {
          if (!text.empty()) text += "\n";
          take((*contents)[i]);
        }
      } else {
        take(*contents);
      }
    }
    // clangd 用 markdown：去掉代码围栏，保留签名与注释正文
    std::string clean;
    for (size_t i = 0; i < text.size();) {
      if (text.compare(i, 3, "```") == 0) {
        i += 3;
        while (i < text.size() && text[i] != '\n') ++i;  // 跳过语言标注
        if (i < text.size()) ++i;
        continue;
      }
      if (text[i] == '*' && i + 1 < text.size() && text[i + 1] == '*') {
        i += 2;
        continue;
      }
      if (text[i] == '`') {
        ++i;
        continue;
      }
      clean.push_back(text[i]);
      ++i;
    }
    while (!clean.empty() && (clean.back() == '\n' || clean.back() == ' ')) clean.pop_back();
    if (on_hover) on_hover(id, clean);
    return;
  }

  if (kind == "textDocument/signatureHelp") {
    std::string text;
    const Json* sigs = result.find("signatures");
    if (sigs && sigs->is_array() && sigs->size() > 0) {
      const Json& sig = (*sigs)[0];
      if (const Json* label = sig.find("label")) text = label->str();
      // activeParameter 可能在 result 上，也可能在单个签名里
      int active = -1;
      const Json* ap = result.find("activeParameter");
      if (!ap) ap = sig.find("activeParameter");
      if (ap && ap->is_number()) active = static_cast<int>(ap->number());
      const Json* params = sig.find("parameters");
      if (params && params->is_array() && active >= 0 &&
          static_cast<size_t>(active) < params->size()) {
        const Json& p = (*params)[static_cast<size_t>(active)];
        if (const Json* pl = p.find("label")) {
          if (pl->is_string() && !pl->str().empty()) {
            text += "\n参数 " + std::to_string(active + 1) + "：" + pl->str();
          }
        }
      }
    }
    if (on_signature) on_signature(id, text);
    return;
  }

  if (kind == "textDocument/prepareCallHierarchy") {
    std::vector<LspCallItem> items;
    if (result.is_array()) {
      for (size_t i = 0; i < result.size(); ++i) {
        LspCallItem item = parse_call_item(result[i]);
        if (!item.name.empty() && !item.path.empty()) items.push_back(std::move(item));
      }
    }
    if (on_call_hierarchy) on_call_hierarchy(id, std::move(items));
    return;
  }

  if (kind == "callHierarchy/incomingCalls" || kind == "callHierarchy/outgoingCalls") {
    const bool incoming = kind == "callHierarchy/incomingCalls";
    std::vector<LspCall> calls = parse_calls(result, incoming ? "from" : "to");
    if (incoming) {
      if (on_incoming_calls) on_incoming_calls(id, std::move(calls));
    } else if (on_outgoing_calls) {
      on_outgoing_calls(id, std::move(calls));
    }
    return;
  }

  if (kind == "textDocument/prepareTypeHierarchy" || kind == "typeHierarchy/supertypes" ||
      kind == "typeHierarchy/subtypes") {
    std::vector<LspCallItem> items;
    if (result.is_array()) {
      for (size_t i = 0; i < result.size(); ++i) {
        LspCallItem item = parse_call_item(result[i]);
        if (!item.name.empty() && !item.path.empty()) items.push_back(std::move(item));
      }
    }
    if (kind == "textDocument/prepareTypeHierarchy") {
      if (on_type_hierarchy) on_type_hierarchy(id, std::move(items));
    } else if (kind == "typeHierarchy/supertypes") {
      if (on_supertypes) on_supertypes(id, std::move(items));
    } else if (on_subtypes) {
      on_subtypes(id, std::move(items));
    }
    return;
  }

  const bool navigation = kind == "textDocument/definition" || kind == "textDocument/declaration" ||
                          kind == "textDocument/typeDefinition" || kind == "textDocument/implementation";
  if (navigation || kind == "textDocument/references") {
    std::vector<LspLocation> locs = parse_locations(result);
    if (navigation) {
      if (on_definition) on_definition(id, std::move(locs));
    } else if (on_references) {
      on_references(id, std::move(locs));
    }
    return;
  }
}

}  // namespace core
